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
  kCtrlLatencyInfo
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
  bool SerializeState(IByteChunk& chunk) const override;
  int UnserializeState(const IByteChunk& chunk, int startPos) override;

private:
  void SyncParametersToWorker();
  void ApplyLatency();
  bool DetectOfflineRender(int nFrames);
  void ResizeBuffers(int blockSize, double sampleRate);
  void ChooseRvcRoot(IGraphics* graphics);
  void ChoosePython(IGraphics* graphics);
  /** One button for both paths: pick the model folder in the file dialog and set the first *.pth and
      the first *.index found in it. @param rescanLastDirectory skip the dialog and re-apply the folder
      that was used last time */
  void ChooseModelDirectory(bool rescanLastDirectory);
  /** Scan a folder and apply its first *.pth / *.index to MODEL and INDEX. */
  void ApplyModelDirectory(const std::string& directory);
  void SetStatusNote(const std::string& note);
  void SetRvcRoot(const char* path);
  void SetPythonPath(const char* path);
  void SetModelPath(const char* path);
  void SetIndexPath(const char* path);
  void UpdateFileLabels();
  void StopEngineForPathChange();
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
  std::atomic<int> mTargetDelayFrames {9120};
  float mActiveBlend = 0.0f;

  /** wall clock vs sample advance heuristic, used when the host does not flag offline processing */
  std::chrono::steady_clock::time_point mLastProcessTime {};
  rvc::RenderPacingDetector mPacing;
  /** time the plugin itself spent waiting for the worker, excluded from the heuristic */
  double mOwnWaitMs = 0.0;
  bool mRenderMode = false;
  /** latency frames currently reported to the host (chain delay + manual sync offset) */
  int mReportedLatencyFrames = 9120;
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
