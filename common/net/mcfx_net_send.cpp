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

#include "mcfx_net_send.h"
#include "mcfx_net_socket.h"
#include "mcfx_net_rt.h"

#include <chrono>
#include <random>
#include <cstring>

namespace mcfx { namespace net {

// Re-INVITE every 1 s while a target is Pending. Drop to Timeout after 5 s
// without an ACK. After Rejected/Timeout, leave the entry in the list for
// 5 s so the UI can render the failure, then sweep.
constexpr int    kInviteRetryMs       = 1000;
constexpr int    kInviteDeadlineMs    = 5000;
// Keep Rejected/Timeout entries visible for 30 s so the user sees
// "[bad password]" / "[no response]" feedback instead of the entry
// vanishing the moment they look at the screen.
constexpr int    kRejectKeepMs        = 30000;
constexpr int    kMaxTargets          = 16;

// Retransmission history depth. Has to cover the deepest jitter buffer a
// receiver can run (500 ms) plus the NACK round trip.
constexpr double kRetxHistorySec      = 0.7;
// Keep recording this long after the last NACK / keep-alive.
constexpr std::uint64_t kRetxIdleUs   = 5'000'000;
constexpr size_t kRetxQueueMax        = 256;
// Resends per SendThread pass, so a large request can't starve live audio
// or flood the link in one burst. The receiver re-asks for what is left.
constexpr int    kRetxBudgetPerPass   = 96;

inline std::uint64_t steadyNowUs() noexcept
{
    return static_cast<std::uint64_t> (
        std::chrono::duration_cast<std::chrono::microseconds> (
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

// ---------------------------------------------------------------------------

class SendStream::SendThread : public juce::Thread
{
public:
    explicit SendThread (SendStream& o) : juce::Thread ("mcfx_send"), owner (o) {}

    void run() override
    {
        setCurrentThreadRealtime (20.0, 3.0, 10.0);

        owner.sendDescriptorToAllActive();
        const auto startWallMs = juce::Time::getMillisecondCounterHiRes();
        auto lastDescTime = startWallMs;
        // Wall-clock pacing: hosts may call the audio thread MUCH faster
        // than realtime (REAPER's anticipative-FX rendering pre-renders
        // tracks ahead so plugins with latency can run at low buffer
        // sizes). Without pacing, our SendThread happily drains the FIFO
        // and ships every sample, flooding the receiver at 2-5x realtime
        // and overrunning its ring. Pace by tracking how many frames
        // SHOULD have been sent by now (wallclock × sampleRate) and only
        // sending up to that. Excess audio backs up in the FIFO and is
        // dropped via audioOverruns when pushAudioBlock can't fit more —
        // exactly the behaviour you want for offline/anticipative
        // rendering: the network stream stays at realtime regardless of
        // how fast the host wants to render.
        uint64_t framesSentTotal = 0;
        bool loggedFastMode = false;
        constexpr int kBacklogBlocks = 3;

        while (! threadShouldExit())
        {
            if (const int ms = owner.testStallMs.exchange (0, std::memory_order_relaxed); ms > 0)
                juce::Thread::sleep (ms);

            // Log fast-mode transitions flagged by the audio thread.
            if (const bool fast = owner.fastModeActive.load (std::memory_order_relaxed);
                fast != loggedFastMode)
            {
                loggedFastMode = fast;
                if (fast)
                    std::cerr << "mcfx_send: host calling pushAudioBlock at "
                              << owner.fastModeRatio.load (std::memory_order_relaxed)
                              << "x realtime — likely anticipative-FX "
                                 "pre-render. Skipping the FIFO push; "
                                 "network audio can't represent future "
                                 "samples. Disable anticipative FX in "
                                 "the host. (occurrence #"
                              << owner.fastModeEntries.load (std::memory_order_relaxed) << ")"
                              << std::endl;
                else
                    std::cerr << "mcfx_send: host returned to realtime "
                                 "pacing — resuming network send."
                              << std::endl;
            }

            const double now = juce::Time::getMillisecondCounterHiRes();
            const double elapsedMs = now - startWallMs;

            // Frames the sender is "allowed" to have sent by this
            // wallclock moment. Allow a small slack of one period so we
            // don't perpetually starve when scheduling adds jitter.
            const uint64_t framesDue = (uint64_t) (elapsedMs * 0.001
                                                  * (double) owner.ringSampleRate)
                                     + (uint64_t) owner.ringBlockSize;

            // Also drain anything beyond kBacklogBlocks: an audio clock a few
            // ppm faster than the wall clock would otherwise fill the FIFO.
            const int blockSamples = owner.ringBlockSize * owner.ringNumChannels;
            while (owner.fifo != nullptr
                   && owner.fifo->getNumReady() >= blockSamples
                   && (framesSentTotal + (uint64_t) owner.ringBlockSize <= framesDue
                       || owner.fifo->getNumReady() > kBacklogBlocks * blockSamples))
            {
                owner.sendPeriodFromFifoToAllActive();
                framesSentTotal += (uint64_t) owner.ringBlockSize;
            }

            // After the live audio: resend what receivers reported missing.
            owner.serviceRetransmits();

            if (now - lastDescTime > 100.0)
            {
                owner.sendDescriptorToAllActive();
                owner.tickInviteRetries();
                lastDescTime = now;
            }

            // Sleep until the next period boundary (or up to 20 ms,
            // whichever comes first). This caps idle CPU while keeping
            // the timing accurate to ~1 ms.
            const double nextDueMs = startWallMs
                + 1000.0 * (double) (framesSentTotal + (uint64_t) owner.ringBlockSize)
                         / (double) owner.ringSampleRate;
            const int waitMs = juce::jlimit (1, 20,
                                             (int) std::ceil (nextDueMs - now));
            owner.wake.wait (waitMs);
        }
    }

    SendStream& owner;
};

// NetThread mirrors the receiver's recv pattern. It exists ONLY to handle
// inbound control packets (INVITE/UNINVITE/INVITE_ACK); the audio data
// path is one-way (us → targets), so all the heavy lifting still happens
// on SendThread. Drain-burst pattern is overkill for the trickle of
// control packets but keeps the code shape uniform with RecvStream and
// is harmless.
class SendStream::NetThread : public juce::Thread
{
public:
    explicit NetThread (SendStream& o) : juce::Thread ("mcfx_send_net"), owner (o) {}

    void run() override
    {
        setCurrentThreadRealtime (20.0, 1.0, 10.0);
        while (! threadShouldExit())
        {
            if (! owner.socketBound || ! owner.socket)
            {
                juce::Thread::sleep (5);
                continue;
            }
            if (! owner.socket->waitUntilReady (true, 50)) continue;

            uint8_t buf[2048];
            juce::String fromHost;
            int fromPort = 0;
            constexpr int kMaxBurst = 32;
            for (int i = 0; i < kMaxBurst; ++i)
            {
                const auto nbytes = owner.socket->read (buf, sizeof (buf), false,
                                                         fromHost, fromPort);
                if (nbytes <= 0) break;
                if (! looksLikeMcfxPacket (buf, (int) nbytes)) continue;

                CommonHeader hdr {};
                std::memcpy (&hdr, buf, sizeof (hdr));

                sockaddr_in from {};
                from.sin_family = AF_INET;
                from.sin_port   = htons (static_cast<uint16_t> (fromPort));
                ::inet_pton (AF_INET, fromHost.toRawUTF8(), &from.sin_addr);

                if (hdr.ptype == PT_INVITE
                    && (int) nbytes >= kInviteTotalBytes)
                {
                    InvitePayload body {};
                    std::memcpy (&body, buf + sizeof (CommonHeader), sizeof (body));
                    owner.handleInvitePacket (from, hdr, body);
                }
                else if (hdr.ptype == PT_UNINVITE
                         && (int) nbytes >= kUninviteTotalBytes)
                {
                    UninvitePayload body {};
                    std::memcpy (&body, buf + sizeof (CommonHeader), sizeof (body));
                    owner.handleUninvitePacket (from, hdr, body);
                }
                else if (hdr.ptype == PT_INVITE_ACK
                         && (int) nbytes >= kInviteAckTotalBytes)
                {
                    InviteAckPayload body {};
                    std::memcpy (&body, buf + sizeof (CommonHeader), sizeof (body));
                    owner.handleInviteAckPacket (from, hdr, body);
                }
                else if (hdr.ptype == PT_NACK
                         && (int) nbytes >= kNackHeaderBytes)
                {
                    owner.handleNackPacket (hdr, buf, (int) nbytes);
                }
                // Anything else (DESC/DATA from a stray sender, garbage):
                // silently drop. We only care about control packets here.
            }
        }
    }

    SendStream& owner;
};

// ---------------------------------------------------------------------------
// Construction / lifecycle
// ---------------------------------------------------------------------------

SendStream::SendStream()
{
    std::random_device rd;
    std::mt19937 gen (rd());
    std::uniform_int_distribution<uint32_t> dist;
    senderUid = dist (gen);
    if (senderUid == 0) senderUid = 1;
}

SendStream::~SendStream()
{
    releaseResources();
}

void SendStream::prepareToPlay (double sampleRate, int blockSize,
                                int numChannels, SampleFormat fmt)
{
    const juce::ScopedLock sl (reconfigLock);

    releaseResources();

    if (blockSize <= 0 || numChannels <= 0) return;

    ringSampleRate  = static_cast<int> (sampleRate);
    ringBlockSize   = blockSize;
    ringNumChannels = numChannels;
    ringFormat      = fmt;
    wireFormat.store (fmt, std::memory_order_release);

    // Headroom for a late SendThread or bunched host blocks; no added
    // latency, SendThread drains above kBacklogBlocks. A full FIFO drops a
    // whole block, which the receiver can't see (the frame count skips
    // it): an audible click. The SendThread does get held up for tens of
    // ms (a sendto() waiting on a send queue the link has stopped
    // draining, a scheduling hiccup), so keep as much as the receiver's
    // robust buffer could absorb as a late burst. 36 ch: ~1.5 MB.
    const int headroomBlocks = (int) std::ceil (0.25 * sampleRate / blockSize) + 1;
    const int capacity = juce::jmax (4, headroomBlocks) * blockSize * numChannels;
    ringBuffer.assign (static_cast<size_t> (capacity), 0.0f);
    fifo = std::make_unique<juce::AbstractFifo> (capacity);

    drainBuffer.assign (static_cast<size_t> (blockSize * numChannels), 0.0f);

    netBuffer.assign (static_cast<size_t> (kDataHeaderBytes
                                           + blockSize * numChannels * sampleSizeBytes (SF_FLOAT32)),
                      0);

    if (! socketBound)
    {
        socket = std::make_unique<juce::DatagramSocket>();
        if (! socket->bindToPort (0))
        {
            DBG ("mcfx_send: socket bindToPort(0) failed");
            socket.reset();
            return;
        }
        socketBound = true;
        listenPort = socket->getBoundPort();

        const auto rawHandle = socket->getRawSocketHandle();
        tuneKernelUdpBuffers (rawHandle, "mcfx_send");
        applyAudioQos (rawHandle, "mcfx_send", qosClass.load (std::memory_order_relaxed));
    }

    retxQueue.clear();
    retxQueue.reserve (kRetxQueueMax);
    retxScratch.clear();
    retxScratch.reserve (kRetxQueueMax);

    // nextSeq and absoluteFrame deliberately survive a re-prepare. The
    // receiver keys this stream by senderUid, which is fixed for the
    // lifetime of the plug-in instance, and drops every DATA packet whose
    // frame range lies behind what it has already written. Rewinding the
    // count to 0 here therefore silenced the stream for good on any host
    // that re-activates the plug-in mid-session (Ableton Live does this
    // routinely), while the steady DATA traffic kept the peer from ever
    // being evicted and rebuilt.
    sentPackets.store (0, std::memory_order_relaxed);
    sentBytes.store (0, std::memory_order_relaxed);
    audioOverruns.store (0, std::memory_order_relaxed);

    // Reset anticipative-render detection state so a fresh prepareToPlay
    // (e.g. user changing channel count) starts from a clean slate. This
    // is what makes channel-change on the sender clear out any sticky
    // fast-mode flag from a previous configuration.
    pushLastSec       = 0.0;
    pushPendingFrames = 0;
    pushFastRunCount  = 0;
    pushSlowRunCount  = 0;
    pushInFastMode    = false;
    pushExitStartSec    = 0.0;
    pushExitFrames      = 0;
    pushExitSlowWindows = 0;
    pushFastSilenceLogged = 0;
    fastModeActive.store (false, std::memory_order_relaxed);

    running.store (true, std::memory_order_release);
    sendThread = std::make_unique<SendThread> (*this);
    sendThread->startThread (juce::Thread::Priority::high);
    netThread = std::make_unique<NetThread> (*this);
    netThread->startThread (juce::Thread::Priority::high);
}

void SendStream::setRingChannels (int numChannels)
{
    if (numChannels <= 0 || numChannels == ringNumChannels) return;
    prepareToPlay (static_cast<double> (ringSampleRate), ringBlockSize,
                   numChannels, wireFormat.load (std::memory_order_acquire));
}

void SendStream::releaseResources()
{
    running.store (false, std::memory_order_release);
    wake.signal();
    if (sendThread) { sendThread->stopThread (400); sendThread.reset(); }
    if (netThread)  { netThread->stopThread  (400); netThread.reset();  }

    if (socketBound)
    {
        socket.reset();
        socketBound = false;
        listenPort = 0;
    }
    fifo.reset();
    ringBuffer.clear();
    drainBuffer.clear();
    netBuffer.clear();

    // Both threads are stopped: nobody else holds the history.
    retxHistory.store (nullptr, std::memory_order_release);
    retxHistoryOwner.reset();
    retxLastNackUs.store (0, std::memory_order_relaxed);
}

void SendStream::setQosClass (QosClass qos) noexcept
{
    qosClass.store (qos, std::memory_order_relaxed);
    const juce::ScopedLock sl (reconfigLock);
    if (socketBound && socket)
        applyAudioQos (socket->getRawSocketHandle(), "mcfx_send", qos);
}

bool SendStream::retxRecordingNow (std::uint64_t nowUs) const noexcept
{
    const auto last = retxLastNackUs.load (std::memory_order_relaxed);
    return last != 0 && nowUs - last < kRetxIdleUs;
}

bool SendStream::isRetransmitActive() const noexcept
{
    return retxHistory.load (std::memory_order_acquire) != nullptr
        && retxRecordingNow (steadyNowUs());
}

// ---------------------------------------------------------------------------
// Audio thread
// ---------------------------------------------------------------------------

bool SendStream::pushAudioBlock (const float* const* channelData,
                                 int numChannels, int numSamples)
{
    const juce::ScopedTryLock sl (reconfigLock);
    if (! sl.isLocked()) return false;

    if (! fifo || numSamples <= 0 || channelData == nullptr) return false;

    const int chans = juce::jmin (numChannels, ringNumChannels);
    if (chans <= 0) return false;

    // Anticipative-render detection. REAPER (and a few other hosts) can
    // call processBlock at multiples of realtime to pre-render plugin
    // output for the buffered playback queue. The SendThread paces UDP
    // emission at WALLCLOCK rate, so any audio pushed past realtime just
    // overflows the FIFO and gets dropped (audioOverruns). Worse, the
    // receiver can't possibly play audio that doesn't exist yet — the
    // pre-rendered output is meaningless across a network. Detect
    // sustained fast calls (~80 ms of consecutive sub-realtime intervals)
    // and short-circuit pushAudioBlock cleanly: no FIFO write, no wake,
    // just return success. Pairs with the receive-side detector so the
    // whole pipeline ignores anticipative-FX rather than fighting it.
    //
    // Calls are judged in chunks of at least one full period, not one by
    // one. Hosts that split a device period into several back-to-back
    // calls (automation breakpoints, sub-block scheduling — seen in Live)
    // make every call after the first look "fast" on its own. Judged per
    // call, those calls reset pushSlowRunCount on every single period, so
    // once anything had tripped fast mode the 16-in-a-row exit could never
    // be reached and the sender stayed silent for the rest of the session.
    //
    // Leaving fast mode is also judged over wall-clock windows of
    // kExitWindowSec. Chunks of one period still fail when a device period
    // spans several full-size host blocks (WASAPI shared mode with small
    // blocks, aggregate / Bluetooth devices): the calls come fast, fast,
    // fast, slow, every fast chunk resets pushSlowRunCount, and the chunk
    // exit is never reached. Over a quarter second that bunching evens out
    // to within a device period of realtime, while a pre-render stays far
    // above it.
    if (ringSampleRate > 0 && ringBlockSize > 0)
    {
        const double nowSec = std::chrono::duration<double> (
            std::chrono::steady_clock::now().time_since_epoch()).count();

        auto leaveFastMode = [this]
        {
            pushInFastMode = false;
            pushFastRunCount    = 0;
            pushSlowRunCount    = 0;
            pushExitStartSec    = 0.0;
            pushExitSlowWindows = 0;
            fastModeActive.store (false, std::memory_order_relaxed);
            pushFastSilenceLogged = 0;
            // logged by SendThread (no stderr on the audio thread)
        };

        if (pushInFastMode)
        {
            constexpr double kExitWindowSec   = 0.25;
            constexpr int    kExitSlowWindows = 2;

            if (pushExitStartSec <= 0.0)
            {
                pushExitStartSec = nowSec;
                pushExitFrames   = 0;
            }
            else if (nowSec - pushExitStartSec >= kExitWindowSec)
            {
                // Frames pushed since the window opened against the time
                // it took; the same 0.8 margin as the chunk test below.
                const double elapsed     = nowSec - pushExitStartSec;
                const double expectedSec = static_cast<double> (pushExitFrames)
                                         / static_cast<double> (ringSampleRate);
                pushExitStartSec = nowSec;
                pushExitFrames   = 0;

                if (elapsed > expectedSec * 0.8)
                {
                    if (++pushExitSlowWindows >= kExitSlowWindows)
                        leaveFastMode();
                }
                else
                {
                    pushExitSlowWindows = 0;
                }
            }
            pushExitFrames += numSamples;
        }
        if (pushLastSec <= 0.0)
        {
            pushLastSec       = nowSec;
            pushPendingFrames = 0;
        }
        else if (pushPendingFrames >= ringBlockSize)
        {
            // pushPendingFrames covers the calls since the last
            // checkpoint, i.e. exactly the audio the host had to produce
            // in the interval that just elapsed.
            const double interval    = nowSec - pushLastSec;
            const double expectedSec = static_cast<double> (pushPendingFrames)
                                     / static_cast<double> (ringSampleRate);
            pushLastSec       = nowSec;
            pushPendingFrames = 0;

            if (interval < expectedSec * 0.5)
            {
                pushFastRunCount++;
                pushSlowRunCount = 0;
                if (pushFastRunCount >= 64 && ! pushInFastMode)
                {
                    pushInFastMode = true;
                    pushExitStartSec    = 0.0;
                    pushExitSlowWindows = 0;
                    fastModeActive.store (true, std::memory_order_relaxed);
                    fastModeEntries.fetch_add (1, std::memory_order_relaxed);
                    pushFastSilenceLogged++;
                    fastModeRatio.store (static_cast<int> (expectedSec
                                                           / juce::jmax (1e-9, interval)),
                                         std::memory_order_relaxed);
                    // logged by SendThread (no stderr on the audio thread)
                }
            }
            else if (interval > expectedSec * 0.8)
            {
                pushSlowRunCount++;
                pushFastRunCount = 0;
                if (pushSlowRunCount >= 16 && pushInFastMode)
                    leaveFastMode();
            }
        }
        pushPendingFrames += numSamples;
    }
    if (pushInFastMode)
        return true;   // Pretend success; nothing to do at multi-realtime.

    const int needed = numSamples * ringNumChannels;

    int start1, size1, start2, size2;
    fifo->prepareToWrite (needed, start1, size1, start2, size2);
    const int actuallyWritable = size1 + size2;
    if (actuallyWritable < needed)
    {
        fifo->finishedWrite (0);
        audioOverruns.fetch_add (1, std::memory_order_relaxed);
        wake.signal();
        return false;
    }

    auto interleaveInto = [&] (int dstStart, int dstFrames)
    {
        float* dst = ringBuffer.data() + dstStart;
        for (int f = 0; f < dstFrames; ++f)
        {
            for (int ch = 0; ch < chans; ++ch)
                dst[f * ringNumChannels + ch] = channelData[ch][f];
            for (int ch = chans; ch < ringNumChannels; ++ch)
                dst[f * ringNumChannels + ch] = 0.0f;
        }
    };

    const int frames1 = size1 / ringNumChannels;
    interleaveInto (start1, frames1);
    if (size2 > 0)
    {
        int dst = start2;
        for (int f = frames1; f < numSamples; ++f)
        {
            for (int ch = 0; ch < chans; ++ch)
                ringBuffer[static_cast<size_t> (dst + (f - frames1) * ringNumChannels + ch)]
                    = channelData[ch][f];
            for (int ch = chans; ch < ringNumChannels; ++ch)
                ringBuffer[static_cast<size_t> (dst + (f - frames1) * ringNumChannels + ch)]
                    = 0.0f;
        }
    }

    fifo->finishedWrite (needed);
    wake.signal();
    return true;
}

// ---------------------------------------------------------------------------
// Target management
// ---------------------------------------------------------------------------

bool SendStream::addTarget (const juce::String& hostIn, int port, std::uint32_t wireUid)
{
    if (hostIn.isEmpty() || port < 1 || port > 65535) return false;

    // A receiver on this same machine is addressed via loopback, whatever
    // address it advertised. See preferLoopbackIfLocal() — the packets were
    // already never leaving the machine; this just stops us depending on a
    // Wi-Fi address that can go stale under us. Applied here as well as at
    // the processor boundary so every caller (Direct IP field, restored
    // session state, auto-reconnect) lands on the same key.
    const juce::String host = preferLoopbackIfLocal (hostIn);

    sockaddr_in addr {};
    if (! resolveIPv4 (host, port, addr)) return false;

    {
        const juce::ScopedLock sl (targetsLock);

        // Match an existing entry: UID first (when caller passed it from
        // the discovered row), host:port as fallback for the Direct IP
        // path. Re-adding an existing target re-arms the INVITE retry,
        // which is useful for nudging a peer that didn't ACK the first
        // round. Reset addedAt + lastInviteAt to NOW on every (re-)add
        // so the retry deadline doesn't fire on a timestamp from a
        // previous connect session.
        const auto nowT = juce::Time::getCurrentTime();
        Target* match = nullptr;
        if (wireUid != 0)
            for (auto& t : targets)
                if (t.receiverUid == wireUid) { match = &t; break; }
        if (! match)
            for (auto& t : targets)
                if (t.host == host && t.port == port) { match = &t; break; }

        if (match != nullptr)
        {
            match->state         = TargetState::Pending;
            match->rejectReason  = IAR_OK;
            match->addedAt       = nowT;
            match->lastInviteAt  = nowT;
            if (wireUid != 0) match->receiverUid = wireUid;
            sendOneInvite (*match);
            return true;
        }

        if ((int) targets.size() >= kMaxTargets)
        {
            DBG ("mcfx_send: target list full (cap " << kMaxTargets << "), refusing add");
            return false;
        }

        Target t;
        t.addr         = addr;
        t.host         = host;
        t.port         = port;
        t.label        = host + ":" + juce::String (port);
        t.state        = TargetState::Pending;
        t.receiverUid  = wireUid;
        t.addedAt      = juce::Time::getCurrentTime();
        t.lastInviteAt = t.addedAt;
        targets.push_back (t);
        sendOneInvite (targets.back());
    }
    wake.signal();
    return true;
}

void SendStream::removeTarget (const juce::String& hostIn, int port)
{
    // Same normalisation as addTarget, so a Disconnect click that carries
    // the Bonjour-advertised LAN address still matches the stored entry.
    const juce::String host = preferLoopbackIfLocal (hostIn);

    Target evicted;
    bool found = false;
    {
        const juce::ScopedLock sl (targetsLock);
        for (auto it = targets.begin(); it != targets.end(); ++it)
        {
            if (it->host == host && it->port == port)
            {
                evicted = *it;
                targets.erase (it);
                found = true;
                break;
            }
        }
    }
    if (found) sendOneUninvite (evicted);
}

void SendStream::clearTargets()
{
    std::vector<Target> evicted;
    {
        const juce::ScopedLock sl (targetsLock);
        evicted.swap (targets);
    }
    for (auto& t : evicted) sendOneUninvite (t);
}

bool SendStream::setSingleTarget (const juce::String& host, int port)
{
    clearTargets();
    if (host.isEmpty() || port <= 0) return true;
    return addTarget (host, port);
}

std::vector<SendStream::Target> SendStream::getTargets() const
{
    const juce::ScopedLock sl (targetsLock);
    return targets;
}

int SendStream::getActiveTargetCount() const noexcept
{
    const juce::ScopedLock sl (targetsLock);
    int n = 0;
    for (auto& t : targets) if (t.state == TargetState::Active) ++n;
    return n;
}

// ---------------------------------------------------------------------------
// Password
// ---------------------------------------------------------------------------

void SendStream::setPassword (const juce::String& pw)
{
    const juce::ScopedLock sl (passwordLock);
    password = pw;
}

juce::String SendStream::getPassword() const
{
    const juce::ScopedLock sl (passwordLock);
    return password;
}

void SendStream::hashPassword (const juce::String& pw, std::uint8_t out[32]) noexcept
{
    if (pw.isEmpty())
    {
        std::memset (out, 0, 32);
        return;
    }
    const auto utf8 = pw.toRawUTF8();
    juce::SHA256 sha (juce::MemoryBlock (utf8, std::strlen (utf8)));
    const auto raw = sha.getRawData();
    jassert (raw.getSize() == 32);
    std::memcpy (out, raw.getData(), 32);
}

bool SendStream::passwordMatches (const std::uint8_t inviterHash[32]) const noexcept
{
    juce::String pw;
    {
        const juce::ScopedLock sl (passwordLock);
        pw = password;
    }
    std::uint8_t mine[32];
    hashPassword (pw, mine);
    return std::memcmp (mine, inviterHash, 32) == 0;
}

// ---------------------------------------------------------------------------
// Send paths
// ---------------------------------------------------------------------------

void SendStream::sendDescriptorTo (const sockaddr_in& addr) noexcept
{
    if (! socket) return;

    uint8_t buf[kDescTotalBytes] {};
    auto* hdr  = reinterpret_cast<CommonHeader*> (buf);
    auto* desc = reinterpret_cast<DescPayload*> (buf + sizeof (CommonHeader));

    std::memcpy (hdr->magic, kMagic, sizeof (kMagic));
    hdr->ptype  = PT_DESC;
    hdr->flags  = HF_RETX_CAPABLE;
    hdr->sfmt   = static_cast<uint8_t> (wireFormat.load (std::memory_order_acquire));
    hdr->nchan  = static_cast<uint8_t> (ringNumChannels);
    hdr->sender = senderUid;
    hdr->seq    = nextSeq.load (std::memory_order_relaxed);

    desc->fsamp     = static_cast<uint32_t> (ringSampleRate);
    desc->period    = static_cast<uint32_t> (ringBlockSize);
    desc->pktsz     = static_cast<uint32_t> (kDefaultMaxPacketBytes);
    desc->steady_us = static_cast<uint64_t> (
        std::chrono::duration_cast<std::chrono::microseconds> (
            std::chrono::steady_clock::now().time_since_epoch()).count());

    const auto rawHandle = socket->getRawSocketHandle();
    auto sent = ::sendto (rawHandle, reinterpret_cast<const char*> (buf),
                          sizeof (buf), 0,
                          reinterpret_cast<const sockaddr*> (&addr),
                          sizeof (addr));
    if (sent > 0)
    {
        sentPackets.fetch_add (1, std::memory_order_relaxed);
        sentBytes.fetch_add (static_cast<uint64_t> (sent), std::memory_order_relaxed);
    }
}

void SendStream::sendDescriptorToAllActive() noexcept
{
    std::vector<sockaddr_in> snap;
    {
        const juce::ScopedLock sl (targetsLock);
        snap.reserve (targets.size());
        for (auto& t : targets)
            if (t.state == TargetState::Active) snap.push_back (t.addr);
    }
    for (auto& a : snap) sendDescriptorTo (a);
}

void SendStream::sendPeriodFromFifoToAllActive() noexcept
{
    if (! socket || fifo == nullptr) return;

    std::vector<sockaddr_in> snap;
    {
        const juce::ScopedLock sl (targetsLock);
        snap.reserve (targets.size());
        for (auto& t : targets)
            if (t.state == TargetState::Active) snap.push_back (t.addr);
    }

    // Drain one period from the FIFO into drainBuffer regardless of
    // target count — even with zero targets we keep up with the audio
    // thread so the FIFO doesn't overrun.
    const int needed = ringBlockSize * ringNumChannels;
    int start1, size1, start2, size2;
    fifo->prepareToRead (needed, start1, size1, start2, size2);
    if (size1 + size2 < needed) { fifo->finishedRead (0); return; }
    std::memcpy (drainBuffer.data(), ringBuffer.data() + start1,
                 static_cast<size_t> (size1) * sizeof (float));
    if (size2 > 0)
        std::memcpy (drainBuffer.data() + size1,
                     ringBuffer.data() + start2,
                     static_cast<size_t> (size2) * sizeof (float));
    fifo->finishedRead (needed);

    if (snap.empty())
    {
        absoluteFrame.fetch_add (static_cast<uint32_t> (ringBlockSize),
                                 std::memory_order_relaxed);
        return;
    }

    const SampleFormat fmt = wireFormat.load (std::memory_order_acquire);
    const int sampSize = sampleSizeBytes (fmt);
    const int framesPerPkt = framesPerPacket (ringNumChannels, fmt);
    if (framesPerPkt <= 0 || sampSize <= 0) return;

    int frameOffset = 0;
    const uint32_t periodStartFrame = absoluteFrame.load (std::memory_order_relaxed);
    const auto rawHandle = socket->getRawSocketHandle();

    // Only record history while a robust-mode receiver is asking for it.
    RetxHistory* const hist = retxRecordingNow (steadyNowUs())
                                ? retxHistory.load (std::memory_order_acquire) : nullptr;

    while (frameOffset < ringBlockSize)
    {
        const int frames = juce::jmin (framesPerPkt, ringBlockSize - frameOffset);
        const bool isLast = (frameOffset + frames >= ringBlockSize);

        auto* hdr = reinterpret_cast<CommonHeader*> (netBuffer.data());
        auto* dat = reinterpret_cast<DataPayload*> (netBuffer.data() + sizeof (CommonHeader));

        std::memcpy (hdr->magic, kMagic, sizeof (kMagic));
        hdr->ptype  = PT_DATA;
        hdr->flags  = static_cast<uint8_t> (HF_RETX_CAPABLE | (isLast ? HF_LAST_OF_PERIOD : 0));
        hdr->sfmt   = static_cast<uint8_t> (fmt);
        hdr->nchan  = static_cast<uint8_t> (ringNumChannels);
        hdr->sender = senderUid;
        hdr->seq    = nextSeq.fetch_add (1, std::memory_order_relaxed);

        // Per-packet sender timestamp. The receiver's per-arrival DLL uses
        // these to filter network jitter out of the rate-loop input on
        // cross-machine streams. Captured here (not at start of period) so
        // multi-packet periods don't all share the same value — each
        // packet's individual sendto-spacing reaches the receiver as
        // signal, and the DLL filters network jitter on top.
        dat->tx_us    = static_cast<std::uint64_t> (
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        dat->count    = periodStartFrame + static_cast<uint32_t> (frameOffset);
        dat->nfram    = static_cast<uint16_t> (frames);
        dat->reserved = 0;

        uint8_t* payload = netBuffer.data() + kDataHeaderBytes;
        const int srcOffset = frameOffset * ringNumChannels;
        const int frameBytes = ringNumChannels * sampSize;
        const int totalSamples = frames * ringNumChannels;
        const float* src = drainBuffer.data() + srcOffset;

        if (fmt == SF_FLOAT32)
        {
            std::memcpy (payload, src,
                         static_cast<size_t> (frames) * static_cast<size_t> (frameBytes));
        }
        else if (fmt == SF_INT16)
        {
            auto* dst = reinterpret_cast<int16_t*> (payload);
            for (int i = 0; i < totalSamples; ++i)
            {
                const float clipped = juce::jlimit (-1.0f, 1.0f, src[i]);
                dst[i] = static_cast<int16_t> (clipped * 32767.0f);
            }
        }
        else if (fmt == SF_INT24)
        {
            uint8_t* dst = payload;
            constexpr float kInt24Max = 8388607.0f;
            for (int i = 0; i < totalSamples; ++i)
            {
                const float clipped = juce::jlimit (-1.0f, 1.0f, src[i]);
                const int32_t s = static_cast<int32_t> (clipped * kInt24Max);
                dst[0] = static_cast<uint8_t> (s         & 0xff);
                dst[1] = static_cast<uint8_t> ((s >> 8)  & 0xff);
                dst[2] = static_cast<uint8_t> ((s >> 16) & 0xff);
                dst += 3;
            }
        }
        else
        {
            std::memset (payload, 0, static_cast<size_t> (frames) * static_cast<size_t> (frameBytes));
        }

        const int totalBytes = kDataHeaderBytes + frames * frameBytes;

        if (hist != nullptr && totalBytes <= hist->slotBytes)
        {
            const auto idx = static_cast<size_t> (hist->written % hist->numSlots);
            std::memcpy (hist->data.data() + idx * static_cast<size_t> (hist->slotBytes),
                         netBuffer.data(), static_cast<size_t> (totalBytes));
            hist->count[idx] = dat->count;
            hist->nfram[idx] = dat->nfram;
            hist->bytes[idx] = static_cast<uint16_t> (totalBytes);
            ++hist->written;
        }

        for (auto& addr : snap)
        {
            auto sent = ::sendto (rawHandle,
                                  reinterpret_cast<const char*> (netBuffer.data()),
                                  static_cast<size_t> (totalBytes), 0,
                                  reinterpret_cast<const sockaddr*> (&addr),
                                  sizeof (addr));
            if (sent > 0)
            {
                sentPackets.fetch_add (1, std::memory_order_relaxed);
                sentBytes.fetch_add (static_cast<uint64_t> (sent), std::memory_order_relaxed);
            }
        }

        frameOffset += frames;
    }

    absoluteFrame.fetch_add (static_cast<uint32_t> (ringBlockSize),
                             std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Retransmission (robust / Wi-Fi mode)
// ---------------------------------------------------------------------------

void SendStream::handleNackPacket (const CommonHeader& hdr,
                                   const uint8_t* buf, int nbytes) noexcept
{
    if (hdr.sender == 0) return;

    // Only resend to a receiver we are already streaming to, and only to the
    // address on file for it — a NACK can't be used to aim traffic elsewhere.
    sockaddr_in to {};
    bool found = false;
    {
        const juce::ScopedLock sl (targetsLock);
        for (auto& t : targets)
            if (t.state == TargetState::Active && t.receiverUid == hdr.sender)
            {
                to = t.addr;
                found = true;
                break;
            }
    }
    if (! found) return;

    nacksReceived.fetch_add (1, std::memory_order_relaxed);

    // First NACK of this prepare: build the history. ringBlockSize /
    // ringNumChannels / ringSampleRate are fixed while the threads run.
    if (retxHistory.load (std::memory_order_acquire) == nullptr
        && ringBlockSize > 0 && ringNumChannels > 0 && ringSampleRate > 0)
    {
        auto h = std::make_unique<RetxHistory>();
        // Sized for float32, the largest packets and the most of them.
        const int fpp = juce::jmax (1, juce::jmin (ringBlockSize,
                                                   framesPerPacket (ringNumChannels, SF_FLOAT32)));
        h->slotBytes = kDataHeaderBytes + fpp * ringNumChannels * sampleSizeBytes (SF_FLOAT32);
        h->numSlots  = static_cast<uint64_t> (std::ceil (kRetxHistorySec * ringSampleRate / fpp)) + 8;
        h->data.assign  (static_cast<size_t> (h->numSlots) * static_cast<size_t> (h->slotBytes), 0);
        h->count.assign (static_cast<size_t> (h->numSlots), 0);
        h->nfram.assign (static_cast<size_t> (h->numSlots), 0);
        h->bytes.assign (static_cast<size_t> (h->numSlots), 0);
        retxHistoryOwner = std::move (h);
        retxHistory.store (retxHistoryOwner.get(), std::memory_order_release);
        std::cerr << "mcfx_send: receiver uid=" << std::hex << hdr.sender << std::dec
                  << " asked for retransmission — keeping "
                  << retxHistoryOwner->numSlots << " packets of history" << std::endl;
    }
    retxLastNackUs.store (steadyNowUs(), std::memory_order_relaxed);

    NackPayload np {};
    std::memcpy (&np, buf + sizeof (CommonHeader), sizeof (np));
    const int fit = (nbytes - kNackHeaderBytes) / static_cast<int> (sizeof (NackRange));
    const int n   = juce::jmin (static_cast<int> (np.nranges), kMaxNackRanges, fit);
    if (n <= 0) return;   // keep-alive

    {
        const juce::ScopedLock sl (retxLock);
        for (int i = 0; i < n && retxQueue.size() < kRetxQueueMax; ++i)
        {
            NackRange r {};
            std::memcpy (&r, buf + kNackHeaderBytes + i * static_cast<int> (sizeof (NackRange)),
                         sizeof (r));
            if (r.nfram == 0) continue;
            retxQueue.push_back ({ to, r.start, r.nfram });
        }
    }
    wake.signal();
}

void SendStream::serviceRetransmits() noexcept
{
    RetxHistory* const h = retxHistory.load (std::memory_order_acquire);
    if (h == nullptr || ! socket) return;

    {
        const juce::ScopedLock sl (retxLock);
        if (retxQueue.empty()) return;
        retxScratch.swap (retxQueue);   // both pre-reserved: no allocation
    }

    const auto rawHandle = socket->getRawSocketHandle();
    const uint64_t avail = juce::jmin (h->written, h->numSlots);
    int budget = kRetxBudgetPerPass;

    for (const auto& req : retxScratch)
    {
        if (budget <= 0) break;

        // Slots hold packets in send order, so frame counts ascend: walk
        // back from the newest until we are past the start of the range.
        // The matches form one contiguous run of slots. 32-bit differences
        // keep this right across the wire count's wrap.
        const uint32_t reqEnd = req.start + req.nfram;
        uint64_t oldestOrd = 0;
        int matches = 0;
        for (uint64_t back = 1; back <= avail; ++back)
        {
            const uint64_t ord = h->written - back;
            const auto idx = static_cast<size_t> (ord % h->numSlots);
            const uint32_t c = h->count[idx];
            const uint32_t e = c + h->nfram[idx];
            if (static_cast<int32_t> (e - req.start) <= 0) break;       // before the range
            if (static_cast<int32_t> (c - reqEnd)    >= 0) continue;    // after the range
            oldestOrd = ord;
            ++matches;
        }

        // Oldest first: it is the closest to its playout deadline.
        for (int k = 0; k < matches && budget > 0; ++k, --budget)
        {
            const auto idx = static_cast<size_t> ((oldestOrd + static_cast<uint64_t> (k)) % h->numSlots);
            uint8_t* pkt = h->data.data() + idx * static_cast<size_t> (h->slotBytes);
            reinterpret_cast<CommonHeader*> (pkt)->flags |= HF_RETRANSMIT;
            const auto sent = ::sendto (rawHandle, reinterpret_cast<const char*> (pkt),
                                        static_cast<size_t> (h->bytes[idx]), 0,
                                        reinterpret_cast<const sockaddr*> (&req.to),
                                        sizeof (req.to));
            if (sent > 0)
                retxPackets.fetch_add (1, std::memory_order_relaxed);
        }
    }
    retxScratch.clear();
}

// ---------------------------------------------------------------------------
// Invite handshake
// ---------------------------------------------------------------------------

void SendStream::sendOneInvite (Target& t) noexcept
{
    if (! socket || ! socketBound) return;

    uint8_t buf[kInviteTotalBytes] {};
    auto* hdr  = reinterpret_cast<CommonHeader*> (buf);
    auto* body = reinterpret_cast<InvitePayload*> (buf + sizeof (CommonHeader));

    std::memcpy (hdr->magic, kMagic, sizeof (kMagic));
    hdr->ptype  = PT_INVITE;
    hdr->flags  = 0;
    hdr->sfmt   = static_cast<uint8_t> (wireFormat.load (std::memory_order_acquire));
    hdr->nchan  = static_cast<uint8_t> (ringNumChannels);
    hdr->sender = senderUid;
    hdr->seq    = nextSeq.load (std::memory_order_relaxed);

    body->listen_port = static_cast<uint32_t> (listenPort);
    {
        juce::String pw;
        {
            const juce::ScopedLock sl (passwordLock);
            pw = password;
        }
        hashPassword (pw, body->pw_hash);
    }

    const auto rawHandle = socket->getRawSocketHandle();
    auto sent = ::sendto (rawHandle, reinterpret_cast<const char*> (buf),
                          sizeof (buf), 0,
                          reinterpret_cast<const sockaddr*> (&t.addr),
                          sizeof (t.addr));
    if (sent > 0)
    {
        sentPackets.fetch_add (1, std::memory_order_relaxed);
        sentBytes.fetch_add (static_cast<uint64_t> (sent), std::memory_order_relaxed);
    }
    t.lastInviteAt = juce::Time::getCurrentTime();
}

void SendStream::sendOneUninvite (const Target& t) noexcept
{
    if (! socket || ! socketBound) return;

    uint8_t buf[kUninviteTotalBytes] {};
    auto* hdr  = reinterpret_cast<CommonHeader*> (buf);
    auto* body = reinterpret_cast<UninvitePayload*> (buf + sizeof (CommonHeader));

    std::memcpy (hdr->magic, kMagic, sizeof (kMagic));
    hdr->ptype  = PT_UNINVITE;
    hdr->sfmt   = static_cast<uint8_t> (wireFormat.load (std::memory_order_acquire));
    hdr->nchan  = static_cast<uint8_t> (ringNumChannels);
    hdr->sender = senderUid;
    hdr->seq    = nextSeq.load (std::memory_order_relaxed);

    body->listen_port = static_cast<uint32_t> (listenPort);

    const auto rawHandle = socket->getRawSocketHandle();
    ::sendto (rawHandle, reinterpret_cast<const char*> (buf),
              sizeof (buf), 0,
              reinterpret_cast<const sockaddr*> (&t.addr),
              sizeof (t.addr));
}

void SendStream::sendInviteAck (const sockaddr_in& to,
                                const InviteAckPayload& body) noexcept
{
    if (! socket || ! socketBound) return;
    uint8_t buf[kInviteAckTotalBytes] {};
    auto* hdr  = reinterpret_cast<CommonHeader*> (buf);
    auto* dst  = reinterpret_cast<InviteAckPayload*> (buf + sizeof (CommonHeader));

    std::memcpy (hdr->magic, kMagic, sizeof (kMagic));
    hdr->ptype  = PT_INVITE_ACK;
    hdr->sfmt   = static_cast<uint8_t> (wireFormat.load (std::memory_order_acquire));
    hdr->nchan  = static_cast<uint8_t> (ringNumChannels);
    hdr->sender = senderUid;
    hdr->seq    = nextSeq.load (std::memory_order_relaxed);
    *dst = body;

    const auto rawHandle = socket->getRawSocketHandle();
    ::sendto (rawHandle, reinterpret_cast<const char*> (buf),
              sizeof (buf), 0,
              reinterpret_cast<const sockaddr*> (&to),
              sizeof (to));
}

void SendStream::tickInviteRetries() noexcept
{
    const auto nowT = juce::Time::getCurrentTime();
    std::vector<Target*> toRetry;
    std::vector<size_t>  toErase;
    // Snapshot under lock, mutate under lock too — but sendOneInvite may
    // do a blocking sendto, so don't hold the lock during it. Two passes.
    {
        const juce::ScopedLock sl (targetsLock);
        for (size_t i = 0; i < targets.size(); ++i)
        {
            auto& t = targets[i];
            if (t.state == TargetState::Pending)
            {
                const auto sinceAdded = (nowT - t.addedAt).inMilliseconds();
                const auto sinceLastInvite = (nowT - t.lastInviteAt).inMilliseconds();
                if (sinceAdded > kInviteDeadlineMs)
                {
                    t.state = TargetState::Timeout;
                    DBG ("mcfx_send: target " << t.label << " INVITE timeout");
                }
                else if (sinceLastInvite > kInviteRetryMs)
                {
                    sendOneInvite (t); // updates t.lastInviteAt
                }
            }
            else if (t.state == TargetState::Rejected
                     || t.state == TargetState::Timeout)
            {
                const auto sinceAdded = (nowT - t.addedAt).inMilliseconds();
                if (sinceAdded > (kInviteDeadlineMs + kRejectKeepMs))
                    toErase.push_back (i);
            }
        }
        // Erase from back to front to keep indices valid.
        for (auto it = toErase.rbegin(); it != toErase.rend(); ++it)
            targets.erase (targets.begin() + static_cast<std::ptrdiff_t> (*it));
    }
}

// ---------------------------------------------------------------------------
// Inbound control packet handling (NetThread)
// ---------------------------------------------------------------------------

void SendStream::handleInvitePacket (const sockaddr_in& from,
                                     const CommonHeader& hdr,
                                     const InvitePayload& body) noexcept
{
    const bool ok = passwordMatches (body.pw_hash);
    InviteAckPayload ack {};
    ack.accepted          = ok ? 1 : 0;
    ack.reason            = ok ? IAR_OK : IAR_BAD_PASSWORD;
    ack.receiver_jitter_ms = 0; // sender doesn't have a jitter buffer
    ack.receiver_period   = static_cast<uint32_t> (ringBlockSize);

    // Build the inviter's audio target sockaddr — IP from the UDP source,
    // port from the INVITE payload. They might differ (NAT, port-mapper)
    // but on a LAN they usually match.
    sockaddr_in inviterAudioAddr = from;
    inviterAudioAddr.sin_port = htons (static_cast<uint16_t> (body.listen_port));

    if (! ok)
    {
        DBG ("mcfx_send: INVITE rejected (bad password) from uid="
             << juce::String::toHexString ((juce::int64) hdr.sender));
        sendInviteAck (from, ack);
        return;
    }

    // Resolve the inviter's IP into a string so we can dedupe + label.
    char ipbuf[INET_ADDRSTRLEN] {};
    ::inet_ntop (AF_INET, &inviterAudioAddr.sin_addr, ipbuf, sizeof (ipbuf));
    const juce::String hostStr (ipbuf);
    const int portInt = static_cast<int> (body.listen_port);

    bool added = false;
    bool full  = false;
    {
        const juce::ScopedLock sl (targetsLock);

        // Match by wire UID — the only identity. Refresh the sockaddr
        // we use for outbound DATA but leave host/port alone so they
        // stay the canonical identity used by the editor's row pairing.
        if (hdr.sender != 0)
        {
            for (auto& t : targets)
            {
                if (t.receiverUid == hdr.sender)
                {
                    t.state = TargetState::Active;
                    t.addr  = inviterAudioAddr;
                    added   = true;
                    break;
                }
            }
        }
        // Direct-IP race: we initiated via addTarget(host, port) and
        // the peer's INVITE arrived before our INVITE_ACK could land.
        // Our entry still has receiverUid=0; populate it now rather
        // than spawning a duplicate. Bonjour-discovered targets carry
        // their wireUid up front and so don't take this branch.
        if (! added)
        {
            for (auto& t : targets)
            {
                if (t.receiverUid == 0 && t.host == hostStr && t.port == portInt)
                {
                    t.state         = TargetState::Active;
                    t.receiverUid   = hdr.sender;
                    added = true;
                    break;
                }
            }
        }
        if (! added)
        {
            if ((int) targets.size() >= kMaxTargets)
            {
                full = true;
            }
            else
            {
                Target t;
                t.addr        = inviterAudioAddr;
                t.host        = hostStr;
                t.port        = portInt;
                t.label       = hostStr + ":" + juce::String (portInt);
                t.receiverUid = hdr.sender;
                t.state       = TargetState::Active;
                t.addedAt     = juce::Time::getCurrentTime();
                t.lastInviteAt = t.addedAt;
                targets.push_back (t);
                added = true;
            }
        }
    }

    if (full)
    {
        ack.accepted = 0;
        ack.reason   = IAR_MAX_TARGETS;
        DBG ("mcfx_send: INVITE rejected (max targets) from uid="
             << juce::String::toHexString ((juce::int64) hdr.sender));
    }
    else
    {
        DBG ("mcfx_send: INVITE accepted from " << hostStr << ":" << portInt
             << " (uid=" << juce::String::toHexString ((juce::int64) hdr.sender) << ")");
        // Send a DESC immediately so the receiver knows our real period
        // and sample rate before its first DATA packet lands. Otherwise
        // the receiver's findOrCreatePeer initializes peer->period to
        // its own outputBlockSize as a placeholder and won't see ours
        // until the next 100 ms DESC tick — by which point its rate-
        // control loop has wound up against the wrong target fill (loop
        // target = prefill + period/2) and pinned rcorr to its ±5%
        // clamp, producing detuning + periodic glitching until rebuild.
        sendDescriptorTo (inviterAudioAddr);
    }
    sendInviteAck (from, ack);
}

void SendStream::handleUninvitePacket (const sockaddr_in& from,
                                       const CommonHeader& /*hdr*/,
                                       const UninvitePayload& body) noexcept
{
    char ipbuf[INET_ADDRSTRLEN] {};
    ::inet_ntop (AF_INET, &from.sin_addr, ipbuf, sizeof (ipbuf));
    const juce::String hostStr (ipbuf);
    const int portInt = static_cast<int> (body.listen_port);

    {
        const juce::ScopedLock sl (targetsLock);
        for (auto it = targets.begin(); it != targets.end(); ++it)
        {
            if (it->host == hostStr && it->port == portInt)
            {
                DBG ("mcfx_send: UNINVITE from " << hostStr << ":" << portInt);
                targets.erase (it);
                return;
            }
        }
    }
}

void SendStream::handleInviteAckPacket (const sockaddr_in& from,
                                        const CommonHeader& hdr,
                                        const InviteAckPayload& body) noexcept
{
    // A receiver responded to *our* INVITE (i.e. we are the inviter, the
    // receiver is the recipient). Match by source IP — we can't match by
    // listen_port because INVITE_ACK doesn't carry one (the response
    // address IS the receiver's listen address since we sent there).
    char ipbuf[INET_ADDRSTRLEN] {};
    ::inet_ntop (AF_INET, &from.sin_addr, ipbuf, sizeof (ipbuf));
    const juce::String hostStr (ipbuf);
    const int portInt = static_cast<int> (ntohs (from.sin_port));

    const juce::ScopedLock sl (targetsLock);
    for (auto& t : targets)
    {
        if (t.host == hostStr && t.port == portInt)
        {
            t.receiverUid   = hdr.sender;
            t.receiverJitterMs = static_cast<int> (body.receiver_jitter_ms);
            t.receiverPeriod   = static_cast<int> (body.receiver_period);
            t.receiverSampleRate = ringSampleRate; // assume same SR for v1
            if (body.accepted == 1)
            {
                t.state = TargetState::Active;
                DBG ("mcfx_send: ACK accepted by " << t.label);
            }
            else
            {
                t.state = TargetState::Rejected;
                t.rejectReason = static_cast<InviteAckReason> (body.reason);
                DBG ("mcfx_send: ACK rejected by " << t.label
                     << " reason=" << (int) body.reason);
            }
            return;
        }
    }
    // Unknown source — ignore (could be a stale ACK after we cleared targets).
}

}} // namespace mcfx::net
