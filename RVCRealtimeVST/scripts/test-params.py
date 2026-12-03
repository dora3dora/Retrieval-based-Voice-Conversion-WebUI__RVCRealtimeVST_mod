"""Regression check for the parameter handling of the VST worker (worker/rvc_worker.py).

Formant (and the Index parameter, which loads a faiss index) change the shape of the RVC synthesis:
a new value means a new CUDA graph capture plus a new resampling kernel, which takes up to a second.
Applied per controller message this froze the audio and produced loud glitches, so such parameters are
quantized and only applied after the control settled. This check runs with plain Python: no CUDA, no
RVC installation, no torch.

    python scripts\test-params.py
"""

import importlib.util
import os
import sys

WORKER = os.path.join(os.path.dirname(os.path.abspath(__file__)), os.pardir, "worker", "rvc_worker.py")


def load_worker_module():
    spec = importlib.util.spec_from_file_location("rvc_worker_under_test", WORKER)
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def main():
    module = load_worker_module()
    failures = 0

    def fail(message):
        nonlocal failures
        failures += 1
        print("FAIL " + message)

    quantize = module.quantize
    cases = [
        (0.24, 0.0), (0.26, 0.5), (0.25, 0.5), (-0.2, 0.0), (-0.3, -0.5),
        (12.0, 12.0), (-12.0, -12.0), (7.49, 7.5), (7.4, 7.5),
    ]
    for value, expected in cases:
        got = quantize(value, 0.5)
        if abs(got - expected) > 1e-9:
            fail(f"quantize({value}, 0.5) = {got}, expected {expected}")

    # A slider sweep must not switch the synthesis for every controller message.
    deferred = module.DeferredParameter(0.0, module.FORMANT_SETTLE_S, module.FORMANT_GAP_S)
    applied = []
    now = 0.0
    value = 0.0
    while value < 6.0:                     # a 1.5 s drag, one controller message every 30 ms
        value += 0.12
        now += 0.03
        resolved = deferred.resolve(quantize(value, module.FORMANT_STEP_SEMITONES), now)
        if resolved != deferred.applied:
            deferred.commit(resolved, now)
            applied.append(resolved)
    for _ in range(100):                   # the control stopped moving: keep processing for 3 s
        now += 0.03
        resolved = deferred.resolve(6.0, now)
        if resolved != deferred.applied:
            deferred.commit(resolved, now)
            applied.append(resolved)
    if len(applied) > 2:
        fail(f"a 1.5 s slider sweep switched the synthesis {len(applied)} times ({applied}); "
             "at most two captures are acceptable")
    if abs(deferred.applied - 6.0) > 1e-9:
        fail(f"the settled value was never applied: applied={deferred.applied}")

    # A single deliberate change is applied once the control settled, and never before.
    deferred = module.DeferredParameter(0.0, module.FORMANT_SETTLE_S, module.FORMANT_GAP_S)
    now = 100.0
    applied_early = False
    for _ in range(int(module.FORMANT_SETTLE_S * 10)):   # half of the settle time
        now += 0.05
        resolved = deferred.resolve(3.0, now)
        if resolved != deferred.applied:
            deferred.commit(resolved, now)
            applied_early = True
    if applied_early:
        fail("a fresh value must not be applied before the settle time passed")
    for _ in range(int(module.FORMANT_SETTLE_S * 20)):   # keep it stable
        now += 0.05
        resolved = deferred.resolve(3.0, now)
        if resolved != deferred.applied:
            deferred.commit(resolved, now)
    if deferred.applied != 3.0:
        fail(f"a stable value must be applied after the settle time, applied={deferred.applied}")
    before = deferred.applied
    now += 0.05
    if deferred.resolve(5.0, now) != before:
        fail("a fresh value must not be applied immediately")
    # ... but it is applied after the settle time once the gap between two changes passed
    now += module.FORMANT_GAP_S + module.FORMANT_SETTLE_S
    if deferred.resolve(5.0, now) != 5.0:
        fail("a stable value must be applied once the minimum gap between changes passed")
    if deferred.resolve(5.0, now + 0.001) != 5.0:
        fail("an already applied value must be returned without delay")

    # A chain restart has to be announced to the bridge, and it has to be possible without torch:
    # restarting means clearing the crossfade/pitch history of the chain and counting, which is what
    # keeps a Formant move from mixing two different stretches of the same audio.
    reprime = module.REPRIME_OFFSET
    for name, used in (("status", 8), ("sequence", 12), ("response", 16), ("frames", 20),
                       ("sample rate", 24), ("pitch", 32), ("formant", 36), ("index rate", 40),
                       ("rms mix", 44), ("gate", 48), ("infer ms", 56), ("f0 method", 64)):
        if reprime == used:
            fail(f"REPRIME_OFFSET collides with the {name} field of the header")
    if not 0 <= reprime or reprime + 4 > module.STATUS_TEXT_OFFSET:
        fail(f"REPRIME_OFFSET {reprime} does not fit into the scalar part of the header")

    class Zeroed:
        def __init__(self):
            self.zeroed = 0

        def zero_(self):
            self.zeroed += 1

    class Filled:
        def __init__(self):
            self.filled = 0

        def fill(self, value):
            self.filled += 1

    class RvcStub:
        def __init__(self):
            self.cache_pitch = Zeroed()
            self.cache_pitchf = Zeroed()

    # __init__ imports torch and loads the model, so the chain state is assembled by hand here.
    engine = module.RVCStreamEngine.__new__(module.RVCStreamEngine)
    engine.input_wav = Zeroed()
    engine.input_wav_res = Zeroed()
    engine.rms_buffer = Filled()
    engine.sola_buffer = Zeroed()
    engine.rvc = RvcStub()
    engine.reprime_epoch = 0
    module.RVCStreamEngine.restart_chain(engine)
    if engine.reprime_epoch != 1:
        fail("restart_chain did not count the restart (reprime_epoch)")
    cleared = (("input_wav", engine.input_wav), ("input_wav_res", engine.input_wav_res),
               ("sola_buffer", engine.sola_buffer), ("cache_pitch", engine.rvc.cache_pitch),
               ("cache_pitchf", engine.rvc.cache_pitchf))
    for name, buffer in cleared:
        if buffer.zeroed < 1:
            fail(f"restart_chain did not clear {name}")
    if engine.rms_buffer.filled < 1:
        fail("restart_chain did not clear the gate RMS history")

    # Both sides of the bridge must agree on the header slot of the restart counter.
    bridge_source = os.path.join(os.path.dirname(os.path.abspath(__file__)), os.pardir, "src", "WorkerClient.cpp")
    try:
        with open(bridge_source, "r", encoding="utf-8") as handle:
            bridge = handle.read()
    except OSError:
        bridge = ""
    if f"kReprimeOffset = {reprime};" not in bridge:
        fail(f"src/WorkerClient.cpp does not read the chain restart counter at offset {reprime} "
             "(the plug-in would keep mixing the old and the new timeline)")

    if failures:
        print(f"worker parameter check FAILED ({failures} problem(s))")
        return 1
    print("worker parameter check OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
