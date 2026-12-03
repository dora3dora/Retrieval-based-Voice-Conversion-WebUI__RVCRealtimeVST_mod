"""Regression check for the noise gate of the VST worker (worker/rvc_worker.py).

Gate is the only parameter that changes the number of samples the worker feeds into the fixed size
CUDA graphs, so a gate implementation that returns a longer block aborts the inference in the middle
of a take (the worker dies, the bridge reloads the model again and again, hosts force quit the
plug-in). This check runs on any machine: no CUDA, no RVC installation and no librosa are needed
because the RMS framing is stubbed with numpy.

    python scripts\test-gate.py
"""

import importlib.util
import math
import os
import sys

import numpy as np

WORKER = os.path.join(os.path.dirname(os.path.abspath(__file__)), os.pardir, "worker", "rvc_worker.py")


class _Feature:
    """Same framing librosa.feature.rms uses with center=True truncated to full frames."""

    @staticmethod
    def rms(y, frame_length, hop_length):
        frames = (len(y) - frame_length) // hop_length + 1
        out = np.zeros((1, frames), dtype=np.float32)
        for i in range(frames):
            segment = y[i * hop_length:i * hop_length + frame_length].astype(np.float64)
            out[0, i] = math.sqrt(float(np.mean(segment * segment)))
        return out


class _Librosa:
    feature = _Feature()

    @staticmethod
    def amplitude_to_db(data, ref=1.0):
        return 20.0 * np.log10(np.maximum(data, 1e-10) / ref)


def load_worker_module():
    spec = importlib.util.spec_from_file_location("rvc_worker_under_test", WORKER)
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def make_engine(module, sample_rate, block_ms):
    """An engine without torch / CUDA: only the members the gate needs are created."""
    engine = object.__new__(module.RVCStreamEngine)
    zc = max(1, sample_rate // 100)
    block = int(round(block_ms / 1000.0 * sample_rate / zc)) * zc
    engine.np = np
    engine.zc = zc
    engine.librosa = _Librosa()
    engine.rms_buffer = np.zeros(4 * zc, dtype=np.float32)
    return engine, block


def main():
    module = load_worker_module()
    failures = 0

    def fail(message):
        nonlocal failures
        failures += 1
        print("FAIL " + message)

    for sample_rate in (44100, 48000, 96000):
        for block_ms in (20, 60, 130, 400, 1000):
            engine, block = make_engine(module, sample_rate, block_ms)
            phase = np.arange(block, dtype=np.float64)
            loud = (0.2 * np.sin(2.0 * np.pi * 220.0 * phase / sample_rate)).astype(np.float32)
            quiet = np.zeros(block, dtype=np.float32)

            for threshold in (-60.0, -59.9, -40.0, -20.0, -6.0, 0.0, float("nan"), float("inf")):
                engine.rms_buffer = np.zeros(4 * engine.zc, dtype=np.float32)
                gated = engine.gate(loud.copy(), threshold)
                if gated.shape[0] != block:
                    fail(f"sr={sample_rate} block={block_ms}ms gate={threshold}: returned "
                         f"{gated.shape[0]} samples, must stay {block}")
                if gated.dtype != np.float32:
                    fail(f"sr={sample_rate} block={block_ms}ms: gate must stay float32")
                if not gated.flags["C_CONTIGUOUS"]:
                    fail(f"sr={sample_rate} block={block_ms}ms: gate output must be contiguous")
                silent = engine.gate(quiet.copy(), threshold)
                if silent.shape[0] != block:
                    fail(f"sr={sample_rate} block={block_ms}ms gate={threshold}: silent block changed length")
                if math.isnan(threshold) and not np.array_equal(gated, loud):
                    fail(f"sr={sample_rate} block={block_ms}ms: a NaN gate value must not mute audio")

            engine.rms_buffer = np.zeros(4 * engine.zc, dtype=np.float32)
            if not np.array_equal(engine.gate(loud.copy(), -60.0), loud):
                fail(f"sr={sample_rate} block={block_ms}ms: gate at its minimum must be a no-op")

            # the gate needs a couple of blocks of history before the RMS framing is meaningful
            for _ in range(4):
                audible = engine.gate(loud.copy(), -40.0)
            if float(np.max(np.abs(audible))) == 0.0:
                fail(f"sr={sample_rate} block={block_ms}ms: a loud block was muted by the gate")
            for _ in range(4):
                muted = engine.gate(quiet.copy(), -40.0)
            if float(np.max(np.abs(muted))) != 0.0:
                fail(f"sr={sample_rate} block={block_ms}ms: a silent block was not muted by the gate")

            # alignment: the block that is returned must be the block that was passed in, so a level
            # drop half way through the block has to be gated half way through the result
            if block >= 8 * engine.zc:
                for _ in range(4):
                    engine.gate(loud.copy(), -40.0)
                half = block // 2
                mixed = np.concatenate((loud[:half], quiet[: block - half]))
                gated = engine.gate(mixed.copy(), -40.0)
                slop = 2 * engine.zc
                if float(np.max(np.abs(gated[: half - slop]))) == 0.0:
                    fail(f"sr={sample_rate} block={block_ms}ms: the loud part of the block was muted")
                if float(np.max(np.abs(gated[half + slop:]))) != 0.0:
                    fail(f"sr={sample_rate} block={block_ms}ms: the silent part of the block was not gated")

    if failures:
        print(f"gate check FAILED ({failures} problem(s))")
        return 1
    print("gate check OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
