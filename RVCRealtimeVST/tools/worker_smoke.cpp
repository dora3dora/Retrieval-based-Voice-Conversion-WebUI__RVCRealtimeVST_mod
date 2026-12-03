#include "WorkerClient.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>

namespace {

bool waitForReady(rvc::WorkerClient& worker, const std::chrono::seconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (worker.isReady())
            return true;
        if (worker.status() == rvc::kStatusError)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

} // namespace

int main(const int argc, char** argv)
{
    constexpr double sampleRate = 48000.0;
    constexpr double frequency = 220.0;
    constexpr double pi = 3.14159265358979323846;

  rvc::WorkerClient worker;
  if (argc < 4) {
      std::cerr << "Usage: rvc-worker-smoke RVC_ROOT PYTHON_EXE MODEL_PTH [INDEX] [BLOCK_MS] [CROSSFADE_MS] [BLOCK_COUNT]\n";
      return EXIT_FAILURE;
  }
  worker.setPath(rvc::kStateRvcRoot, argv[1]);
  worker.setPath(rvc::kStatePythonPath, argv[2]);
  worker.setPath(rvc::kStateModelPath, argv[3]);
  worker.setPath(rvc::kStateIndexPath, argc > 4 ? argv[4] : "");
  if (argc > 5)
      worker.setParameter(rvc::kParamBlockMs, std::stof(argv[5]));
  if (argc > 6)
      worker.setParameter(rvc::kParamCrossfadeMs, std::stof(argv[6]));
  const std::size_t blockCount = argc > 7 ? std::max<std::size_t>(1, std::stoul(argv[7])) : 1;
  worker.setSampleRate(sampleRate);
    worker.setEnabled(true);

    if (!waitForReady(worker, std::chrono::seconds(180))) {
        std::cerr << "Worker did not become ready: " << worker.statusText() << '\n';
        return EXIT_FAILURE;
    }

    const std::size_t frames = worker.blockFrames();
    const std::size_t prefill = worker.prefillFrames();
    const std::size_t reportedLatency = worker.latencyFrames();

    // Raise Gate above its minimum: gating changes the number of samples the worker feeds into the
    // fixed size CUDA graphs, and that used to abort the inference and kill the worker in the middle
    // of a take. Every block of this run is therefore gated.
    worker.setParameter(rvc::kParamThreshold, -40.0f);
  std::vector<float> input(frames * blockCount);
  for (std::size_t i = 0; i < input.size(); ++i)
      input[i] = static_cast<float>(0.1 * std::sin(2.0 * pi * frequency * static_cast<double>(i) / sampleRate));

  // Impulse used to measure the end to end group delay of ring + worker + SOLA chain.
  const std::size_t impulseIndex = input.size() / 2;
  input[impulseIndex] = 1.0f;

    if (worker.pushInput(input.data(), input.size()) != input.size()) {
        std::cerr << "Input ring rejected the test block\n";
        return EXIT_FAILURE;
    }
  const std::size_t expected = prefill + input.size();
  std::vector<float> output(expected);
  std::size_t received = 0;
  const auto outputDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
  while (received < expected && std::chrono::steady_clock::now() < outputDeadline) {
      received += worker.popOutput(output.data() + received, expected - received);
      if (worker.status() == rvc::kStatusError)
          break;
      if (received < expected)
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (received != expected) {
      std::cerr << "Output ring returned " << received << " of " << expected << " frames\n";
      return EXIT_FAILURE;
    }

    double sumSquares = 0.0;
    for (std::size_t i = expected - frames; i < expected; ++i)
        sumSquares += static_cast<double>(output[i]) * output[i];
    const double rms = std::sqrt(sumSquares / static_cast<double>(frames));

    std::size_t measuredImpulse = 0;
    double peak = 0.0;
    for (std::size_t i = 0; i + 1 < received; ++i) {
        const double value = std::abs(static_cast<double>(output[i]));
        if (value > peak * 1.5 && value > 0.3) {
            peak = value;
            measuredImpulse = i;
        }
    }
    const long deviation = static_cast<long>(measuredImpulse) - static_cast<long>(impulseIndex + reportedLatency);
    const long tolerance = static_cast<long>(frames) / 2;

    std::cout << "READY frames=" << frames
              << " prefill=" << prefill
              << " reported_latency=" << reportedLatency
              << " measured_deviation=" << deviation
              << " infer_ms=" << worker.inferMs()
              << " output_rms=" << rms
              << " drops=" << worker.droppedFrames()
              << " blocks=" << blockCount
              << " status=\"" << worker.statusText() << "\"\n";
    if (worker.status() == rvc::kStatusError) {
        std::cerr << "worker failed while Gate was raised: " << worker.statusText() << '\n';
        return EXIT_FAILURE;
    }
    if (std::abs(deviation) > tolerance) {
        std::cerr << "End to end delay differs from the reported latency by " << deviation
                  << " frames (tolerance " << tolerance << ")\n";
        return EXIT_FAILURE;
    }
    return rms > 0.0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
