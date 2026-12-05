/*
 ==============================================================================

 This file is part of the mcfx (Multichannel Effects) plug-in suite.
 Copyright (c) 2013/2014 - Matthias Kronlachner
 www.matthiaskronlachner.com

 Permission is granted to use this software under the terms of:
 the GPL v2 (or any later version)

 Details of these licenses can be found at: www.gnu.org/licenses

 mcfx is distributed in the hope that it will be useful, but WITHOUT ANY
 WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR
 A PARTICULAR PURPOSE.  See the GNU General Public License for more details.

 ==============================================================================
 */

#include "ScopeCapture.h"

void ScopeCapture::prepare (double sampleRate, int numChannels)
{
    const int nCh = jmax (1, numChannels);
    if (sampleRate <= 0.0 || (sampleRate == sampleRate_ && nCh == numChannels_ && isReady()))
        return;

    ready_.store (false, std::memory_order_release);   // audio thread stops writing

    // About a second of history: the longest window is one second, and the
    // trigger search only runs on windows short enough to leave room for it.
    // Capped so 128 channels at a high rate stay at 64 MB rather than 256 —
    // the longest windows then just get clamped to what fits.
    const int wanted   = nextPowerOfTwo ((int) (sampleRate * 1.1));
    const int budget   = (16 * 1024 * 1024) / nCh;
    const int capacity = jmin (wanted, jmax (nextPowerOfTwo ((int) (sampleRate * 0.25)), budget));

    {
        const juce::SpinLock::ScopedLockType sl (ringLock_);
        ring_.setSize (nCh, capacity, false, true, false);
        ring_.clear();
        written_.store (0, std::memory_order_relaxed);
        writeEnd_.store (0, std::memory_order_relaxed);
        validFrom_.store (0, std::memory_order_relaxed);
    }

    sampleRate_  = sampleRate;
    numChannels_ = nCh;
    capacity_    = capacity;

    ready_.store (true, std::memory_order_release);
}

void ScopeCapture::push (const AudioSampleBuffer& buffer, int numSamples)
{
    if (! active_.load (std::memory_order_relaxed) || frozen_.load (std::memory_order_relaxed)
        || ! ready_.load (std::memory_order_acquire))
    {
        interrupted_ = true;
        return;
    }

    // Only prepare() ever holds this lock, and it throws the ring away.
    const juce::SpinLock::ScopedTryLockType sl (ringLock_);
    if (! sl.isLocked() || ring_.getNumSamples() <= 0)
    {
        interrupted_ = true;
        return;
    }

    const int size = ring_.getNumSamples();
    const int nCh  = jmin (buffer.getNumChannels(), ring_.getNumChannels());
    const int n    = jmin (numSamples, size);
    const int skip = numSamples - n;
    const int64 w  = written_.load (std::memory_order_relaxed);

    // Does this block carry straight on from the last one written? Not after
    // a block that was left out, a restart, a block too long to keep whole,
    // or a pause in the calls far longer than a block (the host stopped
    // processing: whatever comes now is not the continuation). The pause has
    // to be generous, so that a slow offline render still counts as one
    // stream.
    const double nowMs   = Time::getMillisecondCounterHiRes();
    const double blockMs = sampleRate_ > 0.0 ? 1000.0 * (double) numSamples / sampleRate_ : 0.0;
    if (interrupted_ || skip > 0 || nowMs - lastPushMs_ > 500.0 + 4.0 * blockMs
        || restart_.exchange (false, std::memory_order_relaxed))
        validFrom_.store (w, std::memory_order_release);
    interrupted_ = false;
    lastPushMs_  = nowMs;

    // Announce the overwrite before doing it (sequentially consistent, to
    // pair with the reader's check after its copy).
    writeEnd_.store (w + n);

    const int wp    = (int) (w % (int64) size);
    const int first = jmin (n, size - wp);
    const int rest  = n - first;

    for (int ch = 0; ch < nCh; ++ch)
    {
        const float* src = buffer.getReadPointer (ch) + skip;
        ring_.copyFrom (ch, wp, src, first);
        if (rest > 0)
            ring_.copyFrom (ch, 0, src + first, rest);
    }

    written_.store (w + n, std::memory_order_release);
}

int ScopeCapture::getNumValid() const
{
    return (int) jmax ((int64) 0, written_.load (std::memory_order_acquire) - getValidStart());
}

int64 ScopeCapture::read (AudioSampleBuffer& dest, int firstCh, int numCh, int numSamples, int endBack)
{
    return readImpl (dest, firstCh, numCh, numSamples, endBack, false);
}

int64 ScopeCapture::readEndingAt (AudioSampleBuffer& dest, int firstCh, int numCh, int numSamples, int64 lastAbs)
{
    return readImpl (dest, firstCh, numCh, numSamples, lastAbs, true);
}

int64 ScopeCapture::readImpl (AudioSampleBuffer& dest, int firstCh, int numCh, int numSamples,
                              int64 end, bool endIsAbsolute)
{
    numCh      = jmax (1, numCh);
    numSamples = jmax (1, numSamples);
    dest.setSize (numCh, numSamples, false, false, true);
    dest.clear();

    if (! isReady())
        return 0;

    // No lock: the audio thread must never have to skip a block for a read
    // (a skipped block is a splice in the captured signal, which the views
    // would show as a click). Instead the copy is checked afterwards.
    const int   size    = ring_.getNumSamples();
    const int64 written = written_.load (std::memory_order_acquire);
    if (size <= 0)
        return written;

    // dest[k] is the sample with absolute index firstAbs + k. Only the part
    // inside the current unbroken stretch and inside the ring is copied; the
    // rest (too old, from before an interruption, or not written yet) stays
    // zero.
    const int64 lastAbs  = endIsAbsolute ? end : written - 1 - end;
    const int64 firstAbs = lastAbs - (int64) (numSamples - 1);
    const int64 lo = jmax (firstAbs, validFrom_.load (std::memory_order_acquire),
                           written - (int64) size, (int64) 0);
    const int64 hi = jmin (lastAbs, written - 1);          // inclusive
    if (lo > hi)
        return written;

    for (int64 a = lo; a <= hi; )
    {
        const int idx = (int) (a % (int64) size);
        const int run = (int) jmin (hi - a + 1, (int64) (size - idx));
        for (int c = 0; c < numCh; ++c)
        {
            const int src = firstCh + c;
            if (isPositiveAndBelow (src, ring_.getNumChannels()))
                dest.copyFrom (c, (int) (a - firstAbs), ring_, src, idx, run);
        }
        a += run;
    }

    // Whatever the audio thread may have been overwriting while we copied
    // cannot be trusted: silence it, like anything else that is too old.
    // Callers keep their frames clear of the ring's far end, so this only
    // happens after a long GUI stall.
    const int64 atRisk = jmin (hi + 1, writeEnd_.load() - (int64) size);
    if (atRisk > lo)
        for (int c = 0; c < numCh; ++c)
            dest.clear (c, (int) (lo - firstAbs), (int) (atRisk - lo));

    return written;
}
