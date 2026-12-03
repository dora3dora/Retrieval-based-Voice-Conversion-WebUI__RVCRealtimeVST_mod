#include "FileScan.hpp"
#include "RenderPacing.hpp"
#include "WorkerClient.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

/** Verifies that the latency reported to the host equals prefill + crossfade + SOLA search, that the
    prefill can never go below one block plus one 10 ms unit, and that the numbers follow the same
    quantization the Python worker uses (zc = sample_rate / 100). */
bool checkCase(const double sampleRate, const int blockMs, const int crossfadeMs)
{
    rvc::WorkerClient worker;
    worker.setSampleRate(sampleRate);
    worker.setParameter(rvc::kParamBlockMs, static_cast<float>(blockMs));
    worker.setParameter(rvc::kParamCrossfadeMs, static_cast<float>(crossfadeMs));

    const uint32_t zc = static_cast<uint32_t>(std::max(1.0, std::floor(sampleRate / 100.0)));
    const uint32_t block = static_cast<uint32_t>(std::lround(blockMs / 1000.0 * sampleRate / zc) * zc);
    const uint32_t crossfade = std::min(static_cast<uint32_t>(std::lround(crossfadeMs / 1000.0 * sampleRate / zc) * zc),
                                        4u * zc);
    const std::size_t prefill = worker.plannedPrefillFrames();
    const std::size_t reported = worker.plannedLatencyFrames();

    std::cout << "sr=" << sampleRate << " block=" << blockMs << "ms crossfade=" << crossfadeMs
              << "ms -> block=" << block << " prefill=" << prefill << " reported=" << reported << '\n';

    if (worker.plannedBlockFrames() != block || worker.plannedCrossfadeFrames() != crossfade
        || worker.plannedSearchFrames() != zc) {
        std::cerr << "frame quantization differs from the RVC chain definition\n";
        return false;
    }
    if (prefill < block + zc || prefill > 2 * block) {
        std::cerr << "prefill out of range [" << block + zc << ", " << 2 * block << "]\n";
        return false;
    }
    if (reported != prefill + crossfade + zc) {
        std::cerr << "reported latency must be prefill + crossfade + search\n";
        return false;
    }
    if (reported <= prefill || reported < block + crossfade + zc) {
        std::cerr << "reported latency misses the crossfade/SOLA search part of the chain delay\n";
        return false;
    }
    return true;
}

} // namespace

/** The offline detection must not be fooled by the plug-in's own blocking waits, must latch within a
    handful of callbacks (otherwise the head of an export is printed as dry audio), must not fire in
    realtime - not even on a burst of back to back callbacks - and must release again when the host
    goes back to wall clock paced playback. */
bool checkRenderPacing()
{
    constexpr double sampleRate = 48000.0;
    constexpr int block = 512;
    const double liveStepMs = 1000.0 * block / sampleRate;      // 10.67 ms per callback in realtime

    // 1. first callback carries no timing information: no render suspicion
    {
        rvc::RenderPacingDetector detector;
        if (detector.update(-1.0, 0.0, sampleRate, block) || detector.renderSuspect()) {
            std::cerr << "first callback must not decide the mode\n";
            return false;
        }
    }

    // 2. realtime cadence must never be mistaken for a render
    {
        rvc::RenderPacingDetector live;
        bool offline = live.update(-1.0, 0.0, sampleRate, block);
        for (int i = 0; i < 500; ++i)
            offline = live.update(liveStepMs, 0.0, sampleRate, block);
        if (offline || live.renderSuspect()) {
            std::cerr << "realtime cadence was misdetected as an offline render\n";
            return false;
        }
    }

    // 3. a burst of fast callbacks during playback must not latch: a host that re-syncs its device
    //    buffer delivers a few of them, an export keeps coming. The waits of this plug-in are part of
    //    the gap while the mode is live, so they are passed uncorrected here.
    {
        rvc::RenderPacingDetector hiccup;
        hiccup.update(-1.0, 0.0, sampleRate, block);
        for (int i = 0; i < 5; ++i)
            hiccup.update(0.2, 0.0, sampleRate, block);
        if (hiccup.offline()) {
            std::cerr << "a realtime burst latched the render mode\n";
            return false;
        }
        // and one wall clock paced callback later the suspicion has to be gone again
        for (int i = 0; i < 100; ++i) {
            if (hiccup.update(30.0 + liveStepMs, 0.0, sampleRate, block)) {
                std::cerr << "a realtime burst was not released again\n";
                return false;
            }
        }
        if (hiccup.renderSuspect()) {
            std::cerr << "suspicion survived the return to realtime pacing\n";
            return false;
        }
    }

    // 4. an export must latch within a few callbacks (the output prefill only lasts that long)
    {
        rvc::RenderPacingDetector render;
        render.update(-1.0, 0.0, sampleRate, block);
        for (int i = 0; i < 3; ++i) {
            if (render.update(0.2 + 300.0, 300.0, sampleRate, block)) {
                std::cerr << "three fast host gaps must not latch the render mode yet\n";
                return false;
            }
        }
        if (!render.renderSuspect()) {
            std::cerr << "a run of fast host gaps must raise the suspicion\n";
            return false;
        }
        bool latched = false;
        for (int i = 0; i < 4 && !latched; ++i)
            latched = render.update(0.2 + 300.0, 300.0, sampleRate, block);
        if (!latched) {
            std::cerr << "a sustained run of fast host gaps must latch the render mode "
                         "(head of the export stays dry otherwise)\n";
            return false;
        }
        // a blocking render keeps measuring tiny host gaps, so the mode must not drop out
        for (int i = 0; i < 2000; ++i) {
            if (!render.update(0.2 + 300.0, 300.0, sampleRate, block)) {
                std::cerr << "render mode dropped out in the middle of a blocking render\n";
                return false;
            }
        }
    }

    // 5. back to realtime pacing must release the mode
    {
        rvc::RenderPacingDetector resumed;
        for (int i = 0; i < 20; ++i)
            resumed.update(0.2 + 300.0, 300.0, sampleRate, block);
        bool offline = true;
        for (int i = 0; i < 200; ++i)
            offline = resumed.update(liveStepMs, 0.0, sampleRate, block);
        if (offline) {
            std::cerr << "render mode did not release after playback resumed\n";
            return false;
        }
    }

    std::cout << "render pacing detection OK\n";
    return true;
}

/** The input backlog watchdog of the bridge must not trim a pipeline that is simply keeping up: what
    one worker block plus one host callback can leave in the ring has to stay under the limit, and the
    amount a render is allowed to queue has to stay under it as well (every trim is a flush, and a flush
    is a dry patch of prefill length). */
bool checkBacklogWatchdog()
{
    struct Case { std::size_t block; std::size_t prefill; std::size_t hostBlock; };
    const Case cases[] = {
        {6240, 6720, 512},
        {6240, 6720, 1024},
        {6240, 6720, 2048},
        {6240, 6720, 4096},
        {960, 1440, 1024},
        {48000, 48480, 4096},
    };

    bool ok = true;
    const auto fail = [&ok](const char* message) {
        std::cerr << message << '\n';
        ok = false;
    };

    for (const Case& entry : cases) {
        const std::size_t limit = rvc::inputBacklogLimitFrames(entry.prefill, entry.block, entry.hostBlock);
        const std::size_t healthy = entry.block + entry.hostBlock;   // most the ring holds when keeping up
        if (healthy > limit) {
            std::cerr << "block=" << entry.block << " hostBlock=" << entry.hostBlock
                      << ": a healthy pipeline would be trimmed (limit " << limit << " < " << healthy << ")\n";
            fail("input backlog watchdog trims a pipeline that keeps up");
        }
        if (entry.prefill > limit) {
            fail("input backlog watchdog would trim what a render is allowed to queue");
        }
    }

    // an unknown host block size still leaves a sane floor instead of a razor thin limit
    if (rvc::inputBacklogLimitFrames(6720, 6240, 0) < 6720 + 4096)
        fail("the watchdog needs a floor when the host block size is unknown");

    if (ok)
        std::cout << "input backlog watchdog OK\n";
    return ok;
}

/** The model / index folder browser needs a reliable extension filter: only plain files whose
    extension matches case insensitively and that live directly in the folder may be listed. */
bool checkFileScan()
{
    wchar_t tempRoot[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, tempRoot) == 0) {
        std::cerr << "cannot resolve the temp folder\n";
        return false;
    }

    const std::wstring folder = std::wstring(tempRoot) + L"rvc-filescan-" + std::to_wstring(GetTickCount64());
    if (!CreateDirectoryW(folder.c_str(), nullptr)) {
        std::cerr << "cannot create the temp folder for the scan test\n";
        return false;
    }

    auto writeFile = [&folder](const wchar_t* name) {
        const std::wstring path = folder + L"\\" + name;
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE)
            CloseHandle(file);
    };

    writeFile(L"voice.PTH");          // upper case extension must still match
    writeFile(L"aaa.pth");
    writeFile(L"zzz.pth");
    writeFile(L"voice.index");
    writeFile(L"readme.txt");
    writeFile(L"noextension");

    const std::wstring nested = folder + L"\\assets";
    CreateDirectoryW(nested.c_str(), nullptr);
    writeFile(L"assets\\hidden.index");   // RVC keeps indexes in sub folders, only a deep scan finds it
    writeFile(L"assets\\note.txt");

    const std::string folderUtf8 = rvc::WideToUtf8(folder);
    const std::vector<std::string> models = rvc::ScanDirectoryForExtension(folderUtf8, L"pth");
    const std::vector<std::string> indexes = rvc::ScanDirectoryForExtension(folderUtf8, L"index");
    const std::vector<std::string> deepIndexes = rvc::ScanDirectoryTreeForExtension(folderUtf8, L"index");

    bool ok = true;
    const auto fail = [&ok](const char* message) {
        std::cerr << message << '\n';
        ok = false;
    };

    if (models.size() != 3)
        fail("scan must list exactly the three *.pth files of the folder");
    if (models.size() == 3) {
        if (models[0] != folderUtf8 + "\\aaa.pth" || models[1] != folderUtf8 + "\\voice.PTH"
            || models[2] != folderUtf8 + "\\zzz.pth")
            fail("scan results must be sorted by name, extension match is case insensitive");
        if (rvc::FileNameOf(models[1]) != "voice.PTH")
            fail("FileNameOf must return the file name part");
        if (rvc::StripExtension(rvc::FileNameOf(models[1])) != "voice")
            fail("StripExtension must pair model and index base names");
    }
    if (indexes.size() != 1 || indexes[0] != folderUtf8 + "\\voice.index")
        fail("index scan must list only the folder's *.index file");
    if (deepIndexes.size() != 2 || deepIndexes[0] != folderUtf8 + "\\assets\\hidden.index"
        || deepIndexes[1] != folderUtf8 + "\\voice.index")
        fail("a deep scan must also find *.index files inside sub folders, sorted by full path");
    if (rvc::ScanDirectoryForExtension(folderUtf8 + "\\", L"pth").size() != models.size())
        fail("a trailing separator must not break the scan");
    if (!rvc::ScanDirectoryForExtension(folderUtf8 + "\\does-not-exist", L"pth").empty())
        fail("a missing folder must yield an empty list instead of failing");

    DeleteFileW((nested + L"\\hidden.index").c_str());
    DeleteFileW((nested + L"\\note.txt").c_str());
    RemoveDirectoryW(nested.c_str());
    for (const wchar_t* name : { L"voice.PTH", L"aaa.pth", L"zzz.pth", L"voice.index", L"readme.txt", L"noextension" })
        DeleteFileW((folder + L"\\" + name).c_str());
    RemoveDirectoryW(folder.c_str());

    if (ok)
        std::cout << "model/index folder scan OK\n";
    return ok;
}

int main()
{
    const std::vector<std::pair<double, std::pair<int, int>>> cases = {
        {48000.0, {130, 80}},
        {48000.0, {20, 80}},
        {48000.0, {1000, 100}},
        {44100.0, {130, 80}},
        {96000.0, {60, 40}},
    };

    for (const auto& entry : cases) {
        if (!checkCase(entry.first, entry.second.first, entry.second.second))
            return EXIT_FAILURE;
    }
    if (!checkRenderPacing())
        return EXIT_FAILURE;
    if (!checkBacklogWatchdog())
        return EXIT_FAILURE;
    if (!checkFileScan())
        return EXIT_FAILURE;
    std::cout << "latency accounting OK\n";
    return EXIT_SUCCESS;
}