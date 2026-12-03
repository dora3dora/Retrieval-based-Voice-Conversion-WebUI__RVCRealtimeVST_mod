#include "WorkerClient.hpp"
#include "config.h"

#if !defined(_WIN32)
#error RVC Realtime worker bridge currently targets Windows.
#endif

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <sstream>

namespace rvc {
namespace {

constexpr uint32_t kMagic = 0x50564352; // RVCP
constexpr uint32_t kProtocolVersion = 1;
constexpr uint32_t kHeaderBytes = 4096;
constexpr uint32_t kMaxFrames = 131072;
constexpr uint32_t kMapBytes = kHeaderBytes + kMaxFrames * sizeof(float) * 2;
constexpr uint32_t kInputOffset = kHeaderBytes;
constexpr uint32_t kOutputOffset = kHeaderBytes + kMaxFrames * sizeof(float);
constexpr uint32_t kStatusTextOffset = 128;
constexpr uint32_t kStatusTextBytes = 512;
/** Written by the worker: counts the times its synthesis chain restarted (Formant or Index switched,
    or a block answered with a pass through). Everything around such a block belongs to a different
    timeline, so the bridge re-primes the rings when this number moves. */
constexpr uint32_t kReprimeOffset = 68;

/** The worker block must stay larger than the measured inference time, otherwise the input ring
    backlog grows every cycle and the plugin latency drifts by (inferMs - blockMs) per block. */
constexpr float kBlockSafetyFactor = 1.35f;
/** Output ring prefill slack on top of one block: absorbs inference jitter without doubling latency. */
constexpr float kPrefillSafetyFactor = 1.2f;
/** Upper bound of the automatically raised block, matching the Block parameter range. */
constexpr float kMaxAutoBlockMs = 1000.0f;
/** A worker that died is detected by polling, so the bridge never sits on the full inference timeout
    while the host waits for audio. */
constexpr DWORD kWorkerResponsePollMs = 25;
/** How many times the same configuration may fail in a row before the bridge stops retrying. Every
    retry reloads torch/CUDA, which is expensive; a restart loop during playback is what makes hosts
    give up on the plug-in. ENGINE has to be switched on again (or any path/block setting changed)
    for the worker to be launched once more. */
constexpr int kMaxConsecutiveWorkerFailures = 4;
constexpr uint32_t kWorkerRetryBackoffStartMs = 300;
constexpr uint32_t kWorkerRetryBackoffMaxMs = 4000;
/** A pipeline flush (transport reset, worker chain restart, backlog watchdog) clears ready_ only while
    it waits for the audio thread to leave the rings. A render waits through that in slices of this
    length instead of giving up and writing a dry patch into the export. */
constexpr uint32_t kFlushRecoverWaitMs = 300;

template <typename T>
void writeAt(void* const base, const std::size_t offset, const T value)
{
    std::memcpy(static_cast<unsigned char*>(base) + offset, &value, sizeof(T));
}

template <typename T>
T readAt(const void* const base, const std::size_t offset)
{
    T value {};
    std::memcpy(&value, static_cast<const unsigned char*>(base) + offset, sizeof(T));
    return value;
}

std::wstring utf8ToWide(const std::string& text)
{
    if (text.empty())
        return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, result.data(), length);
    if (!result.empty() && result.back() == L'\0')
        result.pop_back();
    return result;
}

std::string wideToUtf8(const std::wstring& text)
{
    if (text.empty())
        return {};
    const int length = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, result.data(), length, nullptr, nullptr);
    if (!result.empty() && result.back() == '\0')
        result.pop_back();
    return result;
}

std::wstring moduleDirectory()
{
    static int moduleAnchor = 0;
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&moduleAnchor), &module))
        return {};
    std::vector<wchar_t> path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    if (length == 0 || length >= path.size())
        return {};
    std::wstring result(path.data(), length);
    const std::size_t separator = result.find_last_of(L"\\/");
    return separator == std::wstring::npos ? std::wstring() : result.substr(0, separator);
}

bool isFile(const std::wstring& path)
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring workerScriptPath()
{
    const std::wstring directory = moduleDirectory();
    if (directory.empty())
        return {};
    const std::wstring relativeWorker = utf8ToWide(RVC_WORKER_RELATIVE_PATH);
    const std::wstring vst2Resources = utf8ToWide(RVC_VST2_RESOURCES_DIR);

    const std::wstring vst3Path = directory + L"\\..\\Resources\\" + relativeWorker;
    if (isFile(vst3Path))
        return vst3Path;

    const std::wstring vst2Path = directory + L"\\" + vst2Resources + L"\\" + relativeWorker;
    if (isFile(vst2Path))
        return vst2Path;

    return {};
}

bool ensureDirectory(const std::wstring& path, std::string& error)
{
    if (CreateDirectoryW(path.c_str(), nullptr) != FALSE)
        return true;
    const DWORD code = GetLastError();
    if (code == ERROR_ALREADY_EXISTS) {
        const DWORD attributes = GetFileAttributesW(path.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            return true;
    }
    error = "Cannot create " + wideToUtf8(path) + " (Windows error " + std::to_string(code) + ")";
    return false;
}

std::wstring temporaryLogDirectory(std::string& error)
{
    std::vector<wchar_t> temporaryPath(32768, L'\0');
    const DWORD length = GetTempPathW(static_cast<DWORD>(temporaryPath.size()), temporaryPath.data());
    if (length == 0 || length >= temporaryPath.size()) {
        error = "Windows temporary directory is unavailable (Windows error " + std::to_string(GetLastError()) + ")";
        return {};
    }

    std::wstring productDirectory(temporaryPath.data(), length);
    if (!productDirectory.empty() && productDirectory.back() != L'\\')
        productDirectory += L'\\';
    productDirectory += L"RVCRealtime";
    if (!ensureDirectory(productDirectory, error))
        return {};

    const std::wstring logDirectory = productDirectory + L"\\logs";
    if (!ensureDirectory(logDirectory, error))
        return {};
    return logDirectory;
}

std::string jsonEscape(const std::string& text)
{
    std::ostringstream out;
    for (const unsigned char ch : text) {
        switch (ch) {
        case '\\': out << "\\\\"; break;
        case '"': out << "\\\""; break;
        case '\n': out << "\\n"; break;
        case '\r': out << "\\r"; break;
        case '\t': out << "\\t"; break;
        default:
            if (ch < 0x20)
                out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<int>(ch);
            else
                out << static_cast<char>(ch);
        }
    }
    return out.str();
}

std::string quoteArg(const std::string& text)
{
    return "\"" + text + "\"";
}

} // namespace

struct WorkerClient::Ipc {
    HANDLE mapping = nullptr;
    HANDLE requestEvent = nullptr;
    HANDLE responseEvent = nullptr;
    HANDLE process = nullptr;
    HANDLE processThread = nullptr;
    void* view = nullptr;
    std::string mapName;
    std::string requestName;
    std::string responseName;
    std::string configPath;
    uint32_t sequence = 0;

    ~Ipc()
    {
        if (view != nullptr)
            UnmapViewOfFile(view);
        if (mapping != nullptr)
            CloseHandle(mapping);
        if (requestEvent != nullptr)
            CloseHandle(requestEvent);
        if (responseEvent != nullptr)
            CloseHandle(responseEvent);
        if (processThread != nullptr)
            CloseHandle(processThread);
        if (process != nullptr)
            CloseHandle(process);
    }
};

WorkerClient::WorkerClient()
{
    parameters_[kParamPitch].store(12.0f);
    parameters_[kParamFormant].store(0.0f);
    parameters_[kParamIndexRate].store(0.0f);
    parameters_[kParamRmsMix].store(0.5f);
    parameters_[kParamThreshold].store(-60.0f);
    parameters_[kParamBlockMs].store(130.0f);
    parameters_[kParamCrossfadeMs].store(80.0f);
    parameters_[kParamExtraMs].store(500.0f);
    parameters_[kParamF0Method].store(0.0f);

    paths_.model = RVC_DEFAULT_MODEL;
    paths_.index = RVC_DEFAULT_INDEX;
    paths_.rvcRoot = RVC_DEFAULT_ROOT;
    paths_.python = RVC_DEFAULT_PYTHON;

    thread_ = std::thread(&WorkerClient::threadMain, this);
}

WorkerClient::~WorkerClient()
{
    stopRequested_.store(true, std::memory_order_release);
    if (thread_.joinable())
        thread_.join();
}

void WorkerClient::setEnabled(const bool enabled) noexcept
{
    if (enabled_.exchange(enabled, std::memory_order_acq_rel) != enabled)
        configVersion_.fetch_add(1, std::memory_order_release);
}

void WorkerClient::setSampleRate(const double sampleRate) noexcept
{
    if (std::abs(sampleRate_.load(std::memory_order_relaxed) - sampleRate) > 0.5) {
        sampleRate_.store(sampleRate, std::memory_order_relaxed);
        configVersion_.fetch_add(1, std::memory_order_release);
    }
}

void WorkerClient::setHostBlockFrames(const uint32_t frames) noexcept
{
    hostBlockFrames_.store(frames, std::memory_order_relaxed);
}

void WorkerClient::setParameter(const ParameterId id, const float value) noexcept
{
    if (id >= kParameterCount)
        return;
    const float old = parameters_[id].exchange(value, std::memory_order_relaxed);
    if ((id == kParamBlockMs || id == kParamCrossfadeMs || id == kParamExtraMs) && std::abs(old - value) > 0.01f)
        configVersion_.fetch_add(1, std::memory_order_release);
}

void WorkerClient::setPath(const StateId id, const char* const value)
{
    if (value == nullptr)
        return;
    std::lock_guard<std::mutex> lock(pathsMutex_);
    switch (id) {
    case kStateModelPath: paths_.model = value; break;
    case kStateIndexPath: paths_.index = value; break;
    case kStateRvcRoot: paths_.rvcRoot = value; break;
    case kStatePythonPath: paths_.python = value; break;
    default: return;
    }
    configVersion_.fetch_add(1, std::memory_order_release);
}

std::size_t WorkerClient::pushInput(const float* const samples, const std::size_t count) noexcept
{
    if (!isReady())
        return 0;
    const std::size_t pushed = inputRing_.push(samples, count);
    if (pushed != count) {
        droppedBlocks_.fetch_add(1, std::memory_order_relaxed);
        droppedFrames_.fetch_add(static_cast<uint32_t>(count - pushed), std::memory_order_relaxed);
    }
    return pushed;
}

std::size_t WorkerClient::popOutput(float* const samples, const std::size_t count) noexcept
{
    if (!isReady())
        return 0;
    return outputRing_.pop(samples, count);
}

std::string WorkerClient::statusText() const
{
    std::lock_guard<std::mutex> lock(statusTextMutex_);
    return statusText_;
}

WorkerClient::Paths WorkerClient::pathsSnapshot() const
{
    std::lock_guard<std::mutex> lock(pathsMutex_);
    return paths_;
}

void WorkerClient::setStatus(const int status, const std::string& text)
{
    status_.store(status, std::memory_order_release);
    std::lock_guard<std::mutex> lock(statusTextMutex_);
    statusText_ = text;
}

uint32_t WorkerClient::zeroCrossFrames() const noexcept
{
    return static_cast<uint32_t>(std::max(1.0, std::floor(sampleRate_.load(std::memory_order_relaxed) / 100.0)));
}

uint32_t WorkerClient::quantizedFramesForMs(const double ms) const noexcept
{
    const double sampleRate = sampleRate_.load(std::memory_order_relaxed);
    const double zc = std::max(1.0, std::floor(sampleRate / 100.0));
    const double frames = std::round(ms / 1000.0 * sampleRate / zc) * zc;
    return static_cast<uint32_t>(std::max(zc, frames));
}

uint32_t WorkerClient::userBlockFrames() const noexcept
{
    return std::clamp<uint32_t>(quantizedFramesForMs(parameters_[kParamBlockMs].load(std::memory_order_relaxed)),
                                zeroCrossFrames(), kMaxFrames);
}

/** Block actually sent to the worker: the requested value raised until inference stays faster than the
    block it consumes. Without this, the input ring backlog (and therefore the plugin latency) grows
    without bound whenever the GPU needs longer than block_ms per block. */
uint32_t WorkerClient::effectiveBlockFrames() const noexcept
{
    const uint32_t requested = userBlockFrames();
    const uint32_t upperBound = quantizedFramesForMs(kMaxAutoBlockMs);
    const float inferMs = lastInferMs_.load(std::memory_order_relaxed);
    if (inferMs <= 0.0f)
        return requested;
    const uint32_t lowerBound = quantizedFramesForMs(static_cast<double>(inferMs) * kBlockSafetyFactor);
    return std::clamp<uint32_t>(std::max(requested, lowerBound), zeroCrossFrames(), std::min(upperBound, kMaxFrames));
}

uint32_t WorkerClient::crossfadeFrames() const noexcept
{
    // The worker sizes its analysis window with the SOLA overlap capped at 40 ms, and only that
    // capped part is part of the chain delay. Keep this in sync with rvc_worker.py.
    const uint32_t requested = quantizedFramesForMs(parameters_[kParamCrossfadeMs].load(std::memory_order_relaxed));
    return std::min(requested, 4u * zeroCrossFrames());
}

/** Zeros prepended to the output ring. The pipeline needs P >= B + T to never run dry, capped at 2 B so
    the reported latency cannot double. The Python chain adds crossfade + SOLA search on top, which is
    why the reported latency is prefill + crossfade + search rather than 2 * block. */
uint32_t WorkerClient::calculatePrefillFrames() const noexcept
{
    const uint32_t block = effectiveBlockFrames();
    const uint32_t jitter = quantizedFramesForMs(static_cast<double>(lastInferMs_.load(std::memory_order_relaxed)) * kPrefillSafetyFactor);
    return block + std::min(std::max(zeroCrossFrames(), jitter), block);
}

float WorkerClient::blockMs() const noexcept
{
    const double sampleRate = sampleRate_.load(std::memory_order_relaxed);
    return static_cast<float>(blockFrames_.load(std::memory_order_relaxed) * 1000.0 / (sampleRate > 0.0 ? sampleRate : 48000.0));
}

bool WorkerClient::blockAutoRaised() const noexcept
{
    return blockFrames_.load(std::memory_order_relaxed) > userBlockFrames();
}

bool WorkerClient::waitForAudioIdle(const uint32_t timeoutMs) noexcept
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (mAudioDepth_.load(std::memory_order_seq_cst) > 0) {
        if (stopRequested_.load(std::memory_order_acquire))
            return false;
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

/** Drop everything in flight and re-prime the output ring with exactly the reported latency of zeros.
    Safe because the audio callback guards its ring accesses with enterAudioSection()/leaveAudioSection().
    The prefill of the running session is kept as it is: recomputing it here would let the inference
    jitter change the chain delay in the middle of a take, and a chain delay that moves is a latency
    report the host has not been told about yet (desired != reported), which is audible. */
void WorkerClient::flushStream()
{
    ready_.store(false, std::memory_order_release);
    if (!waitForAudioIdle(250))
        return;                                        // retried on the next loop pass
    inputRing_.resetUnsafe();
    outputRing_.resetUnsafe();
    uint32_t prefill = prefillFrames_.load(std::memory_order_relaxed);
    if (prefill == 0) {
        prefill = calculatePrefillFrames();
        prefillFrames_.store(prefill, std::memory_order_relaxed);
        latencyFrames_.store(prefill + crossfadeFrames() + plannedSearchFrames(), std::memory_order_relaxed);
    }
    outputRing_.pushZeros(prefill);
    ready_.store(true, std::memory_order_release);
}

bool WorkerClient::waitForStreamReset(const uint32_t timeoutMs) noexcept
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (resetRequested_.load(std::memory_order_acquire)) {
        if (stopRequested_.load(std::memory_order_acquire))
            return false;
        if (!enabled_.load(std::memory_order_acquire))
            return true;                                 // nothing queued while the engine is off
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

bool WorkerClient::waitUntilReady(const uint32_t timeoutMs) noexcept
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!isReady()) {
        if (stopRequested_.load(std::memory_order_acquire))
            return false;
        if (status_.load(std::memory_order_acquire) == kStatusError)
            return false;
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}

bool WorkerClient::pushInputWait(const float* const samples, const std::size_t count, const uint32_t timeoutMs, const std::size_t maxPendingFrames) noexcept
{
    std::size_t offset = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (offset < count) {
        if (stopRequested_.load(std::memory_order_acquire))
            return false;
        if (status_.load(std::memory_order_acquire) == kStatusError)
            return false;
        if (!isReady()) {
            if (!waitUntilReady(timeoutMs))
                return false;
            continue;
        }
        // Pace the render thread with the worker: never queue more than the output prefill, otherwise
        // the input backlog watchdog would start discarding audio that belongs to this render.
        const std::size_t limit = maxPendingFrames != 0 ? maxPendingFrames : static_cast<std::size_t>(prefillFrames_.load(std::memory_order_relaxed));
        std::size_t written = 0;
        const std::size_t room = limit > inputRing_.readable() ? limit - inputRing_.readable() : 0;
        if (room > 0) {
            enterAudioSection();
            written = inputRing_.push(samples + offset, std::min(count - offset, room));
            leaveAudioSection();
        }
        offset += written;
        if (offset < count)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (std::chrono::steady_clock::now() > deadline)
            return false;
    }
    return true;
}

std::size_t WorkerClient::popOutputWait(float* const samples, const std::size_t count, const uint32_t timeoutMs) noexcept
{
    std::size_t got = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (got < count) {
        if (stopRequested_.load(std::memory_order_acquire))
            break;
        if (!enabled_.load(std::memory_order_acquire))
            break;                                     // engine off: nothing will come back
        if (!isReady()) {
            // A pipeline flush (transport reset, chain restart, backlog watchdog) clears ready_ only
            // for as long as it takes the audio thread to leave the rings. That is a moment, not a
            // failure, and a render is allowed to wait through it: giving up here is what wrote a dry
            // patch into the export for every flush.
            if (std::chrono::steady_clock::now() > deadline)
                break;
            if (!waitUntilReady(kFlushRecoverWaitMs))
                break;                                 // the caller falls back to the dry signal
            continue;
        }
        std::size_t read = 0;
        enterAudioSection();
        read = outputRing_.pop(samples + got, count - got);
        leaveAudioSection();
        got += read;
        if (got < count)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (std::chrono::steady_clock::now() > deadline)
            break;
    }
    return got;
}

std::string WorkerClient::writeWorkerConfig(const Paths& paths, std::string& error) const
{
    const DWORD pid = GetCurrentProcessId();
    const std::wstring logDirectory = temporaryLogDirectory(error);
    if (logDirectory.empty())
        return {};

    std::wostringstream name;
    name << logDirectory << L"\\instance_" << pid << L"_" << GetTickCount64() << L".json";
    const std::wstring configPath = name.str();
    HANDLE file = CreateFileW(configPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = "Cannot create " + wideToUtf8(configPath) + " (Windows error "
            + std::to_string(GetLastError()) + ")";
        return {};
    }

    std::ostringstream json;
    json << "{\n"
         << "  \"rvc_root\": \"" << jsonEscape(paths.rvcRoot) << "\",\n"
         << "  \"model_path\": \"" << jsonEscape(paths.model) << "\",\n"
         << "  \"index_path\": \"" << jsonEscape(paths.index) << "\",\n"
         << "  \"sample_rate\": " << static_cast<uint32_t>(sampleRate_.load() + 0.5) << ",\n"
         << "  \"block_ms\": " << blockMs() << ",\n"
         << "  \"crossfade_ms\": " << parameters_[kParamCrossfadeMs].load() << ",\n"
         << "  \"extra_ms\": " << parameters_[kParamExtraMs].load() << "\n"
         << "}\n";
    const std::string contents = json.str();
    DWORD bytesWritten = 0;
    const BOOL written = WriteFile(file, contents.data(), static_cast<DWORD>(contents.size()), &bytesWritten, nullptr);
    const DWORD writeError = written != FALSE ? ERROR_SUCCESS : GetLastError();
    CloseHandle(file);
    if (written == FALSE || bytesWritten != static_cast<DWORD>(contents.size())) {
        DeleteFileW(configPath.c_str());
        error = "Cannot write " + wideToUtf8(configPath) + " (Windows error "
            + std::to_string(writeError) + ")";
        return {};
    }
    error.clear();
    return wideToUtf8(configPath);
}

bool WorkerClient::launchWorker(const Paths& paths, const uint64_t)
{
    ipc_ = std::make_unique<Ipc>();
    const DWORD pid = GetCurrentProcessId();
    static std::atomic<uint32_t> instanceCounter {0};
    const uint32_t instance = instanceCounter.fetch_add(1);
    const std::string id = std::to_string(pid) + "_" + std::to_string(instance) + "_" + std::to_string(GetTickCount64());
    ipc_->mapName = "Local\\RVCVST_" + id + "_map";
    ipc_->requestName = "Local\\RVCVST_" + id + "_request";
    ipc_->responseName = "Local\\RVCVST_" + id + "_response";

    const std::wstring mapName = utf8ToWide(ipc_->mapName);
    const std::wstring requestName = utf8ToWide(ipc_->requestName);
    const std::wstring responseName = utf8ToWide(ipc_->responseName);
    ipc_->mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kMapBytes, mapName.c_str());
    ipc_->requestEvent = CreateEventW(nullptr, FALSE, FALSE, requestName.c_str());
    ipc_->responseEvent = CreateEventW(nullptr, FALSE, FALSE, responseName.c_str());
    if (ipc_->mapping == nullptr || ipc_->requestEvent == nullptr || ipc_->responseEvent == nullptr) {
        setStatus(kStatusError, "IPC initialization failed");
        stopWorker();
        return false;
    }

    ipc_->view = MapViewOfFile(ipc_->mapping, FILE_MAP_ALL_ACCESS, 0, 0, kMapBytes);
    if (ipc_->view == nullptr) {
        setStatus(kStatusError, "Shared memory mapping failed");
        stopWorker();
        return false;
    }
    std::memset(ipc_->view, 0, kMapBytes);
    writeAt<uint32_t>(ipc_->view, 0, kMagic);
    writeAt<uint32_t>(ipc_->view, 4, kProtocolVersion);
    writeAt<int32_t>(ipc_->view, 8, kStatusStarting);

    std::string configError;
    ipc_->configPath = writeWorkerConfig(paths, configError);
    if (ipc_->configPath.empty()) {
        setStatus(kStatusError, configError.empty() ? "Could not write worker configuration" : configError);
        stopWorker();
        return false;
    }

    const std::wstring workerScript = workerScriptPath();
    if (workerScript.empty()) {
        setStatus(kStatusError, "Plugin worker resource is missing");
        stopWorker();
        return false;
    }
    std::string command = quoteArg(paths.python) + " -I " + quoteArg(wideToUtf8(workerScript))
        + " --map " + quoteArg(ipc_->mapName)
        + " --request " + quoteArg(ipc_->requestName)
        + " --response " + quoteArg(ipc_->responseName)
        + " --config " + quoteArg(ipc_->configPath);
    std::wstring commandWide = utf8ToWide(command);
    std::vector<wchar_t> commandBuffer(commandWide.begin(), commandWide.end());
    commandBuffer.push_back(L'\0');

    STARTUPINFOW startup {};
    startup.cb = sizeof(startup);
    SECURITY_ATTRIBUTES security {};
    security.nLength = sizeof(security);
    security.bInheritHandle = TRUE;
    const std::wstring logPath = utf8ToWide(ipc_->configPath + ".process.log");
    HANDLE logFile = CreateFileW(logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 &security, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (logFile != INVALID_HANDLE_VALUE) {
        startup.dwFlags |= STARTF_USESTDHANDLES;
        startup.hStdOutput = logFile;
        startup.hStdError = logFile;
        startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    }
    PROCESS_INFORMATION process {};
    const std::wstring cwd = utf8ToWide(paths.rvcRoot);
    const BOOL inheritHandles = logFile != INVALID_HANDLE_VALUE;
    const std::wstring application = utf8ToWide(paths.python);
    // Importing torch and loading the model is CPU heavy; starting the child below normal priority
    // keeps the host audio thread responsive while the engine starts. threadMain() raises the process
    // back to normal once the worker reports READY.
    const DWORD creationFlags = CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS;
    const BOOL launched = CreateProcessW(application.c_str(), commandBuffer.data(), nullptr, nullptr, inheritHandles,
                                         creationFlags, nullptr, cwd.c_str(), &startup, &process);
    if (logFile != INVALID_HANDLE_VALUE)
        CloseHandle(logFile);
    if (!launched) {
        setStatus(kStatusError, "Python worker launch failed");
        stopWorker();
        return false;
    }
    ipc_->process = process.hProcess;
    ipc_->processThread = process.hThread;
    setStatus(kStatusLoading, "Loading RVC model");
    return true;
}

void WorkerClient::stopWorker()
{
    ready_.store(false, std::memory_order_release);
    if (ipc_ && ipc_->view != nullptr && ipc_->requestEvent != nullptr) {
        writeAt<int32_t>(ipc_->view, 8, -2);
        SetEvent(ipc_->requestEvent);
    }
    if (ipc_ && ipc_->process != nullptr) {
        if (WaitForSingleObject(ipc_->process, 1200) == WAIT_TIMEOUT)
            TerminateProcess(ipc_->process, 0);
    }
    ipc_.reset();
}

bool WorkerClient::processOneBlock()
{
    if (!ipc_ || !ipc_->view)
        return false;
    const uint32_t frames = blockFrames_.load(std::memory_order_relaxed);
    if (inputRing_.readable() < frames)
        return true;
    if (requestBuffer_.size() < frames) {
        requestBuffer_.resize(frames);
        responseBuffer_.resize(frames);
    }
    if (inputRing_.pop(requestBuffer_.data(), frames) != frames)
        return true;

    const uint32_t sequence = ++ipc_->sequence;
    writeAt<uint32_t>(ipc_->view, 12, sequence);
    writeAt<uint32_t>(ipc_->view, 20, frames);
    writeAt<uint32_t>(ipc_->view, 24, static_cast<uint32_t>(sampleRate_.load(std::memory_order_relaxed)));
    // The values originate at the host: clamp them and drop non finite ones, so an out of range
    // automation cannot corrupt the RVC caches or raise inside the worker.
    const auto bounded = [this](const ParameterId id, const float fallback, const float low, const float high) noexcept {
        const float value = parameters_[id].load(std::memory_order_relaxed);
        return std::isfinite(value) ? std::clamp(value, low, high) : fallback;
    };
    writeAt<float>(ipc_->view, 32, bounded(kParamPitch, 0.0f, -60.0f, 60.0f));
    writeAt<float>(ipc_->view, 36, bounded(kParamFormant, 0.0f, -24.0f, 24.0f));
    writeAt<float>(ipc_->view, 40, bounded(kParamIndexRate, 0.0f, 0.0f, 1.0f));
    writeAt<float>(ipc_->view, 44, bounded(kParamRmsMix, 1.0f, 0.0f, 1.0f));
    writeAt<float>(ipc_->view, 48, bounded(kParamThreshold, -60.0f, -120.0f, 0.0f));
    writeAt<uint32_t>(ipc_->view, 64, static_cast<uint32_t>(std::round(parameters_[kParamF0Method].load(std::memory_order_relaxed))));
    std::memcpy(static_cast<unsigned char*>(ipc_->view) + kInputOffset, requestBuffer_.data(), frames * sizeof(float));
    SetEvent(ipc_->requestEvent);

    // First blocks can trigger CUDA graph capture, so allow a generous timeout based on the
    // effective (possibly raised) block rather than the requested one. The wait is sliced in
    // milliseconds and checks the child process: a worker that exited (bad parameter, missing
    // dependency, out of memory) used to be noticed only after the whole inference timeout, during
    // which the pipeline runs dry and the host starts to complain about the plug-in.
    const DWORD timeout = std::max<DWORD>(8000, static_cast<DWORD>(blockMs() * 8.0f));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
    DWORD wait = WAIT_TIMEOUT;
    while (wait == WAIT_TIMEOUT) {
        wait = WaitForSingleObject(ipc_->responseEvent, kWorkerResponsePollMs);
        if (wait != WAIT_TIMEOUT)
            break;
        if (stopRequested_.load(std::memory_order_acquire))
            return false;
        if (WaitForSingleObject(ipc_->process, 0) == WAIT_OBJECT_0) {
            const char* const text = reinterpret_cast<const char*>(static_cast<unsigned char*>(ipc_->view) + kStatusTextOffset);
            if (text[0] != '\0') {
                setStatus(kStatusError, text);
            } else {
                DWORD exitCode = 0;
                GetExitCodeProcess(ipc_->process, &exitCode);
                setStatus(kStatusError, "Python worker exited with code " + std::to_string(exitCode));
            }
            return false;
        }
        if (std::chrono::steady_clock::now() > deadline)
            break;
    }
    if (wait != WAIT_OBJECT_0) {
        setStatus(kStatusError, "RVC inference timed out");
        return false;
    }
    // An error reported by the worker is checked before the sequence: the failure handler of the
    // worker answers the request without updating the sequence, and treating that as a dropped block
    // would hide the failure for one more cycle.
    const int workerState = readAt<int32_t>(ipc_->view, 8);
    if (workerState < 0) {
        const char* const text = reinterpret_cast<const char*>(static_cast<unsigned char*>(ipc_->view) + kStatusTextOffset);
        setStatus(kStatusError, text[0] != '\0' ? text : "Worker error");
        return false;
    }
    if (readAt<uint32_t>(ipc_->view, 16) != sequence) {
        droppedBlocks_.fetch_add(1, std::memory_order_relaxed);
        droppedFrames_.fetch_add(frames, std::memory_order_relaxed);
        return true;
    }

    const float measured = readAt<float>(ipc_->view, 56);
    inferMs_.store(measured, std::memory_order_relaxed);
    const float previous = lastInferMs_.load(std::memory_order_relaxed);
    lastInferMs_.store(previous <= 0.0f ? measured : 0.7f * previous + 0.3f * measured, std::memory_order_relaxed);
    rtOverrun_.store(measured > blockMs() ? 1u : 0u, std::memory_order_relaxed);

    // The worker restarted its synthesis chain (Formant or Index applied, or one block answered with a
    // pass through). What it produced around that block belongs to another timeline: mixing it with the
    // dry signal of the plug-in is what is heard as noise. Throw the pipeline away instead and start it
    // over, which leaves the phase correct dry signal in charge until converted audio comes back.
    const uint32_t reprime = readAt<uint32_t>(ipc_->view, kReprimeOffset);
    if (reprime != workerReprimeSeen_) {
        workerReprimeSeen_ = reprime;
        reprimeEpoch_.fetch_add(1, std::memory_order_release);
        // The worker restarted its synthesis chain (Formant or Index applied, or one block answered with
        // a pass through). What it produced around that block belongs to another timeline: mixing it
        // with the dry signal of the plug-in is what is heard as noise. Throw the pipeline away instead
        // and start it over, which leaves the phase correct dry signal in charge until converted audio
        // comes back.
        flushStream();
        return true;
    }

    std::memcpy(responseBuffer_.data(), static_cast<unsigned char*>(ipc_->view) + kOutputOffset, frames * sizeof(float));
    if (outputRing_.push(responseBuffer_.data(), frames) != frames) {
        droppedBlocks_.fetch_add(1, std::memory_order_relaxed);
        droppedFrames_.fetch_add(frames, std::memory_order_relaxed);
    }
    return true;
}

void WorkerClient::threadMain()
{
    uint64_t activeVersion = 0;
    /* One configuration is only allowed to fail a bounded number of times in a row. Reloading torch,
       CUDA and the model costs several seconds, and a bridge that keeps doing it while the host is
       playing starves the audio pipeline; that is how a single bad parameter ended up taking the host
       down. After the limit is reached the worker stays off until the configuration changes, i.e.
       until ENGINE is switched on again. */
    int consecutiveFailures = 0;
    uint32_t backoffMs = kWorkerRetryBackoffStartMs;
    bool suspended = false;
    /** set for a freshly launched worker: its rings are primed from scratch, which the plug-in has
        to know about before it mixes the converted branch back in */
    bool needsFirstPriming = false;

    const auto handleWorkerFailure = [&]() {
        ++consecutiveFailures;
        if (consecutiveFailures < kMaxConsecutiveWorkerFailures) {
            std::this_thread::sleep_for(std::chrono::milliseconds(backoffMs));
            backoffMs = std::min<uint32_t>(backoffMs * 2u, kWorkerRetryBackoffMaxMs);
            return;
        }
        suspended = true;
        setStatus(kStatusError, "worker failed repeatedly: ENGINE off, see %TEMP%\\RVCRealtime\\logs");
    };

    while (!stopRequested_.load(std::memory_order_acquire)) {
        const bool enabled = enabled_.load(std::memory_order_acquire);
        const uint64_t requestedVersion = configVersion_.load(std::memory_order_acquire);
        if (!enabled) {
            if (ipc_)
                stopWorker();
            setStatus(kStatusOff, "Off");
            consecutiveFailures = 0;
            backoffMs = kWorkerRetryBackoffStartMs;
            suspended = false;
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            continue;
        }

        if (suspended) {
            if (requestedVersion == activeVersion) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            // A new configuration (ENGINE switched back on, another model, another block size) gets
            // a fresh chance.
            suspended = false;
            consecutiveFailures = 0;
            backoffMs = kWorkerRetryBackoffStartMs;
        }

        if (!ipc_ || activeVersion != requestedVersion) {
            stopWorker();
            const Paths paths = pathsSnapshot();
            if (paths.model.empty() || paths.rvcRoot.empty() || paths.python.empty()) {
                setStatus(kStatusError, "Select a model and RVC runtime");
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            activeVersion = requestedVersion;
            consecutiveFailures = 0;
            backoffMs = kWorkerRetryBackoffStartMs;
            blockFrames_.store(effectiveBlockFrames(), std::memory_order_relaxed);
            prefillFrames_.store(calculatePrefillFrames(), std::memory_order_relaxed);
            latencyFrames_.store(prefillFrames_.load() + crossfadeFrames() + plannedSearchFrames(),
                                 std::memory_order_relaxed);
            // A new worker starts its own chain counting at zero again.
            workerReprimeSeen_ = 0;
            // Its rings will be primed with silence the plug-in has not seen: announce that as a
            // re-prime once the worker reports ready, so the wet branch starts over instead of being
            // mixed on top of the previous chain's timeline.
            needsFirstPriming = true;
            droppedBlocks_.store(0, std::memory_order_relaxed);
            droppedFrames_.store(0, std::memory_order_relaxed);
            rtOverrun_.store(0, std::memory_order_relaxed);
            inferMs_.store(0.0f, std::memory_order_relaxed);
            if (!launchWorker(paths, activeVersion)) {
                handleWorkerFailure();
                continue;
            }
        }

        if (!ipc_) {
            // Defensive: every path above that tears the bridge down keeps going through the loop,
            // and reading the shared header of a mapping that no longer exists would take the host
            // down with it.
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }

        if (resetRequested_.load(std::memory_order_acquire) && ready_.load(std::memory_order_acquire)) {
            flushStream();                        // clears ready_ while it waits for the audio thread
            if (ready_.load(std::memory_order_acquire))
                resetRequested_.store(false, std::memory_order_release);
        }

        if (!ready_.load(std::memory_order_acquire)) {
            const int workerState = readAt<int32_t>(ipc_->view, 8);
            const char* const workerText = reinterpret_cast<const char*>(static_cast<unsigned char*>(ipc_->view) + kStatusTextOffset);
            if (workerState == kStatusReady) {
                // Adopt the chain counter the worker is currently at. Loading and prewarming a model
                // restarts the chain internally; without this the first real block would look like one
                // more restart and throw the audio the host already handed over for another prefill.
                workerReprimeSeen_ = readAt<uint32_t>(ipc_->view, kReprimeOffset);
                if (needsFirstPriming) {
                    // A chain that starts from scratch always lines up with a fresh prefill of
                    // silence: announce it so the plug-in starts its wet branch over again instead of
                    // continuing the counter of a chain that no longer exists.
                    needsFirstPriming = false;
                    reprimeEpoch_.fetch_add(1, std::memory_order_release);
                }
                // Clears both rings and re-primes the output with exactly the reported latency.
                // If the audio callback is inside a ring access this returns without arming ready_,
                // and the transition is retried on the next loop pass.
                flushStream();
                if (ready_.load(std::memory_order_acquire)) {
                    resetRequested_.store(false, std::memory_order_release);
                    // The model is loaded: the worker may now use its full CPU share again.
                    SetPriorityClass(ipc_->process, NORMAL_PRIORITY_CLASS);
                    setStatus(kStatusReady, workerText[0] != '\0' ? workerText : "Ready");
                }
            } else if (workerState < 0) {
                setStatus(kStatusError, workerText[0] != '\0' ? workerText : "Model load failed");
                stopWorker();
                handleWorkerFailure();
                continue;
            } else if (workerText[0] != '\0') {
                setStatus(kStatusLoading, workerText);
            }
            if (WaitForSingleObject(ipc_->process, 0) == WAIT_OBJECT_0) {
                if (workerState >= 0) {
                    DWORD exitCode = 0;
                    GetExitCodeProcess(ipc_->process, &exitCode);
                    setStatus(kStatusError, "Python worker exited with code " + std::to_string(exitCode));
                }
                stopWorker();
                handleWorkerFailure();
                continue;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }

        // Latency watchdog: if inference cannot keep up, the input backlog would grow by
        // (inferMs - blockMs) per cycle and the reported host compensation would no longer match.
        // A healthy pipeline never holds more than the output prefill plus what one worker block and
        // one host callback can put on top of it, so trim back only when the backlog passes that.
        {
            const std::size_t target = static_cast<std::size_t>(prefillFrames_.load(std::memory_order_relaxed));
            const std::size_t limit = inputBacklogLimitFrames(
                target,
                static_cast<std::size_t>(blockFrames_.load(std::memory_order_relaxed)),
                static_cast<std::size_t>(hostBlockFrames_.load(std::memory_order_relaxed)));
            const std::size_t readable = inputRing_.readable();
            if (readable > limit) {
                const std::size_t dropped = inputRing_.discard(readable - target);
                if (dropped > 0) {
                    droppedBlocks_.fetch_add(1, std::memory_order_relaxed);
                    droppedFrames_.fetch_add(static_cast<uint32_t>(dropped), std::memory_order_relaxed);
                    rtOverrun_.store(1, std::memory_order_relaxed);
                    // Audio is missing from the chain now, so what comes out of it no longer lines up
                    // with the dry signal of the plug-in: start the pipeline over instead of mixing the
                    // two timelines. The flush empties the backlog as well, so this does not repeat.
                    reprimeEpoch_.fetch_add(1, std::memory_order_release);
                    flushStream();
                }
            }
        }

        if (!processOneBlock()) {
            ready_.store(false, std::memory_order_release);
            stopWorker();
            handleWorkerFailure();
            continue;
        }
        consecutiveFailures = 0;
        backoffMs = kWorkerRetryBackoffStartMs;
        if (inputRing_.readable() < blockFrames_.load(std::memory_order_relaxed))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    stopWorker();
}

} // namespace rvc
