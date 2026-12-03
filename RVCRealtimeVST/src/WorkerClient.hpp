#pragma once

#include "RvcParameters.hpp"
#include "SpscRing.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rvc {

/** How many frames the input ring is allowed to hold before the bridge trims the backlog (see
    WorkerClient::threadMain). A healthy live pipeline holds at most one worker block plus whatever a
    single host callback can add on top of it; trimming below that would flush the pipeline over and
    over, and every flush is a hole of silence in the converted branch (a counted dry fallback in a
    render). The render side never queues more than the output prefill, so it cannot trip this. */
inline std::size_t inputBacklogLimitFrames(const std::size_t prefillFrames, const std::size_t blockFrames,
                                           const std::size_t hostBlockFrames)
{
    const std::size_t hostBlock = std::max<std::size_t>(hostBlockFrames, 4096u);
    return prefillFrames + std::max(blockFrames / 2, hostBlock);
}

class WorkerClient {
public:
    WorkerClient();
    ~WorkerClient();

    WorkerClient(const WorkerClient&) = delete;
    WorkerClient& operator=(const WorkerClient&) = delete;

    void setEnabled(bool enabled) noexcept;
    void setSampleRate(double sampleRate) noexcept;
    /** Block size the host's audio callback uses (frames). Only used to size the input backlog
        watchdog: one callback may legitimately leave that many frames in the ring. */
    void setHostBlockFrames(uint32_t frames) noexcept;
    void setParameter(ParameterId id, float value) noexcept;
    void setPath(StateId id, const char* value);

    std::size_t pushInput(const float* samples, std::size_t count) noexcept;
    std::size_t popOutput(float* samples, std::size_t count) noexcept;

    /** Blocking variants used only for offline rendering (the render thread is allowed to wait).
        maxPendingFrames paces the render thread with the worker; 0 = use the output prefill. */
    bool pushInputWait(const float* samples, std::size_t count, uint32_t timeoutMs, std::size_t maxPendingFrames = 0) noexcept;
    std::size_t popOutputWait(float* samples, std::size_t count, uint32_t timeoutMs) noexcept;
    bool waitUntilReady(uint32_t timeoutMs) noexcept;
    /** frames currently queued for the worker (diagnostics) */
    std::size_t pendingInputFrames() const noexcept { return inputRing_.readable(); }
    std::size_t pendingOutputFrames() const noexcept { return outputRing_.readable(); }

    /** Audio thread bookkeeping, used to gate non realtime safe ring resets. */
    void enterAudioSection() noexcept { mAudioDepth_.fetch_add(1, std::memory_order_seq_cst); }
    void leaveAudioSection() noexcept { mAudioDepth_.fetch_sub(1, std::memory_order_seq_cst); }
    /** Ask for a full pipeline flush (transport reset / OnReset). Processed by the worker thread. */
    void requestStreamReset() noexcept { resetRequested_.store(true, std::memory_order_release); }
    /** Wait until a requested flush has actually been applied (used at the start of a render). */
    bool waitForStreamReset(uint32_t timeoutMs) noexcept;

    bool isReady() const noexcept { return ready_.load(std::memory_order_acquire); }
    int status() const noexcept { return status_.load(std::memory_order_acquire); }
    /** Increments whenever the worker restarted its synthesis chain (Formant, Index, a block answered
        with a pass through). The plug-in uses it to start its wet branch over again. */
    uint32_t reprimeEpoch() const noexcept { return reprimeEpoch_.load(std::memory_order_acquire); }
    float inferMs() const noexcept { return inferMs_.load(std::memory_order_relaxed); }
    float droppedBlocks() const noexcept { return static_cast<float>(droppedBlocks_.load(std::memory_order_relaxed)); }
    float droppedFrames() const noexcept { return static_cast<float>(droppedFrames_.load(std::memory_order_relaxed)); }
    /** true when inference is slower than the block it consumes (=> realtime is not guaranteed). */
    bool realtimeOverrun() const noexcept { return rtOverrun_.load(std::memory_order_relaxed) != 0; }

    /** Values of the pipeline that is actually running (set when the worker starts). */
    uint32_t blockFrames() const noexcept { return blockFrames_.load(std::memory_order_relaxed); }
    uint32_t prefillFrames() const noexcept { return prefillFrames_.load(std::memory_order_relaxed); }
    uint32_t latencyFrames() const noexcept { return latencyFrames_.load(std::memory_order_relaxed); }
    float blockMs() const noexcept;
    bool blockAutoRaised() const noexcept;

    /** Values for the configuration that is about to start; this is what the host must compensate. */
    uint32_t plannedBlockFrames() const noexcept { return effectiveBlockFrames(); }
    uint32_t plannedPrefillFrames() const noexcept { return calculatePrefillFrames(); }
    uint32_t plannedCrossfadeFrames() const noexcept { return crossfadeFrames(); }
    uint32_t plannedSearchFrames() const noexcept { return zeroCrossFrames(); }
    uint32_t plannedLatencyFrames() const noexcept
    {
        return plannedPrefillFrames() + plannedCrossfadeFrames() + plannedSearchFrames();
    }
    std::string statusText() const;

private:
    struct Paths {
        std::string model;
        std::string index;
        std::string rvcRoot;
        std::string python;
    };

    struct Ipc;

    void threadMain();
    bool launchWorker(const Paths& paths, uint64_t version);
    void stopWorker();
    bool processOneBlock();
    Paths pathsSnapshot() const;
    void setStatus(int status, const std::string& text);
    bool waitForAudioIdle(uint32_t timeoutMs) noexcept;
    void flushStream();
    /** frames of a ms duration, quantized to the 10 ms unit the RVC chain works with */
    uint32_t zeroCrossFrames() const noexcept;
    uint32_t crossfadeFrames() const noexcept;
    uint32_t quantizedFramesForMs(double ms) const noexcept;
    uint32_t userBlockFrames() const noexcept;
    uint32_t effectiveBlockFrames() const noexcept;
    uint32_t calculatePrefillFrames() const noexcept;
    std::string writeWorkerConfig(const Paths& paths, std::string& error) const;

    /** Bounded so that a realtime overrun is reported quickly instead of hiding up to 20 s of drift. */
    static constexpr std::size_t kRingCapacity = 1u << 18;
    SpscFloatRing inputRing_ {kRingCapacity};
    SpscFloatRing outputRing_ {kRingCapacity};

    std::array<std::atomic<float>, kParameterCount> parameters_ {};
    std::atomic<bool> enabled_ {false};
    std::atomic<bool> stopRequested_ {false};
    std::atomic<bool> ready_ {false};
    std::atomic<bool> resetRequested_ {false};
    std::atomic<int> status_ {kStatusOff};
    std::atomic<float> inferMs_ {0.0f};
    /** smoothed inference time of the last blocks, drives the automatic block floor */
    std::atomic<float> lastInferMs_ {0.0f};
    std::atomic<uint32_t> droppedBlocks_ {0};
    std::atomic<uint32_t> droppedFrames_ {0};
    std::atomic<uint32_t> rtOverrun_ {0};
    /** re-prime notifications for the plug-in, and the last worker epoch already handled */
    std::atomic<uint32_t> reprimeEpoch_ {0};
    uint32_t workerReprimeSeen_ = 0;
    std::atomic<uint32_t> blockFrames_ {6240};
    std::atomic<uint32_t> prefillFrames_ {6720};
    std::atomic<uint32_t> latencyFrames_ {9120};
    std::atomic<double> sampleRate_ {48000.0};
    std::atomic<uint64_t> configVersion_ {1};
    /** host audio callback block size in frames, 0 = unknown (watchdog then uses its own floor) */
    std::atomic<uint32_t> hostBlockFrames_ {0};
    /** depth counter of the plugin audio callback, gates non realtime safe ring access */
    std::atomic<int> mAudioDepth_ {0};

    mutable std::mutex pathsMutex_;
    Paths paths_;
    mutable std::mutex statusTextMutex_;
    std::string statusText_ {"Off"};

    std::unique_ptr<Ipc> ipc_;
    std::vector<float> requestBuffer_;
    std::vector<float> responseBuffer_;
    std::thread thread_;
};

} // namespace rvc
