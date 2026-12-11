/*
  ==============================================================================

  mcfx_net_loopback_test — single-process integration test for SendStream
  + RecvStream over a localhost UDP loopback.

  This is the heart of the network-audio test suite. Both stream classes
  are instantiated directly (no DAW, no audio device, no Bonjour) and
  driven from paced helper threads, so we can simulate clock drift,
  pre-roll bursts, and long-running stability without any host-side
  variation.

  CLI:
    mcfx_net_loopback_test --scenario <name> [options...]
    mcfx_net_loopback_test --rtwake-test     (RtWake unit check, exit 0 = pass)

  Scenarios are documented in the kScenarios table below. Most common:
    smoke           5 s    basic connect + audio
    passthrough    10 s    sine-wave round-trip fidelity
    drift_match    30 s    matched SR, no-underrun verification
    drift_small    60 s    ±200 ppm SR mismatch, convergence
    drift_large    60 s    ±2000 ppm
    drift_extreme  30 s    ±50000 ppm, must degrade gracefully
    burst          60 s    2× sender push for 5 s, recovery
    channel_change 30 s    mid-stream channel-count change
    reconnect      60 s    10× connect/disconnect cycles
    reprepare      18 s    sender prepareToPlay re-run mid-stream
    stall          18 s    sender stops pushing for 50 ms mid-stream
    split_fast_mode 12 s   pre-render burst, then periods split into sub-calls
    bunch_fast_mode 12 s   pre-render burst, then full blocks bunched per device period
    counter_rewind 18 s    sender frame counter jumps back to 0 mid-stream
    counter_wrap   18 s    sender frame counter wraps 2^32 mid-stream
    soak          14400 s  hours-long matched-rate run
    wifi           30 s    lossy / jittery / stalling link (see --robust)

  Network impairment (any scenario; routes the stream through an in-process
  UDP proxy that mistreats it the way a Wi-Fi link does):
    --loss-pct P         drop P % of packets (each drop starts a loss burst)
    --loss-burst-ms B    mean length of a loss burst; 0 = single packets
    --net-jitter-ms J    delay each packet by a random 0..J ms, order kept
    --reorder-pct P      let P % of packets overtake the ones before them
    --net-stall-every S  every S seconds the link freezes ...
    --net-stall-ms M     ... for M ms, then delivers everything it held
    --net-stall-drop 1   ... or drops what it held instead
    --seed N             RNG seed (default 1)
    --impair-from-s T    link is clean until T seconds into the run
    --impair-until-s T   link is clean again from T seconds on
    --robust M           receiver robust (Wi-Fi) mode: 0 off, 1 on, 2 auto
    --auto-release-s T   auto mode: clean time before robust mode goes off
    --jitter-floor-ms N  receiver jitter floor

  Pacing: every audio block is scheduled by `std::chrono::steady_clock`
  + `sleep_until`. The "sender clock" thread mirrors the sender plugin's
  audio thread (calls SendStream::pushAudioBlock); the "receiver clock"
  thread mirrors the receiver plugin's audio thread (calls
  RecvStream::pullAndMix into a capture buffer). Crucially, pacing is
  realtime — the SendThread inside SendStream uses the wall clock for
  outbound rate limiting, so synthetic time would defeat the purpose.

  Two-machine mode (real network instead of loopback):
    --role recv --port N           bind the receiver to UDP port N and run
                                   only the receiver half (metrics, capture,
                                   damage analysis)
    --role send --peer HOST --port N
                                   run only the sender half, pushing to the
                                   receiver at HOST:N
  Start the receiver first and give the sender a few seconds more duration
  than the receiver, so the receiver's whole run carries audio.

  Metrics output (--metrics-out path):
    JSON with summary fields the pytest harness asserts on. Sampled
    once per second during the run, plus a final summary block.

  Exit code:
    0 — scenario ran to completion. (Pass/fail interpretation lives
        in the pytest wrapper; the binary just reports.)
    1 — internal error (couldn't bind, couldn't connect, etc.).

  ==============================================================================
*/

#include <JuceHeader.h>

#include "mcfx_net_send.h"
#include "mcfx_net_recv.h"
#include "mcfx_net_rt.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace mcfx::net;

// ---------------------------------------------------------------------------
// CLI args
// ---------------------------------------------------------------------------
namespace {
struct Options
{
    juce::String scenario      = "smoke";
    double       durationSec   = 5.0;
    double       senderSampleRate = 48000.0;   // reported via prepareToPlay + DESC
    double       recvSampleRate   = 48000.0;   // reported via prepareToPlay
    // Wallclock pacing for the test driver's helper threads. Defaults to
    // the corresponding SR, which simulates "two devices that report the
    // truth". Setting them differently from the reported SR simulates
    // unreported clock drift (the ONLY thing the rate-control loop can
    // actually compensate for — reported SR mismatch is absorbed by the
    // resampler's nominal output/input ratio with no loop work needed).
    // 0 means "use the reported SR" (the default behaviour).
    double       senderPaceSampleRate = 0.0;
    double       recvPaceSampleRate   = 0.0;
    int          senderPeriod  = 64;
    int          wireBits      = 32;      // sender wire format: 16, 24 (PCM) or 32 (float)
    SampleFormat wireFormat() const { return wireBits == 16 ? SF_INT16 : wireBits == 24 ? SF_INT24 : SF_FLOAT32; }
    int          recvPeriod    = 64;
    int          channels      = 4;
    double       burstMultiplier = 1.0;   // sender push rate as multiple of realtime, scenario-specific
    double       burstDurationSec = 0.0;  // how long the burst lasts (then back to 1×)
    // Capture buffer length, in seconds. Default keeps a short ring for
    // the smoke / passthrough fidelity tests; the pitch-stability test
    // bumps it up to cover the full duration. Capped per-scenario to
    // avoid 11 GB allocations on the 4-hour soak run.
    double       captureSeconds = 10.0;
    // Host-behaviour events (scenario-specific, off by default).
    int          splitCalls     = 1;      // push each sender period as this many back-to-back calls
    int          bunchCalls     = 1;      // push this many whole periods back-to-back, then wait for all of them
    double       reprepareAtSec = -1.0;   // re-run SendStream::prepareToPlay at this time
    double       stallAtSec     = -1.0;   // stop pushing for stallMs at this time
    double       stallMs        = 50.0;   // length of the --stall-at / --reprepare-at gap
    double       rewindAtSec    = -1.0;   // set the sender frame counter to 0 at this time
    double       sendStallEvery = 0.0;    // >0: hold the sender's SendThread up this often (s) ...
    double       sendStallMs    = 0.0;    // ... for this long, while the audio thread keeps pushing
    double       counterStart   = -1.0;   // seed the sender frame counter before the run
    // Report tail_* metrics: is the end of the run still carrying audio?
    // Needs captureSeconds >= durationSec.
    bool         tailCheck      = false;
    // Network impairment + receiver mode (see the file header).
    double       lossPct        = 0.0;
    double       lossBurstMs    = 0.0;
    double       netJitterMs    = 0.0;
    double       reorderPct     = 0.0;
    double       netStallEvery  = 0.0;
    double       netStallMs     = 0.0;
    int          netStallDrop   = 0;
    double       netStallDelayMs = 0.0;   // >0: a stall delays every packet by this much instead of holding them
    double       netDrainX      = 0.0;    // >1: link carries this multiple of the stream rate, so a held backlog drains slowly
    int          seed           = 1;
    int          robust         = 0;      // 0 off, 1 on, 2 auto
    double       impairFromSec  = 0.0;
    double       impairUntilSec = 0.0;    // 0 = to the end of the run
    double       autoReleaseSec = -1.0;   // -1 = leave the default
    int          jitterFloorMs  = -1;     // -1 = leave the default
    bool impaired() const
    {
        return lossPct > 0.0 || netJitterMs > 0.0 || reorderPct > 0.0
            || (netStallEvery > 0.0 && netStallMs > 0.0)
            || (sendStallEvery > 0.0 && sendStallMs > 0.0);
    }
    juce::String role          = "both";  // both | send | recv
    juce::String peerHost      = {};
    int          port          = 0;
    bool doSend() const { return role != "recv"; }
    bool doRecv() const { return role != "send"; }
    bool remote() const { return role != "both"; }
    bool rtClocks = false;   // --rt: realtime clock threads (implied by --role send/recv)
    juce::String metricsOut    = {};
    bool         verbose       = false;
    double       fastTraceFrom = -1.0, fastTraceTo = -1.0;   // print state every 50 ms in this window

    double effectiveSenderPace() const
    {
        return senderPaceSampleRate > 0.0 ? senderPaceSampleRate : senderSampleRate;
    }
    double effectiveRecvPace() const
    {
        return recvPaceSampleRate > 0.0 ? recvPaceSampleRate : recvSampleRate;
    }
};

bool parseArgs (int argc, char** argv, Options& o)
{
    auto need = [&] (int i) {
        if (i >= argc) { std::cerr << "missing arg after " << argv[i - 1] << "\n"; return false; }
        return true;
    };
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        if      (a == "--scenario")        { if (! need (++i)) return false; o.scenario = argv[i]; }
        else if (a == "--duration-sec")    { if (! need (++i)) return false; o.durationSec = std::atof (argv[i]); }
        else if (a == "--sender-sr")       { if (! need (++i)) return false; o.senderSampleRate = std::atof (argv[i]); }
        else if (a == "--recv-sr")         { if (! need (++i)) return false; o.recvSampleRate = std::atof (argv[i]); }
        else if (a == "--sender-pace-sr")  { if (! need (++i)) return false; o.senderPaceSampleRate = std::atof (argv[i]); }
        else if (a == "--recv-pace-sr")    { if (! need (++i)) return false; o.recvPaceSampleRate = std::atof (argv[i]); }
        else if (a == "--sender-period")   { if (! need (++i)) return false; o.senderPeriod = std::atoi (argv[i]); }
        else if (a == "--wire-bits")       { if (! need (++i)) return false; o.wireBits = std::atoi (argv[i]); }
        else if (a == "--recv-period")     { if (! need (++i)) return false; o.recvPeriod = std::atoi (argv[i]); }
        else if (a == "--channels")        { if (! need (++i)) return false; o.channels = std::atoi (argv[i]); }
        else if (a == "--burst-multiplier"){ if (! need (++i)) return false; o.burstMultiplier = std::atof (argv[i]); }
        else if (a == "--burst-duration")  { if (! need (++i)) return false; o.burstDurationSec = std::atof (argv[i]); }
        else if (a == "--split-calls")     { if (! need (++i)) return false; o.splitCalls = std::atoi (argv[i]); }
        else if (a == "--bunch-calls")     { if (! need (++i)) return false; o.bunchCalls = std::atoi (argv[i]); }
        else if (a == "--reprepare-at")    { if (! need (++i)) return false; o.reprepareAtSec = std::atof (argv[i]); }
        else if (a == "--stall-at")        { if (! need (++i)) return false; o.stallAtSec = std::atof (argv[i]); }
        else if (a == "--stall-ms")        { if (! need (++i)) return false; o.stallMs = std::atof (argv[i]); }
        else if (a == "--send-stall-every") { if (! need (++i)) return false; o.sendStallEvery = std::atof (argv[i]); }
        else if (a == "--send-stall-ms")   { if (! need (++i)) return false; o.sendStallMs = std::atof (argv[i]); }
        else if (a == "--rewind-at")       { if (! need (++i)) return false; o.rewindAtSec = std::atof (argv[i]); }
        else if (a == "--counter-start")   { if (! need (++i)) return false; o.counterStart = std::atof (argv[i]); }
        else if (a == "--loss-pct")        { if (! need (++i)) return false; o.lossPct = std::atof (argv[i]); }
        else if (a == "--loss-burst-ms")   { if (! need (++i)) return false; o.lossBurstMs = std::atof (argv[i]); }
        else if (a == "--net-jitter-ms")   { if (! need (++i)) return false; o.netJitterMs = std::atof (argv[i]); }
        else if (a == "--reorder-pct")     { if (! need (++i)) return false; o.reorderPct = std::atof (argv[i]); }
        else if (a == "--net-stall-every") { if (! need (++i)) return false; o.netStallEvery = std::atof (argv[i]); }
        else if (a == "--net-stall-ms")    { if (! need (++i)) return false; o.netStallMs = std::atof (argv[i]); }
        else if (a == "--net-stall-drop")  { if (! need (++i)) return false; o.netStallDrop = std::atoi (argv[i]); }
        else if (a == "--net-stall-delay-ms") { if (! need (++i)) return false; o.netStallDelayMs = std::atof (argv[i]); }
        else if (a == "--net-drain-x")     { if (! need (++i)) return false; o.netDrainX = std::atof (argv[i]); }
        else if (a == "--seed")            { if (! need (++i)) return false; o.seed = std::atoi (argv[i]); }
        else if (a == "--robust")          { if (! need (++i)) return false; o.robust = std::atoi (argv[i]); }
        else if (a == "--impair-from-s")   { if (! need (++i)) return false; o.impairFromSec = std::atof (argv[i]); }
        else if (a == "--impair-until-s")  { if (! need (++i)) return false; o.impairUntilSec = std::atof (argv[i]); }
        else if (a == "--auto-release-s")  { if (! need (++i)) return false; o.autoReleaseSec = std::atof (argv[i]); }
        else if (a == "--jitter-floor-ms") { if (! need (++i)) return false; o.jitterFloorMs = std::atoi (argv[i]); }
        else if (a == "--rt")              { o.rtClocks = true; }
        else if (a == "--role")            { if (! need (++i)) return false; o.role = argv[i]; }
        else if (a == "--peer")            { if (! need (++i)) return false; o.peerHost = argv[i]; }
        else if (a == "--port")            { if (! need (++i)) return false; o.port = std::atoi (argv[i]); }
        else if (a == "--metrics-out")     { if (! need (++i)) return false; o.metricsOut = argv[i]; }
        else if (a == "-v" || a == "--verbose") { o.verbose = true; }
        else if (a == "--fast-trace")      { if (! need (i + 2)) return false; o.fastTraceFrom = std::atof (argv[++i]); o.fastTraceTo = std::atof (argv[++i]); }
        else if (a == "-h" || a == "--help")
        {
            std::cout << "mcfx_net_loopback_test — see Main.cpp header for scenarios\n";
            return false;
        }
        else { std::cerr << "unknown arg: " << a << "\n"; return false; }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Test signal generator. Single-frequency sine, channel-multiplexed by
// adding a small frequency offset per channel so we can verify channel
// integrity (no cross-channel mixing).
// ---------------------------------------------------------------------------
class SineGen
{
public:
    SineGen (double sampleRate, int numChannels)
        : sr (sampleRate), nch (numChannels)
    {
        phase.assign ((size_t) nch, 0.0);
    }

    void fill (float* const* chans, int numFrames)
    {
        // Channel k → 1000 + 100*k Hz.
        for (int c = 0; c < nch; ++c)
        {
            const double freq  = 1000.0 + 100.0 * c;
            const double dphi  = 2.0 * M_PI * freq / sr;
            float* dst = chans[c];
            double ph = phase[(size_t) c];
            for (int f = 0; f < numFrames; ++f)
            {
                dst[f] = static_cast<float> (0.5 * std::sin (ph));
                ph += dphi;
                if (ph > 2.0 * M_PI) ph -= 2.0 * M_PI;
            }
            phase[(size_t) c] = ph;
        }
    }

private:
    double sr;
    int    nch;
    std::vector<double> phase;
};

// ---------------------------------------------------------------------------
// Impairment proxy. Sits between the two streams on loopback: the sender is
// pointed at the proxy's port instead of the receiver's, and the proxy
// forwards in both directions, mistreating packets on the way. The receiver
// therefore sees the proxy as the stream's source and sends its NACKs there
// too, so resends and resend requests suffer the same link as the audio.
//
// The INVITE handshake is passed through untouched: connection setup isn't
// what these scenarios measure, and a lost INVITE would only add a random
// one-second delay to the start of the run.
// ---------------------------------------------------------------------------
class ImpairProxy
{
public:
    ImpairProxy (const Options& o, int receiverPort)
        : opts (o), recvPort (receiverPort), rng ((uint32_t) o.seed) {}

    ~ImpairProxy() { stop(); }

    bool start()
    {
        if (! sock.bindToPort (0, "127.0.0.1")) return false;
        running.store (true);
        thread = std::thread ([this] { run(); });
        return true;
    }

    void stop()
    {
        if (! running.exchange (false)) return;
        if (thread.joinable()) thread.join();
    }

    int getPort() const { return sock.getBoundPort(); }

    std::atomic<uint64_t> forwarded { 0 }, dropped { 0 };

private:
    using Clock = std::chrono::steady_clock;
    struct Held { std::vector<uint8_t> bytes; int destPort; };

    double uniform() { return std::uniform_real_distribution<double> (0.0, 1.0) (rng); }

    void run()
    {
        const auto t0 = Clock::now();
        auto secSince = [&] { return std::chrono::duration<double> (Clock::now() - t0).count(); };

        std::multimap<double, Held> queue;      // release time -> packet
        double lastRelease[2] = { 0.0, 0.0 };   // per direction, keeps order
        double lossUntil[2]   = { -1.0, -1.0 };
        double nextStallAt    = opts.netStallEvery > 0.0 ? opts.netStallEvery : 1.0e300;
        double stallUntil     = -1.0;
        uint8_t buf[2048];

        while (running.load())
        {
            if (sock.waitUntilReady (true, 1) > 0)
            {
                for (int i = 0; i < 512; ++i)
                {
                    juce::String fromHost; int fromPort = 0;
                    const int n = sock.read (buf, (int) sizeof (buf), false, fromHost, fromPort);
                    if (n <= 0) break;

                    const bool upstream = (fromPort == recvPort);   // receiver -> sender
                    if (! upstream) senderPort = fromPort;
                    const int destPort = upstream ? senderPort : recvPort;
                    if (destPort <= 0) continue;
                    const int dir = upstream ? 1 : 0;
                    const double now = secSince();

                    const uint8_t ptype = (n > 4) ? buf[4] : 0;
                    // Handshake packets, and everything outside the
                    // --impair-from-s .. --impair-until-s window, pass untouched.
                    const bool handshake = (ptype == PT_INVITE || ptype == PT_UNINVITE
                                            || ptype == PT_INVITE_ACK)
                                        || now < opts.impairFromSec
                                        || (opts.impairUntilSec > 0.0 && now >= opts.impairUntilSec);
                    double release = now;
                    if (! handshake)
                    {
                        // Link stall: nothing gets through until it ends.
                        if (now >= nextStallAt)
                        {
                            stallUntil  = now + opts.netStallMs * 1e-3;
                            nextStallAt = now + opts.netStallEvery;
                        }
                        if (now < stallUntil && opts.netStallDrop)
                        {
                            dropped.fetch_add (1);
                            continue;
                        }

                        // Loss, optionally in bursts.
                        if (now < lossUntil[dir])
                        {
                            dropped.fetch_add (1);
                            continue;
                        }
                        if (opts.lossPct > 0.0 && uniform() < opts.lossPct * 0.01)
                        {
                            if (opts.lossBurstMs > 0.0)
                                lossUntil[dir] = now - std::log (juce::jmax (1e-9, uniform()))
                                                       * opts.lossBurstMs * 1e-3;
                            dropped.fetch_add (1);
                            continue;
                        }

                        if (opts.netJitterMs > 0.0)
                            release = now + uniform() * opts.netJitterMs * 1e-3;
                        // A stall holds everything until it ends, or with
                        // --net-stall-delay-ms just carries it that much late.
                        if (now < stallUntil && opts.netStallDelayMs > 0.0)
                            release = juce::jmax (release, now + opts.netStallDelayMs * 1e-3);
                        else if (now < stallUntil)
                            release = juce::jmax (release, stallUntil);
                        // A wireless link delays packets but rarely swaps
                        // them: later packets queue behind earlier ones.
                        const bool overtake = opts.reorderPct > 0.0
                                              && uniform() < opts.reorderPct * 0.01;
                        if (! overtake)
                        {
                            // Finite link rate, --net-drain-x times the stream's
                            // audio byte rate: each packet takes its size over
                            // that rate, so a backlog after a stall drains at
                            // that multiple of realtime.
                            if (dir == 0 && opts.netDrainX > 1.0)
                            {
                                const double streamBytesPerSec = opts.channels * opts.senderSampleRate * opts.wireBits / 8.0;
                                release = juce::jmax (release, lastRelease[dir] + (double) n / (opts.netDrainX * streamBytesPerSec));
                            }
                            release = juce::jmax (release, lastRelease[dir]);
                            lastRelease[dir] = release;
                        }
                    }
                    queue.emplace (release, Held { std::vector<uint8_t> (buf, buf + n), destPort });
                }
            }

            const double now = secSince();
            while (! queue.empty() && queue.begin()->first <= now)
            {
                auto& h = queue.begin()->second;
                sock.write ("127.0.0.1", h.destPort, h.bytes.data(), (int) h.bytes.size());
                forwarded.fetch_add (1);
                queue.erase (queue.begin());
            }
        }
    }

    const Options& opts;
    const int recvPort;
    int senderPort = 0;
    std::mt19937 rng;
    juce::DatagramSocket sock;
    std::atomic<bool> running { false };
    std::thread thread;
};

// ---------------------------------------------------------------------------
// Scope for the test driver. Owns both streams + paced threads + capture.
// ---------------------------------------------------------------------------
struct Driver
{
    Options opts;

    SendStream send;
    RecvStream recv;
    std::unique_ptr<ImpairProxy> proxy;

    // Capture buffer: one row per receiver channel, raw concatenated.
    // Used by passthrough fidelity tests; we don't need to buffer the
    // entire long-running scenarios so it's pre-sized small and we drop
    // overflow.
    std::mutex             captureMutex;
    std::vector<std::vector<float>> capture;
    int                    captureMaxFrames = 0;
    int                    captureFramesNow = 0;

    // Sampled per-second metrics for trend analysis.
    struct PerSecond {
        double t;
        int    fillFrames;
        double rcorr;
        double rcZ3;
        uint64_t underruns;
        uint64_t recvPackets;
        uint64_t sentPackets;
        int      latencyMs, bufMs, jitterMs;
        uint64_t lostFrames, starvedFrames;
        bool     robustActive;
    };
    std::vector<PerSecond> trace;

    // Counters at scenario end.
    uint64_t finalUnderruns       = 0;
    uint64_t finalRecvPackets     = 0;
    uint64_t finalSentPackets     = 0;
    uint64_t finalAudioOverruns   = 0;   // sender-side push failures
    uint64_t finalGapFrames       = 0;
    uint64_t finalDroppedReorder  = 0;
    uint64_t finalStreamRestarts  = 0;
    uint64_t finalRecovered = 0, finalLost = 0, finalStarved = 0, finalNacksSent = 0;
    uint64_t finalRetxPackets = 0, finalNacksReceived = 0;
    int      finalJitterMs = 0, finalEffectiveBufMs = 0, finalAutoExtraMs = 0;
    int      finalLatencyMs = 0, finalMeasuredBufMs = -1;
    bool     finalRobustActive = false;
    double   robustOnAtSec = -1.0, robustOffAtSec = -1.0;   // first switch on / last switch off
    bool     robustWasOn = false;
    uint32_t finalFastModeEntries = 0;
    bool     finalFastModeActive  = false;
    int      finalFillFrames      = 0;
    double   finalRcorr           = 1.0;
    double   finalRcZ3            = 0.0;
    double   finalRcNominal       = 1.0;
    bool     fillStable           = true;  // fill stayed within ±3*period of target after settle
    int      peakFillFrames       = 0;
    bool     peerEverPrimed       = false;
    bool     internalError        = false;
    juce::String errorMsg;

    std::atomic<bool> stopFlag { false };

    // Sender-side stall diagnostics (role send): how late the paced clock
    // thread woke up, and the longest stretch with no packet leaving
    // SendThread. Max since the last per-second report, and overall.
    std::atomic<double> clockLateMaxMs { 0.0 }, sendGapMaxMs { 0.0 };
    double clockLateMaxAllMs = 0.0, sendGapMaxAllMs = 0.0;
    static void atomicMax (std::atomic<double>& a, double v)
    {
        double cur = a.load();
        while (v > cur && ! a.compare_exchange_weak (cur, v)) {}
    }
    void sendGapMonitor()
    {
        uint64_t last = send.getSentPackets();
        auto lastT = std::chrono::steady_clock::now();
        while (! stopFlag.load (std::memory_order_acquire))
        {
            std::this_thread::sleep_for (std::chrono::microseconds (500));
            const auto n = send.getSentPackets();
            const auto now = std::chrono::steady_clock::now();
            if (n != last)
            {
                if (last != 0)
                    atomicMax (sendGapMaxMs, std::chrono::duration<double, std::milli> (now - lastT).count());
                last = n; lastT = now;
            }
        }
    }

    Driver (const Options& o) : opts (o) {}

    bool setup()
    {
        if (opts.role == "send")
        {
            if (opts.peerHost.isEmpty() || opts.port <= 0)
            { errorMsg = "--role send needs --peer and --port"; return false; }
            send.prepareToPlay (opts.senderSampleRate, opts.senderPeriod,
                                opts.channels, opts.wireFormat());
            if (! send.addTarget (opts.peerHost, opts.port))
            { errorMsg = "addTarget failed"; return false; }
            return true;
        }

        const int recvPort = recv.bind (opts.port);   // 0 = ephemeral
        if (recvPort <= 0) { errorMsg = "RecvStream bind failed"; return false; }
        if (opts.role == "recv")
        {
            recv.prepareToPlay (opts.recvSampleRate, opts.recvPeriod, opts.channels);
            if (opts.jitterFloorMs >= 0) recv.setJitterFloorMs (opts.jitterFloorMs);
            recv.setRobustMode (opts.robust == 2 ? RecvStream::RobustMode::Auto
                              : opts.robust != 0 ? RecvStream::RobustMode::On
                                                 : RecvStream::RobustMode::Off);
            if (opts.autoReleaseSec >= 0.0) recv.setAutoReleaseSeconds (opts.autoReleaseSec);
            std::cerr << "receiver listening on UDP " << recvPort << "\n";
            captureMaxFrames = (int) (opts.recvSampleRate
                                      * juce::jmin (opts.durationSec, opts.captureSeconds));
            // Keep only the first and last channel: the analysis reads those,
            // and a full capture of a long many-channel run is gigabytes.
            capture.assign ((size_t) opts.channels, std::vector<float>());
            capture.front().assign ((size_t) captureMaxFrames, 0.0f);
            capture.back().assign ((size_t) captureMaxFrames, 0.0f);
            return true;
        }
        recv.prepareToPlay (opts.recvSampleRate, opts.recvPeriod, opts.channels);

        send.prepareToPlay (opts.senderSampleRate, opts.senderPeriod,
                            opts.channels, opts.wireFormat());

        if (opts.jitterFloorMs >= 0) recv.setJitterFloorMs (opts.jitterFloorMs);
        recv.setRobustMode (opts.robust == 2 ? RecvStream::RobustMode::Auto
                          : opts.robust != 0 ? RecvStream::RobustMode::On
                                             : RecvStream::RobustMode::Off);
        if (opts.autoReleaseSec >= 0.0) recv.setAutoReleaseSeconds (opts.autoReleaseSec);

        // With impairment requested, the stream goes through the proxy.
        int targetPort = recvPort;
        if (opts.impaired())
        {
            proxy = std::make_unique<ImpairProxy> (opts, recvPort);
            if (! proxy->start()) { errorMsg = "impairment proxy bind failed"; return false; }
            targetPort = proxy->getPort();
        }

        // Direct-IP: tell the sender to push to the receiver's bound port.
        // Pass the receiver's wireUid up front so the rate-loop has a
        // chance to pair correctly from the start.
        send.addTarget ("127.0.0.1", targetPort, recv.getReceiverUid());

        if (opts.counterStart >= 0.0)
            send.setFrameCounterForTesting ((uint32_t) opts.counterStart);

        // Pre-size the capture buffer for the passthrough fidelity test
        // (10 s max). Larger scenarios will just stop appending past
        // captureMaxFrames; we only need the first few seconds for FFTs.
        captureMaxFrames = (int) (opts.recvSampleRate
                                  * juce::jmin (opts.durationSec, opts.captureSeconds));
        capture.assign ((size_t) opts.channels, std::vector<float> ((size_t) captureMaxFrames, 0.0f));
        return true;
    }

    void teardown()
    {
        if (opts.doSend()) send.releaseResources();
        if (opts.doRecv()) recv.releaseResources();
        if (proxy) proxy->stop();
    }

    // Audible damage in the captured output of one channel, from `skipSec`
    // on. The test signal is a steady 0.5-amplitude sine, so:
    //   dropoutMs — total length of 5 ms windows whose RMS fell below 0.1
    //               (silence: a lost packet, a starved block, a re-prime).
    //   clicks    — sample-to-sample steps larger than the sine can make
    //               (0.065 per sample at 1 kHz / 48 kHz), i.e. the edges of
    //               zero-filled gaps and of skips. Steps within 1 ms of
    //               each other count once.
    void measureDamage (int channel, double skipSec, double& dropoutMs, int& clicks) const
    {
        dropoutMs = -1.0; clicks = -1;
        if (channel < 0 || channel >= (int) capture.size()) return;
        const int sr   = (int) opts.recvSampleRate;
        const int skip = (int) (skipSec * sr);
        if (captureFramesNow - skip < sr) return;
        const float* x = capture[(size_t) channel].data();

        const int win = juce::jmax (1, sr / 200);
        int silentWindows = 0;
        for (int i = skip; i + win <= captureFramesNow; i += win)
        {
            double acc = 0.0;
            for (int k = 0; k < win; ++k) acc += (double) x[i + k] * (double) x[i + k];
            if (std::sqrt (acc / win) < 0.1) ++silentWindows;
        }
        dropoutMs = silentWindows * 1000.0 * win / sr;

        const double freq    = 1000.0 + 100.0 * channel;
        const float  maxStep = (float) (3.0 * 0.5 * 2.0 * M_PI * freq / sr);
        clicks = 0;
        int lastClick = -sr;
        for (int i = skip + 1; i < captureFramesNow; ++i)
            if (std::abs (x[i] - x[i - 1]) > maxStep)
            {
                if (i - lastClick > sr / 1000)
                {
                    ++clicks;
                    // Where it was: lines up with the per-second trace.
                    if (clicks <= 20)
                        std::cerr << "CLICK ch=" << channel << " t=" << (double) i / sr
                                  << " step=" << (x[i] - x[i - 1]) << "\n";
                }
                lastClick = i;
            }
    }

    // Sender clock thread: paces SendStream::pushAudioBlock at
    // (senderPeriod / senderSampleRate) seconds per block, optionally
    // multiplied by burstMultiplier for the first burstDurationSec
    // seconds of the run. After that, returns to realtime.
    void senderClock()
    {
        SineGen gen (opts.senderSampleRate, opts.channels);
        std::vector<std::vector<float>> chanBuf ((size_t) opts.channels,
            std::vector<float> ((size_t) opts.senderPeriod, 0.0f));
        std::vector<float*> chanPtrs ((size_t) opts.channels);
        for (int c = 0; c < opts.channels; ++c)
            chanPtrs[(size_t) c] = chanBuf[(size_t) c].data();

        // Two-machine runs stand in for a real host, whose audio thread runs
        // with realtime scheduling; a plain thread gets descheduled for tens
        // of ms on macOS and reads as a network stall.
        if (opts.remote() || opts.rtClocks)
            setCurrentThreadRealtime (1000.0 * opts.senderPeriod / opts.senderSampleRate, 0.3, 1.0);

        const auto start = std::chrono::steady_clock::now();
        auto next = start;
        // Pace at the *actual* sender rate, not the *reported* one.
        // Defaults to reported (no drift); set --sender-pace-sr to
        // simulate a sender clock that drifts relative to what its
        // DESC packet advertises.
        const double basePeriodSec = (double) opts.senderPeriod / opts.effectiveSenderPace();

        // Sub-call layout for --split-calls: the period is pushed as
        // `splitCalls` back-to-back calls, the way a host that splits its
        // device period (automation breakpoints, sub-block scheduling)
        // calls processBlock.
        const int splits = juce::jlimit (1, opts.senderPeriod, opts.splitCalls);
        // --bunch-calls: a device period of several full host blocks, all
        // processed back-to-back when the device asks (WASAPI shared mode
        // with small blocks, aggregate / Bluetooth devices).
        const int bunch = juce::jmax (1, opts.bunchCalls);
        std::vector<float*> subPtrs ((size_t) opts.channels);

        bool reprepared = false;
        bool stalled    = false;
        bool rewound    = false;
        double nextSendStallSec = 0.0;

        while (! stopFlag.load (std::memory_order_acquire))
        {
            std::this_thread::sleep_until (next);
            atomicMax (clockLateMaxMs, std::chrono::duration<double, std::milli> (
                                           std::chrono::steady_clock::now() - next).count());

            const double elapsedSec = std::chrono::duration<double>
                (std::chrono::steady_clock::now() - start).count();

            // Host re-activates the plug-in: audio stops briefly, then
            // prepareToPlay runs again with the same settings.
            if (! reprepared && opts.reprepareAtSec >= 0.0 && elapsedSec >= opts.reprepareAtSec)
            {
                reprepared = true;
                std::this_thread::sleep_for (std::chrono::duration<double, std::milli> (opts.stallMs));
                send.prepareToPlay (opts.senderSampleRate, opts.senderPeriod,
                                    opts.channels, opts.wireFormat());
                next = std::chrono::steady_clock::now();   // no catch-up burst
            }
            // Host stops calling processBlock for a moment (CPU spike,
            // device hiccup) without re-preparing.
            if (! stalled && opts.stallAtSec >= 0.0 && elapsedSec >= opts.stallAtSec)
            {
                stalled = true;
                std::this_thread::sleep_for (std::chrono::duration<double, std::milli> (opts.stallMs));
                next = std::chrono::steady_clock::now();
            }
            // The send thread is held up while the host keeps going.
            if (opts.sendStallEvery > 0.0 && opts.sendStallMs > 0.0 && elapsedSec >= nextSendStallSec)
            {
                if (nextSendStallSec > 0.0) send.stallSendThreadForTesting ((int) opts.sendStallMs);
                nextSendStallSec = (std::floor (elapsedSec / opts.sendStallEvery) + 1.0) * opts.sendStallEvery;
            }
            if (! rewound && opts.rewindAtSec >= 0.0 && elapsedSec >= opts.rewindAtSec)
            {
                rewound = true;
                send.setFrameCounterForTesting (0);
            }

            const double mult = (opts.burstDurationSec > 0.0
                                 && elapsedSec < opts.burstDurationSec)
                                  ? opts.burstMultiplier : 1.0;
            const double thisPeriodSec = basePeriodSec / mult;

            for (int b = 0; b < bunch; ++b)
            {
                gen.fill (chanPtrs.data(), opts.senderPeriod);
                int offset = 0;
                for (int k = 0; k < splits; ++k)
                {
                    const int n = (k == splits - 1) ? opts.senderPeriod - offset
                                                    : opts.senderPeriod / splits;
                    for (int c = 0; c < opts.channels; ++c)
                        subPtrs[(size_t) c] = chanPtrs[(size_t) c] + offset;
                    send.pushAudioBlock (subPtrs.data(), opts.channels, n);
                    offset += n;
                }
            }

            next += std::chrono::duration_cast<std::chrono::steady_clock::duration> (
                std::chrono::duration<double> (thisPeriodSec * bunch));
        }
    }

    // Receiver clock thread: paces RecvStream::pullAndMix at
    // (recvPeriod / recvSampleRate) seconds per block. Output samples
    // are appended to the capture buffer up to captureMaxFrames.
    void receiverClock()
    {
        std::vector<std::vector<float>> chanBuf ((size_t) opts.channels,
            std::vector<float> ((size_t) opts.recvPeriod, 0.0f));
        std::vector<float*> chanPtrs ((size_t) opts.channels);
        for (int c = 0; c < opts.channels; ++c)
            chanPtrs[(size_t) c] = chanBuf[(size_t) c].data();

        if (opts.remote() || opts.rtClocks)
            setCurrentThreadRealtime (1000.0 * opts.recvPeriod / opts.recvSampleRate, 0.3, 1.0);

        const auto start = std::chrono::steady_clock::now();
        auto next = start;
        // Pace at the *actual* receiver rate. With --recv-pace-sr ==
        // recv-sr (the default), the loop has no work to do (rcorr ≈ 1).
        // Setting them differently simulates an unreported clock drift
        // — exactly the regime the rate-control loop is built to fix.
        const double periodSec = (double) opts.recvPeriod / opts.effectiveRecvPace();

        while (! stopFlag.load (std::memory_order_acquire))
        {
            std::this_thread::sleep_until (next);

            // Zero the per-block output (pullAndMix accumulates).
            for (int c = 0; c < opts.channels; ++c)
                std::memset (chanPtrs[(size_t) c], 0,
                             (size_t) opts.recvPeriod * sizeof (float));

            recv.pullAndMix (chanPtrs.data(), opts.channels, opts.recvPeriod);

            // Append to capture (up to captureMaxFrames).
            {
                std::lock_guard<std::mutex> lk (captureMutex);
                if (captureFramesNow < captureMaxFrames)
                {
                    const int room  = captureMaxFrames - captureFramesNow;
                    const int copyN = juce::jmin (opts.recvPeriod, room);
                    for (int c = 0; c < opts.channels; ++c)
                        if (! capture[(size_t) c].empty())
                            std::memcpy (capture[(size_t) c].data() + captureFramesNow,
                                         chanPtrs[(size_t) c],
                                         (size_t) copyN * sizeof (float));
                    captureFramesNow += copyN;
                }
            }

            next += std::chrono::duration_cast<std::chrono::steady_clock::duration> (
                std::chrono::duration<double> (periodSec));
        }
    }

    // Main loop: spawn clocks, sample metrics every second, stop after
    // duration, snapshot final state.
    void run()
    {
        const auto start = std::chrono::steady_clock::now();

        std::thread senderT, recvT;
        if (opts.doSend()) senderT = std::thread (&Driver::senderClock,   this);
        if (opts.doRecv()) recvT   = std::thread (&Driver::receiverClock, this);
        std::thread gapT;
        if (opts.role == "send") gapT = std::thread (&Driver::sendGapMonitor, this);

        // Ramp evaluation kicks in after the first 5 s — let priming
        // and convergence settle before declaring fill-stability.
        constexpr double kSettleSec = 5.0;
        const int    settlePeriods = (int) (opts.recvSampleRate * kSettleSec
                                            / juce::jmax (1, opts.recvPeriod));

        int blocksSinceStart = 0;
        double nextSampleAt = 0.0;
        while (! stopFlag.load (std::memory_order_acquire))
        {
            const double t = std::chrono::duration<double>
                (std::chrono::steady_clock::now() - start).count();
            if (t >= opts.durationSec)
                break;

            if (t >= opts.fastTraceFrom && t <= opts.fastTraceTo && opts.doRecv())
            {
                const auto peers = recv.snapshotPeers();
                if (! peers.empty())
                {
                    const auto& p = peers.front();
                    std::fprintf (stderr, "ft t=%.3f fill=%5d rc=%+7.0fppm z3=%+.5f primed=%d buf=%3d meas=%3d lat=%3d robust=%d under=%llu starved=%llu jit=%d\n",
                                  t, p.fillFrames, (p.rcorr - 1.0) * 1e6, p.rcZ3, (int) p.primed, p.effectiveBufMs,
                                  p.measuredBufMs, p.totalLatencyMs, (int) p.robustActive,
                                  (unsigned long long) p.underruns, (unsigned long long) p.starvedFrames, p.jitterMs);
                }
            }
            if (t >= nextSampleAt)
            {
                const auto peers = recv.snapshotPeers();
                if (! peers.empty())
                {
                    const auto& p = peers.front();
                    PerSecond rec;
                    rec.t           = t;
                    rec.fillFrames  = p.fillFrames;
                    rec.rcorr       = p.rcorr;
                    rec.rcZ3        = p.rcZ3;
                    rec.underruns   = p.underruns;
                    rec.recvPackets = p.recvPackets;
                    rec.sentPackets = opts.doSend() ? send.getSentPackets() : 0;
                    rec.latencyMs   = p.totalLatencyMs;
                    rec.bufMs       = p.effectiveBufMs;
                    rec.jitterMs    = p.jitterMs;
                    rec.lostFrames  = p.lostFrames;
                    rec.starvedFrames = p.starvedFrames;
                    rec.robustActive  = p.robustActive;
                    trace.push_back (rec);

                    if (p.primed) peerEverPrimed = true;
                    if (p.robustActive && robustOnAtSec < 0.0) robustOnAtSec = t;
                    if (robustWasOn && ! p.robustActive)       robustOffAtSec = t;
                    robustWasOn = p.robustActive;
                    if (p.fillFrames > peakFillFrames)
                        peakFillFrames = p.fillFrames;

                    // Fill-stability check (after settle): fill should
                    // stay within ~3× the sender period of the target.
                    if (blocksSinceStart > settlePeriods && p.primed)
                    {
                        const int target = p.effectiveBufMs * (int) opts.senderSampleRate / 1000
                                         + p.period / 2;
                        const int slack  = 3 * juce::jmax (1, p.period);
                        if (std::abs (p.fillFrames - target) > slack)
                            fillStable = false;
                    }
                }
                if (opts.verbose && ! peers.empty())
                {
                    const auto& p = peers.front();
                    std::cerr << "t=" << t
                              << " fill=" << p.fillFrames
                              << " rcorr=" << p.rcorr
                              << " z3=" << p.rcZ3
                              << " under=" << p.underruns
                              << " primed=" << p.primed
                              << " latMs=" << p.totalLatencyMs
                              << " jitMs=" << p.jitterMs
                              << " bufMs=" << p.effectiveBufMs
                              << " robust=" << p.robustActive
                              << " lost=" << p.lostFrames
                              << " recov=" << p.recoveredFrames
                              << " starved=" << p.starvedFrames
                              << " nacks=" << p.nacksSent
                              << "\n";
                }
                if (opts.role == "send")
                {
                    const double late = clockLateMaxMs.exchange (0.0), gap = sendGapMaxMs.exchange (0.0);
                    clockLateMaxAllMs = juce::jmax (clockLateMaxAllMs, late);
                    sendGapMaxAllMs   = juce::jmax (sendGapMaxAllMs, gap);
                    if (opts.verbose)
                        std::cerr << "t=" << t << " clockLateMaxMs=" << late << " sendGapMaxMs=" << gap << "\n";
                }
                if (opts.verbose && opts.role == "send")
                    std::cerr << "t=" << t
                              << " sent=" << send.getSentPackets()
                              << " targets=" << send.getActiveTargetCount()
                              << " nacksRx=" << send.getNacksReceived()
                              << " retx=" << send.getRetransmittedPackets()
                              << " overruns=" << send.getOverruns()
                              << "\n";
                nextSampleAt = t + 1.0;
            }
            ++blocksSinceStart;
            std::this_thread::sleep_for (std::chrono::milliseconds (50));
        }

        stopFlag.store (true, std::memory_order_release);
        if (senderT.joinable()) senderT.join();
        if (recvT.joinable())   recvT.join();
        if (gapT.joinable())    gapT.join();

        // Final snapshot.
        const auto peers = recv.snapshotPeers();
        if (! peers.empty())
        {
            const auto& p = peers.front();
            finalUnderruns   = p.underruns;
            finalRecvPackets = p.recvPackets;
            finalFillFrames  = p.fillFrames;
            finalRcorr       = p.rcorr;
            finalRcZ3        = p.rcZ3;
            finalRcNominal   = p.rcNominalRatio;
            finalGapFrames   = p.gapFrames;
            finalDroppedReorder = p.droppedReorder;
            finalStreamRestarts = p.streamRestarts;
            finalRecovered      = p.recoveredFrames;
            finalLost           = p.lostFrames;
            finalStarved        = p.starvedFrames;
            finalNacksSent      = p.nacksSent;
            finalJitterMs       = p.jitterMs;
            finalEffectiveBufMs = p.effectiveBufMs;
            finalAutoExtraMs    = p.autoExtraMs;
            finalLatencyMs      = p.totalLatencyMs;
            finalMeasuredBufMs  = p.measuredBufMs;
            finalRobustActive   = p.robustActive;
        }
        finalRetxPackets   = send.getRetransmittedPackets();
        finalNacksReceived = send.getNacksReceived();
        finalSentPackets   = send.getSentPackets();
        finalAudioOverruns = send.getOverruns();
        finalFastModeEntries = send.getFastModeEntries();
        finalFastModeActive  = send.isInFastMode();
    }

    // Capture analysis: fundamental-frequency check on channel 0. Used
    // by the `passthrough` scenario.
    double measureFundamentalHz (int channel) const
    {
        if (channel < 0 || channel >= (int) capture.size()) return -1.0;
        if (captureFramesNow < 4096) return -1.0;
        // Skip the first 5 s — covers priming + the rate loop's fast-bw
        // lock-in window during which the receiver's output is muted to
        // hide convergence transients.
        const int skip = (int) (opts.recvSampleRate * 5.0);
        if (skip + 4096 > captureFramesNow) return -1.0;
        // Goertzel-bin scan around expected (1 kHz on ch0, 1 kHz + 100·c
        // on chN). Find the bin with max magnitude in [500, 5000] Hz.
        const int N = 4096;
        const float* x = capture[(size_t) channel].data() + skip;
        double bestMag = -1.0;
        double bestHz  = -1.0;
        // 1-Hz bin resolution in the search range.
        for (double f = 500.0; f <= 5000.0; f += 1.0)
        {
            const double w = 2.0 * M_PI * f / opts.recvSampleRate;
            const double cw = std::cos (w);
            double s0 = 0.0, s1 = 0.0, s2 = 0.0;
            for (int n = 0; n < N; ++n)
            {
                s0 = x[n] + 2.0 * cw * s1 - s2;
                s2 = s1;
                s1 = s0;
            }
            const double mag = s1 * s1 + s2 * s2 - 2.0 * cw * s1 * s2;
            if (mag > bestMag) { bestMag = mag; bestHz = f; }
        }
        return bestHz;
    }

    // High-precision fundamental frequency measurement on one window.
    // Uses an FFT-magnitude spectrum and parabolic interpolation around
    // the peak bin to recover sub-bin precision. With N = 131072 at
    // 48 kHz, raw bin width = 0.366 Hz; parabolic fit on a clean sine
    // gives ≈ 1/100 bin precision = 4 mHz = 4 ppm at 1 kHz.
    double measurePreciseHzAt (int channel, int offsetSamples, int N) const
    {
        if (channel < 0 || channel >= (int) capture.size()) return -1.0;
        if (offsetSamples < 0 || offsetSamples + N > captureFramesNow) return -1.0;
        // N must be a power of two for juce::dsp::FFT.
        const int log2N = (int) std::round (std::log2 ((double) N));
        if ((1 << log2N) != N) return -1.0;

        std::vector<float> buf ((size_t) (2 * N), 0.0f);   // real-imag interleaved scratch
        const float* src = capture[(size_t) channel].data() + offsetSamples;
        // Hann window: with a rectangular one the parabolic fit below is off
        // by a fraction of a bin that depends on where the tone falls
        // between bins (~0.6 cent at 1 kHz with N = 32768).
        for (int n = 0; n < N; ++n)
            buf[(size_t) n] = src[n] * (float) (0.5 - 0.5 * std::cos (2.0 * M_PI * n / N));

        juce::dsp::FFT fft (log2N);
        // Frequency-only forward transform: writes magnitudes into buf[0..N/2-1].
        fft.performFrequencyOnlyForwardTransform (buf.data());

        const double sr = opts.recvSampleRate;
        const int    loBin = juce::jmax (1, (int) std::floor (500.0  * N / sr));
        const int    hiBin = juce::jmin (N / 2 - 2,
                                         (int) std::ceil  (5000.0 * N / sr));
        int    peakBin = loBin;
        float  peakMag = 0.0f;
        for (int b = loBin; b <= hiBin; ++b)
        {
            const float m = buf[(size_t) b];
            if (m > peakMag) { peakMag = m; peakBin = b; }
        }
        if (peakBin <= 0 || peakBin >= N / 2 - 1)
            return (double) peakBin * sr / (double) N;

        // Parabolic interpolation on log magnitudes: a Hann main lobe is close to a parabola
        // in dB, so the vertex lands within ~1 % of a bin.
        const double y0 = std::log (buf[(size_t) (peakBin - 1)] + 1e-30);
        const double y1 = std::log (buf[(size_t) peakBin] + 1e-30);
        const double y2 = std::log (buf[(size_t) (peakBin + 1)] + 1e-30);
        const double denom = y0 - 2.0 * y1 + y2;
        const double delta = (std::abs (denom) > 1e-30)
                                ? 0.5 * (y0 - y2) / denom : 0.0;
        return ((double) peakBin + delta) * sr / (double) N;
    }

    // RMS of the last `seconds` of captured output on one channel. The
    // host-event scenarios use it to tell "audio came back" from "silent
    // after the event". A 0.5-amplitude sine reads ~0.354.
    double tailRms (int channel, double seconds) const
    {
        if (channel < 0 || channel >= (int) capture.size()) return -1.0;
        const int n = juce::jmin (captureFramesNow, (int) (opts.recvSampleRate * seconds));
        if (n <= 0) return -1.0;
        const float* x = capture[(size_t) channel].data() + (captureFramesNow - n);
        double acc = 0.0;
        for (int i = 0; i < n; ++i) acc += (double) x[i] * (double) x[i];
        return std::sqrt (acc / (double) n);
    }

    // Measure fundamental frequency in `numWindows` evenly-spaced
    // non-overlapping windows of size N starting after `skipSec` of
    // priming. Returns the array of measured Hz; empty on insufficient
    // capture.
    std::vector<double> measurePreciseHzWindowed (int channel, int N,
                                                  int numWindows,
                                                  double skipSec) const
    {
        std::vector<double> out;
        if (channel < 0 || channel >= (int) capture.size()) return out;
        const int skip = (int) (opts.recvSampleRate * skipSec);
        if (skip + N > captureFramesNow) return out;

        const int usableStart = skip;
        const int usableEnd   = captureFramesNow - N;
        if (usableEnd <= usableStart) return out;

        // Distribute numWindows starts evenly across the usable range,
        // ensuring non-overlap (start_i+1 - start_i >= N).
        const int span     = usableEnd - usableStart;
        const int strideMin = N;
        if (numWindows < 1) numWindows = 1;
        if (numWindows > 1)
        {
            const int maxNumWindows = juce::jmax (1, span / strideMin + 1);
            if (numWindows > maxNumWindows) numWindows = maxNumWindows;
        }

        out.reserve ((size_t) numWindows);
        for (int w = 0; w < numWindows; ++w)
        {
            const int offset = usableStart
                             + (numWindows == 1 ? span / 2
                                                : (int) ((double) w
                                                         * (span - strideMin)
                                                         / (double) (numWindows - 1)));
            const double f = measurePreciseHzAt (channel, offset, N);
            if (f > 0.0) out.push_back (f);
        }
        return out;
    }
};

// ---------------------------------------------------------------------------
// Scenario configurations. Each scenario tweaks Options.
// ---------------------------------------------------------------------------
struct Scenario
{
    const char* name;
    void (*config) (Options&);
    const char* docstring;
};

void scn_smoke (Options& o)
{
    if (o.durationSec <= 0.0) o.durationSec = 5.0;
}
void scn_passthrough (Options& o)
{
    if (o.durationSec <= 0.0) o.durationSec = 10.0;
}
void scn_pitch_stability (Options& o)
{
    // Long-window pitch stability check. Run at matched rate for 60 s
    // and capture the entire receiver output so the harness can run
    // multiple FFTs across the duration and verify the fundamental
    // doesn't drift or wobble. Capture buffer is sized to the full
    // duration (60 s × 4 ch × float = 46 MB at 48 k — fine).
    if (o.durationSec   <= 0.0) o.durationSec   = 60.0;
    if (o.captureSeconds < o.durationSec) o.captureSeconds = o.durationSec;
}
void scn_drift_match (Options& o)
{
    if (o.durationSec <= 0.0) o.durationSec = 30.0;
}
void scn_drift_small (Options& o)
{
    // Both sides REPORT 48 kHz. Receiver's wallclock paces 200 ppm fast.
    // From the loop's POV: we consume input slightly faster than the
    // sender provides. Loop must drive rcorr DOWN to consume less per
    // output. Expected steady-state rcorr = sender/recv = 1/1.0002.
    if (o.durationSec <= 0.0) o.durationSec = 60.0;
    if (o.recvPaceSampleRate <= 0.0)
        o.recvPaceSampleRate = 48000.0 * (1.0 + 200.0e-6);
}
void scn_drift_large (Options& o)
{
    // ±2000 ppm — well within the ±5% clamp, must converge.
    if (o.durationSec <= 0.0) o.durationSec = 60.0;
    if (o.recvPaceSampleRate <= 0.0)
        o.recvPaceSampleRate = 48000.0 * (1.0 + 2000.0e-6);
}
void scn_drift_extreme (Options& o)
{
    // ±60000 ppm — past the 50000 ppm clamp. Loop pins at the extreme;
    // verify it doesn't crash, leak, or loop infinitely on anti-windup.
    if (o.durationSec <= 0.0) o.durationSec = 30.0;
    if (o.recvPaceSampleRate <= 0.0)
        o.recvPaceSampleRate = 48000.0 * (1.0 + 60000.0e-6);
}
void scn_burst (Options& o)
{
    if (o.durationSec <= 0.0)      o.durationSec = 60.0;
    if (o.burstMultiplier == 1.0)  o.burstMultiplier = 2.0;
    if (o.burstDurationSec <= 0.0) o.burstDurationSec = 5.0;
}
void scn_channel_change (Options& o)
{
    // Channel-change is implemented in the run() override, not via Options
    // alone. Default duration kept short.
    if (o.durationSec <= 0.0) o.durationSec = 30.0;
}
void scn_reconnect (Options& o)
{
    if (o.durationSec <= 0.0) o.durationSec = 60.0;
}
void scn_tail (Options& o, double defaultDuration)
{
    if (o.durationSec <= 0.0) o.durationSec = defaultDuration;
    if (o.captureSeconds < o.durationSec) o.captureSeconds = o.durationSec;
    o.tailCheck = true;
}
void scn_reprepare (Options& o)
{
    // Host re-activates the sender (setActive off/on) with unchanged
    // settings. The stream must carry on: the frame count may not rewind
    // under the same sender UID.
    scn_tail (o, 18.0);
    if (o.reprepareAtSec < 0.0) o.reprepareAtSec = 6.0;
}
void scn_stall (Options& o)
{
    // Host stops calling processBlock for 50 ms (overloaded machine), then
    // carries on. Same gap as `reprepare` without the re-prepare.
    scn_tail (o, 18.0);
    if (o.stallAtSec < 0.0) o.stallAtSec = 6.0;
}
void scn_split_fast_mode (Options& o)
{
    // 0.5 s of 8x pre-render trips the sender's anticipative-render
    // detector; afterwards the host runs at realtime but pushes every
    // period as 4 back-to-back calls. The detector has to notice the
    // realtime pacing and resume sending.
    scn_tail (o, 12.0);
    if (o.senderPeriod == 64)     o.senderPeriod = 256;
    if (o.splitCalls <= 1)        o.splitCalls = 4;
    if (o.burstMultiplier == 1.0) o.burstMultiplier = 8.0;
    if (o.burstDurationSec <= 0.0) o.burstDurationSec = 0.5;
}
void scn_bunch_fast_mode (Options& o)
{
    // Same burst, then a device period of 4 full-size blocks processed
    // back-to-back: fast, fast, fast, slow. Judged per block, the fast ones
    // reset the exit count every period and the sender never resumed.
    scn_tail (o, 12.0);
    if (o.senderPeriod == 64)      o.senderPeriod = 128;
    if (o.bunchCalls <= 1)         o.bunchCalls = 4;
    if (o.burstMultiplier == 1.0)  o.burstMultiplier = 16.0;
    if (o.burstDurationSec <= 0.0) o.burstDurationSec = 0.5;
}
void scn_counter_rewind (Options& o)
{
    // Sender frame count jumps back to 0 under the same UID (what older
    // senders did on every prepareToPlay). Receiver must re-align.
    scn_tail (o, 18.0);
    if (o.rewindAtSec < 0.0) o.rewindAtSec = 6.0;
}
void scn_counter_wrap (Options& o)
{
    // 32-bit wire frame count wraps ~6 s into the run.
    scn_tail (o, 18.0);
    if (o.counterStart < 0.0)
        o.counterStart = 4294967296.0 - 6.0 * o.senderSampleRate;
}
void scn_wifi (Options& o)
{
    // A Wi-Fi-like link: steady jitter, scattered loss in short bursts, and
    // a periodic stall (channel scan, power save, roam) after which the
    // access point delivers what it held. Whatever the caller set explicitly
    // wins; run it with --robust 0 and --robust 1 to compare.
    if (o.durationSec <= 0.0)  o.durationSec = 30.0;
    if (o.captureSeconds < o.durationSec) o.captureSeconds = o.durationSec;
    if (! o.impaired())
    {
        o.lossPct       = 1.0;
        o.lossBurstMs   = 3.0;
        o.netJitterMs   = 10.0;
        o.netStallEvery = 7.0;
        o.netStallMs    = 80.0;
    }
}
void scn_soak (Options& o)
{
    if (o.durationSec <= 0.0) o.durationSec = 14400.0;  // 4 hours
}

const Scenario kScenarios[] = {
    { "smoke",          scn_smoke,          "5 s minimal connect + audio" },
    { "passthrough",    scn_passthrough,    "10 s sine fidelity check" },
    { "pitch_stability",scn_pitch_stability,"60 s long-term pitch-stability FFT" },
    { "drift_match",    scn_drift_match,    "30 s matched SR" },
    { "drift_small",    scn_drift_small,    "60 s ~200 ppm mismatch" },
    { "drift_large",    scn_drift_large,    "60 s ~2000 ppm mismatch" },
    { "drift_extreme",  scn_drift_extreme,  "30 s ~50000 ppm (past clamp)" },
    { "burst",          scn_burst,          "60 s with 5 s @ 2× burst" },
    { "channel_change", scn_channel_change, "30 s with mid-stream chan change" },
    { "reconnect",      scn_reconnect,      "60 s of connect/disconnect cycles" },
    { "reprepare",      scn_reprepare,      "18 s with sender re-prepare at 6 s" },
    { "stall",          scn_stall,          "18 s with a 50 ms sender stall at 6 s" },
    { "split_fast_mode",scn_split_fast_mode,"12 s pre-render burst then split periods" },
    { "bunch_fast_mode",scn_bunch_fast_mode,"12 s pre-render burst then bunched blocks" },
    { "counter_rewind", scn_counter_rewind, "18 s with frame counter reset at 6 s" },
    { "counter_wrap",   scn_counter_wrap,   "18 s with 32-bit frame counter wrap at ~6 s" },
    { "wifi",           scn_wifi,           "30 s lossy / jittery / stalling link" },
    { "soak",           scn_soak,           "4 h matched-rate soak" },
};

const Scenario* findScenario (const juce::String& name)
{
    for (const auto& s : kScenarios)
        if (name == s.name) return &s;
    return nullptr;
}

// ---------------------------------------------------------------------------
// Metrics JSON output. Keep the shape stable so the pytest wrapper can
// rely on it across versions.
// ---------------------------------------------------------------------------
void writeMetricsJson (const Driver& d, double measuredFreqCh0Hz,
                       const std::vector<double>& fundHzWindows,
                       double tailRmsCh0 = -1.0, double tailHzCh0 = -1.0,
                       double dropoutMs = -1.0, int clicks = -1)
{
    if (d.opts.metricsOut.isEmpty()) return;

    juce::DynamicObject::Ptr root = new juce::DynamicObject();
    root->setProperty ("scenario",          d.opts.scenario);
    root->setProperty ("role",              d.opts.role);
    root->setProperty ("duration_sec",      d.opts.durationSec);
    root->setProperty ("sender_sample_rate", d.opts.senderSampleRate);
    root->setProperty ("recv_sample_rate",   d.opts.recvSampleRate);
    root->setProperty ("sender_pace_sr",     d.opts.effectiveSenderPace());
    root->setProperty ("recv_pace_sr",       d.opts.effectiveRecvPace());
    root->setProperty ("sender_period",      d.opts.senderPeriod);
    root->setProperty ("recv_period",        d.opts.recvPeriod);
    root->setProperty ("channels",           d.opts.channels);

    root->setProperty ("internal_error",     d.internalError);
    root->setProperty ("error_message",      d.errorMsg);
    root->setProperty ("peer_ever_primed",   d.peerEverPrimed);

    root->setProperty ("underruns",          (juce::int64) d.finalUnderruns);
    root->setProperty ("audio_overruns",     (juce::int64) d.finalAudioOverruns);
    root->setProperty ("gap_frames",         (juce::int64) d.finalGapFrames);
    root->setProperty ("recv_packets",       (juce::int64) d.finalRecvPackets);
    root->setProperty ("sent_packets",       (juce::int64) d.finalSentPackets);

    root->setProperty ("final_fill_frames",  d.finalFillFrames);
    root->setProperty ("peak_fill_frames",   d.peakFillFrames);
    root->setProperty ("fill_stable",        d.fillStable);

    root->setProperty ("final_rcorr",        d.finalRcorr);
    root->setProperty ("final_rcZ3",         d.finalRcZ3);
    root->setProperty ("final_rcNominalRatio", d.finalRcNominal);

    root->setProperty ("measured_fundamental_hz", measuredFreqCh0Hz);

    root->setProperty ("dropped_reorder",      (juce::int64) d.finalDroppedReorder);
    root->setProperty ("stream_restarts",      (juce::int64) d.finalStreamRestarts);
    root->setProperty ("fast_mode_entries",    (juce::int64) d.finalFastModeEntries);
    root->setProperty ("fast_mode_active_end", d.finalFastModeActive);
    // -1 when the scenario doesn't request a tail check.
    root->setProperty ("tail_rms_ch0",         tailRmsCh0);
    root->setProperty ("tail_fundamental_hz",  tailHzCh0);

    // Robust-mode / impairment metrics. dropout_ms and clicks are -1 unless
    // the run was impaired (they need the whole run captured).
    root->setProperty ("robust",               d.opts.robust != 0);
    root->setProperty ("robust_active",        d.finalRobustActive);
    root->setProperty ("robust_on_at_sec",     d.robustOnAtSec);
    root->setProperty ("robust_off_at_sec",    d.robustOffAtSec);
    root->setProperty ("measured_buf_ms",      d.finalMeasuredBufMs);
    root->setProperty ("dropout_ms",           dropoutMs);
    // When the receiver's output first carried the test tone: the end of the
    // start-up mute. -1 if it never did within the captured part of the run.
    {
        double firstAudioSec = -1.0;
        if (! d.capture.empty() && d.opts.recvSampleRate > 0)
        {
            const int sr  = (int) d.opts.recvSampleRate;
            const int win = juce::jmax (1, sr / 200);
            const float* x = d.capture[0].data();
            for (int i = 0; i + win <= d.captureFramesNow; i += win)
            {
                double acc = 0.0;
                for (int k = 0; k < win; ++k) acc += (double) x[i + k] * (double) x[i + k];
                if (std::sqrt (acc / win) > 0.1) { firstAudioSec = (double) i / sr; break; }
            }
        }
        root->setProperty ("first_audio_sec", firstAudioSec);
    }
    root->setProperty ("clicks",               clicks);
    root->setProperty ("recovered_frames",     (juce::int64) d.finalRecovered);
    root->setProperty ("lost_frames",          (juce::int64) d.finalLost);
    root->setProperty ("starved_frames",       (juce::int64) d.finalStarved);
    root->setProperty ("nacks_sent",           (juce::int64) d.finalNacksSent);
    root->setProperty ("nacks_received",       (juce::int64) d.finalNacksReceived);
    root->setProperty ("retx_packets",         (juce::int64) d.finalRetxPackets);
    root->setProperty ("jitter_ms",            d.finalJitterMs);
    root->setProperty ("effective_buf_ms",     d.finalEffectiveBufMs);
    root->setProperty ("auto_extra_ms",        d.finalAutoExtraMs);
    root->setProperty ("latency_ms",           d.finalLatencyMs);
    root->setProperty ("proxy_dropped",        (juce::int64) (d.proxy ? d.proxy->dropped.load() : 0));
    root->setProperty ("proxy_forwarded",      (juce::int64) (d.proxy ? d.proxy->forwarded.load() : 0));

    // Per-window fundamental frequency (channel 0) for the long-term
    // pitch-stability test. Empty for scenarios that don't request it.
    juce::Array<juce::var> fundArr;
    for (double f : fundHzWindows) fundArr.add (juce::var (f));
    root->setProperty ("fundamental_hz_windows", fundArr);

    // Trace as an array of objects. Pytest can use these for ramp/converge
    // analysis.
    juce::Array<juce::var> trace;
    for (const auto& t : d.trace)
    {
        juce::DynamicObject::Ptr e = new juce::DynamicObject();
        e->setProperty ("t",            t.t);
        e->setProperty ("fillFrames",   t.fillFrames);
        e->setProperty ("rcorr",        t.rcorr);
        e->setProperty ("rcZ3",         t.rcZ3);
        e->setProperty ("underruns",    (juce::int64) t.underruns);
        e->setProperty ("recvPackets",  (juce::int64) t.recvPackets);
        e->setProperty ("sentPackets",  (juce::int64) t.sentPackets);
        e->setProperty ("latencyMs",    t.latencyMs);
        e->setProperty ("bufMs",        t.bufMs);
        e->setProperty ("jitterMs",     t.jitterMs);
        e->setProperty ("lost",         (juce::int64) t.lostFrames);
        e->setProperty ("starved",      (juce::int64) t.starvedFrames);
        e->setProperty ("robust",       t.robustActive);
        trace.add (juce::var (e.get()));
    }
    root->setProperty ("trace", trace);

    juce::var v (root.get());
    juce::File out (d.opts.metricsOut);
    out.replaceWithText (juce::JSON::toString (v, true));
}

}  // namespace

// ---------------------------------------------------------------------------
// RtWake self-test (--rtwake-test): signals while the waiter is awake must
// not leave posts behind, or later waits stop sleeping. Exit 0 = pass.
// ---------------------------------------------------------------------------
int runRtWakeTest()
{
    mcfx::net::RtWake wake;

    // Signal while the waiter is awake: each wait() finds the flag set.
    for (int i = 0; i < 100; ++i)
    {
        wake.signal();
        wake.wait (50);
    }

    // Nothing signalled now, so each wait must sleep for its timeout.
    constexpr int kTimeoutMs = 20;
    for (int i = 0; i < 3; ++i)
    {
        const auto t0 = std::chrono::steady_clock::now();
        wake.wait (kTimeoutMs);
        const auto ms = std::chrono::duration<double, std::milli> (
                            std::chrono::steady_clock::now() - t0).count();
        if (ms < kTimeoutMs / 2)
        {
            std::cerr << "rtwake: wait " << i << " returned after " << ms
                      << " ms with nothing signalled (timeout " << kTimeoutMs << " ms)\n";
            return 1;
        }
    }

    // And a signal still wakes a sleeping waiter early.
    std::thread signaller ([&wake] {
        std::this_thread::sleep_for (std::chrono::milliseconds (10));
        wake.signal();
    });
    const auto t0 = std::chrono::steady_clock::now();
    wake.wait (2000);
    const auto ms = std::chrono::duration<double, std::milli> (
                        std::chrono::steady_clock::now() - t0).count();
    signaller.join();
    if (ms > 1000)
    {
        std::cerr << "rtwake: signal did not wake the waiter (" << ms << " ms)\n";
        return 1;
    }

    std::cerr << "rtwake: ok\n";
    return 0;
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------
int main (int argc, char** argv)
{
    if (argc == 2 && std::strcmp (argv[1], "--rtwake-test") == 0)
        return runRtWakeTest();

    Options opts;
    if (! parseArgs (argc, argv, opts)) return 2;

    const auto* scenario = findScenario (opts.scenario);
    if (scenario == nullptr)
    {
        std::cerr << "unknown scenario: " << opts.scenario.toStdString() << "\n";
        std::cerr << "available scenarios:\n";
        for (const auto& s : kScenarios)
            std::cerr << "  " << s.name << " — " << s.docstring << "\n";
        return 2;
    }
    scenario->config (opts);
    // Damage is measured over the whole run, so all of it has to be captured.
    if ((opts.impaired() || opts.remote()) && opts.captureSeconds < opts.durationSec)
        opts.captureSeconds = opts.durationSec;

    std::cerr << "mcfx_net_loopback_test scenario=" << opts.scenario.toStdString()
              << " duration=" << opts.durationSec << "s"
              << " senderSR=" << opts.senderSampleRate
              << " recvSR=" << opts.recvSampleRate
              << " senderPeriod=" << opts.senderPeriod
              << " recvPeriod=" << opts.recvPeriod
              << " channels=" << opts.channels
              << " burstMultiplier=" << opts.burstMultiplier
              << " burstDurationSec=" << opts.burstDurationSec
              << "\n";

    Driver d (opts);
    if (! d.setup())
    {
        d.internalError = true;
        std::cerr << "setup failed: " << d.errorMsg.toStdString() << "\n";
        writeMetricsJson (d, -1.0, {});
        return 1;
    }

    d.run();

    const double measuredHz = (opts.scenario == "passthrough"
                               || opts.scenario == "pitch_stability")
                                ? d.measureFundamentalHz (0) : -1.0;

    // Long-term pitch stability — only for the pitch_stability scenario.
    // 131072 = 2^17 samples (~2.7 s at 48 kHz). 8 non-overlapping windows
    // span ~22 s of audio; we skip the first 5 s to give the rate loop
    // time to settle past its fast-bw lock-in phase.
    std::vector<double> fundHzWindows;
    if (opts.scenario == "pitch_stability")
        fundHzWindows = d.measurePreciseHzWindowed (0, 131072, 8, 5.0);
    else if (opts.role == "recv" || opts.impaired())   // ~0.7 s windows across the run: pitch wobble
        fundHzWindows = d.measurePreciseHzWindowed (0, 32768, 400, 6.0);

    // Tail check: last 3 s RMS and a ~2.7 s FFT ending at the last frame.
    double tailRmsCh0 = -1.0, tailHzCh0 = -1.0;
    if (opts.tailCheck)
    {
        tailRmsCh0 = d.tailRms (0, 3.0);
        constexpr int kTailN = 131072;
        if (d.captureFramesNow >= kTailN)
            tailHzCh0 = d.measurePreciseHzAt (0, d.captureFramesNow - kTailN, kTailN);
    }

    // Audible damage, skipping the first 6 s (priming, lock-in mute, and the
    // robust-mode buffer target settling on the measured jitter).
    double dropoutMs = -1.0; int clicks = -1;
    if (opts.impaired() || opts.role == "recv")
    {
        d.measureDamage (0, 6.0, dropoutMs, clicks);
        if (opts.role == "recv" && opts.channels > 1)
        {
            double lastMs = -1.0; int lastClicks = -1;
            d.measureDamage (opts.channels - 1, 6.0, lastMs, lastClicks);
            dropoutMs = juce::jmax (dropoutMs, lastMs);
            clicks    = juce::jmax (clicks, lastClicks);
        }
    }

    d.teardown();

    std::cerr << "DONE underruns=" << d.finalUnderruns
              << " peakFill=" << d.peakFillFrames
              << " finalFill=" << d.finalFillFrames
              << " finalRcorr=" << d.finalRcorr
              << " finalRcZ3=" << d.finalRcZ3
              << " sentPkts=" << d.finalSentPackets
              << " recvPkts=" << d.finalRecvPackets
              << " reorderDrop=" << d.finalDroppedReorder
              << " restarts=" << d.finalStreamRestarts
              << " fastModeEntries=" << d.finalFastModeEntries
              << " tailRms=" << tailRmsCh0
              << " tailHz=" << tailHzCh0
              << "\n";
    if (opts.role == "send")
        std::cerr << "SENDER clockLateMaxMs=" << d.clockLateMaxAllMs
                  << " sendGapMaxMs=" << d.sendGapMaxAllMs << "\n";
    if (opts.impaired() || opts.robust || opts.remote())
        std::cerr << "NET robust=" << opts.robust
                  << " active=" << (d.finalRobustActive ? 1 : 0)
                  << " onAt=" << d.robustOnAtSec
                  << " offAt=" << d.robustOffAtSec
                  << " measBufMs=" << d.finalMeasuredBufMs
                  << " dropoutMs=" << dropoutMs
                  << " clicks=" << clicks
                  << " gapFrames=" << d.finalGapFrames
                  << " recovered=" << d.finalRecovered
                  << " lost=" << d.finalLost
                  << " starved=" << d.finalStarved
                  << " nacks=" << d.finalNacksSent
                  << " retxPkts=" << d.finalRetxPackets
                  << " jitterMs=" << d.finalJitterMs
                  << " bufMs=" << d.finalEffectiveBufMs
                  << " (+" << d.finalAutoExtraMs << ")"
                  << " latencyMs=" << d.finalLatencyMs
                  << " proxyDropped=" << (d.proxy ? d.proxy->dropped.load() : 0)
                  << "\n";

    writeMetricsJson (d, measuredHz, fundHzWindows, tailRmsCh0, tailHzCh0, dropoutMs, clicks);
    return 0;
}
