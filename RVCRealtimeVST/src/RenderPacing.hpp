#pragma once

#include <algorithm>

namespace rvc {

/** Detects that the host advances samples faster than wall clock (offline render / freeze) even when
    it does not flag the process level. Time the plug-in itself spent waiting for the worker must be
    passed in as ownWaitMs: without that correction a blocking render measures as realtime, the mode
    flips back to non blocking, the output ring runs dry and the export loses the converted signal.
    The caller is responsible for only passing ownWaitMs once a render has been established - while
    the mode is still live, a wait of the plug-in is a real gap of the audio thread and must read as
    one, otherwise a single hiccup latches the render mode and keeps it latched.

    Two independent rules are used, because waiting for a long window would render the head of the
    export dry (the host can push several seconds of audio through in a fraction of a second):
      * fast gap rule  - the host left the plug-in far less time than the block it just asked for.
                         Compared with the block period, not with an absolute millisecond value: a
                         realtime hiccup delivers one or two callbacks back to back, an export does
                         that for its whole run. The suspicion starts after a few of them, the mode
                         latches only after a run of them.
      * ratio rule     - samples advanced per unit of host wall time averaged over a short window.
    The fast gap streak is also exposed as a hint (renderSuspect) so the plug-in can start pacing
    with the worker before the mode is fully latched. */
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

        const double fastGapMs = expectedMs > 0.0 ? std::min(kFastGapCeilMs, kFastGapFraction * expectedMs)
                                                  : kFastGapCeilMs;
        if (hostMs < fastGapMs)
            ++mFastStreak;
        else
            mFastStreak = 0;
        if (mFastStreak >= kFastStreakToLatch)
            mRender = true;

        // Wall clock paced callbacks (realtime playback) release the mode again, and with it the run
        // of fast gaps that got it latched: a host that keeps to its own block period cannot be
        // printing an export, whatever a device hiccup did on the way. The measurement windows are
        // emptied as well - the samples they hold belong to the phase that just ended, and comparing
        // them against the new one would latch the mode straight back.
        if (expectedMs > 0.0 && hostMs >= kLiveGapFactor * expectedMs) {
            if (++mLiveStreak >= kLiveStreakToRelease) {
                mRender = false;
                mFastStreak = 0;
                mWallWindowMs = 0.0;
                mSampleWindow = 0.0;
                mWindowCallbacks = 0;
            }
        } else {
            mLiveStreak = 0;
        }

        mWallWindowMs += hostMs;
        mSampleWindow += static_cast<double>(nFrames);
        ++mWindowCallbacks;
        if (mWallWindowMs >= kWindowMs) {
            const double hostSamples = mWallWindowMs * 0.001 * rate;
            if (hostSamples > 0.0) {
                const double ratio = mSampleWindow / hostSamples;
                // The ratio alone is not enough: a host that re-syncs its device buffer delivers a few
                // blocks in no time at all and then goes back to the block period, which measures as a
                // sustained fast advance. An export instead puts more than several blocks of audio
                // through in one window, every window, for as long as it runs.
                const double averageBlock = mSampleWindow / static_cast<double>(std::max(1, mWindowCallbacks));
                const double excessBlocks = (mSampleWindow - hostSamples) / averageBlock;
                if (ratio > kOfflineRatio && excessBlocks >= kExcessBlocks)
                    mRender = true;
                else if (ratio < kLiveRatio)
                    mRender = false;
            }
            mWallWindowMs = 0.0;
            mSampleWindow = 0.0;
            mWindowCallbacks = 0;
        }
        return mRender;
    }

    /** True as soon as the host clearly is not wall clock paced, before the mode latches. */
    bool renderSuspect() const noexcept
    {
        return mHasSample && (mRender || mFastStreak >= kFastStreakToSuspect);
    }

    bool offline() const noexcept { return mRender; }
    void reset() noexcept
    {
        mWallWindowMs = 0.0;
        mSampleWindow = 0.0;
        mWindowCallbacks = 0;
        mFastStreak = 0;
        mLiveStreak = 0;
        mHasSample = false;
        mRender = false;
    }

private:
    /** an export leaves the plug-in no measurable time at all; a realtime hiccup leaves a fraction of
        the block period, so the gap has to stay well under that to count */
    static constexpr double kFastGapCeilMs = 3.0;
    static constexpr double kFastGapFraction = 0.25;
    static constexpr int kFastStreakToSuspect = 3;
    static constexpr int kFastStreakToLatch = 6;
    static constexpr double kLiveGapFactor = 0.6;
    static constexpr int kLiveStreakToRelease = 2;
    static constexpr double kWindowMs = 25.0;
    static constexpr double kOfflineRatio = 1.5;
    static constexpr double kLiveRatio = 1.3;
    /** blocks of audio the window must hold more than wall clock allows before the ratio counts as a
        render: a device resync delivers a couple of blocks at once, an export keeps that up */
    static constexpr double kExcessBlocks = 8.0;

    double mWallWindowMs = 0.0;
    double mSampleWindow = 0.0;
    int mWindowCallbacks = 0;
    int mFastStreak = 0;
    int mLiveStreak = 0;
    bool mHasSample = false;
    bool mRender = false;
};

} // namespace rvc
