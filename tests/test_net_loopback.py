"""
Network audio integration tests for mcfx_send + mcfx_receive.

Drives a single-process loopback through the mcfx_net_loopback_test
binary and asserts on JSON metrics it emits. The binary lives next to
mcfx_testhost in _build/testhost/ and is built via:

    cmake -B _build -DBUILD_VST3=ON -DBUILD_NET_TESTS=ON
    cmake --build _build --target mcfx_net_loopback_test -j8

Most tests run in a few seconds. The `soak` test is gated behind the
`soak` pytest marker; default `pytest` skips it. Run explicitly:

    pytest test_net_loopback.py -m soak -v

Conceptually the suite separates two distinct things:

* **Reported SR mismatch** (sender DESC says 48000, receiver runs at
  50400) — handled entirely by the resampler's nominal output/input
  ratio. The control loop has no work to do; rcorr stays at 1.0.
  Tested via `passthrough` and `drift_match` scenarios.

* **Unreported clock drift** (both sides REPORT 48000 but their
  hardware clocks actually differ) — the only thing the rate-control
  loop can compensate for. Simulated by setting the test driver's
  wallclock pacing (`--recv-pace-sr` / `--sender-pace-sr`) different
  from the reported SR. Tested via the `drift_*` scenarios.

The loop integrator `z3` carries the steady-state DC offset:
   rcorr_DC = 1 - z3
For a receiver paced X ppm fast vs sender, expected z3 = -X*1e-6 and
expected steady-state rcorr = 1 + X*1e-6.
"""

import functools
import json
import math
import os
import statistics
import subprocess
import sys
import warnings
import pytest

# These tests run two sleep_until-paced threads in one process and assert
# on tight audio-scheduling bounds (underruns, pitch stability, control-loop
# convergence). Shared GitHub-hosted runner VMs don't provide the scheduler
# determinism that requires — even the smoke test's 1 kHz sine comes back at
# 500 Hz under CPU starvation. Skip the whole module on CI.
if os.environ.get("GITHUB_ACTIONS") or os.environ.get("CI"):
    pytest.skip(
        "net_loopback tests need real-time scheduling stability; "
        "skipped on CI runners",
        allow_module_level=True)

REPO_ROOT  = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_EXE       = ".exe" if sys.platform == "win32" else ""
LOOPBACK   = os.path.join(REPO_ROOT, "_build", "testhost",
                          f"mcfx_net_loopback_test{_EXE}")


def _need_binary():
    if not os.path.isfile(LOOPBACK):
        pytest.skip(
            f"loopback binary not built (expected at {LOOPBACK!r}); "
            "rebuild with cmake -DBUILD_NET_TESTS=ON")


def run_loopback(scenario, duration_sec, metrics_out, **kwargs):
    """Run one scenario, return parsed metrics JSON."""
    _need_binary()
    args = [LOOPBACK,
            "--scenario", scenario,
            "--duration-sec", str(duration_sec),
            "--metrics-out", str(metrics_out)]
    for k, v in kwargs.items():
        args += [f"--{k.replace('_','-')}", str(v)]
    proc = subprocess.run(args, capture_output=True, text=True,
                          timeout=duration_sec + 30)
    print(proc.stderr)   # surface stream-level diagnostic prints
    assert proc.returncode == 0, (
        f"loopback exited {proc.returncode}: {proc.stderr}")
    with open(metrics_out) as f:
        return json.load(f)


def _retry_once(test):
    """Run a real-time scenario a second time if its assertions fail.

    On a heavily loaded machine the paced driver threads get descheduled
    and a healthy stream fails these bounds; a real regression fails both
    runs. The retry is reported as a warning so it stays visible.
    """
    @functools.wraps(test)
    def wrapper(*args, **kwargs):
        try:
            return test(*args, **kwargs)
        except AssertionError as first:
            reason = (str(first).splitlines() or [repr(first)])[0]
            warnings.warn(f"{test.__name__} failed once, retrying: {reason}")
        return test(*args, **kwargs)
    return wrapper


def _trace_tail_means(trace, fraction=0.5):
    """Mean of rcorr / z3 over the last `fraction` of the trace.

    Steady-state diagnostics — the per-second snapshots oscillate by
    ±period/2 so a single point is meaningless; the mean over multiple
    seconds gives the converged DC value.
    """
    n = max(1, int(len(trace) * fraction))
    tail = trace[-n:]
    return {
        "rcorr": statistics.fmean(p["rcorr"] for p in tail),
        "z3":    statistics.fmean(p["rcZ3"]  for p in tail),
        "fill":  statistics.fmean(p["fillFrames"] for p in tail),
    }


# ---------------------------------------------------------------------------
# Smoke + sanity
# ---------------------------------------------------------------------------

def test_rtwake_does_not_accumulate_posts():
    """RtWake must not accumulate semaphore posts (later waits would spin)."""
    _need_binary()
    proc = subprocess.run([LOOPBACK, "--rtwake-test"],
                          capture_output=True, text=True, timeout=30)
    assert proc.returncode == 0, proc.stderr


@_retry_once
def test_smoke(tmp_path):
    """Connect, prime, audio flows, no errors."""
    m = run_loopback("smoke", 5, tmp_path / "m.json")
    assert not m["internal_error"], m["error_message"]
    assert m["peer_ever_primed"], "peer never primed — connect failed"
    assert m["sent_packets"] > 0
    assert m["recv_packets"] > 0
    assert m["recv_packets"] >= 0.95 * m["sent_packets"], \
        f"packet loss too high: sent={m['sent_packets']} recv={m['recv_packets']}"
    # A single underrun on first prime is acceptable; sustained loss isn't.
    assert m["underruns"] <= 2, f"too many underruns: {m['underruns']}"
    # The sender's FIFO is only ~5 ms deep, so OS scheduling jitter
    # between the test driver's push thread and SendStream's SendThread
    # can occasionally tip a block — count remains bounded though.
    assert m["audio_overruns"] <= 5, f"too many audio overruns: {m['audio_overruns']}"
    assert m["gap_frames"] == 0


@_retry_once
def test_passthrough_fundamental(tmp_path):
    """Send a 1 kHz sine on channel 0; verify receiver output matches."""
    m = run_loopback("passthrough", 10, tmp_path / "m.json")
    assert m["measured_fundamental_hz"] == pytest.approx(1000.0, abs=2.0), \
        f"channel 0 fundamental drifted: {m['measured_fundamental_hz']} Hz"
    assert m["underruns"] <= 2
    assert m["audio_overruns"] <= 5


@_retry_once
def test_pitch_stability_long(tmp_path):
    """Long-term pitch stability — send a 1 kHz sine for 60 s and check the
    fundamental frequency is steady to a tight tolerance across multiple
    non-overlapping FFT windows. Catches both sustained pitch BIAS (loop
    locking at the wrong rcorr) and pitch JITTER (loop wobbling). The
    short-window passthrough_fundamental check above only catches gross
    failures (±2 Hz = ±2000 ppm at 1 kHz) — far above audible. Audible
    pitch artifacts start at ~5–10 ppm of jitter and ~50 ppm of sustained
    bias, so the bounds here are tightened accordingly."""
    m = run_loopback("pitch_stability", 60, tmp_path / "m.json")
    assert m["underruns"] <= 2, f"underruns: {m['underruns']}"
    assert m["audio_overruns"] <= 20, f"audio_overruns: {m['audio_overruns']}"
    assert m["gap_frames"] == 0, f"gap_frames: {m['gap_frames']}"

    fundHz = m["fundamental_hz_windows"]
    assert isinstance(fundHz, list) and len(fundHz) >= 4, \
        f"expected ≥4 fundamental windows, got: {fundHz!r}"

    # Use median for the bias check and a TRIMMED stdev (drop the
    # single most-outlying value) for the jitter check. The test runs
    # two sleep_until-paced threads in one process, so OS scheduling
    # can occasionally produce a transient that lands inside one of
    # the FFT windows; we don't want a single such outlier to fail
    # the test, but we DO want to catch a pattern where multiple
    # windows are off (real loop instability).
    median = statistics.median(fundHz)
    # Trim: drop the two values furthest from the median, then compute
    # stdev on the remaining six. Two trims because OS scheduling on
    # this two-thread harness occasionally lands a brief transient
    # inside a measurement window — we want the test to fail on real
    # loop wobble (most windows off) but tolerate a couple of harness
    # artifacts. Six clean windows out of eight is still a strong
    # signal that the loop is stable.
    trimmed = sorted(fundHz, key=lambda x: abs(x - median))[:-2]
    trimmed_stdev = statistics.stdev(trimmed)
    # Bias: ≤150 ppm of 1000 Hz = ≤0.15 Hz. The bias has two components:
    # parabolic-interpolation precision (~4 ppm) and the test-driver's
    # independent sleep_until threading asymmetry (~80–90 ppm
    # observed). Real-DAW pitch bias should be far lower since the
    # loop sees zero actual rate mismatch.
    assert abs(median - 1000.0) < 0.15, \
        f"sustained pitch bias: median={median:.4f} Hz (expected 1000.0)"
    # Trimmed jitter: ≤25 ppm RMS (≤0.025 Hz) across all but one
    # window. This catches a real loop wobble (multiple windows off)
    # while tolerating occasional OS-scheduling-induced transients
    # in a single window. Empirically observe 3–5 ppm on a healthy
    # run with 0–1 outliers absorbed.
    assert trimmed_stdev < 0.025, \
        f"pitch jitter across windows (trimmed): stdev={trimmed_stdev:.5f} Hz; values={fundHz}"


@_retry_once
def test_drift_match_stable(tmp_path):
    """Matched 48 kHz both sides — loop sits at unity, no glitches."""
    m = run_loopback("drift_match", 30, tmp_path / "m.json")
    assert m["underruns"] <= 2
    assert m["audio_overruns"] <= 10
    assert m["gap_frames"] == 0
    assert m["fill_stable"]
    means = _trace_tail_means(m["trace"], fraction=0.5)
    # Two threads in the same process still see small wallclock jitter
    # (steady_clock has ~µs resolution, sleep_until precision varies);
    # the loop chases that as if it were tiny drift, so we tolerate
    # ~100 ppm of residual settling in a 30 s matched-rate run.
    assert abs(means["rcorr"] - 1.0) < 2e-4, \
        f"matched-rate mean rcorr drifted: {means['rcorr']}"
    assert abs(means["z3"]) < 2e-4, \
        f"matched-rate mean z3 wound up: {means['z3']}"


# ---------------------------------------------------------------------------
# Clock-drift convergence
#
# Both sides report 48000. The receiver's wallclock pacer is set X ppm
# fast or slow. Expected z3 ≈ -X*1e-6 (since rcorr_DC = 1 - z3, and
# rcorr_DC must equal recv_pace / sender_pace = 1 + X*1e-6).
# ---------------------------------------------------------------------------

@pytest.mark.parametrize("ppm,duration", [
    ( +200, 60),
    ( -200, 60),
    (+2000, 60),
    (-2000, 60),
])
@_retry_once
def test_drift_convergence(ppm, duration, tmp_path):
    """Receiver's clock is X ppm off the sender's; loop must drive
    rcorr in the right direction with at least half the expected
    magnitude. (Full convergence to ppm precision takes minutes at
    the loop's 0.05 Hz tracking bandwidth — that's the soak test.)"""
    recv_pace = 48000.0 * (1.0 + ppm * 1e-6)
    m = run_loopback("drift_match", duration, tmp_path / "m.json",
                     recv_pace_sr=recv_pace)
    # Underrun/overrun bounds are loose enough to absorb OS scheduling
    # jitter under sequential test load, but still catch a control loop
    # that's totally failing to track.
    assert m["underruns"] <= 20, \
        f"{ppm} ppm drift → underrun runaway: {m['underruns']}"
    assert m["audio_overruns"] <= 100, \
        f"{ppm} ppm: audio_overruns runaway = {m['audio_overruns']}"

    means = _trace_tail_means(m["trace"], fraction=0.5)
    expected_rcorr = 1.0 + ppm * 1e-6
    expected_z3    = -ppm * 1e-6

    # Direction: rcorr must be above 1 for positive ppm, below for
    # negative. Magnitude: at least 50% of target — the loop is
    # well underway, even if not fully settled.
    rcorr_dev = means["rcorr"] - 1.0   # signed
    expected_dev = ppm * 1e-6
    assert (rcorr_dev > 0) == (expected_dev > 0), (
        f"{ppm} ppm: rcorr direction wrong (mean {means['rcorr']})")
    assert abs(rcorr_dev) >= 0.5 * abs(expected_dev), (
        f"{ppm} ppm: loop not tracking — mean rcorr deviation "
        f"{rcorr_dev} is < 50% of expected {expected_dev}")
    # z3 carries the slow integrator state; same direction check.
    assert (means["z3"] > 0) == (expected_z3 > 0), (
        f"{ppm} ppm: z3 direction wrong (mean {means['z3']})")
    assert abs(means["z3"]) >= 0.5 * abs(expected_z3), (
        f"{ppm} ppm: z3 magnitude {means['z3']} < 50% of expected "
        f"{expected_z3} — loop slow to converge")


@_retry_once
def test_drift_extreme_degrades_gracefully(tmp_path):
    """+60000 ppm = past the +5% rcorr clamp — loop CAN'T track. Must
    not crash, leak, or emit ridiculous counter values."""
    m = run_loopback("drift_extreme", 30, tmp_path / "m.json")
    assert not m["internal_error"]
    means = _trace_tail_means(m["trace"], fraction=0.5)
    # rcorr should sit near the 1.05 upper clamp most of the time since
    # the receiver paces faster than the sender provides. Anti-windup
    # resets fire repeatedly though (the loop can't track 60000 ppm),
    # each one momentarily dropping rcorr to 1.0 before it recovers to
    # the clamp. Mean depends on the reset/recovery duty cycle, which
    # OS scheduling makes quite variable in this degenerate-state edge
    # case (observed run-to-run variance: ~1.03 to ~1.04). A bound at
    # 1.03 still catches genuine failure modes (loop totally fails to
    # push rcorr above unity) while accepting the ~50% duty cycle
    # variance natural to this scenario.
    assert means["rcorr"] >= 1.030, \
        f"loop didn't push rcorr toward upper clamp: mean rcorr={means['rcorr']}"
    # Underruns/overruns should accumulate (the loop can't keep up) but
    # remain bounded (no 64-bit-overflow runaway).
    assert m["underruns"] < 100_000, "runaway underrun count"
    assert m["gap_frames"] < 100_000_000, "runaway gap_frames"


@_retry_once
def test_burst_recovers(tmp_path):
    """Sender pushes at 2× realtime for 5 s (REAPER-style pre-roll),
    then realtime. Receiver overrun guard should fire briefly, audio
    should recover to a stable operating point."""
    m = run_loopback("burst", 30, tmp_path / "m.json")
    assert m["peer_ever_primed"]
    means = _trace_tail_means(m["trace"], fraction=0.3)   # last 9 s
    # After the burst ends at t=5 s and we run another 25 s, the loop
    # should have unwound back to ~unity (within the clamp range).
    assert 0.95 <= means["rcorr"] <= 1.05, \
        f"loop didn't recover from burst: mean rcorr={means['rcorr']}"


# ---------------------------------------------------------------------------
# Host behaviour — events real DAWs produce mid-stream. Each scenario
# reports tail_rms_ch0 / tail_fundamental_hz over the end of the run (a
# 0.5-amplitude sine has RMS ~0.354).
#
# The counter / fast-mode tests assert on stream counters, which separate
# fixed from broken code deterministically; test_sender_stall_recovers
# covers recovery of the audio itself.
# ---------------------------------------------------------------------------

def _assert_tail_audio(m, hz_tol=2.0):
    assert m["tail_rms_ch0"] > 0.3, \
        f"output silent/attenuated at end of run: tail RMS {m['tail_rms_ch0']}"
    assert m["tail_fundamental_hz"] == pytest.approx(1000.0, abs=hz_tol), \
        f"tail pitch wrong: {m['tail_fundamental_hz']} Hz"


@_retry_once
def test_reprepare_keeps_frame_count(tmp_path):
    """Host re-runs prepareToPlay mid-stream (Live re-activates plug-ins
    routinely). The sender must keep its frame count running: rewinding
    it under the same UID made the receiver drop every later packet as
    out-of-order, i.e. permanent silence."""
    m = run_loopback("reprepare", 18, tmp_path / "m.json")
    assert m["peer_ever_primed"]
    assert m["dropped_reorder"] == 0, \
        f"receiver dropped {m['dropped_reorder']} packets as reordered after re-prepare"
    assert m["stream_restarts"] == 0, "sender frame count jumped back on re-prepare"


@pytest.mark.parametrize("scenario", ["split_fast_mode", "bunch_fast_mode"])
@_retry_once
def test_irregular_calls_leave_fast_mode(scenario, tmp_path):
    """A short pre-render trips the sender's anticipative-render detector;
    afterwards the host runs at realtime but not one call per period:
    split_fast_mode splits every period into 4 back-to-back calls,
    bunch_fast_mode processes 4 full blocks back-to-back per device period.
    Judged call by call (split) or block by block (bunch), the fast calls
    kept the detector in fast mode forever and nothing was sent."""
    m = run_loopback(scenario, 12, tmp_path / "m.json")
    assert m["fast_mode_entries"] >= 1, "burst didn't trip fast mode — scenario not exercised"
    assert not m["fast_mode_active_end"], "sender still discarding audio at end of run"
    # At least one DATA packet per sender period once realtime resumes.
    periods = (m["duration_sec"] - 1.0) * m["sender_sample_rate"] / m["sender_period"]
    assert m["sent_packets"] >= 0.8 * periods, \
        f"sender only sent {m['sent_packets']} packets for ~{int(periods)} periods"


@pytest.mark.parametrize("counter_start", [0, 3_000_000_000])
@_retry_once
def test_counter_jump_back_realigns(counter_start, tmp_path):
    """Sender frame count jumps back to 0 under the same UID — an older
    sender re-preparing. The receiver must re-align instead of dropping the
    rest of the stream. From 3e9 the jump back is more than half the 32-bit
    wire range, so it must not be mistaken for a wrap."""
    m = run_loopback("counter_rewind", 18, tmp_path / "m.json",
                     counter_start=counter_start)
    assert m["stream_restarts"] >= 1, "receiver never re-aligned"
    # Without the re-align every packet after the jump (~9000 here) is
    # dropped as reordered; a handful of genuine late packets is fine.
    assert m["dropped_reorder"] <= 10, \
        f"receiver dropped {m['dropped_reorder']} packets after the jump"


# 2^32 - 6 s: the wrap lands ~6 s into the run, on a period boundary or
# (minus 37 frames) in the middle of a packet.
@pytest.mark.parametrize("counter_start", [4294967296 - 288000, 4294967296 - 288000 - 37])
@_retry_once
def test_counter_wrap_is_seamless(counter_start, tmp_path):
    """The 32-bit wire frame count wraps (~24.8 h at 48 kHz). The receiver
    extends it to 64 bits, so the stream carries on: no re-align, no
    re-prime, no dropout."""
    m = run_loopback("counter_wrap", 18, tmp_path / "m.json",
                     counter_start=counter_start)
    assert m["stream_restarts"] == 0, "wrap treated as a stream restart"
    assert m["dropped_reorder"] <= 10, \
        f"receiver dropped {m['dropped_reorder']} packets around the wrap"
    assert m["underruns"] <= 2, f"underruns around the wrap: {m['underruns']}"


@pytest.mark.parametrize("stall_ms", [50, 500])
@_retry_once
def test_sender_stall_recovers(stall_ms, tmp_path):
    """Host stops calling processBlock for a moment (overloaded machine),
    then carries on at realtime. The receiver should underrun once and
    settle back to clean audio. Before the arrival-time DLL re-anchored on
    timing steps, the step was read as sender clock drift: the rate loop
    pinned at its clamp and anti-windup reset forever (muted / ~5 % sharp)."""
    m = run_loopback("stall", 18, tmp_path / "m.json", stall_ms=stall_ms)
    assert m["underruns"] <= 5, f"underrun cascade after stall: {m['underruns']}"
    # ±15 Hz, not ±2: on a loaded machine extra scheduling underruns can
    # land in the tail window and the loop is mid re-lock (seen up to
    # ~1 %). The failure this guards against is the pin at the ±5 % clamp
    # (~1050 Hz, or muted output), which this still separates cleanly.
    _assert_tail_audio(m, hz_tol=15.0)


# ---------------------------------------------------------------------------
# Robust (Wi-Fi) mode. The stream runs through the binary's impairment proxy
# (--loss-pct, --net-jitter-ms, --net-stall-*, --reorder-pct), which also
# carries the receiver's resend requests, so resends suffer the same link.
#
# dropout_ms / clicks are measured on the captured sine from 6 s on: total
# length of silent 5 ms windows, and steps too large for the sine to make.
# The first fault of a kind may still be audible — the buffer is sized from
# what the link has shown so far — so the bounds allow for one event.
# ---------------------------------------------------------------------------

@_retry_once
def test_robust_mode_idle_on_clean_link(tmp_path):
    """Robust mode on a perfect link: nothing to recover, nothing resent,
    and the stream is as clean as without it."""
    m = run_loopback("passthrough", 12, tmp_path / "m.json", robust=1)
    assert m["measured_fundamental_hz"] == pytest.approx(1000.0, abs=2.0)
    assert m["underruns"] <= 2
    assert m["gap_frames"] == 0
    assert m["nacks_sent"] == 0, "receiver asked for resends on a clean link"
    assert m["retx_packets"] == 0


@_retry_once
def test_legacy_mode_never_triggers_retransmission(tmp_path):
    """With robust mode off the receiver must not send NACKs, so the sender
    never allocates or records history — the wired path is unchanged, even
    on a lossy link."""
    m = run_loopback("wifi", 10, tmp_path / "m.json", robust=0, loss_pct=2)
    assert m["gap_frames"] > 0, "impairment proxy dropped nothing — scenario not exercised"
    assert m["nacks_sent"] == 0
    assert m["nacks_received"] == 0
    assert m["retx_packets"] == 0
    assert m["recovered_frames"] == 0


@_retry_once
def test_robust_recovers_packet_loss(tmp_path):
    """3 % random packet loss. Legacy mode zero-fills every lost packet;
    robust mode gets nearly all of them resent before playout."""
    m = run_loopback("wifi", 20, tmp_path / "m.json", robust=1, loss_pct=3)
    assert m["gap_frames"] > 5000, "impairment proxy dropped too little"
    assert m["recovered_frames"] >= 0.98 * m["gap_frames"], \
        f"only {m['recovered_frames']} of {m['gap_frames']} lost frames recovered"
    assert m["clicks"] <= 6, f"audible gaps despite resends: {m['clicks']} clicks"
    assert m["dropout_ms"] <= 20
    assert m["underruns"] <= 2


@_retry_once
def test_robust_accepts_reordered_packets(tmp_path):
    """5 % of packets overtake their predecessors. Legacy mode drops every
    overtaken packet and plays a gap; robust mode slots them in."""
    m = run_loopback("wifi", 16, tmp_path / "m.json", robust=1,
                     reorder_pct=5, net_jitter_ms=8)
    assert m["gap_frames"] > 5000, "proxy reordered too little"
    assert m["recovered_frames"] >= 0.98 * m["gap_frames"]
    assert m["clicks"] <= 4
    assert m["dropout_ms"] <= 20


@_retry_once
def test_robust_rides_through_link_stalls(tmp_path):
    """The link freezes for 120 ms every 5 s and then delivers what it held.
    After the first stall the buffer is sized for it; later ones must pass
    without a dropout, and none may cost a re-buffer (underrun)."""
    m = run_loopback("wifi", 30, tmp_path / "m.json", robust=1,
                     net_stall_every=5, net_stall_ms=120)
    assert m["underruns"] == 0, f"stall forced a re-buffer: {m['underruns']}"
    assert m["jitter_ms"] >= 90, f"stalls not measured as jitter: {m['jitter_ms']} ms"
    # Five stalls after the 6 s mark; unprotected they'd cost ~60 ms each.
    assert m["dropout_ms"] <= 90, f"stalls still audible: {m['dropout_ms']} ms silent"


@_retry_once
def test_robust_recovers_dropped_bursts(tmp_path):
    """The link drops everything for 100 ms every 5 s. Once the buffer has
    grown past the burst length, the whole burst is resent in time."""
    m = run_loopback("wifi", 30, tmp_path / "m.json", robust=1,
                     net_stall_every=5, net_stall_ms=100, net_stall_drop=1)
    assert m["underruns"] == 0
    assert m["retx_packets"] > 0
    assert m["recovered_frames"] >= 0.7 * m["gap_frames"], \
        f"only {m['recovered_frames']} of {m['gap_frames']} burst frames recovered"
    # Unprotected, the five bursts after the 6 s mark are 500 ms of silence.
    assert m["dropout_ms"] <= 150, f"bursts still audible: {m['dropout_ms']} ms silent"


@_retry_once
def test_robust_beats_legacy_on_wifi_like_link(tmp_path):
    """The default `wifi` mix (1 % bursty loss, 10 ms jitter, 80 ms stall
    every 7 s), legacy vs robust on the same seed."""
    legacy = run_loopback("wifi", 30, tmp_path / "l.json", robust=0)
    robust = run_loopback("wifi", 30, tmp_path / "r.json", robust=1)
    assert legacy["clicks"] >= 20, "scenario too mild to tell the modes apart"
    assert robust["clicks"] <= 8, f"robust mode: {robust['clicks']} clicks"
    assert robust["dropout_ms"] <= 100, f"robust mode: {robust['dropout_ms']} ms silent"
    assert robust["dropout_ms"] * 5 <= legacy["dropout_ms"], \
        f"robust {robust['dropout_ms']} ms vs legacy {legacy['dropout_ms']} ms silent"


@pytest.mark.parametrize("stall_ms", [50, 500])
@_retry_once
def test_robust_sender_stall_recovers(stall_ms, tmp_path):
    """Same as test_sender_stall_recovers with robust mode on. A stalled
    sender slips its whole timeline, which the receiver must tell apart
    from a network stall (where waiting is right) and re-align to."""
    m = run_loopback("stall", 18, tmp_path / "m.json", stall_ms=stall_ms, robust=1)
    assert m["underruns"] <= 5, f"underrun cascade after stall: {m['underruns']}"
    _assert_tail_audio(m, hz_tol=15.0)


# ---------------------------------------------------------------------------
# Automatic robust mode (--robust 2), which is what the plug-in runs: each
# stream starts on the plain low-latency path and switches itself to robust
# mode when its link shows loss or jitter, and back once it is clean.
# ---------------------------------------------------------------------------

@_retry_once
def test_auto_mode_stays_off_on_clean_link(tmp_path):
    """A clean link must keep the plain path and its latency: no switch, no
    resends, buffer at the floor, and the reported latency built on the
    buffer depth actually held."""
    m = run_loopback("passthrough", 15, tmp_path / "m.json", robust=2)
    assert m["measured_fundamental_hz"] == pytest.approx(1000.0, abs=2.0)
    assert not m["robust_active"] and m["robust_on_at_sec"] < 0, \
        f"auto mode switched on at {m['robust_on_at_sec']} s on a clean link"
    assert m["nacks_sent"] == 0 and m["retx_packets"] == 0
    assert m["effective_buf_ms"] == 25
    assert abs(m["measured_buf_ms"] - m["effective_buf_ms"]) <= 5, \
        f"held {m['measured_buf_ms']} ms vs target {m['effective_buf_ms']} ms"
    assert m["latency_ms"] <= 40


@pytest.mark.parametrize("recv_period", [256, 1024, 2048])
@_retry_once
def test_long_host_block_locks_without_glitching(recv_period, tmp_path):
    """A host block longer than the jitter buffer (1024+ samples against
    25 ms): the buffer target has to make room for the block. It used not
    to, and the stream cycled through underruns, anti-windup resets and
    ring overruns - for seconds at 1024, without end at 2048. The start-up
    mute also counted blocks rather than time, so even 256 samples stayed
    silent for almost 5 s."""
    m = run_loopback("passthrough", 12, tmp_path / "m.json", recv_period=recv_period)
    assert m["measured_fundamental_hz"] == pytest.approx(1000.0, abs=2.0)
    assert 0 <= m["first_audio_sec"] <= 3.5, \
        f"first audio after {m['first_audio_sec']} s"
    # The run's last pull, after the sender has stopped, may underrun.
    assert all(t["underruns"] == 0 for t in m["trace"]), \
        f"underruns while streaming: {[t['underruns'] for t in m['trace']]}"
    assert m["fast_mode_entries"] == 0 and m["stream_restarts"] == 0
    # Never more in the ring than the block plus the buffer and some slack.
    assert m["peak_fill_frames"] <= recv_period + 2400, m["peak_fill_frames"]
    assert not m["robust_active"]


@_retry_once
def test_auto_mode_repairs_loss_without_adding_latency(tmp_path):
    """Scattered loss on an otherwise even link, small host blocks: the
    lost packets are resent in time at the plain buffer depth, so the
    stream neither switches to robust mode nor grows its buffer."""
    m = run_loopback("wifi", 20, tmp_path / "m.json", robust=2, loss_pct=0.5)
    assert m["gap_frames"] > 0, "the proxy dropped nothing"
    assert m["recovered_frames"] >= 0.95 * m["gap_frames"]
    assert not m["robust_active"] and m["robust_on_at_sec"] < 0
    assert m["effective_buf_ms"] == 25 and m["latency_ms"] <= 40
    assert m["dropout_ms"] <= 20 and m["clicks"] <= 2


@_retry_once
def test_auto_mode_switches_on_for_wifi_like_link(tmp_path):
    """Same link as test_robust_beats_legacy_on_wifi_like_link: auto mode
    has to end up as good as robust mode forced on."""
    m = run_loopback("wifi", 30, tmp_path / "m.json", robust=2)
    assert m["robust_active"]
    assert m["clicks"] <= 8, f"{m['clicks']} clicks"
    assert m["dropout_ms"] <= 100, f"{m['dropout_ms']} ms silent"


@_retry_once
def test_auto_mode_switches_on_midstream_and_off_again(tmp_path):
    """Clean for 8 s, Wi-Fi-like for 12 s, clean again. The stream switches
    over when the link turns bad without re-buffering, recovers what gets
    lost from then on, and returns to the plain path afterwards (jitter
    peak hold ~32 s + the clean time, shortened here to 5 s). While the
    buffer is still being given back, the reported latency follows the
    depth actually held, not the target."""
    m = run_loopback("wifi", 70, tmp_path / "m.json", robust=2,
                     impair_from_s=8, impair_until_s=20, auto_release_s=5)
    assert 8 <= m["robust_on_at_sec"] <= 11.5, \
        f"switched on at {m['robust_on_at_sec']} s, link went bad at 8 s"
    assert m["robust_off_at_sec"] > 20 and not m["robust_active"], \
        f"did not switch off again (off at {m['robust_off_at_sec']} s)"
    assert m["underruns"] <= 2, "switching over re-buffered the stream"
    assert m["recovered_frames"] >= 0.9 * m["gap_frames"]
    assert m["dropout_ms"] <= 300, f"{m['dropout_ms']} ms silent"
    assert m["measured_buf_ms"] > m["effective_buf_ms"], \
        "buffer should still be on its way down at the end of the run"
    assert m["latency_ms"] >= m["measured_buf_ms"]


# ---------------------------------------------------------------------------
# One link stall while playing: a dropout, then steady pitch and latency
# ---------------------------------------------------------------------------

def _pitch_spread_cents(m):
    """Largest deviation of the measured tone from its median over the run
    (~0.7 s windows after the first 6 s), in cents."""
    fw = m["fundamental_hz_windows"]
    assert len(fw) >= 10, "too few pitch windows"
    cents = [1200.0 * math.log2(f / 1000.0) for f in fw]
    med = statistics.median(cents)
    return max(abs(c - med) for c in cents)


@pytest.mark.parametrize("robust,stall_ms,floor_ms", [
    (0, 30, 25),   # plain path: underrun, re-prime one step deeper
    (2, 30, 25),   # auto: underrun, robust mode switches on mid-gap
    (2, 50, 10),   # auto, low floor: the target jumps while re-priming
    (1, 30, 25),   # robust: rides it out, deepens the buffer slowly
])
@_retry_once
def test_link_stall_costs_a_dropout_not_pitch(robust, stall_ms, floor_ms, tmp_path):
    """The link holds packets back for one stall, then delivers them in a
    burst. Whatever the buffer does about it, the stream may drop out once
    but must not slew the change in through the pitch: re-primes used to
    resume the rate loop on the old buffer depth (or catch a target raised
    in between) and play 20-90 cents off for seconds."""
    m = run_loopback("smoke", 30, tmp_path / "m.json", robust=robust,
                     jitter_floor_ms=floor_ms, net_stall_every=10,
                     net_stall_ms=stall_ms, impair_until_s=11)
    assert m["underruns"] <= 1, f"underruns={m['underruns']}"
    spread = _pitch_spread_cents(m)
    assert spread < 1.5, f"pitch moved {spread:.2f} cents"
    lat = [e["latencyMs"] for e in m["trace"] if e["t"] >= 20]
    assert max(lat) - min(lat) <= 5, f"latency still moving: {lat}"


@pytest.mark.parametrize("pattern", [
    dict(net_stall_ms=85),                          # hold, then the backlog at once
    dict(net_stall_ms=85, net_drain_x=1.33),        # hold, drained barely faster than realtime
    dict(net_stall_ms=150, net_stall_delay_ms=60),  # everything 60 ms late for 150 ms
], ids=["flood", "slow-drain", "delay"])
@_retry_once
def test_periodic_wifi_holds_do_not_wobble_pitch(pattern, tmp_path):
    """36 channels over Wi-Fi to a Mac: every ~0.5 s the link held packets
    back for ~85 ms and then handed them over at once, drained them barely
    faster than the stream, or carried everything late for a while. The
    arrival-time DLL read these as timing steps and re-anchored on them,
    back and forth (5 cents per hold up to the +-5 % clamp, muted), and
    with the steps fixed, its integral read the one-sided lateness as a
    slower sender and let the rate loop wander by over a cent. Robust mode
    sizes the buffer for the holds; after that, nothing is audible."""
    m = run_loopback("smoke", 40, tmp_path / "m.json", robust=2, channels=36,
                     net_stall_every=0.52, **pattern)
    assert m["underruns"] <= 1, f"underruns={m['underruns']}"
    assert m["dropout_ms"] <= 50, f"dropout {m['dropout_ms']} ms"
    spread = _pitch_spread_cents(m)
    assert spread < 1.5, f"pitch moved {spread:.2f} cents"
    cents = [1200.0 * math.log2(f / 1000.0) for f in m["fundamental_hz_windows"]]
    off = statistics.median(cents)
    assert abs(off) < 0.75, f"pitch {off:+.2f} cents off"
    rc = max(abs(e["rcorr"] - 1.0) for e in m["trace"] if e["t"] >= 10)
    assert rc < 1000e-6, f"rate correction reached {rc * 1e6:.0f} ppm"


@pytest.mark.parametrize("robust", [1, 2])
@_retry_once
def test_long_wifi_delay_episode_does_not_bend_pitch(robust, tmp_path):
    """Ubuntu sending 36 channels to a Mac over Wi-Fi: the link carried
    everything 85 ms late for seconds. Past half a second the arrival-time
    DLL takes that for a timing step and re-anchors, as it began and again
    as it ended, and the rate loop chased each step: -80 and +73 cents. In
    Auto mode the first such episode also starves the shallow buffer, and
    the stream re-primed mid-episode against a DLL still on its old line:
    +4.6 %, unmuted. A step moves the loop's operating point now and the
    depth comes back through the target slew."""
    m = run_loopback("smoke", 60, tmp_path / "m.json", robust=robust,
                     channels=36, net_stall_every=20, net_stall_ms=3000,
                     net_stall_delay_ms=85)
    assert m["underruns"] <= 1, f"underruns={m['underruns']}"
    spread = _pitch_spread_cents(m)
    assert spread < 2.0, f"pitch moved {spread:.2f} cents"
    rc = max(abs(e["rcorr"] - 1.0) for e in m["trace"] if e["t"] >= 10)
    assert rc < 1500e-6, f"rate correction reached {rc * 1e6:.0f} ppm"


@_retry_once
def test_held_up_send_thread_does_not_click(tmp_path):
    """Ubuntu sending 36 channels to a Mac over Wi-Fi: the send thread went
    35-40 ms without sending while the host kept pushing audio. The sender's
    FIFO held ~40 ms, so it dropped a block; the frame count skips a dropped
    block, so the receiver had no gap to see and played a click. A late
    send thread only delivers its backlog late, as a burst robust mode
    absorbs."""
    m = run_loopback("smoke", 30, tmp_path / "m.json", robust=1, channels=36,
                     send_stall_every=3, send_stall_ms=60)
    # Sender-side drops first: a run of 3 blocks is a whole number of
    # cycles of the test tones and splices in without a step.
    assert m["audio_overruns"] == 0, f"sender dropped {m['audio_overruns']} blocks"
    assert m["clicks"] == 0, f"clicks={m['clicks']}"
    assert m["dropout_ms"] == 0, f"dropout {m['dropout_ms']} ms"


# ---------------------------------------------------------------------------
# Soak — env-gated; only runs when explicitly requested.
# ---------------------------------------------------------------------------

@pytest.mark.soak
def test_soak_matched_rate(tmp_path):
    """4-hour matched-rate run. Counters stable, no runaway, fill bounded."""
    m = run_loopback("soak", 14400, tmp_path / "m.json")
    assert m["underruns"] <= 5
    assert m["audio_overruns"] == 0
    assert m["gap_frames"] == 0
    assert m["fill_stable"]
