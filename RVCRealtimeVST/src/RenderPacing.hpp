#pragma once

namespace rvc {

/** Detects that the host advances samples faster than wall clock (offline render / freeze) even when
    it does not flag the process level. Time the plug-in itself spent waiting for the worker must be
    passed in as ownWaitMs: without that correction a blocking render measures as realtime, the mode
    flips back to non blocking, the output ring runs dry and the export loses the converted signal.

    Two independent rules are used, because waiting for a long window would render the head of the
    export dry (the host can push several seconds of audio through in a fraction of a second):
      * fast gap rule  - two callbacks in a row arriving within a millisecond of host time is only
                         possible when the host is not pacing by wall clock. This latches within a
                         couple of blocks.
      * ratio rule     - samples advanced per unit of host wall time averaged over a short window.
    The fast gap count is also exposed as a hint (renderSuspect) so the plug-in can start waiting for
    the model before the mode is fully latched. */
class RenderPacingDetector {
public:
    /** elapsedMs = wall time since the previous process callback, ownWaitMs = part of it spent waiting.
        Pass a negative elapsedMs when there is no previous callback (no information yet). */
    bool update(double elapsedMs, double ownWaitMs, double sampleRate, int nFrames)
    {
        if (elapsedMs < 0.0)
            return mRender;                 // first callback: nothing measurable yet

        const double rate = sampleRate > 0.0 ? sampleRate : 48000.0;
        const double hostMs = elapsedMs > ownWaitMs ? elapsedMs - ownWaitMs : 0.0;
        const double expectedMs = 1000.0 * static_cast<double>(nFrames) / rate;
        mHasSample = true;

        if (hostMs < kFastGapMs)
            ++mFastStreak;
        else
            mFastStreak = 0;
        if (mFastStreak >= kFastStreakToLatch)
            mRender = true;

        // Wall clock paced callbacks (realtime playback) release the mode again.
        if (expectedMs > 0.0 && hostMs >= kLiveGapFactor * expectedMs) {
            if (++mLiveStreak >= kLiveStreakToRelease)
                mRender = false;
        } else {
            mLiveStreak = 0;
        }

        mWallWindowMs += hostMs;
        mSampleWindow += static_cast<double>(nFrames);
        if (mWallWindowMs >= kWindowMs) {
            const double hostSamples = mWallWindowMs * 0.001 * rate;
            if (hostSamples > 0.0) {
                const double ratio = mSampleWindow / hostSamples;
                if (ratio > kOfflineRatio)
                    mRender = true;
                else if (ratio < kLiveRatio)
                    mRender = false;
            }
            mWallWindowMs = 0.0;
            mSampleWindow = 0.0;
        }
        return mRender;
    }

    /** True as soon as the host clearly is not wall clock paced, before the mode latches. */
    bool renderSuspect() const noexcept { return mHasSample && mFastStreak >= kFastStreakToSuspect; }
    bool offline() const noexcept { return mRender; }
    void reset() noexcept
    {
        mWallWindowMs = 0.0;
        mSampleWindow = 0.0;
        mFastStreak = 0;
        mLiveStreak = 0;
        mHasSample = false;
        mRender = false;
    }

private:
    static constexpr double kFastGapMs = 1.0;
    static constexpr int kFastStreakToSuspect = 1;
    static constexpr int kFastStreakToLatch = 2;
    static constexpr double kLiveGapFactor = 0.75;
    static constexpr int kLiveStreakToRelease = 3;
    static constexpr double kWindowMs = 25.0;
    static constexpr double kOfflineRatio = 1.5;
    static constexpr double kLiveRatio = 1.3;

    double mWallWindowMs = 0.0;
    double mSampleWindow = 0.0;
    int mFastStreak = 0;
    int mLiveStreak = 0;
    bool mHasSample = false;
    bool mRender = false;
};

} // namespace rvc