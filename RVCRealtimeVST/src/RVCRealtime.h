#pragma once

#include "IPlug_include_in_plug_hdr.h"

#include "RvcParameters.hpp"
#include "RenderPacing.hpp"
#include "WorkerClient.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <vector>

const int kNumPresets = 1;

enum EParams {
  kEngine = 0,
  kPitch,
  kFormant,
  kIndexRate,
  kRmsMix,
  kThreshold,
  kBlockMs,
  kCrossfadeMs,
  kExtraMs,
  kF0Method,
  kDryWet,
  kOutputGain,
  kSyncOffset,
  kNumParams
};

enum EControlTags {
  kCtrlStatus = 100,
  kCtrlPerformance,
  kCtrlStatusDetail,
  kCtrlRvcRoot,
  kCtrlPythonPath,
  kCtrlModelName,
  kCtrlIndexName,
  kCtrlLatencyInfo,
  kCtrlEngineToggle,
  kCtrlUiScale
};

using namespace iplug;
using namespace igraphics;

class RVCRealtime final : public Plugin {
public:
  RVCRealtime(const InstanceInfo& info);

#if IPLUG_DSP
  void ProcessBlock(sample** inputs, sample** outputs, int nFrames) override;
  void OnReset() override;
  void OnParamChange(int paramIdx) override;
#endif

  void OnIdle() override;
  void OnUIOpen() override;
  /** Called when the host resizes the editor. iPlug2 answers it by forcing the draw scale back to 1,
      which would undo the display scale this plug-in stores in the draw scale (the layout is fixed);
      the current scale is preserved instead. */
  void OnParentWindowResize(int width, int height) override;
  bool SerializeState(IByteChunk& chunk) const override;
  int UnserializeState(const IByteChunk& chunk, int startPos) override;

private:
  void SyncParametersToWorker();
  /** Reports the latency to the host. Never call it from the audio thread: iPlug2 resizes its own
      compensation delay line and (on VST2) sends audioMasterIOChanged, neither of which is realtime
      safe. @param force apply even when the debounce window has not elapsed (used by OnReset) */
  void ApplyLatency(bool force = false);
  /** Latency the host has to compensate: 0 while the plug-in is not converting audio (ENGINE off),
      chain delay plus manual sync offset once the engine is requested. */
  int DesiredLatencyFrames();
  /** Chain delay of the pipeline that is really running (the planned value while the worker is still
      starting). The dry branch is aligned to this, so it never moves with the inference jitter. */
  int ChainLatencyFrames() const;
  /** Queues a latency report for OnIdle; call instead of ApplyLatency when the current context is not
      allowed to touch the host (audio thread, host rendering). */
  void RequestLatencyApply();
  /** true while the audio callback of this plug-in is running; iPlug2 may call OnParamChange there */
  bool InAudioThread() const noexcept;
  /** Switches the ENGINE parameter off because the running worker cannot keep the new configuration.
      Defers to OnIdle when called from the audio thread. @param reason status line, may be nullptr */
  void StopEngineForRestart(const char* reason);
  /** Writes the input delayed by @param delayFrames so the host compensation cancels out while the
      plug-in passes audio through unconverted. */
  void RenderThrough(sample** inputs, sample** outputs, int nFrames, int delayFrames);
  /** @param hostOffline the host's own offline flag, forwarded to the pacing detector so it knows
      whether a wait of this plug-in may be excluded from the measurement */
  bool DetectOfflineRender(int nFrames, bool hostOffline);
  void ResizeBuffers(int blockSize, double sampleRate);
  void ChooseRvcRoot(IGraphics* graphics);
  void ChoosePython(IGraphics* graphics);
  /** One button for both paths: pick the model folder in the file dialog and set the first *.pth and
      the first *.index found in it. @param rescanLastDirectory skip the dialog and re-apply the folder
      that was used last time */
  void ChooseModelDirectory(bool rescanLastDirectory);
  /** Scan a folder and apply its first *.pth / *.index to MODEL and INDEX. */
  void ApplyModelDirectory(const std::string& directory);
  /** INDEX row button: left click opens the file dialog filtered on *.index so the index can be
      chosen on its own, right click re-scans the index folder used last time and applies the
      *.index matching the current model. @param rescanLastDirectory skip the dialog */
  void ChooseIndexFile(bool rescanLastDirectory);
  /** Scan a folder for *.index files and apply the one matching the current model to INDEX. */
  void ApplyIndexDirectory(const std::string& directory);
  void SetStatusNote(const std::string& note);
  /** Applies a UI display scale (80 % to 200 %, 10 % steps). Stored in settings.ini, used whenever the
      editor is created and applied to a running editor by ApplyUiScale. */
  void SetUiScalePercent(int percent);
  /** Rescales the open editor with the stored percentage (called from OnUIOpen and OnIdle). */
  void ApplyUiScale();
  /** @return the draw scale that matches mUiScalePercent, relative to the scale iPlug2 suggests for
      the current display. */
  float TargetDrawScale() const;
  int UiScalePercent() const { return mUiScalePercent; }
  void SetRvcRoot(const char* path);
  void SetPythonPath(const char* path);
  void SetModelPath(const char* path);
  void SetIndexPath(const char* path);
  void UpdateFileLabels();
  bool ValidateConfiguration(std::string& error) const;
  void LoadUserConfiguration();
  void SaveUserConfiguration() const;

  rvc::WorkerClient mWorker;
  std::vector<float> mMonoInput;
  std::vector<float> mWetOutput;
  std::vector<float> mDryDelay;
  int mDryWritePosition = 0;
  /** frames written into mDryDelay since the last buffer/engine reset */
  uint64_t mDryWrites = 0;
  /** frames taken from the worker output since the pipeline was last primed. The ring starts with
      prefillFrames zeros (the chain delay), and those must not be mixed in instead of the dry signal */
  uint64_t mWetFramesSeen = 0;
  /** chain restart reported by the worker bridge (Formant, Index, dropped audio). The priming counter
      above is reset when it moves, otherwise the old and the new timeline are mixed on top of each
      other, which is the noise a Formant move used to make. Audio thread only. */
  uint32_t mReprimeEpoch = 0;
  /** frames left of the fade out of the converted signal: started as soon as a control that restarts
      the chain moves, so the restart itself is never heard */
  std::atomic<int> mWetFadeFrames {0};
  /** last Formant (in worker steps) and last Index zero/non zero the plug-in sent, used to recognise a
      change that can restart the chain at all */
  std::atomic<int> mChainFormantSteps {0};
  std::atomic<int> mChainIndexNonZero {0};
  /** notch (frames remaining / total) that covers a latency report the host receives while rendering */
  std::atomic<int> mLatencyDipFrames {0};
  std::atomic<int> mLatencyDipTotal {0};
  float mActiveBlend = 0.0f;

  /** wall clock vs sample advance heuristic, used when the host does not flag offline processing */
  std::chrono::steady_clock::time_point mLastProcessTime {};
  rvc::RenderPacingDetector mPacing;
  /** time the plugin itself spent waiting for the worker, excluded from the heuristic */
  double mOwnWaitMs = 0.0;
  bool mRenderMode = false;
  /** latency frames currently reported to the host: chain delay plus manual sync offset while the
      engine delivers converted audio, 0 when it passes audio through. Read by the audio thread for
      the through path, written on the main thread only. */
  std::atomic<int> mReportedLatencyFrames {0};
  /** depth of the audio callback of this plugin; iPlug2 can call OnParamChange on the audio thread,
      where neither SetLatency() nor a UI update is allowed */
  std::atomic<int> mAudioDepth {0};
  /** steady clock milliseconds of the most recent ProcessBlock (host activity detection) */
  std::atomic<long long> mLastProcessMs {-10000};
  /** work that must land on the main thread: a latency report and an automatic ENGINE off */
  std::atomic<bool> mLatencyPending {false};
  std::atomic<long long> mLatencyRequestedMs {-10000};
  std::atomic<bool> mEngineStopPending {false};
  /** when the last SetLatency() was sent; hosts tolerate one change, not a slider sweep */
  std::chrono::steady_clock::time_point mLastLatencyApply {};
  /** a latency value is only reported after it has stopped moving for kLatencySettleMs */
  int mPendingLatencyFrames = -1;
  std::chrono::steady_clock::time_point mLatencyStableAt {};
  /** editor only: display scale in percent (80-200) and the draw scale that was requested from
      IGraphics. A host may answer a resize with OnParentWindowResize, which then re-asserts it. */
  int mUiScalePercent = 100;
  float mUiScaleTarget = 0.f;
  bool mUiScalePending = false;
  /** how often a render had to fall back to the dry signal */
  int mRenderStalls = 0;
  /** set while OnParamChange is replayed for every parameter, so a resync cannot stop the engine */
  bool mSyncingParameters = false;

  mutable std::mutex mStateMutex;
  WDL_String mModelPath {RVC_DEFAULT_MODEL};
  WDL_String mIndexPath {RVC_DEFAULT_INDEX};
  WDL_String mRvcRoot {RVC_DEFAULT_ROOT};
  WDL_String mPythonPath {RVC_DEFAULT_PYTHON};
  WDL_String mModelBrowseDirectory;
  WDL_String mIndexBrowseDirectory;
  WDL_String mValidationMessage;
  /** informational line for the status area (folder scans etc.), never blocks the engine */
  WDL_String mStatusNote;
  /** editor only: files found by the folder scans, full paths */
  std::vector<std::string> mModelFiles;
  std::vector<std::string> mIndexFiles;

  RVCRealtime(const RVCRealtime&) = delete;
  RVCRealtime& operator=(const RVCRealtime&) = delete;
};
