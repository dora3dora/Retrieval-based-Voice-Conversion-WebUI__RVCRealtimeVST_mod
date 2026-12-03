"""RVC inference worker for the RVC Realtime VST2/VST3 plugin."""

from __future__ import annotations

import argparse
import ctypes
import json
import math
import mmap
import os
import struct
import sys
import time
import traceback
from pathlib import Path

MAGIC = 0x50564352
PROTOCOL_VERSION = 1
HEADER_BYTES = 4096
MAX_FRAMES = 131072
MAP_BYTES = HEADER_BYTES + MAX_FRAMES * 4 * 2
INPUT_OFFSET = HEADER_BYTES
OUTPUT_OFFSET = HEADER_BYTES + MAX_FRAMES * 4
STATUS_TEXT_OFFSET = 128
STATUS_TEXT_BYTES = 512
# Written by the worker next to the measured inference time. It counts how often the worker restarted
# its synthesis chain (Formant or Index switched: the CUDA graph, the resampling kernel and the crossfade
# history all change with them). The bridge re-primes the rings when this number moves, because the
# audio that comes out afterwards no longer belongs to the same timeline as the audio before it.
REPRIME_OFFSET = 68

STATUS_STARTING = 1
STATUS_LOADING = 2
STATUS_READY = 3
STATUS_ERROR = -1
STATUS_STOP = -2

# Number of consecutive blocks that may fail before the worker gives up. A single bad block is
# answered with a pass through instead of taking the engine down: the plug-in would otherwise
# restart the model load again and again while the host is playing.
MAX_CONSECUTIVE_BLOCK_ERRORS = 8

# Formant is not a free parameter at runtime: RVC derives return_length2 = ceil(return_length *
# 2**(formant/12)) from it, and that number is part of the CUDA graph name *and* of the shape of the
# tensors captured into it. Every distinct value therefore needs a fresh graph capture (three warmup
# runs plus the capture, typically a second or more), and the graph cache only holds a handful of
# entries. A slider with a 0.01 semitone step used to trigger capture after capture: the audio
# freezes, the pipeline runs dry, and the recovery is heard as loud glitches. The same holds for the
# resampling kernel RVC builds per upsampling rate, and for the faiss index load that happens when
# Index moves away from zero. Such parameters are quantized and applied only after they settled.
FORMANT_STEP_SEMITONES = 0.5
FORMANT_SETTLE_S = 0.5
FORMANT_GAP_S = 2.0
INDEX_SETTLE_S = 0.5
INDEX_GAP_S = 1.5
# How many CUDA graphs the RVC tooling keeps alive. Two of them are the input and output resampler;
# the rest are formant variants. setdefault keeps a user provided value.
CUDA_GRAPH_CACHE_ENTRIES = "12"

SYNCHRONIZE = 0x00100000
EVENT_MODIFY_STATE = 0x0002
WAIT_OBJECT_0 = 0
WAIT_TIMEOUT = 258


def write_value(shared: mmap.mmap, offset: int, fmt: str, value) -> None:
    struct.pack_into("<" + fmt, shared, offset, value)


def quantize_frames(ms: float, sample_rate: int, zc: int) -> int:
    """Frames for a duration, rounded like C++ std::round (half away from zero) and snapped to the
    10 ms unit. The plugin derives the same numbers, and a mismatch would break block sizing."""
    value = ms / 1000.0 * sample_rate / zc
    rounded = math.floor(value + 0.5) if value >= 0.0 else math.ceil(value - 0.5)
    return int(rounded) * zc


def read_value(shared: mmap.mmap, offset: int, fmt: str):
    return struct.unpack_from("<" + fmt, shared, offset)[0]


def finite_or(value, fallback: float) -> float:
    """Shared memory carries whatever the host automated. A NaN or inf would poison the RVC pitch /
    formant caches and later fail inside a CUDA kernel, so every parameter is sanitised here."""
    try:
        number = float(value)
    except (TypeError, ValueError):
        return fallback
    return number if math.isfinite(number) else fallback


def clamp(value: float, low: float, high: float) -> float:
    return low if value < low else (high if value > high else value)


def quantize(value: float, step: float) -> float:
    """Rounds to a multiple of step, half away from zero (same rule as the frame quantization)."""
    if step <= 0.0:
        return value
    scaled = value / step
    rounded = math.floor(scaled + 0.5) if scaled >= 0.0 else math.ceil(scaled - 0.5)
    return float(rounded) * step


class DeferredParameter:
    """Keeps an expensive parameter at its last applied value while the control is still moving.

    The value handed to RVC only changes once the request has been stable for settle_s, and never
    more often than once per gap_s. That turns a slider sweep into a single switch (one CUDA graph
    capture, one resampler, one faiss load) instead of one per controller message, which is what made
    Formant freeze the audio and tear holes into it."""

    def __init__(self, value: float, settle_s: float, gap_s: float):
        self.applied = value
        self.pending = value
        self.pending_since = 0.0
        self.last_change = 0.0
        self.settle_s = settle_s
        self.gap_s = gap_s

    def resolve(self, requested: float, now: float) -> float:
        if requested == self.applied:
            self.pending = requested
            self.pending_since = 0.0
            return requested
        if requested != self.pending:
            self.pending = requested
            self.pending_since = now
            return self.applied
        if now - self.pending_since < self.settle_s or now - self.last_change < self.gap_s:
            return self.applied
        return requested

    def commit(self, value: float, now: float) -> None:
        self.applied = value
        self.pending = value
        self.pending_since = 0.0
        self.last_change = now


def write_status(shared: mmap.mmap, state: int, message: str) -> None:
    write_value(shared, 8, "i", state)
    encoded = message.encode("utf-8", errors="replace")[: STATUS_TEXT_BYTES - 1]
    shared[STATUS_TEXT_OFFSET : STATUS_TEXT_OFFSET + STATUS_TEXT_BYTES] = b"\0" * STATUS_TEXT_BYTES
    shared[STATUS_TEXT_OFFSET : STATUS_TEXT_OFFSET + len(encoded)] = encoded
    shared.flush()


class WinEvent:
    def __init__(self, name: str):
        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.OpenEventW.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_wchar_p]
        kernel32.OpenEventW.restype = ctypes.c_void_p
        self._wait = kernel32.WaitForSingleObject
        self._wait.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
        self._wait.restype = ctypes.c_uint32
        self._set = kernel32.SetEvent
        self._set.argtypes = [ctypes.c_void_p]
        self._set.restype = ctypes.c_int
        self._close = kernel32.CloseHandle
        self._close.argtypes = [ctypes.c_void_p]
        self._close.restype = ctypes.c_int
        self.handle = kernel32.OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, False, name)
        if not self.handle:
            raise OSError(ctypes.get_last_error(), f"OpenEventW failed: {name}")

    def wait(self, timeout_ms: int) -> int:
        return int(self._wait(self.handle, timeout_ms))

    def set(self) -> None:
        if not self._set(self.handle):
            raise OSError(ctypes.get_last_error(), "SetEvent failed")

    def close(self) -> None:
        if self.handle:
            self._close(self.handle)
            self.handle = None


class RVCStreamEngine:
    def __init__(self, cfg: dict):
        self.root = Path(cfg["rvc_root"]).resolve()
        os.chdir(self.root)
        sys.path.insert(0, str(self.root))
        os.environ.setdefault("OPENBLAS_NUM_THREADS", "1")
        os.environ.setdefault("OMP_NUM_THREADS", "4")
        # More graphs stay cached so switching Formant back to an earlier value does not capture
        # again; the RVC default of 8 entries also holds the two resampler graphs.
        os.environ.setdefault("RVC_CUDA_GRAPH_MAX_CACHE", CUDA_GRAPH_CACHE_ENTRIES)

        import librosa
        import numpy as np
        import torch
        import torch.nn.functional as F
        import torchaudio.transforms as tat

        from configs.config import Config
        from infer import rtrvc
        from tools.cuda_graph import run_cuda_graph

        self.librosa = librosa
        self.np = np
        self.torch = torch
        self.F = F
        self.tat = tat
        self.run_cuda_graph = run_cuda_graph

        self.sample_rate = int(cfg["sample_rate"])
        self.block_ms = float(cfg["block_ms"])
        self.crossfade_ms = float(cfg["crossfade_ms"])
        self.extra_ms = float(cfg["extra_ms"])
        self.zc = max(1, self.sample_rate // 100)
        self.block_frame = max(self.zc, quantize_frames(self.block_ms, self.sample_rate, self.zc))
        self.block_frame_16k = 160 * self.block_frame // self.zc
        self.crossfade_frame = max(self.zc, quantize_frames(self.crossfade_ms, self.sample_rate, self.zc))
        # Match the source realtime GUI: SOLA overlap is capped at 40 ms and
        # remains independent of the audio callback block length.
        self.sola_buffer_frame = min(self.crossfade_frame, 4 * self.zc)
        self.effective_crossfade_ms = 1000.0 * self.sola_buffer_frame / self.sample_rate
        self.sola_search_frame = self.zc
        self.extra_frame = max(self.zc, quantize_frames(self.extra_ms, self.sample_rate, self.zc))
        # Algorithmic delay this chain adds on top of the host side buffering: the returned block is
        # the oldest part of the window, so the newest sola_buffer + search frames are held back.
        self.chain_delay_frames = self.sola_buffer_frame + self.sola_search_frame

        self.config = Config()
        self.rvc = rtrvc.RVC(
            0.0,
            0.0,
            str(Path(cfg["model_path"]).resolve()),
            str(Path(cfg["index_path"]).resolve()) if cfg.get("index_path") else "",
            0.0,
            self.config,
            None,
        )

        total_frames = self.extra_frame + self.sola_buffer_frame + self.sola_search_frame + self.block_frame
        # The synthesis consumes exactly skip_head + return_length frames, but the F0 extractors need
        # a wider input window (rtrvc.RVC.infer takes input_wav_res[-f0_extractor_frame:]). Grow the
        # context so the smallest legal request still has enough samples, instead of crashing later.
        rmvpe_window_16k = 5120 * ((self.block_frame_16k + 800 - 1) // 5120 + 1) - 160
        required_frames = -(-(rmvpe_window_16k * self.zc) // 160)
        if total_frames < required_frames:
            grow = required_frames - total_frames
            grow = ((grow + self.zc - 1) // self.zc) * self.zc
            self.extra_frame += grow
            total_frames += grow
        self.input_wav = torch.zeros(total_frames, device=self.config.device, dtype=torch.float32)
        self.input_wav_res = torch.zeros(160 * total_frames // self.zc, device=self.config.device, dtype=torch.float32)
        self.rms_buffer = np.zeros(4 * self.zc, dtype="float32")
        self.sola_buffer = torch.zeros(self.sola_buffer_frame, device=self.config.device, dtype=torch.float32)
        self.sola_den_kernel = torch.ones(1, 1, self.sola_buffer_frame, device=self.config.device, dtype=torch.float32)
        self.skip_head = self.extra_frame // self.zc
        self.return_length = (self.block_frame + self.sola_buffer_frame + self.sola_search_frame) // self.zc
        self.fade_in_window = torch.sin(
            0.5 * np.pi * torch.linspace(0.0, 1.0, steps=self.sola_buffer_frame, device=self.config.device)
        ) ** 2
        self.fade_out_window = 1 - self.fade_in_window
        self.resampler = tat.Resample(orig_freq=self.sample_rate, new_freq=16000, dtype=torch.float32).to(self.config.device)
        self.resampler2 = None
        if self.rvc.tgt_sr != self.sample_rate:
            self.resampler2 = tat.Resample(orig_freq=self.rvc.tgt_sr, new_freq=self.sample_rate, dtype=torch.float32).to(self.config.device)
        self.last_pitch = None
        self.last_formant = None
        self.last_index_rate = None
        self.last_f0_method = None
        # Counts the chain restarts the plug-in has to know about (see REPRIME_OFFSET).
        self.reprime_epoch = 0
        # Parameters whose application is expensive (see DeferredParameter).
        self.formant_param = DeferredParameter(0.0, FORMANT_SETTLE_S, FORMANT_GAP_S)
        self.index_param = DeferredParameter(0.0, INDEX_SETTLE_S, INDEX_GAP_S)

    def restart_chain(self) -> None:
        """Forget every piece of state the chain carries from one block into the next.

        Formant decides the synthesis length (return_length2, the CUDA graph variant, the resampling
        kernel), so the tail of the previous block was made with a different stretch than the block that
        follows it. Crossfading those two is exactly the click and the loud noise that used to appear
        when Formant moved. Index has the same problem in a milder form: loading the faiss index makes
        one block enormously slow, the input backlog watchdog throws the difference away and the
        remaining audio no longer lines up with the dry signal of the plug-in.

        The epoch is what tells the bridge about it; the bridge then clears both rings, re-primes the
        output with the chain delay of zeros and the plug-in keeps mixing its phase correct dry signal
        until real converted audio arrives again."""
        self.input_wav.zero_()
        self.input_wav_res.zero_()
        self.rms_buffer.fill(0.0)
        self.sola_buffer.zero_()
        if hasattr(self.rvc, "cache_pitch"):
            self.rvc.cache_pitch.zero_()
        if hasattr(self.rvc, "cache_pitchf"):
            self.rvc.cache_pitchf.zero_()
        self.reprime_epoch += 1

    def gate(self, indata, threshold: float):
        """Noise gate identical to the RVC realtime GUI (same framing, same dB decision) but always
        returning exactly as many samples as were handed in.

        The GUI appends its RMS history to the block, gates frame by frame and keeps the whole
        result, which makes the block 2 * zc samples longer than the incoming one. A sound card
        callback can live with that; this worker cannot: the plug-in feeds fixed size blocks and the
        CUDA graphs are captured for one fixed length, so the longer block used to abort the
        inference with a tensor shape error. That killed the worker in the middle of a take, the
        bridge restarted the model load over and over and hosts force quit the plug-in.
        The extra samples are the tail of the previous block, which self.input_wav already holds,
        so trimming them to the incoming length loses nothing.
        """
        np = self.np
        zc = self.zc
        block = int(indata.shape[0])
        if zc <= 0 or block < zc or threshold is None or not math.isfinite(threshold) or threshold <= -60.0:
            return indata

        gated = np.append(self.rms_buffer, indata)
        rms = self.librosa.feature.rms(y=gated, frame_length=4 * zc, hop_length=zc)[:, 2:]
        self.rms_buffer[:] = gated[-4 * zc :]
        gated = gated[2 * zc - zc // 2 :]
        below = self.librosa.amplitude_to_db(rms, ref=1.0)[0] < threshold
        for i, mute in enumerate(below):
            if mute:
                gated[i * zc : (i + 1) * zc] = 0
        gated = gated[zc // 2 :]
        if gated.shape[0] != block:
            # The gate is length preserving by construction (4 * zc of history in, 2 * zc of it
            # trimmed again). Anything else is fitted to the incoming length here instead of being
            # handed to the fixed size tensors below, which would raise and end the worker.
            aligned = np.zeros(block, dtype=np.float32)
            taken = min(block, int(gated.shape[0]))
            aligned[block - taken :] = gated[int(gated.shape[0]) - taken :]
            gated = aligned
        return gated

    def prewarm(self) -> None:
        phase = self.torch.arange(self.block_frame, device=self.config.device, dtype=self.torch.float32)
        probe = 0.05 * self.torch.sin(2 * self.np.pi * 220.0 * phase / self.sample_rate)
        self.process(probe.cpu().numpy(), 12.0, 0.0, 0.0, 0.5, -60.0, 0)
        if self.torch.device(self.config.device).type == "cuda":
            self.torch.cuda.synchronize(self.config.device)

        self.input_wav.zero_()
        self.input_wav_res.zero_()
        self.rms_buffer.fill(0.0)
        self.sola_buffer.zero_()
        if hasattr(self.rvc, "cache_pitch"):
            self.rvc.cache_pitch.zero_()
        if hasattr(self.rvc, "cache_pitchf"):
            self.rvc.cache_pitchf.zero_()
        # The warmup runs restart the chain internally (formant and pitch extractor applied for the
        # first time, CUDA graphs captured), and the lines above leave it as clean as restart_chain()
        # would. The bridge must not see those restarts: it would throw the audio the host already
        # handed over away for another prefill at the start of every session - a hole at the head of a
        # take, and a counted dry fallback in a render.
        self.reprime_epoch = 0

    def process(self, audio, pitch: float, formant: float, index_rate: float,
                rms_mix: float, threshold: float, f0_method: int):
        np = self.np
        torch = self.torch
        F = self.F
        if len(audio) != self.block_frame:
            raise ValueError(f"block mismatch: worker={self.block_frame}, request={len(audio)}")

        # The values come straight from shared memory: keep them inside the range the RVC chain and
        # the parameter controls use, so a stray automation cannot take the worker down.
        pitch = clamp(finite_or(pitch, 0.0), -60.0, 60.0)
        formant = clamp(finite_or(formant, 0.0), -24.0, 24.0)
        index_rate = clamp(finite_or(index_rate, 0.0), 0.0, 1.0)
        rms_mix = clamp(finite_or(rms_mix, 1.0), 0.0, 1.0)
        threshold = clamp(finite_or(threshold, -60.0), -120.0, 0.0)

        # Formant and Index decide the synthesis shape (CUDA graph, resampling kernel) or load the
        # faiss index; both are far too slow for one controller message. Quantize and wait until the
        # control settled, then apply once.
        now = time.perf_counter()
        requested_formant = quantize(formant, FORMANT_STEP_SEMITONES)
        applied_formant = self.formant_param.resolve(requested_formant, now)
        applied_index_rate = self.index_param.resolve(index_rate, now)

        method = ("rmvpe", "fcpe", "pm")[max(0, min(2, int(f0_method)))]
        if self.last_pitch != pitch:
            self.rvc.change_key(pitch)
            self.last_pitch = pitch
        if self.last_formant != applied_formant:
            self.rvc.change_formant(applied_formant)
            self.last_formant = applied_formant
            self.formant_param.commit(applied_formant, now)
            # Formant changes the length the synthesizer produces, so the crossfade history the previous
            # block left behind belongs to another stretch of the same audio. Mixing the two is the noise
            # that used to follow every Formant move: start the chain over instead.
            self.restart_chain()
        if self.last_index_rate != applied_index_rate:
            previous_index_rate = self.last_index_rate
            self.rvc.change_index_rate(applied_index_rate)
            self.last_index_rate = applied_index_rate
            self.index_param.commit(applied_index_rate, now)
            # Only crossing zero costs anything: that is when RVC loads the faiss index, which blocks
            # for a long time. A plain level change just blends features and stays in one timeline.
            if previous_index_rate is None or (previous_index_rate > 0.0) != (applied_index_rate > 0.0):
                self.restart_chain()
        if self.last_f0_method != method:
            # Another pitch extractor fills the pitch caches differently, and from short blocks on the
            # used window is not refreshed completely: old and new pitch would be crossfaded together.
            self.last_f0_method = method
            self.restart_chain()

        indata = self.gate(np.asarray(audio, dtype=np.float32).copy(), threshold)

        self.input_wav[:-self.block_frame] = self.input_wav[self.block_frame:].clone()
        self.input_wav[-self.block_frame:] = torch.from_numpy(indata).to(self.config.device)
        self.input_wav_res[:-self.block_frame_16k] = self.input_wav_res[self.block_frame_16k:].clone()
        resample_input = self.input_wav[-self.block_frame - 2 * self.zc :]
        resampled = self.run_cuda_graph(
            self.resampler,
            "vst-input-resample",
            lambda value: self.resampler(value),
            resample_input,
        )[160:]
        self.input_wav_res[-self.block_frame_16k:] = resampled[-self.block_frame_16k:]

        infer_wav = self.rvc.infer(
            self.input_wav_res,
            self.block_frame_16k,
            self.skip_head,
            self.return_length,
            method,
        )
        if self.resampler2 is not None:
            infer_wav = self.run_cuda_graph(
                self.resampler2,
                "vst-output-resample",
                lambda value: self.resampler2(value),
                infer_wav,
            )

        if rms_mix < 1.0:
            input_tail = self.input_wav[self.extra_frame :]
            rms1 = self.librosa.feature.rms(
                y=input_tail[: infer_wav.shape[0]].cpu().numpy(), frame_length=4 * self.zc, hop_length=self.zc
            )
            rms1 = torch.from_numpy(rms1).to(self.config.device)
            rms1 = F.interpolate(rms1.unsqueeze(0), size=infer_wav.shape[0] + 1, mode="linear", align_corners=True)[0, 0, :-1]
            rms2 = self.librosa.feature.rms(
                y=infer_wav.cpu().numpy(), frame_length=4 * self.zc, hop_length=self.zc
            )
            rms2 = torch.from_numpy(rms2).to(self.config.device)
            rms2 = F.interpolate(rms2.unsqueeze(0), size=infer_wav.shape[0] + 1, mode="linear", align_corners=True)[0, 0, :-1]
            rms2 = torch.maximum(rms2, torch.full_like(rms2, 1e-3))
            infer_wav *= torch.pow(rms1 / rms2, 1.0 - rms_mix)

        conv_input = infer_wav[None, None, : self.sola_buffer_frame + self.sola_search_frame]
        cor_nom = F.conv1d(conv_input, self.sola_buffer[None, None, :])
        cor_den = torch.sqrt(F.conv1d(conv_input**2, self.sola_den_kernel) + 1e-8)
        sola_offset = int(torch.argmax(cor_nom[0, 0] / cor_den[0, 0]))
        infer_wav = infer_wav[sola_offset:]
        infer_wav[: self.sola_buffer_frame] *= self.fade_in_window
        infer_wav[: self.sola_buffer_frame] += self.sola_buffer * self.fade_out_window
        self.sola_buffer[:] = infer_wav[self.block_frame : self.block_frame + self.sola_buffer_frame]
        return infer_wav[: self.block_frame].float().cpu().numpy()


def run(args: argparse.Namespace) -> int:
    shared = None
    request_event = None
    response_event = None
    try:
        shared = mmap.mmap(-1, MAP_BYTES, tagname=args.map, access=mmap.ACCESS_WRITE)
        request_event = WinEvent(args.request)
        response_event = WinEvent(args.response)
        if read_value(shared, 0, "I") != MAGIC or read_value(shared, 4, "I") != PROTOCOL_VERSION:
            raise RuntimeError("RVC VST protocol mismatch")
        write_status(shared, STATUS_LOADING, "Loading Python and CUDA")
        with open(args.config, "r", encoding="utf-8") as handle:
            cfg = json.load(handle)
        # RVC's Config parses process-wide CLI flags intended for its WebUI.
        sys.argv = [sys.argv[0]]
        engine = RVCStreamEngine(cfg)
        write_status(shared, STATUS_LOADING, "Prewarming CUDA and F0")
        engine.prewarm()
        # Publish the chain counter the bridge has to start from: it adopts this value when the
        # pipeline turns ready, so the warmup restarts above do not look like a restart to it.
        write_value(shared, REPRIME_OFFSET, "I", engine.reprime_epoch)
        write_status(shared, STATUS_READY, f"Ready (SOLA {engine.effective_crossfade_ms:.0f} ms, chain "
                                          f"+{1000.0 * engine.chain_delay_frames / engine.sample_rate:.0f} ms)")

        import numpy as np

        input_view = np.ndarray((MAX_FRAMES,), dtype=np.float32, buffer=shared, offset=INPUT_OFFSET)
        output_view = np.ndarray((MAX_FRAMES,), dtype=np.float32, buffer=shared, offset=OUTPUT_OFFSET)
        last_sequence = 0
        block_errors = 0
        while True:
            result = request_event.wait(1000)
            if result == WAIT_TIMEOUT:
                continue
            if result != WAIT_OBJECT_0:
                raise OSError("WaitForSingleObject failed")
            if read_value(shared, 8, "i") == STATUS_STOP:
                break
            sequence = read_value(shared, 12, "I")
            if sequence == last_sequence:
                continue
            frames = read_value(shared, 20, "I")
            if frames <= 0 or frames > MAX_FRAMES:
                raise ValueError(f"invalid frame count: {frames}")
            started = time.perf_counter()
            request = input_view[:frames]
            try:
                processed = engine.process(
                    request,
                    read_value(shared, 32, "f"),
                    read_value(shared, 36, "f"),
                    read_value(shared, 40, "f"),
                    read_value(shared, 44, "f"),
                    read_value(shared, 48, "f"),
                    read_value(shared, 64, "I"),
                )
            except Exception:
                # One bad block must never take the engine down: the plug-in keeps streaming, this
                # block is answered with its own input, and the reason is logged once. Only a run of
                # failures gives up, and then it is reported as a normal worker error instead of
                # leaving the bridge to restart the whole model load mid-take.
                block_errors += 1
                if block_errors == 1:
                    try:
                        Path(args.config + ".block-error.log").write_text(traceback.format_exc(), encoding="utf-8")
                    except Exception:
                        pass
                if block_errors >= MAX_CONSECUTIVE_BLOCK_ERRORS:
                    raise
                # The pass through below is not chain output: it must not be crossfaded into what the
                # chain produced before, so the chain starts again and the bridge re-primes.
                engine.restart_chain()
                processed = request
            else:
                block_errors = 0
            output_view[:frames] = processed
            write_value(shared, 56, "f", (time.perf_counter() - started) * 1000.0)
            write_value(shared, REPRIME_OFFSET, "I", engine.reprime_epoch)
            write_value(shared, 16, "I", sequence)
            write_value(shared, 8, "i", STATUS_READY)
            last_sequence = sequence
            response_event.set()
        return 0
    except BaseException:
        message = traceback.format_exc()
        try:
            Path(args.config + ".log").write_text(message, encoding="utf-8")
        except Exception:
            pass
        try:
            if shared is not None:
                write_status(shared, STATUS_ERROR, message[-500:])
            if response_event is not None:
                response_event.set()
        except Exception:
            pass
        return 1
    finally:
        if request_event is not None:
            request_event.close()
        if response_event is not None:
            response_event.close()
        if shared is not None:
            shared.close()


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser()
    parser.add_argument("--map", required=True)
    parser.add_argument("--request", required=True)
    parser.add_argument("--response", required=True)
    parser.add_argument("--config", required=True)
    return parser.parse_args()


if __name__ == "__main__":
    raise SystemExit(run(parse_args()))
