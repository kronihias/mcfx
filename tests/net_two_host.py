#!/usr/bin/env python3
"""Two-machine mcfx_send -> mcfx_receive smoke test over a real network.

Runs mcfx_net_loopback_test --role recv on one host and --role send on the
other, then pulls the receiver's metrics JSON back and prints what matters
for live use: latency and how much it moves, pitch error (rate-loop
correction and the measured tone), dropouts and clicks.

  tests/net_two_host.py --remote matthias@syng-ML --remote-ip 192.168.0.181 \
      --local-ip 192.168.0.36 --direction to-remote --robust 2 --duration 60

Both hosts need the binary built with -DBUILD_NET_TESTS=ON; --local-bin and
--remote-bin point at it. --direction to-remote: this machine sends;
from-remote: the remote sends to this machine.
"""
import argparse, json, math, os, shlex, statistics, subprocess, sys, time

def cents(ratio):
    return 1200.0 * math.log2(ratio) if ratio > 0 else float("nan")

def summarize(m, settle):
    tr = [e for e in m.get("trace", []) if e["t"] >= settle]
    out = {}
    lat = [e["latencyMs"] for e in tr if e.get("latencyMs", 0) > 0]
    buf = [e["bufMs"] for e in tr]
    rc = [e["rcorr"] for e in tr]
    if lat:
        out["latency_ms"] = f"final {m['latency_ms']}  min {min(lat)}  max {max(lat)}  sd {statistics.pstdev(lat):.2f}"
    if buf:
        out["buffer_ms"] = f"min {min(buf)}  max {max(buf)}  changes {sum(1 for a, b in zip(buf, buf[1:]) if a != b)}"
    if rc:
        dev = [abs(r - 1.0) * 1e6 for r in rc]
        out["rate_corr"] = (f"max |dev| {max(dev):.0f} ppm ({max(abs(cents(r)) for r in rc):.3f} cent)"
                            f"  sd {statistics.pstdev(rc) * 1e6:.0f} ppm")
    fw = m.get("fundamental_hz_windows", [])
    if fw:
        c = [cents(f / 1000.0) for f in fw]
        out["pitch_1k"] = (f"{len(fw)} windows  mean {statistics.mean(c):+.3f}  "
                           f"min {min(c):+.3f}  max {max(c):+.3f}  sd {statistics.pstdev(c):.3f} cent")
    out["audio"] = (f"first at {m['first_audio_sec']:.2f} s  dropout {m['dropout_ms']:.0f} ms  "
                    f"clicks {m['clicks']}  underruns {m['underruns']}")
    out["net"] = (f"pkts {m['recv_packets']}  lost {m['lost_frames']} fr  recovered {m['recovered_frames']} fr  "
                  f"starved {m['starved_frames']} fr  nacks {m['nacks_sent']}  jitter {m['jitter_ms']} ms  "
                  f"reorderDrop {m['dropped_reorder']}  restarts {m['stream_restarts']}")
    out["robust"] = f"active {m['robust_active']}  on@ {m['robust_on_at_sec']:.1f}s  off@ {m['robust_off_at_sec']:.1f}s"
    return out

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--remote", required=True)
    ap.add_argument("--remote-ip", required=True)
    ap.add_argument("--local-ip", required=True)
    ap.add_argument("--remote-bin", default="~/mcfx_nettest/_build_net/testhost/mcfx_net_loopback_test")
    ap.add_argument("--local-bin", default=os.path.join(os.path.dirname(__file__), "..", "_build_net", "testhost", "mcfx_net_loopback_test"))
    ap.add_argument("--direction", choices=["to-remote", "from-remote"], default="to-remote")
    ap.add_argument("--duration", type=float, default=30.0)
    ap.add_argument("--robust", type=int, default=2)
    ap.add_argument("--period", type=int, default=64)
    ap.add_argument("--recv-period", type=int, default=0)
    ap.add_argument("--channels", type=int, default=4)
    ap.add_argument("--wire-bits", type=int, choices=[16, 24, 32], default=32,
                    help="sender wire format: 16/24-bit PCM or 32-bit float")
    ap.add_argument("--port", type=int, default=47123)
    ap.add_argument("--extra-recv", default="")
    ap.add_argument("--out", default="net_two_host.json")
    ap.add_argument("--trace", action="store_true", help="print the per-second receiver trace")
    a = ap.parse_args()

    rp = a.recv_period or a.period
    recv_args = ["--role", "recv", "--port", str(a.port), "--scenario", "smoke",
                 "--duration-sec", str(a.duration), "--robust", str(a.robust),
                 "--recv-period", str(rp), "--sender-period", str(a.period),
                 "--channels", str(a.channels), "-v"] + shlex.split(a.extra_recv)
    send_dur = a.duration + 8
    if a.direction == "to-remote":
        recv_ip, metrics = a.remote_ip, "/tmp/mcfx_net_two_host.json"
        recv_cmd = ["ssh", a.remote, " ".join([a.remote_bin] + recv_args + ["--metrics-out", metrics])]
        send_cmd = [a.local_bin]
    else:
        recv_ip, metrics = a.local_ip, os.path.abspath(a.out)
        recv_cmd = [a.local_bin] + recv_args + ["--metrics-out", metrics]
        send_cmd = ["ssh", a.remote, a.remote_bin]
    send_args = ["--role", "send", "--peer", recv_ip, "--port", str(a.port), "--scenario", "smoke",
                 "--duration-sec", str(send_dur), "--sender-period", str(a.period),
                 "--channels", str(a.channels), "--wire-bits", str(a.wire_bits), "-v"]
    send_cmd = send_cmd + send_args if send_cmd[0] != "ssh" else send_cmd[:2] + [" ".join(send_cmd[2:] + send_args)]

    rlog = open(a.out + ".recv.log", "w"); slog = open(a.out + ".send.log", "w")
    rproc = subprocess.Popen(recv_cmd, stderr=rlog, stdout=rlog)
    time.sleep(1.5)
    sproc = subprocess.Popen(send_cmd, stderr=slog, stdout=slog)
    rproc.wait()
    sproc.wait()
    if a.direction == "to-remote":
        subprocess.run(["scp", "-q", f"{a.remote}:{metrics}", a.out], check=True)
    m = json.load(open(a.out))
    if m.get("internal_error"):
        sys.exit("receiver error: " + m.get("error_message", ""))
    print(f"== {a.direction}  robust={a.robust}  period={a.period}/{rp}  {a.channels} ch  "
          f"{a.wire_bits}-bit  {a.duration:.0f}s")
    for k, v in summarize(m, 6.0).items():
        print(f"  {k:10s} {v}")
    if a.trace:
        for e in m["trace"]:
            print(f"   t={e['t']:5.1f} lat={e['latencyMs']:3d} buf={e['bufMs']:3d} jit={e['jitterMs']:3d} "
                  f"fill={e['fillFrames']:5d} rc={(e['rcorr'] - 1) * 1e6:+6.0f}ppm lost={e['lost']} "
                  f"starved={e['starved']} robust={int(e['robust'])}")

if __name__ == "__main__":
    main()
