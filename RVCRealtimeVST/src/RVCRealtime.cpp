#include "RVCRealtime.h"
#include "IPlug_include_in_plug_src.h"
#include "IPlugPaths.h"
#include "IControls.h"
#include "FileScan.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <functional>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

using rvc::FileNameOf;
using rvc::ScanDirectoryForExtension;

namespace {

const IColor kBackground = IColor(255, 18, 20, 23);
const IColor kPanel = IColor(255, 33, 36, 39);
const IColor kHeaderColor = IColor(255, 235, 234, 228);
const IColor kText = IColor(255, 233, 232, 226);
const IColor kMuted = IColor(255, 152, 155, 155);
const IColor kAccent = IColor(255, 41, 151, 126);
const IColor kAmber = IColor(255, 230, 160, 48);

/** Offline render timeouts (ms). A render is allowed to run slower than wall clock, so waiting is
    preferable to dropping audio, but every wait stays bounded so a dead worker cannot hang the host. */
constexpr uint32_t kRenderReadyTimeoutMs = 240000;
constexpr uint32_t kRenderPushTimeoutMs = 120000;
constexpr uint32_t kRenderPopTimeoutMs = 120000;
/** Timeouts used when the render mode was inferred instead of flagged by the host: still long enough
    to keep a whole export converted, short enough that a misclassification cannot stall for minutes. */
constexpr uint32_t kInferredReadyTimeoutMs = 60000;
constexpr uint32_t kInferredPushTimeoutMs = 20000;
constexpr uint32_t kInferredPopTimeoutMs = 20000;

std::wstring SettingsFilePath(const bool createDirectory)
{
  WDL_String directory;
  iplug::INIPath(directory, BUNDLE_NAME);
  const UTF8AsUTF16 directoryWide(directory.Get());
  if (createDirectory)
    CreateDirectoryW(directoryWide.Get(), nullptr);
  std::wstring result(directoryWide.Get());
  result += L"\\settings.ini";
  return result;
}

std::string ReadSetting(const wchar_t* key)
{
  const std::wstring settingsPath = SettingsFilePath(false);
  std::vector<wchar_t> value(32768, L'\0');
  GetPrivateProfileStringW(L"Paths", key, L"", value.data(), static_cast<DWORD>(value.size()), settingsPath.c_str());
  return UTF16AsUTF8(value.data()).Get();
}

void WriteSetting(const std::wstring& settingsPath, const wchar_t* key, const std::string& value)
{
  WritePrivateProfileStringW(L"Paths", key, UTF8AsUTF16(value.c_str()).Get(), settingsPath.c_str());
}

bool PathIsFile(const std::string& path)
{
  if (path.empty())
    return false;
  const DWORD attributes = GetFileAttributesW(UTF8AsUTF16(path.c_str()).Get());
  return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool PathIsDirectory(const std::string& path)
{
  if (path.empty())
    return false;
  const DWORD attributes = GetFileAttributesW(UTF8AsUTF16(path.c_str()).Get());
  return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::string TrimTrailingSeparators(std::string path)
{
  while (path.size() > 3 && (path.back() == '\\' || path.back() == '/'))
    path.pop_back();
  return path;
}

std::string JoinPath(const std::string& root, const char* relative)
{
  if (root.empty())
    return {};
  std::string result = TrimTrailingSeparators(root);
  result += "\\";
  result += relative;
  return result;
}

std::string ParentDirectory(const std::string& filePath)
{
  const std::size_t separator = filePath.find_last_of("\\/");
  return separator == std::string::npos ? std::string() : filePath.substr(0, separator);
}

bool Is64BitExecutable(const std::string& path)
{
  DWORD binaryType = 0;
  return GetBinaryTypeW(UTF8AsUTF16(path.c_str()).Get(), &binaryType) != FALSE
      && binaryType == SCS_64BIT_BINARY;
}

/** the status detail line is drawn in a single row, so keep it inside the panel width */
constexpr std::size_t kMaxStatusDetailChars = 92;

/** Truncates a one line status string so it cannot run off the panel. */
std::string ClampLine(const std::string& text, const std::size_t maxChars)
{
  if (text.size() <= maxChars)
    return text;
  if (maxChars <= 4)
    return text.substr(0, maxChars);
  return text.substr(0, maxChars - 3) + "...";
}

IVStyle MakeStyle()
{
  return DEFAULT_STYLE
    .WithColor(kBG, kPanel)
    .WithColor(kFG, kAccent)
    .WithColor(kPR, kText)
    .WithColor(kFR, IColor(255, 64, 68, 72))
    .WithLabelText(IText(13.f, kMuted, "Roboto-Regular", EAlign::Center))
    // EVAlign::Bottom puts the current value under the slider. The default (Middle) draws it in the
    // middle of the control, right on top of the slider track, which is what used to overlap.
    .WithValueText(IText(13.f, kText, "Roboto-Regular", EAlign::Center, EVAlign::Bottom))
    .WithRoundness(0.15f)
    .WithWidgetFrac(0.75f)
    .WithDrawShadows(false)
    .WithDrawFrame(false);
}

enum EParamMenuItems { kMenuResetToDefault = 0, kMenuEnterValue = 1 };

/** Adds the standard items to the right-click menu of any parameter control.
    IGraphics routes right clicks on parameter linked controls through
    IControl::CreateContextMenu / IControl::OnContextSelection, which does not touch the
    parameter value itself (unlike IGraphics::CreatePopupMenu). */
void BuildParamContextMenu(IPopupMenu& menu, const IParam* pParam)
{
  if (pParam == nullptr)
    return;

  WDL_String valueText;
  pParam->GetDisplay(pParam->GetDefault(), false, valueText, true);

  WDL_String label;
  label.SetFormatted(64, "Reset to default: %s", valueText.Get());
  const char* unit = pParam->GetLabel();
  if (unit != nullptr && unit[0] != '\0') {
    label.Append(" ");
    label.Append(unit);
  }

  menu.AddItem(label.Get());
  menu.AddItem("Enter value...");
}

void HandleParamContextSelection(IControl* pControl, int itemSelected)
{
  if (itemSelected == kMenuResetToDefault)
    pControl->SetValueToDefault();
  else if (itemSelected == kMenuEnterValue)
    pControl->PromptUserInput();
}

class RVCSliderControl final : public IVSliderControl
{
public:
  using IVSliderControl::IVSliderControl;

  void OnMouseDown(float x, float y, const IMouseMod& mod) override
  {
    ISliderControlBase::OnMouseDown(x, y, mod);
  }

  // Double click resets to the parameter default (iPlug2 default behaviour, restored here because
  // the value box used to open a text prompt instead).
  void OnMouseDblClick(float x, float y, const IMouseMod&) override
  {
    SetValueToDefault(GetValIdxForPos(x, y));
  }

  void CreateContextMenu(IPopupMenu& menu) override { BuildParamContextMenu(menu, GetParam()); }
  void OnContextSelection(int itemSelected) override { HandleParamContextSelection(this, itemSelected); }
};

class RVCToggleControl final : public IVToggleControl
{
public:
  using IVToggleControl::IVToggleControl;

  void OnMouseDblClick(float x, float y, const IMouseMod&) override
  {
    SetValueToDefault(GetValIdxForPos(x, y));
  }

  void CreateContextMenu(IPopupMenu& menu) override { BuildParamContextMenu(menu, GetParam()); }
  void OnContextSelection(int itemSelected) override { HandleParamContextSelection(this, itemSelected); }
};

class RVCMenuButtonControl final : public IVMenuButtonControl
{
public:
  using IVMenuButtonControl::IVMenuButtonControl;

  void OnMouseDblClick(float x, float y, const IMouseMod&) override
  {
    SetValueToDefault(GetValIdxForPos(x, y));
  }

  void CreateContextMenu(IPopupMenu& menu) override { BuildParamContextMenu(menu, GetParam()); }
  void OnContextSelection(int itemSelected) override { HandleParamContextSelection(this, itemSelected); }
};

/** Push button that runs an action opening a modal dialog.
    IVButtonControl derives its "pressed" look from the control value: IButtonControlBase::OnMouseDown()
    sets the value to 1 and only OnEndAnimation() puts it back to 0, which is done by the default
    SplashClickActionFunc. The actions used here run a modal file dialog instead of starting an
    animation, so the value would stay at 1 and the button would keep being filled with the pressed
    colour (kPR, near white in this theme) after the first click. */
class RVCActionButtonControl : public IVButtonControl
{
public:
  RVCActionButtonControl(const IRECT& bounds, IActionFunction action, const char* label, const IVStyle& style)
  : IVButtonControl(bounds, action, label, style, true)
  {
  }

  void OnMouseDown(float x, float y, const IMouseMod& mod) override
  {
    IVButtonControl::OnMouseDown(x, y, mod);
    SetValue(0.0);
    SetDirty(false);   // repaint in the normal (unpressed) look, no parameter is involved
  }
};

/** The single model folder button. Left click opens the ordinary file dialog, where picking any *.pth
    identifies the model folder; right click re-scans the folder that was used last time. */
class RVCModelFolderControl final : public RVCActionButtonControl
{
public:
  RVCModelFolderControl(const IRECT& bounds, const char* label, const IVStyle& style, std::function<void(bool)> action)
  : RVCActionButtonControl(bounds, [this](IControl*) { mAction(mRightClick); }, label, style)
  , mAction(std::move(action))
  {
  }

  void OnMouseDown(float x, float y, const IMouseMod& mod) override
  {
    mRightClick = mod.R != 0;
    RVCActionButtonControl::OnMouseDown(x, y, mod);
  }

private:
  std::function<void(bool)> mAction;
  bool mRightClick = false;
};

const char* StatusName(const int status)
{
  switch (status) {
    case rvc::kStatusStarting: return "STARTING";
    case rvc::kStatusLoading: return "LOADING MODEL";
    case rvc::kStatusReady: return "READY";
    case rvc::kStatusError: return "ERROR";
    default: return "ENGINE OFF";
  }
}

} // namespace

RVCRealtime::RVCRealtime(const InstanceInfo& info)
: Plugin(info, MakeConfig(kNumParams, kNumPresets))
{
  GetParam(kEngine)->InitBool("Engine", false);
  GetParam(kPitch)->InitInt("Pitch", 0, -24, 24, "st");
  GetParam(kFormant)->InitDouble("Formant", 0.0, -12.0, 12.0, 0.01, "st");
  GetParam(kIndexRate)->InitDouble("Index", 0.0, 0.0, 1.0, 0.001);
  GetParam(kRmsMix)->InitDouble("RMS Mix", 0.5, 0.0, 1.0, 0.001);
  GetParam(kThreshold)->InitDouble("Gate", -60.0, -60.0, 0.0, 0.1, "dB");
  GetParam(kBlockMs)->InitInt("Block", 130, 20, 1000, "ms");
  GetParam(kCrossfadeMs)->InitInt("Crossfade", 80, 10, 100, "ms");
  GetParam(kExtraMs)->InitInt("Context", 1000, 500, 3000, "ms");
  GetParam(kF0Method)->InitEnum("F0 Method", 0, {"RMVPE", "FCPE", "PM"});
  GetParam(kDryWet)->InitDouble("Mix", 100.0, 0.0, 100.0, 0.1, "%");
  GetParam(kOutputGain)->InitDouble("Output", 0.0, -18.0, 12.0, 0.1, "dB");
  // Manual trim of the latency reported to the host. Positive values make the DAW compensate more,
  // i.e. the converted output is heard earlier; negative values reduce the compensation.
  GetParam(kSyncOffset)->InitInt("Sync Offset", 0, -500, 1000, "ms");

  LoadUserConfiguration();
  if (mPythonPath.GetLength() == 0 && mRvcRoot.GetLength() > 0) {
    const std::string detected = JoinPath(mRvcRoot.Get(), "runtime\\python.exe");
    if (PathIsFile(detected))
      mPythonPath.Set(detected.c_str());
  }
  const std::string modelDirectory = ParentDirectory(mModelPath.Get());
  const std::string indexDirectory = ParentDirectory(mIndexPath.Get());
  if (mModelBrowseDirectory.GetLength() == 0)
    mModelBrowseDirectory.Set(modelDirectory.empty() ? mRvcRoot.Get() : modelDirectory.c_str());
  if (mIndexBrowseDirectory.GetLength() == 0)
    mIndexBrowseDirectory.Set(indexDirectory.empty() ? mRvcRoot.Get() : indexDirectory.c_str());

  mWorker.setPath(rvc::kStateModelPath, mModelPath.Get());
  mWorker.setPath(rvc::kStateIndexPath, mIndexPath.Get());
  mWorker.setPath(rvc::kStateRvcRoot, mRvcRoot.Get());
  mWorker.setPath(rvc::kStatePythonPath, mPythonPath.Get());
  SyncParametersToWorker();

#if IPLUG_EDITOR
  mMakeGraphicsFunc = [&]() {
    return MakeGraphics(*this, PLUG_WIDTH, PLUG_HEIGHT, PLUG_FPS,
                        GetScaleForScreen(PLUG_WIDTH, PLUG_HEIGHT));
  };

  mLayoutFunc = [&](IGraphics* graphics) {
    graphics->EnableMouseOver(true);
    graphics->AttachCornerResizer(EUIResizerMode::Scale, false); // drag corner to scale whole UI
    graphics->AttachPanelBackground(kBackground);
    graphics->LoadFont("Roboto-Regular", ROBOTO_FN);
    const IVStyle style = MakeStyle();
    const IRECT bounds = graphics->GetBounds();

    // Header
    graphics->AttachControl(new IPanelControl(bounds.GetFromTop(86.f), kHeaderColor));
    graphics->AttachControl(new ITextControl(IRECT(28, 10, 420, 52), "RVC REALTIME",
                                              IText(28.f, IColor(255, 23, 25, 27), "Roboto-Regular", EAlign::Near)));
    graphics->AttachControl(new ITextControl(IRECT(30, 50, 420, 76), "VOICE CONVERSION / CUDA BRIDGE",
                                              IText(12.f, IColor(255, 85, 89, 90), "Roboto-Regular", EAlign::Near)));
    graphics->AttachControl(new ITextControl(IRECT(560, 16, 750, 42), "ENGINE OFF",
                                              IText(14.f, IColor(255, 80, 84, 86), "Roboto-Regular", EAlign::Far)), kCtrlStatus);
    graphics->AttachControl(new ITextControl(IRECT(560, 42, 750, 66), "0 ms / 0 drop",
                                              IText(12.f, IColor(255, 100, 104, 105), "Roboto-Regular", EAlign::Far)), kCtrlPerformance);

    // Runtime and model paths. RVC ROOT and PYTHON keep their own file dialog; the model folder is
    // chosen with a single button that fills both MODEL and INDEX from that folder.
    const float rowHeight = 36.f;
    auto attachPathRow = [&](const float y, const char* label, const int textTag, const char* initial,
                             const bool withButton) {
      const float panelRight = withButton ? 692.f : 750.f;
      graphics->AttachControl(new ITextControl(IRECT(30, y, 92, y + rowHeight), label,
                                                IText(13.f, kMuted, "Roboto-Regular", EAlign::Near)));
      graphics->AttachControl(new IPanelControl(IRECT(96, y, panelRight, y + rowHeight), kPanel));
      graphics->AttachControl(new ITextControl(IRECT(110, y, panelRight - 12.f, y + rowHeight), initial,
                                                IText(12.f, kText, "Roboto-Regular", EAlign::Near)), textTag);
    };
    const IVStyle buttonStyle = style.WithLabelText(IText(15.f, kText, "Roboto-Regular", EAlign::Center));
    auto attachButton = [&](const float y, const char* text, const char* tooltip, IActionFunction action) {
      auto* button = new RVCActionButtonControl(IRECT(700.f, y, 750.f, y + rowHeight), action, text, buttonStyle);
      button->SetTooltip(tooltip);
      graphics->AttachControl(button);
    };

    attachPathRow(100.f, "RVC ROOT", kCtrlRvcRoot, mRvcRoot.Get(), true);
    attachButton(100.f, "...", "Select the RVC installation folder.",
                 [this, graphics](IControl*) { ChooseRvcRoot(graphics); });

    attachPathRow(142.f, "PYTHON", kCtrlPythonPath, mPythonPath.Get(), true);
    attachButton(142.f, "...", "Select python.exe.",
                 [this, graphics](IControl*) { ChoosePython(graphics); });

    attachPathRow(184.f, "MODEL", kCtrlModelName, mModelPath.get_filepart(), true);
    {
      auto* folderButton = new RVCModelFolderControl(IRECT(700.f, 184.f, 750.f, 184.f + rowHeight), "DIR",
                                                     buttonStyle,
                                                     [this](const bool rescanLast) { ChooseModelDirectory(rescanLast); });
      folderButton->SetTooltip("Choose the model folder in the file dialog (pick any *.pth inside it): the first *.pth and the first *.index of that folder are set below. Right-click re-scans the folder used last time.");
      graphics->AttachControl(folderButton);
    }

    attachPathRow(226.f, "INDEX", kCtrlIndexName, mIndexPath.get_filepart(), false);
    graphics->AttachControl(new ITextControl(IRECT(96, 266, 750, 290), "Select RVC root and Python runtime",
                                              IText(12.f, kAmber, "Roboto-Regular", EAlign::Near)), kCtrlStatusDetail);

    // 3x3 slider grid
    struct SliderLayout { int param; const char* label; };
    const SliderLayout sliders[] = {
      {kPitch, "PITCH"}, {kFormant, "FORMANT"}, {kIndexRate, "INDEX"},
      {kRmsMix, "RMS MIX"}, {kThreshold, "GATE"}, {kDryWet, "MIX"},
      {kBlockMs, "BLOCK"}, {kCrossfadeMs, "CROSSFADE"}, {kExtraMs, "CONTEXT"}
    };
    const float gridLeft = 30.f, gridTop = 300.f;
    const float cellWidth = 226.f, cellHeight = 74.f;
    const float gapX = 21.f, gapY = 8.f;
    for (int i = 0; i < 9; ++i) {
      const int column = i % 3;
      const int row = i / 3;
      const float x = gridLeft + column * (cellWidth + gapX);
      const float y = gridTop + row * (cellHeight + gapY);
      const IRECT cell(x, y, x + cellWidth, y + cellHeight);
      graphics->AttachControl(new IPanelControl(cell, kPanel));
      graphics->AttachControl(new RVCSliderControl(cell.GetPadded(-8.f), sliders[i].param,
                                                   sliders[i].label, style, true, EDirection::Horizontal));
    }

    // Bottom row: F0 method, output gain, sync offset, engine toggle. The sliders need the extra
    // height because their value text is drawn below the track.
    const float bottomY = 548.f, bottomHeight = 58.f;
    graphics->AttachControl(new ITextControl(IRECT(30, bottomY, 100, bottomY + bottomHeight), "F0 METHOD",
                                              IText(12.f, kMuted, "Roboto-Regular", EAlign::Near)));
    graphics->AttachControl(new RVCMenuButtonControl(IRECT(104, bottomY, 236, bottomY + bottomHeight), kF0Method,
                                                     "", style));
    graphics->AttachControl(new IPanelControl(IRECT(258, bottomY, 588, bottomY + bottomHeight), kPanel));
    graphics->AttachControl(new RVCSliderControl(IRECT(266, bottomY + 2, 424, bottomY + bottomHeight - 2), kOutputGain,
                                                 "OUTPUT", style, true, EDirection::Horizontal));
    graphics->AttachControl(new RVCSliderControl(IRECT(432, bottomY + 2, 580, bottomY + bottomHeight - 2), kSyncOffset,
                                                 "SYNC", style, true, EDirection::Horizontal));
    graphics->AttachControl(new RVCToggleControl(IRECT(600, bottomY, 750, bottomY + bottomHeight), kEngine,
                                                 "ENGINE", style));
    graphics->AttachControl(new ITextControl(IRECT(30, 612, 750, 628), "",
                                             IText(11.f, kMuted, "Roboto-Regular", EAlign::Near)), kCtrlLatencyInfo);
  };
#endif
}

#if IPLUG_DSP
void RVCRealtime::OnReset()
{
  const double sampleRate = GetSampleRate() > 0.0 ? GetSampleRate() : 48000.0;
  const int blockSize = std::max(1, GetBlockSize());
  mWorker.setSampleRate(sampleRate);
  ResizeBuffers(blockSize, sampleRate);
  SyncParametersToWorker();
  ApplyLatency();
  mWorker.requestStreamReset();
}

void RVCRealtime::ApplyLatency()
{
  const double sampleRate = GetSampleRate() > 0.0 ? GetSampleRate() : 48000.0;
  // Chain delay = what the audio really spends inside the plugin (prefill + SOLA overlap + search).
  // The dry path is aligned to it, so dry/wet stay coherent no matter what is reported to the host.
  const int chain = static_cast<int>(mWorker.plannedLatencyFrames());
  const int offset = static_cast<int>(std::llround(GetParam(kSyncOffset)->Value() * 0.001 * sampleRate));
  mTargetDelayFrames.store(chain, std::memory_order_relaxed);

  const int reported = std::max(0, chain + offset);
  mReportedLatencyFrames = reported;
  SetLatency(reported);
  // Report enough tail so the host keeps rendering after the last input: the pipeline still holds the
  // prefill plus up to one block of audio, and a render that ends early would lose that.
  const int tail = std::max(reported, chain) + 2 * static_cast<int>(mWorker.blockFrames());
  SetTailSize(tail);
}

void RVCRealtime::OnParamChange(const int paramIdx)
{
  if (paramIdx < 0 || paramIdx >= kNumParams)
    return;
  double value = GetParam(paramIdx)->Value();
  if (paramIdx == kDryWet)
    value /= 100.0;
  if (paramIdx != kEngine && paramIdx != kSyncOffset)
    mWorker.setParameter(static_cast<rvc::ParameterId>(paramIdx), static_cast<float>(value));
  if (paramIdx == kEngine) {
    if (value >= 0.5) {
      std::string error;
      if (!ValidateConfiguration(error)) {
        {
          std::lock_guard<std::mutex> lock(mStateMutex);
          mValidationMessage.Set(error.c_str());
        }
        GetParam(kEngine)->Set(0.0);
        SendParameterValueFromAPI(kEngine, 0.0, false);
        mWorker.setEnabled(false);
        return;
      }
      {
        std::lock_guard<std::mutex> lock(mStateMutex);
        mValidationMessage.Set("");
      }
      SaveUserConfiguration();
      mActiveBlend = 0.0f;
      mDryWrites = 0;
      mRenderStalls = 0;
      // The effective block may have been raised by the measured inference time, so refresh the
      // latency the host compensates before the pipeline starts.
      ApplyLatency();
      mWorker.setEnabled(true);
    } else {
      mWorker.setEnabled(false);
    }
  }
  if (paramIdx == kBlockMs || paramIdx == kCrossfadeMs || paramIdx == kExtraMs) {
    // Latency is only allowed to change while the engine is off: hosts query it once per
    // activation (VST3 has no notification), so a mid-take change would desync the compensation.
    if (!mSyncingParameters && mWorker.isReady() && GetParam(kEngine)->Bool()) {
      GetParam(kEngine)->Set(0.0);
      SendParameterValueFromAPI(kEngine, 0.0, false);
      mWorker.setEnabled(false);
      std::lock_guard<std::mutex> lock(mStateMutex);
      mValidationMessage.Set("Block / Crossfade / Context changed: enable ENGINE again to apply the new latency.");
    }
    ApplyLatency();
  }
  if (paramIdx == kSyncOffset) {
    // Pure host-facing trim: no pipeline change, so the engine can stay running. VST2 hosts get
    // audioMasterIOChanged through SetLatency(); VST3 hosts re-read the latency on re-activation.
    ApplyLatency();
  }
}

void RVCRealtime::ProcessBlock(sample** inputs, sample** outputs, const int nFrames)
{
  const int nIn = NInChansConnected();
  const int nOut = NOutChansConnected();
  if (nFrames <= 0 || nOut <= 0)
    return;

  if (nIn <= 0) {
    for (int channel = 0; channel < nOut; ++channel)
      std::memset(outputs[channel], 0, static_cast<size_t>(nFrames) * sizeof(sample));
    return;
  }

  // Mono-safe passthrough: never leave output buffers unwritten.
  auto passthrough = [&]() {
    for (int channel = 0; channel < nOut; ++channel) {
      const sample* source = inputs[std::min(channel, nIn - 1)];
      if (outputs[channel] != source)
        std::memcpy(outputs[channel], source, static_cast<size_t>(nFrames) * sizeof(sample));
    }
  };

  // The host flags offline processing on VST3 (processMode) and VST2 (process level), but some hosts
  // export without doing so. The detector compares the sample advance with wall clock and ignores the
  // time the plugin itself spends waiting for the worker. renderSuspect() (one fast gap) is enough to
  // start waiting for the model, so the head of an export is never printed as dry audio again.
  const bool hostOffline = GetRenderingOffline();
  const bool inferredOffline = DetectOfflineRender(nFrames);
  const bool blockMode = hostOffline || inferredOffline || mPacing.renderSuspect();
  mRenderMode = blockMode;

  if (nFrames > static_cast<int>(mMonoInput.size())) {
    if (!blockMode) {
      passthrough();
      return;
    }
    ResizeBuffers(nFrames, GetSampleRate()); // offline: allocating here is acceptable
  }

  const bool requested = GetParam(kEngine)->Bool();
  if (!requested) {
    mActiveBlend = std::max(0.0f, mActiveBlend - static_cast<float>(nFrames) / 1024.0f);
    passthrough();
    return;
  }

  bool workerReady = mWorker.isReady();
  if (!workerReady && blockMode) {
    // A render must not start before the model is loaded; emitting dry audio for the head of the
    // export cannot be undone afterwards, so the render thread waits instead.
    const auto readyWaitBegin = std::chrono::steady_clock::now();
    workerReady = mWorker.waitUntilReady(hostOffline ? kRenderReadyTimeoutMs : kInferredReadyTimeoutMs);
    mOwnWaitMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - readyWaitBegin).count();
  }
  if (!workerReady) {
    mActiveBlend = std::max(0.0f, mActiveBlend - static_cast<float>(nFrames) / 1024.0f);
    if (blockMode)
      ++mRenderStalls;
    passthrough();
    return;
  }

  if (blockMode) {
    // OnReset (transport restart, sample rate change, activation) asks for a clean pipeline. A render
    // must not start on audio left over from the live session, so wait for that flush to land.
    const auto resetWaitBegin = std::chrono::steady_clock::now();
    mWorker.waitForStreamReset(5000);
    mOwnWaitMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - resetWaitBegin).count();
  }

  const sample* inL = inputs[0];
  const sample* inR = inputs[nIn > 1 ? 1 : 0];
  sample* outL = outputs[0];
  sample* outR = nOut > 1 ? outputs[1] : nullptr;

  for (int frame = 0; frame < nFrames; ++frame)
    mMonoInput[static_cast<size_t>(frame)] = static_cast<float>(0.5 * (inL[frame] + inR[frame]));

  // Offline rendering advances much faster than wall clock, so the render thread waits for the
  // worker instead of running past it. In realtime the non blocking path is kept.
  std::size_t wetRead = 0;
  const auto waitBegin = std::chrono::steady_clock::now();
  if (blockMode) {
    const uint32_t pushTimeout = hostOffline ? kRenderPushTimeoutMs : kInferredPushTimeoutMs;
    const uint32_t popTimeout = hostOffline ? kRenderPopTimeoutMs : kInferredPopTimeoutMs;
    // maxPendingFrames = 0 keeps at most the output prefill queued, which paces the render thread
    // with the worker and prevents the backlog watchdog from discarding audio of this render.
    if (mWorker.pushInputWait(mMonoInput.data(), static_cast<size_t>(nFrames), pushTimeout))
      wetRead = mWorker.popOutputWait(mWetOutput.data(), static_cast<size_t>(nFrames), popTimeout);
  } else {
    mWorker.enterAudioSection();
    mWorker.pushInput(mMonoInput.data(), static_cast<size_t>(nFrames));
    wetRead = mWorker.popOutput(mWetOutput.data(), static_cast<size_t>(nFrames));
    mWorker.leaveAudioSection();
  }
  mOwnWaitMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waitBegin).count();

  const bool useWet = wetRead > 0;
  if (blockMode && !useWet)
    ++mRenderStalls;
  const bool wetComplete = wetRead == static_cast<size_t>(nFrames);
  if (!wetComplete)
    std::fill(mWetOutput.begin() + static_cast<ptrdiff_t>(wetRead),
              mWetOutput.begin() + nFrames, 0.0f);

  const float mix = static_cast<float>(GetParam(kDryWet)->Value() / 100.0);
  const float gain = static_cast<float>(std::pow(10.0, GetParam(kOutputGain)->Value() / 20.0));
  const int maxDelay = std::max(2, static_cast<int>(mDryDelay.size() / 2));
  const int delay = std::clamp(mTargetDelayFrames.load(std::memory_order_relaxed), 0, maxDelay - 1);
  const int readPosition = (mDryWritePosition + maxDelay - delay) % maxDelay;
  const bool dryPrimed = mDryWrites >= static_cast<uint64_t>(delay);
  const float blend = mActiveBlend;

  // A starved pipeline is never mixed in as silence: the wet branch is dropped and the dry signal
  // is taken from the delay line (phase correct) or straight through at the start of a take.
  const float wetWeight = useWet ? blend * mix : 0.0f;
  const float dryDelayedWeight = useWet ? blend * (1.0f - mix) + (1.0f - blend) : (dryPrimed ? 1.0f : 0.0f);
  const float rawWeight = 1.0f - wetWeight - dryDelayedWeight;

  for (int frame = 0; frame < nFrames; ++frame) {
    const int write = (mDryWritePosition + frame) % maxDelay;
    const int read = (readPosition + frame) % maxDelay;
    const float dryL = static_cast<float>(inL[frame]);
    const float dryR = static_cast<float>(inR[frame]);
    mDryDelay[static_cast<size_t>(write) * 2] = dryL;
    mDryDelay[static_cast<size_t>(write) * 2 + 1] = dryR;
    const float delayedL = mDryDelay[static_cast<size_t>(read) * 2];
    const float delayedR = mDryDelay[static_cast<size_t>(read) * 2 + 1];
    const float wet = mWetOutput[static_cast<size_t>(frame)] * gain;
    outL[frame] = static_cast<sample>(rawWeight * dryL + dryDelayedWeight * delayedL + wetWeight * wet);
    if (outR)
      outR[frame] = static_cast<sample>(rawWeight * dryR + dryDelayedWeight * delayedR + wetWeight * wet);
  }
  mDryWritePosition = (mDryWritePosition + nFrames) % maxDelay;
  mDryWrites += static_cast<uint64_t>(nFrames);
  if (useWet)
    mActiveBlend = std::min(1.0f, blend + static_cast<float>(nFrames) / 2048.0f);
  else
    mActiveBlend = std::max(0.0f, blend - static_cast<float>(nFrames) / 1024.0f);

  // Copy to any extra connected outputs beyond stereo.
  for (int channel = 2; channel < nOut; ++channel)
    std::memcpy(outputs[channel], outputs[channel & 1], static_cast<size_t>(nFrames) * sizeof(sample));
}
#endif

void RVCRealtime::OnIdle()
{
#if IPLUG_EDITOR
  if (GetUI() == nullptr)
    return;
  std::string validationMessage, statusNote;
  {
    std::lock_guard<std::mutex> lock(mStateMutex);
    validationMessage = mValidationMessage.Get();
    statusNote = mStatusNote.Get();
  }
  const double sampleRate = GetSampleRate() > 0.0 ? GetSampleRate() : 48000.0;
  std::string detailText = validationMessage.empty() ? mWorker.statusText() : validationMessage;
  if (validationMessage.empty()) {
    if (mWorker.blockAutoRaised())
      detailText += " | block raised to " + std::to_string(static_cast<int>(mWorker.blockMs() + 0.5f)) + " ms for this GPU";
    else if (mWorker.realtimeOverrun())
      detailText += " | inference slower than block: increase Block or reduce Context";
    if (!statusNote.empty())
      detailText += " | " + statusNote;
  }
  detailText = ClampLine(detailText, kMaxStatusDetailChars);
  if (auto* status = GetUI()->GetControlWithTag(kCtrlStatus))
    status->As<ITextControl>()->SetStr(validationMessage.empty() ? StatusName(mWorker.status()) : "CONFIG ERROR");
  if (auto* detail = GetUI()->GetControlWithTag(kCtrlStatusDetail))
    detail->As<ITextControl>()->SetStr(detailText.c_str());
  if (auto* performance = GetUI()->GetControlWithTag(kCtrlPerformance))
    performance->As<ITextControl>()->SetStrFmt(96, "%.0f ms inf / %.0f drop / lat %.0f ms",
        mWorker.inferMs(), mWorker.droppedFrames(), 1000.0 * mReportedLatencyFrames / sampleRate);
  if (auto* info = GetUI()->GetControlWithTag(kCtrlLatencyInfo)) {
    char mode[64];
    if (!mRenderMode)
      snprintf(mode, sizeof(mode), "LIVE MODE");
    else if (mRenderStalls > 0)
      snprintf(mode, sizeof(mode), "RENDER MODE (dry fallback x%d)", mRenderStalls);
    else
      snprintf(mode, sizeof(mode), "RENDER MODE");
    info->As<ITextControl>()->SetStrFmt(256,
        "reported %.0f ms = chain %.0f ms + offset %+.0f ms   |   block %.0f ms   |   queue in %d / out %d   |   %s",
        1000.0 * mReportedLatencyFrames / sampleRate,
        1000.0 * mWorker.plannedLatencyFrames() / sampleRate,
        GetParam(kSyncOffset)->Value(),
        static_cast<double>(mWorker.blockMs()),
        static_cast<int>(mWorker.pendingInputFrames()),
        static_cast<int>(mWorker.pendingOutputFrames()),
        mode);
  }
#endif
}

void RVCRealtime::OnUIOpen()
{
  Plugin::OnUIOpen(); // pushes current param values to the UI controls
  UpdateFileLabels();
}

bool RVCRealtime::SerializeState(IByteChunk& chunk) const
{
  std::lock_guard<std::mutex> lock(mStateMutex);
  chunk.PutStr(mModelPath.Get());
  chunk.PutStr(mIndexPath.Get());
  chunk.PutStr(mRvcRoot.Get());
  chunk.PutStr(mPythonPath.Get());
  return SerializeParams(chunk);
}

int RVCRealtime::UnserializeState(const IByteChunk& chunk, int startPos)
{
  WDL_String model, index, root, python;
  startPos = chunk.GetStr(model, startPos);
  startPos = chunk.GetStr(index, startPos);
  startPos = chunk.GetStr(root, startPos);
  startPos = chunk.GetStr(python, startPos);
  if (startPos < 0)
    return startPos;
  {
    std::lock_guard<std::mutex> lock(mStateMutex);
    mModelPath.Set(model.Get());
    mIndexPath.Set(index.Get());
    mRvcRoot.Set(root.Get());
    mPythonPath.Set(python.Get());
  }
  mWorker.setPath(rvc::kStateModelPath, model.Get());
  mWorker.setPath(rvc::kStateIndexPath, index.Get());
  mWorker.setPath(rvc::kStateRvcRoot, root.Get());
  mWorker.setPath(rvc::kStatePythonPath, python.Get());
  startPos = UnserializeParams(chunk, startPos);
  SyncParametersToWorker();
  UpdateFileLabels();
  return startPos;
}

void RVCRealtime::SyncParametersToWorker()
{
  mSyncingParameters = true;
  for (int i = 0; i < kNumParams; ++i)
    OnParamChange(i);
  mSyncingParameters = false;
}

bool RVCRealtime::DetectOfflineRender(const int nFrames)
{
  // Some hosts export or freeze without setting the offline process level. Detect the sustained
  // advance of more samples than wall clock passes. Time the plugin spent waiting for the worker is
  // subtracted, otherwise a blocking render would measure as realtime and the mode would flip back
  // and forth (which used to drop the converted signal from the export).
  const auto now = std::chrono::steady_clock::now();
  double elapsedMs = -1.0;
  if (mLastProcessTime.time_since_epoch().count() != 0)
    elapsedMs = std::chrono::duration<double, std::milli>(now - mLastProcessTime).count();
  mLastProcessTime = now;

  const double ownWaitMs = mOwnWaitMs;
  mOwnWaitMs = 0.0;
  const double sampleRate = GetSampleRate() > 0.0 ? GetSampleRate() : 48000.0;
  return mPacing.update(elapsedMs, ownWaitMs, sampleRate, nFrames);
}

void RVCRealtime::ResizeBuffers(const int blockSize, const double sampleRate)
{
  const double rate = sampleRate > 0.0 ? sampleRate : 48000.0;
  const size_t scratch = static_cast<size_t>(std::max(blockSize, 131072));
  mMonoInput.assign(scratch, 0.0f);
  mWetOutput.assign(scratch, 0.0f);
  // Headroom for the largest latency this plugin can report (2 * max block + crossfade + search).
  mDryDelay.assign(static_cast<size_t>(std::max(1.0, rate * 4.0)) * 2, 0.0f);
  mDryWritePosition = 0;
  mDryWrites = 0;
  mActiveBlend = 0.0f;
}

void RVCRealtime::ChooseRvcRoot(IGraphics* graphics)
{
  WDL_String directory(mRvcRoot.Get());
  graphics->PromptForDirectory(directory, [this](const WDL_String&, const WDL_String& selectedDirectory) {
    if (selectedDirectory.GetLength() > 0)
      SetRvcRoot(selectedDirectory.Get());
  });
}

void RVCRealtime::ChoosePython(IGraphics* graphics)
{
  WDL_String fileName, path;
  const std::string currentDirectory = ParentDirectory(mPythonPath.Get());
  if (!currentDirectory.empty())
    path.Set(currentDirectory.c_str());
  else if (mRvcRoot.GetLength() > 0)
    path.Set(JoinPath(mRvcRoot.Get(), "runtime").c_str());
  graphics->PromptForFile(fileName, path, EFileAction::Open, "exe",
                          [this](const WDL_String& selected, const WDL_String&) {
    if (selected.GetLength() > 0)
      SetPythonPath(selected.Get());
  });
}

void RVCRealtime::ChooseModelDirectory(const bool rescanLastDirectory)
{
  const std::string directory = mModelBrowseDirectory.GetLength() > 0 ? mModelBrowseDirectory.Get() : mRvcRoot.Get();

  if (rescanLastDirectory) {
    // right click: re-apply the folder that was used last time, no dialog
    if (!directory.empty())
      ApplyModelDirectory(directory);
    return;
  }

  IGraphics* graphics = GetUI();
  if (graphics == nullptr)
    return;

  // The same file dialog the "..." buttons use. Windows' Open dialog cannot return a folder, so the
  // folder is identified by picking any *.pth inside it; the folder itself is what gets scanned.
  WDL_String fileName, path(directory.c_str());
  if (path.GetLength() == 0)
    path.Set(mRvcRoot.Get());
  graphics->PromptForFile(fileName, path, EFileAction::Open, "pth",
                          [this](const WDL_String& selected, const WDL_String& selectedDirectory) {
    if (selected.GetLength() == 0)
      return;
    const std::string folder = selectedDirectory.GetLength() > 0 ? selectedDirectory.Get()
                                                                : ParentDirectory(selected.Get());
    if (!folder.empty())
      ApplyModelDirectory(folder);
  });
}

void RVCRealtime::ApplyModelDirectory(const std::string& directory)
{
  const std::string folder = TrimTrailingSeparators(directory);
  if (folder.empty()) {
    SetStatusNote("Model folder: none selected.");
    return;
  }

  mModelBrowseDirectory.Set(folder.c_str());
  mIndexBrowseDirectory.Set(folder.c_str());

  // first *.pth and first *.index of that folder (alphabetical). RVC sometimes keeps the index in a
  // sub folder (assets/index/<name>), so a nested search is used when the folder itself has none.
  mModelFiles = rvc::ScanDirectoryForExtension(folder, L"pth");
  mIndexFiles = rvc::ScanDirectoryForExtension(folder, L"index");
  if (mIndexFiles.empty())
    mIndexFiles = rvc::ScanDirectoryTreeForExtension(folder, L"index");
  SaveUserConfiguration();

  if (mModelFiles.empty()) {
    SetStatusNote("No *.pth model found in " + folder);
    return;
  }

  SetModelPath(mModelFiles.front().c_str());
  SetIndexPath(mIndexFiles.empty() ? "" : mIndexFiles.front().c_str());

  WDL_String note;
  note.SetFormatted(240, "folder has %d model(s) / %d index(es): %s + %s",
                    static_cast<int>(mModelFiles.size()), static_cast<int>(mIndexFiles.size()),
                    FileNameOf(mModelFiles.front()).c_str(),
                    mIndexFiles.empty() ? "no index" : FileNameOf(mIndexFiles.front()).c_str());
  SetStatusNote(note.Get());
}

void RVCRealtime::SetRvcRoot(const char* path)
{
  const std::string root = TrimTrailingSeparators(path != nullptr ? path : "");
  const std::string detectedPython = JoinPath(root, "runtime\\python.exe");
  const bool pythonDetected = PathIsFile(detectedPython);
  {
    std::lock_guard<std::mutex> lock(mStateMutex);
    mRvcRoot.Set(root.c_str());
    mPythonPath.Set(pythonDetected ? detectedPython.c_str() : "");
    mModelBrowseDirectory.Set(root.c_str());
    mIndexBrowseDirectory.Set(root.c_str());
    mValidationMessage.Set(pythonDetected ? "" : "runtime\\python.exe not found; select Python manually.");
  }
  mWorker.setPath(rvc::kStateRvcRoot, root.c_str());
  mWorker.setPath(rvc::kStatePythonPath, pythonDetected ? detectedPython.c_str() : "");
  StopEngineForPathChange();
  UpdateFileLabels();
}

void RVCRealtime::SetPythonPath(const char* path)
{
  const char* value = path != nullptr ? path : "";
  {
    std::lock_guard<std::mutex> lock(mStateMutex);
    mPythonPath.Set(value);
    mValidationMessage.Set("");
  }
  mWorker.setPath(rvc::kStatePythonPath, value);
  StopEngineForPathChange();
  UpdateFileLabels();
}

void RVCRealtime::SetModelPath(const char* path)
{
  {
    std::lock_guard<std::mutex> lock(mStateMutex);
    mModelPath.Set(path);
  }
  mWorker.setPath(rvc::kStateModelPath, path);
  StopEngineForPathChange();
  UpdateFileLabels();
}

void RVCRealtime::SetIndexPath(const char* path)
{
  {
    std::lock_guard<std::mutex> lock(mStateMutex);
    mIndexPath.Set(path);
  }
  mWorker.setPath(rvc::kStateIndexPath, path);
  StopEngineForPathChange();
  UpdateFileLabels();
}

void RVCRealtime::SetStatusNote(const std::string& note)
{
  std::lock_guard<std::mutex> lock(mStateMutex);
  mStatusNote.Set(note.c_str());
}

void RVCRealtime::StopEngineForPathChange()
{
  mWorker.setEnabled(false);
  if (GetParam(kEngine)->Bool()) {
    GetParam(kEngine)->Set(0.0);
    SendParameterValueFromAPI(kEngine, 0.0, false);
  }
}

bool RVCRealtime::ValidateConfiguration(std::string& error) const
{
  std::string root, python, model, index;
  {
    std::lock_guard<std::mutex> lock(mStateMutex);
    root = mRvcRoot.Get();
    python = mPythonPath.Get();
    model = mModelPath.Get();
    index = mIndexPath.Get();
  }
  if (root.empty()) { error = "Select the RVC package root."; return false; }
  if (!PathIsDirectory(root)) { error = "RVC root folder does not exist."; return false; }
  if (!PathIsFile(JoinPath(root, "infer\\rtrvc.py"))) { error = "RVC source not found: infer\\rtrvc.py."; return false; }
  if (!PathIsFile(JoinPath(root, "configs\\config.py"))) { error = "RVC source not found: configs\\config.py."; return false; }
  if (python.empty()) { error = "runtime\\python.exe not found; select Python manually."; return false; }
  if (!PathIsFile(python)) { error = "Selected Python executable does not exist."; return false; }
  if (!Is64BitExecutable(python)) { error = "Selected Python must be a 64-bit executable."; return false; }
  if (model.empty()) { error = "Select an RVC .pth model."; return false; }
  if (!PathIsFile(model)) { error = "Selected model file does not exist."; return false; }
  if (!index.empty() && !PathIsFile(index)) { error = "Selected index file does not exist."; return false; }
  error.clear();
  return true;
}

void RVCRealtime::LoadUserConfiguration()
{
  const std::string root = ReadSetting(L"RvcRoot");
  const std::string python = ReadSetting(L"PythonPath");
  const std::string model = ReadSetting(L"ModelPath");
  const std::string index = ReadSetting(L"IndexPath");
  const std::string modelDir = ReadSetting(L"ModelDir");
  const std::string indexDir = ReadSetting(L"IndexDir");
  if (!root.empty()) mRvcRoot.Set(root.c_str());
  if (!python.empty()) mPythonPath.Set(python.c_str());
  if (!model.empty()) mModelPath.Set(model.c_str());
  if (!index.empty()) mIndexPath.Set(index.c_str());
  if (!modelDir.empty()) mModelBrowseDirectory.Set(modelDir.c_str());
  if (!indexDir.empty()) mIndexBrowseDirectory.Set(indexDir.c_str());
}

void RVCRealtime::SaveUserConfiguration() const
{
  std::string root, python, model, index, modelDir, indexDir;
  {
    std::lock_guard<std::mutex> lock(mStateMutex);
    root = mRvcRoot.Get();
    python = mPythonPath.Get();
    model = mModelPath.Get();
    index = mIndexPath.Get();
    modelDir = mModelBrowseDirectory.Get();
    indexDir = mIndexBrowseDirectory.Get();
  }
  const std::wstring settingsPath = SettingsFilePath(true);
  WriteSetting(settingsPath, L"RvcRoot", root);
  WriteSetting(settingsPath, L"PythonPath", python);
  WriteSetting(settingsPath, L"ModelPath", model);
  WriteSetting(settingsPath, L"IndexPath", index);
  WriteSetting(settingsPath, L"ModelDir", modelDir);
  WriteSetting(settingsPath, L"IndexDir", indexDir);
}

void RVCRealtime::UpdateFileLabels()
{
#if IPLUG_EDITOR
  if (GetUI() == nullptr)
    return;
  std::lock_guard<std::mutex> lock(mStateMutex);
  if (auto* root = GetUI()->GetControlWithTag(kCtrlRvcRoot))
    root->As<ITextControl>()->SetStr(mRvcRoot.Get());
  if (auto* python = GetUI()->GetControlWithTag(kCtrlPythonPath))
    python->As<ITextControl>()->SetStr(mPythonPath.Get());
  if (auto* model = GetUI()->GetControlWithTag(kCtrlModelName))
    model->As<ITextControl>()->SetStr(mModelPath.get_filepart());
  if (auto* index = GetUI()->GetControlWithTag(kCtrlIndexName))
    index->As<ITextControl>()->SetStr(mIndexPath.get_filepart());
#endif
}
