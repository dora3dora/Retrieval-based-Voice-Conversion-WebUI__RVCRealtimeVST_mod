#include "RVCRealtime.h"
#include "IPlug_include_in_plug_src.h"
#include "IPlugPaths.h"
#include "IControls.h"
#include "FileScan.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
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
/** Warning colours for the controls that need the Python worker to restart: moving them switches the
    engine off, so they must not look like the live parameters (pitch, formant, gate, mix, sync). */
const IColor kWarnAccent = IColor(255, 193, 58, 50);
const IColor kWarnText = IColor(255, 246, 150, 140);
const IColor kWarnLabel = IColor(255, 226, 120, 110);
/** Status badge backgrounds: green once the worker converts audio, amber while it is starting or
    loading a model. ENGINE OFF and errors keep the plain header (no badge). */
const IColor kReadyBackground = IColor(255, 116, 198, 132);
const IColor kLoadingBackground = IColor(255, 236, 190, 92);
/** ENGINE button states. The theme fills a pressed vector control with kPR (= kText, near white) and
    draws its value text in kText too, so the stock look of a boolean toggle is a blank white box: the
    ENGINE state is drawn explicitly with these colours instead. */
const IColor kEngineOnBackground = IColor(255, 66, 178, 145);
const IColor kEngineOnText = IColor(255, 12, 30, 25);
/** Off is red: the engine being stopped is the state a user has to notice, and it matches the colour
    of the controls that stop it. */
const IColor kEngineOffBackground = IColor(255, 168, 52, 44);
const IColor kEngineOffText = IColor(255, 250, 236, 234);
const IColor kEngineFrame = IColor(255, 92, 96, 100);
const IColor kEngineOffFrame = IColor(255, 208, 96, 86);
/** Status badge of the header: red while the engine is off, green while it converts, amber while it
    loads. All three stay light enough for the dark header text to remain readable. */
const IColor kOffBackground = IColor(255, 231, 128, 116);

/** Display scale: 80 % to 200 % in 10 % steps. */
constexpr int kMinUiScalePercent = 80;
constexpr int kMaxUiScalePercent = 200;
constexpr int kUiScaleStepPercent = 10;

/** Offline render timeouts (ms). A render is allowed to run slower than wall clock, so waiting is
    preferable to dropping audio, but every wait stays bounded so a dead worker cannot hang the host.
    The model load itself is never waited for during live processing (see ProcessBlock). */
constexpr uint32_t kRenderReadyTimeoutMs = 240000;
constexpr uint32_t kInferredReadyTimeoutMs = 60000;
constexpr uint32_t kRenderPushTimeoutMs = 120000;
constexpr uint32_t kRenderPopTimeoutMs = 120000;
/** Timeouts used when the render mode was inferred instead of flagged by the host: still long enough
    to keep a whole export converted (the render thread is throttled by the worker), short enough that
    a misclassification cannot stall the audio thread for minutes. */
constexpr uint32_t kInferredPushTimeoutMs = 10000;
constexpr uint32_t kInferredPopTimeoutMs = 10000;
/** Waits used when nothing but a couple of fast host gaps hinted at a render. Two or three callbacks
    arriving back to back also happen in ordinary playback (transport start, a host that re-syncs its
    device buffer), and blocking the audio callback for seconds then makes the host force quit the
    plug-in. These values are the ceiling for a live session. */
constexpr uint32_t kSuspectPushTimeoutMs = 200;
constexpr uint32_t kSuspectPopTimeoutMs = 200;
/** Time to wait for the pipeline flush requested by OnReset. Only a render waits here at all; an
    inferred render gets the shorter bound so a misdetection cannot stall an export for minutes. */
constexpr uint32_t kRenderResetTimeoutMs = 5000;
constexpr uint32_t kInferredResetTimeoutMs = 1500;
/** Minimum delay between two latency reports to the host. A host has to re-read the compensation and
    (VST2) may rebuild its internal buffers for this plug-in, so a slider sweep must not turn that
    into a message storm. */
constexpr int kLatencyApplyGapMs = 300;
/** No ProcessBlock for this long means the host is not rendering: the safest moment for a latency
    report. A pending change is still applied after kLatencyMaxWaitMs even while rendering, otherwise
    a DAW that keeps the plugin running would never see it. */
constexpr long long kHostIdleMs = 60;
constexpr long long kLatencyMaxWaitMs = 5000;
/** A latency value is only sent once it has not moved for this long. Dragging SYNC produces a
    controller message per step; every one of them would otherwise make the host re-position the
    plug-in, and each re-position is a chance to hear a click or a jump. */
constexpr long long kLatencySettleMs = 300;
/** Notch that covers a latency report which could not wait for a host gap (ms). */
constexpr int kLatencyDipMs = 90;
/** Upper bound for the fade out of the converted signal while the worker is about to restart its
    chain. The fade normally ends as soon as the restart is announced; this bound only makes the
    signal come back when nothing was restarted after all (the control moved within one step). */
constexpr int kWetFadeMs = 3000;
/** Formant step the worker quantizes to (worker/rvc_worker.py FORMANT_STEP_SEMITONES, and the step of
    the plug-in parameter). A move inside one of these steps never restarts the chain. */
constexpr double kWetFadeFormantStepSemitones = 0.5;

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

/** Case insensitive comparison of two file base names. Windows names are compared this way, and the
    extension matching of the folder scans is case insensitive too. */
bool NamesMatch(const std::string& left, const std::string& right)
{
  if (left.size() != right.size())
    return false;
  for (std::size_t i = 0; i < left.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(left[i])) != std::tolower(static_cast<unsigned char>(right[i])))
      return false;
  }
  return true;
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

/** Style of every control whose change requires a worker restart (Block, Crossfade, Context, and the
    path buttons). Reddish so a user can see at a glance which handles switch the engine off. */
IVStyle MakeRestartStyle()
{
  return MakeStyle()
    .WithColor(kFG, kWarnAccent)
    .WithColor(kPR, kText)
    .WithLabelText(IText(13.f, kText, "Roboto-Regular", EAlign::Center))
    .WithValueText(IText(13.f, kText, "Roboto-Regular", EAlign::Center, EVAlign::Bottom));
}

/** Marks the whole scope as realtime context: iPlug2 may deliver parameter changes on the audio
    thread, and the plugin must not react to them with host or UI calls from there. */
class AudioCallbackScope
{
public:
  explicit AudioCallbackScope(std::atomic<int>& depth) : mDepth(depth)
  {
    mDepth.fetch_add(1, std::memory_order_seq_cst);
  }

  ~AudioCallbackScope() { mDepth.fetch_sub(1, std::memory_order_seq_cst); }

  AudioCallbackScope(const AudioCallbackScope&) = delete;
  AudioCallbackScope& operator=(const AudioCallbackScope&) = delete;

private:
  std::atomic<int>& mDepth;
};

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

/** ENGINE on/off button.
    The stock IVToggleControl derives its look from the control's own value and fills the "on" state
    with the kPR colour, which is kText (near white) in this theme, while the ON/OFF text is drawn in
    kText as well. Whenever the parameter changes behind the control's back - the engine is switched
    off automatically as soon as a change requires a worker restart, and hosts can automate it too -
    the button was left as a white box with no readable caption. This control paints its whole area
    itself and asks the parameter for the state, so the display cannot disagree with the engine. */
class RVCEngineToggleControl final : public IVToggleControl
{
public:
  RVCEngineToggleControl(const IRECT& bounds, int paramIdx, const char* label, const IVStyle& style)
  : IVToggleControl(bounds, paramIdx, label, style)
  , mCaption(label)
  {
  }

  void OnMouseDblClick(float x, float y, const IMouseMod&) override
  {
    SetValueToDefault(GetValIdxForPos(x, y));
  }

  void CreateContextMenu(IPopupMenu& menu) override { BuildParamContextMenu(menu, GetParam()); }
  void OnContextSelection(int itemSelected) override { HandleParamContextSelection(this, itemSelected); }

  /** the complete card reacts, not only the inner state display */
  bool IsHit(float x, float y) const override { return mRECT.Contains(x, y); }

  void Draw(IGraphics& g) override
  {
    const bool on = EngineIsOn();
    g.FillRect(kPanel, mRECT);

    // Caption above, state button below (the caption used to sit under the button).
    const IRECT card = mRECT.GetPadded(-6.f);
    const IRECT caption(card.L, card.T, card.R, card.T + 16.f);
    const IRECT state(card.L, caption.B + 3.f, card.R, card.B);

    g.FillRoundRect(on ? kEngineOnBackground : kEngineOffBackground, state, 5.f);
    g.DrawRoundRect(mMouseIsOver ? kText : (on ? kEngineFrame : kEngineOffFrame), state, 5.f);
    g.DrawText(IText(16.f, on ? kEngineOnText : kEngineOffText, "Roboto-Regular", EAlign::Center, EVAlign::Middle),
               on ? mOnText.Get() : mOffText.Get(), state);
    g.DrawText(IText(11.f, on ? kMuted : kWarnLabel, "Roboto-Regular", EAlign::Center, EVAlign::Middle),
               mCaption.Get(), caption);
  }

private:
  /** The parameter is the single source of truth for the visible state. */
  bool EngineIsOn() const
  {
    const IParam* pParam = GetParam();
    if (pParam != nullptr)
      return pParam->GetNormalized() > 0.5;
    return GetValue() > 0.5;
  }

  WDL_String mCaption;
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

/** Push button of the INDEX row. Left click opens the file dialog filtered on *.index so an index
   file can be picked on its own, independently of the model folder button; right click re-scans the
   index folder used last time and applies the *.index whose base name matches the current model.
   Same pressed look handling as RVCActionButtonControl. */
class RVCIndexFileControl final : public RVCActionButtonControl
{
public:
  RVCIndexFileControl(const IRECT& bounds, const char* label, const IVStyle& style, std::function<void(bool)> action)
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

/** Status readout of the header. It draws a coloured badge behind the text: red while the engine is
   off, amber while the worker starts or loads a model and green once it converts audio. Errors keep the
   plain header, exactly as before. */
class RVCStatusControl final : public ITextControl
{
public:
  enum EBadge {
    kBadgeNone = 0,     // configuration error: header as before
    kBadgeReady,        // the worker converts audio
    kBadgeLoading,      // starting, loading a model, retrying
    kBadgeOff           // the engine is not running
  };

  RVCStatusControl(const IRECT& bounds, const char* str, const IText& text)
  : ITextControl(bounds, str, text)
  {
  }

  void SetBadge(const EBadge badge)
  {
    if (mBadge == badge)
      return;
    mBadge = badge;
    SetDirty(false);
  }

  void Draw(IGraphics& g) override
  {
    if (mBadge != kBadgeNone)
      g.FillRect(BadgeColor(mBadge), mRECT.GetPadded(-2.f));
    ITextControl::Draw(g);
  }

private:
  static const IColor& BadgeColor(const EBadge badge)
  {
    switch (badge) {
      case kBadgeReady:  return kReadyBackground;
      case kBadgeLoading:return kLoadingBackground;
      case kBadgeOff:    return kOffBackground;
      default:           return kHeaderColor;    // never used: kBadgeNone draws nothing
    }
  }

  EBadge mBadge = kBadgeNone;
};

/** The header bar carries the display scale selector: a right click anywhere inside it opens a menu
    with the supported percentages. The control does not draw a panel (the header panel underneath it
    does) - it draws the current scale readout and claims the mouse for the whole header, so no header
    label can swallow the click.

    The menu is shown when the button is released rather than when it is pressed: IGraphicsWin runs the
    platform menu synchronously inside the call (TrackPopupMenu), and while the right button is still
    down the pending release message closes the menu again before it can be seen. */
class RVCHeaderScaleControl final : public IControl
{
public:
  RVCHeaderScaleControl(const IRECT& bounds, int percent, std::function<void(int)> onPick)
  : IControl(bounds)
  , mOnPick(std::move(onPick))
  , mPercent(ScalePercentInRange(percent))
  {
    SetTooltip("Right-click the header bar to set the display scale of the interface (80% to 200% in 10% steps).");
  }

  void SetPercent(const int percent)
  {
    mPercent = ScalePercentInRange(percent);
  }

  int GetPercent() const { return mPercent; }

  /** deliberately empty apart from remembering the press: the base implementation would start a text
      prompt, and the menu belongs on the button release. IGraphicsWin builds the IMouseMod of the
      release message from the key state bits of WM_*BUTTONUP, where the button flag is already cleared,
      so the right button cannot be recognised in OnMouseUp - it has to be remembered here. */
  void OnMouseDown(float x, float y, const IMouseMod& mod) override
  {
    mRightPressed = mod.R != 0;
    if (mRightPressed) {
      mPressX = x;
      mPressY = y;
    }
  }

  void OnMouseUp(float x, float y, const IMouseMod& mod) override
  {
    (void)x;
    (void)y;
    (void)mod;
    if (!mRightPressed)
      return;
    mRightPressed = false;
    OpenMenu(mPressX, mPressY);
  }

  /** nothing: the header panel underneath draws the bar, this control only carries the click */
  void Draw(IGraphics& g) override
  {
    (void)g;
  }

private:
  static int ScalePercentInRange(const int percent)
  {
    const int rounded = ((percent + kUiScaleStepPercent / 2) / kUiScaleStepPercent) * kUiScaleStepPercent;
    return std::clamp(rounded, kMinUiScalePercent, kMaxUiScalePercent);
  }

  void BuildMenu()
  {
    mMenu.Clear();
    mMenu.SetRootTitle("DISPLAY SCALE");
    int index = 0;
    for (int percent = kMinUiScalePercent; percent <= kMaxUiScalePercent; percent += kUiScaleStepPercent, ++index) {
      WDL_String item;
      item.SetFormatted(32, "%d%%", percent);
      mMenu.AddItem(item.Get());
      if (percent == mPercent)
        mMenu.CheckItemAlone(index);
    }
    mMenu.SetFunction([this](IPopupMenu* pMenu) {
      if (pMenu == nullptr)
        return;
      const int chosen = pMenu->GetChosenItemIdx();
      if (chosen < 0)
        return;
      const int percent = ScalePercentInRange(kMinUiScalePercent + chosen * kUiScaleStepPercent);
      SetPercent(percent);
      if (mOnPick)
        mOnPick(percent);
    });
  }

  void OpenMenu(const float x, const float y)
  {
    IGraphics* graphics = GetUI();
    if (graphics == nullptr)
      return;
    BuildMenu();
    // Keep the menu inside the interface: the header reaches to its right edge, and a left aligned
    // platform menu opened there would run past the window.
    const float menuWidth = 140.f;
    const float clampedX = std::min(x, mRECT.R - menuWidth);
    graphics->CreatePopupMenu(*this, mMenu, clampedX > mRECT.L ? clampedX : mRECT.L, y);
  }

  IPopupMenu mMenu;
  std::function<void(int)> mOnPick;
  int mPercent = 100;
  bool mRightPressed = false;
  float mPressX = 0.f;
  float mPressY = 0.f;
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
  // 0.5 semitone steps: RVC derives the synthesis length (and therefore the CUDA graph variant) from
  // the formant shift, so a finer resolution only buys graph captures, not audible detail.
  GetParam(kFormant)->InitDouble("Formant", 0.0, -12.0, 12.0, 0.5, "st");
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
    // The editor opens with the stored display scale: GetScaleForScreen is the factor iPlug2 suggests
    // for the current display, the percentage chosen by the user multiplies it (IGraphics draw scale).
    return MakeGraphics(*this, PLUG_WIDTH, PLUG_HEIGHT, PLUG_FPS, TargetDrawScale());
  };

  mLayoutFunc = [&](IGraphics* graphics) {
    // iPlug2 lays the UI out again when its size changes; the controls of this plug-in are static, so
    // a second pass must not attach them twice.
    if (graphics->NControls() > 0)
      return;
    graphics->EnableMouseOver(true);
    // The interface explains itself through tooltips (including the right-click hint of the header),
    // and IGraphicsWin only creates its tooltip window when this is on.
    graphics->EnableTooltips(true);
    graphics->AttachCornerResizer(EUIResizerMode::Scale, false); // drag corner to scale whole UI
    graphics->AttachPanelBackground(kBackground);
    graphics->LoadFont("Roboto-Regular", ROBOTO_FN);
    const IVStyle style = MakeStyle();
    // Everything that restarts the Python worker (path buttons, Block, Crossfade, Context) is drawn in
    // the warning colour: moving it switches ENGINE off.
    const IVStyle restartStyle = MakeRestartStyle();
    /** panel behind the slider cells that restart the worker, a shade redder than the live ones */
    const IColor kWarnPanel = IColor(255, 54, 32, 32);
    const IRECT bounds = graphics->GetBounds();

    // Header. A right click anywhere in this bar opens the display scale menu (80% to 200%, 10% steps);
    // the title itself only carries the tooltip that says so.
    graphics->AttachControl(new IPanelControl(bounds.GetFromTop(86.f), kHeaderColor));
    auto* title = new ITextControl(IRECT(28, 10, 420, 52), "RVC REALTIME",
                                   IText(28.f, IColor(255, 23, 25, 27), "Roboto-Regular", EAlign::Near));
    title->SetTooltip("Right-click the header bar to set the display scale of the interface (80% to 200% in 10% steps).");
    graphics->AttachControl(title);
    graphics->AttachControl(new ITextControl(IRECT(30, 50, 420, 76), "VOICE CONVERSION / CUDA BRIDGE",
                                              IText(12.f, IColor(255, 85, 89, 90), "Roboto-Regular", EAlign::Near)));
    graphics->AttachControl(new RVCStatusControl(IRECT(560, 16, 750, 42), "ENGINE OFF",
                                              IText(14.f, IColor(255, 80, 84, 86), "Roboto-Regular", EAlign::Center)), kCtrlStatus);
    graphics->AttachControl(new ITextControl(IRECT(560, 42, 750, 66), "0 ms / 0 drop",
                                              IText(12.f, IColor(255, 100, 104, 105), "Roboto-Regular", EAlign::Far)), kCtrlPerformance);

    // Attached last of the header controls so it is the one that receives the right click, whatever is
    // underneath it. It draws the current percentage and nothing else.
    graphics->AttachControl(new RVCHeaderScaleControl(bounds.GetFromTop(86.f), mUiScalePercent,
                                                      [this](const int percent) { SetUiScalePercent(percent); }),
                            kCtrlUiScale);

    // Runtime and model paths. RVC ROOT and PYTHON keep their own file dialog; the model folder is
    // chosen with a single button that fills both MODEL and INDEX from that folder, and INDEX has a
    // button of its own for picking one *.index file independently.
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
    const IVStyle buttonStyle = restartStyle.WithLabelText(IText(15.f, kText, "Roboto-Regular", EAlign::Center));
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
      auto* folderButton = new RVCModelFolderControl(IRECT(700.f, 184.f, 750.f, 184.f + rowHeight), "...",
                                                     buttonStyle,
                                                     [this](const bool rescanLast) { ChooseModelDirectory(rescanLast); });
      folderButton->SetTooltip("Choose the model folder in the file dialog (pick any *.pth inside it): the first *.pth and the first *.index of that folder are set below. Right-click re-scans the folder used last time.");
      graphics->AttachControl(folderButton);
    }

    attachPathRow(226.f, "INDEX", kCtrlIndexName, mIndexPath.get_filepart(), true);
    {
      auto* indexButton = new RVCIndexFileControl(IRECT(700.f, 226.f, 750.f, 226.f + rowHeight), "...",
                                                  buttonStyle,
                                                  [this](const bool rescanLast) { ChooseIndexFile(rescanLast); });
      indexButton->SetTooltip("Select the *.index file used for retrieval on its own. Right-click re-scans the index folder used last time and applies the *.index whose base name matches the current model.");
      graphics->AttachControl(indexButton);
    }
    graphics->AttachControl(new ITextControl(IRECT(96, 266, 750, 290), "Select RVC root and Python runtime",
                                              IText(12.f, kAmber, "Roboto-Regular", EAlign::Near)), kCtrlStatusDetail);

    // 3x3 slider grid. restart = true marks the controls that stop the engine when moved.
    struct SliderLayout { int param; const char* label; bool restart; };
    const SliderLayout sliders[] = {
      {kPitch, "PITCH", false}, {kFormant, "FORMANT", false}, {kIndexRate, "INDEX", false},
      {kRmsMix, "RMS MIX", false}, {kThreshold, "GATE", false}, {kDryWet, "MIX", false},
      {kBlockMs, "BLOCK", true}, {kCrossfadeMs, "CROSSFADE", true}, {kExtraMs, "CONTEXT", true}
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
      auto* slider = new RVCSliderControl(cell.GetPadded(-8.f), sliders[i].param,
                                          sliders[i].label,
                                          sliders[i].restart ? restartStyle : style,
                                          true, EDirection::Horizontal);
      if (sliders[i].restart)
        slider->SetTooltip("Red controls restart the Python worker: ENGINE switches off automatically, switch it back on to apply the new latency.");
      graphics->AttachControl(slider);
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
                                                 "SYNC OFFSET", style, true, EDirection::Horizontal));
    graphics->AttachControl(new RVCEngineToggleControl(IRECT(600, bottomY, 750, bottomY + bottomHeight), kEngine,
                                                       "ENGINE", style), kCtrlEngineToggle);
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
  // The pipeline is flushed below and every priming counter was just reset by ResizeBuffers, so a
  // fade that was armed for an earlier chain restart has nothing left to hide. Keeping it would keep
  // the wet branch away for seconds after the transport started.
  mWetFadeFrames.store(0, std::memory_order_relaxed);
  mReprimeEpoch = mWorker.reprimeEpoch();
  // OnReset runs while the host is (re)setting up the processing, which is the safe point for a
  // latency report; the engine state decides whether the value is 0 or the chain delay.
  ApplyLatency(true);
  mWorker.requestStreamReset();
}

void RVCRealtime::OnParamChange(const int paramIdx)
{
  if (paramIdx < 0 || paramIdx >= kNumParams)
    return;
  // During a parameter replay (constructor, state load, OnReset) the latency is reported explicitly at
  // a host safe point instead; iPlug2 must not notify a host while the plug-in is being built.
  const auto requestLatency = [&]() { if (!mSyncingParameters) ApplyLatency(); };
  double value = GetParam(paramIdx)->Value();
  if (paramIdx == kDryWet)
    value /= 100.0;
  if (paramIdx != kEngine && paramIdx != kSyncOffset)
    mWorker.setParameter(static_cast<rvc::ParameterId>(paramIdx), static_cast<float>(value));
  if (paramIdx == kFormant || paramIdx == kIndexRate || paramIdx == kF0Method) {
    // These make the worker restart its synthesis chain (new CUDA graph and resampling kernel, faiss
    // index load, another pitch extractor). Fade the converted signal out here - the worker only
    // applies the value once the control settled - so the restart and its slow first block are never
    // heard. Only a change that can actually cause one arms the fade.
    bool restartExpected = false;
    if (paramIdx == kFormant) {
      const int steps = static_cast<int>(std::lround(value / kWetFadeFormantStepSemitones));
      if (steps != mChainFormantSteps.exchange(steps, std::memory_order_relaxed))
        restartExpected = true;
    } else if (paramIdx == kIndexRate) {
      const int nonzero = value > 0.0005 ? 1 : 0;
      if (nonzero != mChainIndexNonZero.exchange(nonzero, std::memory_order_relaxed))
        restartExpected = true;
    } else {
      restartExpected = true;
    }
    if (restartExpected && !mSyncingParameters && GetParam(kEngine)->Bool() && mWorker.isReady()) {
      // Arming needs a change that really happened, on a pipeline that really converts:
      //  * a parameter replay (constructor, OnReset, state recall) sends the values the pipeline is
      //    already running with. Nothing restarts there, so arming at every OnReset held the
      //    converted signal back for the whole fade window - the first three seconds of every take
      //    came out unconverted.
      //  * with the engine off or the model still loading there is no converted signal to hide, and
      //    the fade would expire only after the new pipeline is already up and running.
      const double rate = GetSampleRate() > 0.0 ? GetSampleRate() : 48000.0;
      mWetFadeFrames.store(static_cast<int>(kWetFadeMs * 0.001 * rate), std::memory_order_relaxed);
    }
  }
  if (paramIdx == kEngine) {
    if (value >= 0.5) {
      std::string error;
      if (!ValidateConfiguration(error)) {
        {
          std::lock_guard<std::mutex> lock(mStateMutex);
          mValidationMessage.Set(error.c_str());
        }
        StopEngineForRestart(nullptr);
        requestLatency();
        return;
      }
      {
        std::lock_guard<std::mutex> lock(mStateMutex);
        mValidationMessage.Set("");
      }
      SaveUserConfiguration();
      mActiveBlend = 0.0f;
      mDryWrites = 0;
      mWetFramesSeen = 0;
      mRenderStalls = 0;
      // A fade armed by the parameter replay at start-up must not hold the new pipeline back, and the
      // chain of this engine start is primed by the bridge right away.
      mWetFadeFrames.store(0, std::memory_order_relaxed);
      mReprimeEpoch = mWorker.reprimeEpoch();
      mWorker.setEnabled(true);
      // The chain delay is reported immediately: the through fallback delays the dry signal by the
      // same amount, so the track stays aligned while the model is still loading.
      requestLatency();
    } else {
      mWorker.setEnabled(false);
      requestLatency();
    }
  }
  if (paramIdx == kBlockMs || paramIdx == kCrossfadeMs || paramIdx == kExtraMs) {
    // Latency is only allowed to change while the engine is off: hosts query it once per
    // activation (VST3 has no notification), so a mid-take change would desync the compensation.
    // These controls are drawn in the warning colour because they stop the engine.
    if (!mSyncingParameters && mWorker.isReady() && GetParam(kEngine)->Bool()) {
      StopEngineForRestart("Block / Crossfade / Context changed: enable ENGINE again to apply the new latency.");
    }
    requestLatency();
  }
  if (paramIdx == kSyncOffset) {
    // Pure host-facing trim: no pipeline change. Only the reported latency moves, and that is done on
    // the main thread at a host gap (OnParamChange may arrive on the audio thread), debounced in
    // ApplyLatency.
    requestLatency();
  }
}

void RVCRealtime::ProcessBlock(sample** inputs, sample** outputs, const int nFrames)
{
  const AudioCallbackScope audioScope(mAudioDepth);
  mLastProcessMs.store(static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count()), std::memory_order_relaxed);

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

  // Through output: delay the dry signal by exactly what has been reported to the host, so the
  // compensation cancels out and an idle engine stays sample aligned with the rest of the project -
  // including the moments where a new latency value has not reached the host yet.
  auto through = [&]() {
    mActiveBlend = std::max(0.0f, mActiveBlend - static_cast<float>(nFrames) / 1024.0f);
    if (mDryDelay.size() < 4) {
      passthrough();
      return;
    }
    const int delayLineFrames = std::max(2, static_cast<int>(mDryDelay.size() / 2));
    const int throughDelay = std::clamp(mReportedLatencyFrames.load(std::memory_order_relaxed), 0, delayLineFrames - 1);
    RenderThrough(inputs, outputs, nFrames, throughDelay);
  };

  // The host flags offline processing on VST3 (processMode) and VST2 (process level), but some hosts
  // export without doing so. The detector compares the sample advance with wall clock and ignores the
  // time the plugin itself spends waiting for the worker - but only once a render has been established
  // (see DetectOfflineRender): while the mode is still live, a wait of this plugin is a genuine gap of
  // the audio thread, and hiding it would turn one host hiccup into a latched render mode.
  const bool hostOffline = GetRenderingOffline();
  const bool inferredOffline = DetectOfflineRender(nFrames, hostOffline);
  const bool suspected = mPacing.renderSuspect();
  const bool blockMode = hostOffline || inferredOffline || suspected;
  // Only a flagged or latched render counts as one: a single fast host gap during playback must not
  // claim "RENDER MODE" in the status line, and it must not change how long the callback waits.
  mRenderMode = hostOffline || inferredOffline;

  // The bridge sizes its input backlog watchdog with the block this host really uses: what a single
  // callback leaves in the ring is legitimate and must not be trimmed away (a trim means a pipeline
  // flush, i.e. a hole in the converted branch). Only the live path needs that: a render paces itself
  // to the output prefill and never reaches the limit.
  if (!mRenderMode)
    mWorker.setHostBlockFrames(static_cast<uint32_t>(nFrames));

  // How long the audio callback is allowed to wait for the worker. Only a host that flags offline
  // processing, or a render mode that has really latched, justifies waiting for seconds: a single
  // fast host gap during normal playback must never turn into a stall, because hosts force quit
  // plug-ins whose callback blocks the audio thread.
  const uint32_t pushTimeout = hostOffline ? kRenderPushTimeoutMs
                                           : (inferredOffline ? kInferredPushTimeoutMs : kSuspectPushTimeoutMs);
  const uint32_t popTimeout = hostOffline ? kRenderPopTimeoutMs
                                          : (inferredOffline ? kInferredPopTimeoutMs : kSuspectPopTimeoutMs);
  const uint32_t resetTimeout = hostOffline ? kRenderResetTimeoutMs : kInferredResetTimeoutMs;

  if (nFrames > static_cast<int>(mMonoInput.size())) {
    if (!blockMode || !mWorker.isReady()) {
      // Offline growth of the scratch buffers is only acceptable once the pipeline really runs; while
      // the model loads there is nothing to convert, so the input is passed through unchanged.
      through();
      return;
    }
    ResizeBuffers(nFrames, GetSampleRate()); // offline: allocating here is acceptable
  }

  const bool requested = GetParam(kEngine)->Bool();
  if (!requested) {
    through();
    return;
  }

  bool workerReady = mWorker.isReady();
  if (!workerReady) {
    // The model is still loading (or the bridge is restarting). Blocking here was heard as a frozen,
    // distorted output for the whole load time: the callback stops honouring the device deadline, the
    // host underruns and repeats a partial buffer. Pass the input through instead and switch to the
    // converted signal when the worker reports READY.
    // A render is different: what has been written out dry cannot be redone, so it waits for the
    // model. The bound is shorter when the render was only inferred, and live playback never waits.
    if (mRenderMode) {
      const uint32_t readyTimeout = hostOffline ? kRenderReadyTimeoutMs : kInferredReadyTimeoutMs;
      const auto readyWaitBegin = std::chrono::steady_clock::now();
      workerReady = mWorker.waitUntilReady(readyTimeout);
      mOwnWaitMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - readyWaitBegin).count();
    }
  }
  if (!workerReady) {
    if (mRenderMode)
      ++mRenderStalls;
    through();
    return;
  }

  if (mRenderMode) {
    // OnReset (transport restart, sample rate change, activation) asks for a clean pipeline. A render
    // must not start on audio left over from the live session, so wait for that flush to land. Live
    // playback never waits here: a pending flush only costs one through() block, while blocking the
    // audio thread for the flush retries is what makes hosts drop out.
    const auto resetWaitBegin = std::chrono::steady_clock::now();
    mWorker.waitForStreamReset(resetTimeout);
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
  // A fallback is a frame count the pipeline could not deliver during a real render. A live session
  // that runs dry for one block is covered by the crossfade and must not feed this counter: that is
  // what made the status line read "RENDER MODE (dry fallback xN)" during ordinary playback.
  if (mRenderMode && wetRead != static_cast<std::size_t>(nFrames))
    ++mRenderStalls;
  // The worker restarted its synthesis chain (Formant or Index switched, a block was dropped): the
  // converted audio that comes out now belongs to a timeline that started with the prefill zeros, so
  // the priming check has to run again. Without this the two timelines are mixed on top of each other,
  // which is the noise that followed every Formant move. The crossfade factor runs down from here, so
  // whatever of the old chain is still in the buffers fades out instead of being cut.
  const uint32_t reprimeEpoch = mWorker.reprimeEpoch();
  if (reprimeEpoch != mReprimeEpoch) {
    mReprimeEpoch = reprimeEpoch;
    mWetFramesSeen = 0;
    // The restart the fade was waiting for has happened. From here the priming check keeps the crossfade
    // factor running down, so the converted signal fades out anyway and can come back as soon as the new
    // chain has run through instead of waiting for the fade window to expire.
    mWetFadeFrames.store(0, std::memory_order_relaxed);
  }
  // A starved pop does not start a new timeline: the chain keeps running, and the priming this counter
  // guards has already happened. Zeroing it on every gap made one hiccup cost a fresh prefill of the
  // wet branch, i.e. seconds of unconverted signal. Only a chain restart (the epoch above) or a buffer
  // reset re-primes.
  mWetFramesSeen += static_cast<uint64_t>(wetRead);
  // A freshly started pipeline is primed with prefillFrames of zeros: that is the chain delay the
  // host compensates. Bringing the wet branch in while those zeros are still coming out would open a
  // silent hole every time the engine starts, so the crossfade only begins once they have passed.
  const bool wetPrimed = mWetFramesSeen >= static_cast<uint64_t>(std::max(1u, mWorker.prefillFrames()));
  const bool wetComplete = wetRead == static_cast<size_t>(nFrames);
  if (!wetComplete)
    std::fill(mWetOutput.begin() + static_cast<ptrdiff_t>(wetRead),
              mWetOutput.begin() + nFrames, 0.0f);

  // A parameter change that restarts the chain (Formant, Index) is announced here long before the
  // worker applies it, so the wet branch can fade out quietly instead of being cut when the pipeline is
  // re-primed.
  const int fadeFramesLeft = mWetFadeFrames.load(std::memory_order_relaxed);
  if (fadeFramesLeft > 0)
    mWetFadeFrames.store(std::max(0, fadeFramesLeft - nFrames), std::memory_order_relaxed);

  const float mix = static_cast<float>(GetParam(kDryWet)->Value() / 100.0);
  const float gain = static_cast<float>(std::pow(10.0, GetParam(kOutputGain)->Value() / 20.0));
  const int maxDelay = std::max(2, static_cast<int>(mDryDelay.size() / 2));
  // Align the dry branch with the delay of the pipeline that is actually running, not with the one the
  // configuration would produce: the two differ whenever a change is still waiting for the host, and
  // mixing a dry signal that was delayed by a different amount is a flam/comb artefact.
  const int delay = std::clamp(ChainLatencyFrames(), 0, maxDelay - 1);
  const int readPosition = (mDryWritePosition + maxDelay - delay) % maxDelay;
  const bool dryPrimed = mDryWrites >= static_cast<uint64_t>(delay);
  const float blend = mActiveBlend;

  // A starved pipeline is never mixed in as silence: the wet branch is dropped and the dry signal
  // is taken from the delay line (phase correct) or straight through at the start of a take. While the
  // crossfade factor is still running out, the frames that are there keep being mixed so the branch
  // fades instead of being cut.
  const bool wetActive = useWet && (wetPrimed || blend > 0.0f);
  const float wetWeight = wetActive ? blend * mix : 0.0f;
  const float dryDelayedWeight = wetActive ? blend * (1.0f - mix) + (1.0f - blend) : (dryPrimed ? 1.0f : 0.0f);
  const float rawWeight = 1.0f - wetWeight - dryDelayedWeight;

  // A latency report that has to reach the host while it is rendering moves the plug-in inside the
  // host's timeline. Cover that moment with a short raised cosine notch.
  int dipLeft = mLatencyDipFrames.load(std::memory_order_relaxed);
  const int dipTotal = std::max(1, mLatencyDipTotal.load(std::memory_order_relaxed));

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
    float dip = 1.0f;
    if (dipLeft > 0) {
      const float progress = 1.0f - static_cast<float>(dipLeft) / static_cast<float>(dipTotal);
      const float cosine = std::cos(3.14159265358979323846f * progress);
      dip = cosine * cosine;
      --dipLeft;
    }
    outL[frame] = static_cast<sample>(dip * (rawWeight * dryL + dryDelayedWeight * delayedL + wetWeight * wet));
    if (outR)
      outR[frame] = static_cast<sample>(dip * (rawWeight * dryR + dryDelayedWeight * delayedR + wetWeight * wet));
  }
  if (dipLeft != mLatencyDipFrames.load(std::memory_order_relaxed))
    mLatencyDipFrames.store(std::max(0, dipLeft), std::memory_order_relaxed);
  mDryWritePosition = (mDryWritePosition + nFrames) % maxDelay;
  mDryWrites += static_cast<uint64_t>(nFrames);
  // One target for the crossfade factor instead of separate up/down rules: the wet branch fades out
  // whenever it is not usable (chain restarting, render falling back to dry) and fades back in when it
  // is. Every switch of the two branches is therefore a crossfade, never a step.
  const float targetBlend = (useWet && wetPrimed && fadeFramesLeft <= 0) ? 1.0f : 0.0f;
  if (blend < targetBlend)
    mActiveBlend = std::min(targetBlend, blend + static_cast<float>(nFrames) / 2048.0f);
  else
    mActiveBlend = std::max(targetBlend, blend - static_cast<float>(nFrames) / 1024.0f);

  // Copy to any extra connected outputs beyond stereo.
  for (int channel = 2; channel < nOut; ++channel)
    std::memcpy(outputs[channel], outputs[channel & 1], static_cast<size_t>(nFrames) * sizeof(sample));
}
#endif

bool RVCRealtime::InAudioThread() const noexcept
{
  return mAudioDepth.load(std::memory_order_seq_cst) > 0;
}

int RVCRealtime::ChainLatencyFrames() const
{
  // The chain delay of the pipeline that is really running. While the worker is starting, the value the
  // configuration will produce is the best estimate; using it for a running pipeline as well would let
  // the inference jitter move the dry signal away from the converted one.
  return static_cast<int>(mWorker.isReady() ? mWorker.latencyFrames() : mWorker.plannedLatencyFrames());
}

int RVCRealtime::DesiredLatencyFrames()
{
  // ENGINE off (no model loaded, nothing converted): the host must not compensate anything. Reporting
  // the chain delay while the plug-in only passed audio through shifted the dry signal by ~190 ms,
  // which is what made an idle engine sound broken.
  if (!GetParam(kEngine)->Bool())
    return 0;
  // ENGINE on: the chain delay is reported even while the model is still loading, because the through
  // fallback delays the unconverted signal by exactly what is reported, so the track stays sample
  // aligned in both states.
  const double sampleRate = GetSampleRate() > 0.0 ? GetSampleRate() : 48000.0;
  const int chain = ChainLatencyFrames();
  const int offset = static_cast<int>(std::llround(GetParam(kSyncOffset)->Value() * 0.001 * sampleRate));
  return std::max(0, chain + offset);
}

void RVCRealtime::RequestLatencyApply()
{
  const long long nowMs = static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
  if (mLatencyRequestedMs.load(std::memory_order_relaxed) < 0)
    mLatencyRequestedMs.store(nowMs, std::memory_order_release);
  mLatencyPending.store(true, std::memory_order_release);
}

void RVCRealtime::ApplyLatency(const bool force)
{
  const long long nowMs = static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());

  if (InAudioThread()) {
    // iPlug2 resizes its own bypass compensation delay line in SetLatency() and, on VST2, sends
    // audioMasterIOChanged to the host. Both allocate and re-enter the host: doing them from the
    // audio callback is what made hosts force quit the plug-in when SYNC was moved during playback.
    RequestLatencyApply();
    return;
  }

  if (!force) {
    const bool tooSoon = mLastLatencyApply.time_since_epoch().count() != 0
        && std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - mLastLatencyApply).count() < kLatencyApplyGapMs;
    const bool hostIdle = nowMs - mLastProcessMs.load(std::memory_order_relaxed) >= kHostIdleMs;
    const long long requestedMs = mLatencyRequestedMs.load(std::memory_order_relaxed);
    const bool waitedLongEnough = requestedMs >= 0 && nowMs - requestedMs >= kLatencyMaxWaitMs;
    if (tooSoon || (!hostIdle && !waitedLongEnough)) {
      RequestLatencyApply();                       // retried by OnIdle, at the next host gap
      return;
    }
  }

  const int desired = DesiredLatencyFrames();
  if (desired == mReportedLatencyFrames.load(std::memory_order_relaxed)) {
    mLatencyPending.store(false, std::memory_order_release);
    mLatencyRequestedMs.store(-10000, std::memory_order_release);
    mPendingLatencyFrames = desired;
    return;
  }

  // Only a value that stopped moving is worth telling the host about: a report makes the host
  // re-position the plug-in, so one per step of a dragged slider is one too many.
  if (!force) {
    if (desired != mPendingLatencyFrames) {
      mPendingLatencyFrames = desired;
      mLatencyStableAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(kLatencySettleMs);
    }
    if (std::chrono::steady_clock::now() < mLatencyStableAt) {
      RequestLatencyApply();
      return;
    }
  }
  mPendingLatencyFrames = desired;
  mLastLatencyApply = std::chrono::steady_clock::now();
  mLatencyPending.store(false, std::memory_order_release);
  mLatencyRequestedMs.store(-10000, std::memory_order_release);

  // Chain delay = what the audio really spends inside the plugin (prefill + SOLA overlap + search) of
  // the pipeline that is running. ProcessBlock aligns the dry branch with it, so dry and wet stay
  // coherent no matter what has been reported to the host.
  const int chain = ChainLatencyFrames();

  const bool hostRendering = nowMs - mLastProcessMs.load(std::memory_order_relaxed) < kHostIdleMs;
  mReportedLatencyFrames.store(desired, std::memory_order_relaxed);
  SetLatency(desired);
  // Report enough tail so the host keeps rendering after the last input: the pipeline still holds the
  // prefill plus up to one block of audio, and a render that ends early would lose that.
  const int tail = std::max(desired, chain) + 2 * static_cast<int>(mWorker.blockFrames());
  SetTailSize(tail);
  if (hostRendering && !force) {
    // This one could not wait for a gap: cover the host re-positioning the plug-in with a short notch.
    const double rate = GetSampleRate() > 0.0 ? GetSampleRate() : 48000.0;
    const int dipFrames = std::max(1, static_cast<int>(kLatencyDipMs * 0.001 * rate));
    mLatencyDipTotal.store(dipFrames, std::memory_order_relaxed);
    mLatencyDipFrames.store(dipFrames, std::memory_order_relaxed);
  }
}

void RVCRealtime::StopEngineForRestart(const char* reason)
{
  mWorker.setEnabled(false);
  if (reason != nullptr) {
    std::lock_guard<std::mutex> lock(mStateMutex);
    mValidationMessage.Set(reason);
  }
  if (InAudioThread()) {
    mEngineStopPending.store(true, std::memory_order_release);   // applied by OnIdle
    return;
  }
  mEngineStopPending.store(false, std::memory_order_release);
  if (!GetParam(kEngine)->Bool())
    return;
  // Send the change through the API instead of writing the parameter: iPlug2 then notifies the host and
  // updates every control linked to the parameter, so the ENGINE button really shows off as well.
  SendParameterValueFromAPI(kEngine, 0.0, false);
}

void RVCRealtime::OnIdle()
{
  // Deferred work first: it must also happen when the editor is closed. Both items are only allowed
  // on the main thread, so ProcessBlock / OnParamChange queue them here.
  if (mEngineStopPending.load(std::memory_order_acquire))
    StopEngineForRestart(nullptr);
  if (DesiredLatencyFrames() != mReportedLatencyFrames.load(std::memory_order_relaxed))
    RequestLatencyApply();
  if (mLatencyPending.load(std::memory_order_acquire))
    ApplyLatency();

#if IPLUG_EDITOR
  if (mUiScalePending) {
    mUiScalePending = false;
    ApplyUiScale();
  }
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
  if (auto* statusControl = GetUI()->GetControlWithTag(kCtrlStatus)) {
    auto* badge = statusControl->As<RVCStatusControl>();
    const int workerStatus = mWorker.status();
    badge->SetStr(validationMessage.empty() ? StatusName(workerStatus) : "CONFIG ERROR");
    // Badge colour: red while the engine is off, green once the worker really converts audio, amber
    // while it starts or loads. Configuration errors keep the plain header.
    RVCStatusControl::EBadge badgeState = RVCStatusControl::kBadgeNone;
    if (validationMessage.empty()) {
      if (workerStatus == rvc::kStatusReady)
        badgeState = RVCStatusControl::kBadgeReady;
      else if (workerStatus == rvc::kStatusStarting || workerStatus == rvc::kStatusLoading)
        badgeState = RVCStatusControl::kBadgeLoading;
      else
        badgeState = RVCStatusControl::kBadgeOff;
    }
    badge->SetBadge(badgeState);
  }
  if (auto* detail = GetUI()->GetControlWithTag(kCtrlStatusDetail))
    detail->As<ITextControl>()->SetStr(detailText.c_str());
  const int reportedFrames = mReportedLatencyFrames.load(std::memory_order_relaxed);
  const int desiredFrames = DesiredLatencyFrames();
  if (auto* performance = GetUI()->GetControlWithTag(kCtrlPerformance))
    performance->As<ITextControl>()->SetStrFmt(96, "%.0f ms inf / %.0f drop / lat %.0f ms",
        mWorker.inferMs(), mWorker.droppedFrames(), 1000.0 * reportedFrames / sampleRate);
  if (auto* info = GetUI()->GetControlWithTag(kCtrlLatencyInfo)) {
    char mode[64];
    if (!mRenderMode)
      snprintf(mode, sizeof(mode), "  LIVE MODE");
    else if (mRenderStalls > 0)
      snprintf(mode, sizeof(mode), "RENDER MODE (dry fallback x%d)", mRenderStalls);
    else
      snprintf(mode, sizeof(mode), "RENDER MODE");
    char pending[64];
    // A latency change is only sent to the host at a safe point; say so instead of looking stuck.
    if (desiredFrames != reportedFrames)
      snprintf(pending, sizeof(pending), "   |   want %.0f ms", 1000.0 * desiredFrames / sampleRate);
    else
      pending[0] = '\0';
    info->As<ITextControl>()->SetStrFmt(256,
        "reported %.0f ms = chain %.0f ms + offset %+.0f ms   |   block %5.0f ms   |   queue in %5d / out %5d   |   %s%s",
        1000.0 * reportedFrames / sampleRate,
        1000.0 * ChainLatencyFrames() / sampleRate,
        GetParam(kSyncOffset)->Value(),
        static_cast<double>(mWorker.blockMs()),
        static_cast<int>(mWorker.pendingInputFrames()),
        static_cast<int>(mWorker.pendingOutputFrames()),
        mode, pending);
  }
#endif
}

void RVCRealtime::OnUIOpen()
{
  Plugin::OnUIOpen(); // pushes current param values to the UI controls
  UpdateFileLabels();
  ApplyUiScale();     // the freshly created editor opens with the stored display scale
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

bool RVCRealtime::DetectOfflineRender(const int nFrames, const bool hostOffline)
{
  // Some hosts export or freeze without setting the offline process level. Detect the sustained
  // advance of more samples than wall clock passes. Time the plugin spent waiting for the worker is
  // subtracted, otherwise a blocking render would measure as realtime and the mode would flip back
  // and forth (which used to drop the converted signal from the export).
  //
  // That subtraction is only allowed once a render has been established (flagged by the host or
  // already latched). While the mode is still live it hides the audio thread's own stall: a single
  // host hiccup that makes this plug-in wait then looks like a host that advances faster than wall
  // clock, latches the render mode and keeps it latched with a run of blocking callbacks - which is
  // how one dropout used to turn into a long stretch of dry fallbacks during playback.
  const auto now = std::chrono::steady_clock::now();
  double elapsedMs = -1.0;
  if (mLastProcessTime.time_since_epoch().count() != 0)
    elapsedMs = std::chrono::duration<double, std::milli>(now - mLastProcessTime).count();
  mLastProcessTime = now;

  const bool renderEstablished = hostOffline || mPacing.offline();
  const double ownWaitMs = renderEstablished ? mOwnWaitMs : 0.0;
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
  mWetFramesSeen = 0;
  mActiveBlend = 0.0f;
  // The bridge needs the host block to size its input backlog watchdog: the ring legitimately holds
  // what one callback can hand over, and trimming that would flush the pipeline over and over. Only
  // the live block size matters here, so the offline scratch growth is clamped away.
  mWorker.setHostBlockFrames(static_cast<uint32_t>(std::clamp(blockSize, 1, 16384)));
}

/** Writes the input back out delayed by delayFrames. The delay line is the one the wet path uses, so
    the through signal keeps advancing in step with the engine and the switch between both stays
    click free. */
void RVCRealtime::RenderThrough(sample** inputs, sample** outputs, const int nFrames, const int delayFrames)
{
  const int nIn = NInChansConnected();
  const int nOut = NOutChansConnected();
  if (nIn <= 0 || nOut <= 0 || mDryDelay.size() < 4)
    return;

  const int maxDelay = std::max(2, static_cast<int>(mDryDelay.size() / 2));
  const int delay = std::clamp(delayFrames, 0, maxDelay - 1);
  const bool primed = mDryWrites >= static_cast<uint64_t>(delay);
  const sample* inL = inputs[0];
  const sample* inR = inputs[nIn > 1 ? 1 : 0];

  for (int frame = 0; frame < nFrames; ++frame) {
    const int write = (mDryWritePosition + frame) % maxDelay;
    const int read = (mDryWritePosition + frame + maxDelay - delay) % maxDelay;
    const float dryL = static_cast<float>(inL[frame]);
    const float dryR = static_cast<float>(inR[frame]);
    mDryDelay[static_cast<size_t>(write) * 2] = dryL;
    mDryDelay[static_cast<size_t>(write) * 2 + 1] = dryR;
    outputs[0][frame] = static_cast<sample>(primed ? mDryDelay[static_cast<size_t>(read) * 2] : dryL);
    if (nOut > 1)
      outputs[1][frame] = static_cast<sample>(primed ? mDryDelay[static_cast<size_t>(read) * 2 + 1] : dryR);
  }
  for (int channel = 2; channel < nOut; ++channel)
    std::memcpy(outputs[channel], outputs[channel & 1], static_cast<size_t>(nFrames) * sizeof(sample));

  mDryWritePosition = (mDryWritePosition + nFrames) % maxDelay;
  mDryWrites += static_cast<uint64_t>(nFrames);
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

void RVCRealtime::ChooseIndexFile(const bool rescanLastDirectory)
{
  std::string directory, indexDirectory;
  {
    std::lock_guard<std::mutex> lock(mStateMutex);
    directory = mIndexBrowseDirectory.GetLength() > 0 ? mIndexBrowseDirectory.Get()
              : (mModelBrowseDirectory.GetLength() > 0 ? mModelBrowseDirectory.Get() : mRvcRoot.Get());
    indexDirectory = ParentDirectory(mIndexPath.Get());
  }

  if (rescanLastDirectory) {
    // right click: re-scan the index folder that was used last time, no dialog
    if (directory.empty())
      directory = indexDirectory;
    if (!directory.empty())
      ApplyIndexDirectory(directory);
    else
      SetStatusNote("Index folder: none selected.");
    return;
  }

  IGraphics* graphics = GetUI();
  if (graphics == nullptr)
    return;

  // The same file dialog the "..." buttons use. It starts in the folder that was used last time and
  // only offers *.index files, so an index can be chosen file by file.
  WDL_String fileName, path(directory.empty() ? indexDirectory.c_str() : directory.c_str());
  if (path.GetLength() == 0)
    path.Set(mRvcRoot.Get());
  graphics->PromptForFile(fileName, path, EFileAction::Open, "index",
                          [this](const WDL_String& selected, const WDL_String& selectedDirectory) {
    if (selected.GetLength() == 0)
      return;
    if (selectedDirectory.GetLength() > 0) {
      std::lock_guard<std::mutex> lock(mStateMutex);
      mIndexBrowseDirectory.Set(selectedDirectory.Get());
    }
    SetIndexPath(selected.Get());
    SaveUserConfiguration();
    WDL_String note;
    note.SetFormatted(240, "index set to %s", FileNameOf(selected.Get()).c_str());
    SetStatusNote(note.Get());
  });
}

void RVCRealtime::ApplyIndexDirectory(const std::string& directory)
{
  const std::string folder = TrimTrailingSeparators(directory);
  if (folder.empty()) {
    SetStatusNote("Index folder: none selected.");
    return;
  }

  {
    std::lock_guard<std::mutex> lock(mStateMutex);
    mIndexBrowseDirectory.Set(folder.c_str());
  }

  // *.index of that folder (alphabetical). RVC sometimes keeps the index in a sub folder
  // (assets/index/<name>), so a nested search is used when the folder itself has none.
  mIndexFiles = rvc::ScanDirectoryForExtension(folder, L"index");
  if (mIndexFiles.empty())
    mIndexFiles = rvc::ScanDirectoryTreeForExtension(folder, L"index");
  SaveUserConfiguration();

  if (mIndexFiles.empty()) {
    SetStatusNote("No *.index found in " + folder);
    return;
  }

  // A folder usually holds one index per model: prefer the one named like the selected model.
  std::string modelBaseName;
  {
    std::lock_guard<std::mutex> lock(mStateMutex);
    modelBaseName = rvc::StripExtension(FileNameOf(mModelPath.Get()));
  }
  std::size_t pick = 0;
  if (!modelBaseName.empty()) {
    for (std::size_t i = 0; i < mIndexFiles.size(); ++i) {
      if (NamesMatch(rvc::StripExtension(FileNameOf(mIndexFiles[i])), modelBaseName)) {
        pick = i;
        break;
      }
    }
  }

  SetIndexPath(mIndexFiles[pick].c_str());
  WDL_String note;
  note.SetFormatted(240, "folder has %d index(es): %s selected",
                    static_cast<int>(mIndexFiles.size()), FileNameOf(mIndexFiles[pick]).c_str());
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
  StopEngineForRestart(nullptr);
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
  StopEngineForRestart(nullptr);
  UpdateFileLabels();
}

void RVCRealtime::SetModelPath(const char* path)
{
  {
    std::lock_guard<std::mutex> lock(mStateMutex);
    mModelPath.Set(path);
  }
  mWorker.setPath(rvc::kStateModelPath, path);
  StopEngineForRestart(nullptr);
  UpdateFileLabels();
}

void RVCRealtime::SetIndexPath(const char* path)
{
  {
    std::lock_guard<std::mutex> lock(mStateMutex);
    mIndexPath.Set(path);
  }
  mWorker.setPath(rvc::kStateIndexPath, path);
  StopEngineForRestart(nullptr);
  UpdateFileLabels();
}

void RVCRealtime::SetStatusNote(const std::string& note)
{
  std::lock_guard<std::mutex> lock(mStateMutex);
  mStatusNote.Set(note.c_str());
}

void RVCRealtime::SetUiScalePercent(const int percent)
{
  const int rounded = ((percent + 5) / 10) * 10;
  const int clamped = std::clamp(rounded, 80, 200);
  if (clamped == mUiScalePercent)
    return;
  mUiScalePercent = clamped;
  SaveUserConfiguration();
  SetStatusNote("display scale " + std::to_string(clamped) + "%");

#if IPLUG_EDITOR
  if (GetUI() != nullptr) {
    if (auto* header = GetUI()->GetControlWithTag(kCtrlUiScale))
      header->As<RVCHeaderScaleControl>()->SetPercent(mUiScalePercent);
    // The choice arrives from inside a popup menu callback: resizing the graphics there would re-enter
    // the layout while the menu is still alive, so OnIdle performs it.
    mUiScalePending = true;
  }
#endif
}

float RVCRealtime::TargetDrawScale() const
{
#if IPLUG_EDITOR
  const float screenScale = GetScaleForScreen(PLUG_WIDTH, PLUG_HEIGHT);
  const float factor = screenScale > 0.f ? screenScale : 1.f;
#else
  const float factor = 1.f;
#endif
  return factor * (static_cast<float>(mUiScalePercent) / 100.f);
}

void RVCRealtime::ApplyUiScale()
{
#if IPLUG_EDITOR
  IGraphics* graphics = GetUI();
  if (graphics == nullptr)
    return;
  // The display scale lives in the IGraphics draw scale: Resize(logical width, logical height, scale)
  // is the call the corner resizer performs in EUIResizerMode::Scale, and it changes the size of the
  // editor window. iPlug2's screen scale (its DPI value) does not - setting it leaves the window the
  // same size, which is why choosing a percentage appeared to do nothing.
  const float target = TargetDrawScale();
  if (target < 0.25f || target > 8.f)
    return;
  mUiScaleTarget = target;
  graphics->Resize(PLUG_WIDTH, PLUG_HEIGHT, target);
#endif
}

void RVCRealtime::OnParentWindowResize(const int width, const int height)
{
#if IPLUG_EDITOR
  IGraphics* graphics = GetUI();
  if (graphics == nullptr)
    return;
  if (mUiScaleTarget > 0.f) {
    // The layout of this plug-in is fixed and the display scale of the title menu is its only size
    // control. iPlug2 answers a host driven resize with a draw scale of 1 and the logical size of the
    // host, which would undo that scale, so the stored scale is asserted instead. IGraphics drops a
    // Resize request that changes nothing, therefore the host echo of the new size ends the exchange.
    (void)width;
    (void)height;
    graphics->Resize(PLUG_WIDTH, PLUG_HEIGHT, mUiScaleTarget);
    return;
  }
  Plugin::OnParentWindowResize(width, height);
#endif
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
  const std::string uiScale = ReadSetting(L"UiScale");
  if (!root.empty()) mRvcRoot.Set(root.c_str());
  if (!python.empty()) mPythonPath.Set(python.c_str());
  if (!model.empty()) mModelPath.Set(model.c_str());
  if (!index.empty()) mIndexPath.Set(index.c_str());
  if (!modelDir.empty()) mModelBrowseDirectory.Set(modelDir.c_str());
  if (!indexDir.empty()) mIndexBrowseDirectory.Set(indexDir.c_str());
  if (!uiScale.empty()) {
    const int percent = std::atoi(uiScale.c_str());
    if (percent >= 80 && percent <= 200)
      mUiScalePercent = ((percent + 5) / 10) * 10;
  }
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
  WDL_String scale;
  scale.SetFormatted(16, "%d", mUiScalePercent);
  WriteSetting(settingsPath, L"UiScale", scale.Get());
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
