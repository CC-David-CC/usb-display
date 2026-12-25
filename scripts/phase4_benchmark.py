#!/usr/bin/env python3
"""Phase 4 on-device benchmark: legacy vs canvas vs GL presentation.

Workloads per backend:
  static : 8 s idle (zero-byte suppression, stable final state)
  sweep  : continuous demo-window sweep across the virtual display,
           then 3 s of silence ("rest") for final-frame correctness.

Collects, from non-circular sources only:
  host   sender CAPHASH seq delta (captures), TX/REFHASH lines in the
         cycle window (byte-sliced sender log), sender CPU seconds from
         /proc/<pid>/stat, screencap.
  phone  logcat slice between log markers: backend metrics lines
         (CANVASMETRIC / METRIC / GLMETRIC + GPUUPLOAD), per-tx HASH
         (reconstruction, H3) and PRESENTHASH (presented, H4), receiver
         CPU from dumpsys cpuinfo.

Cross-checks: every PRESENTHASH gen must equal the sender REHASH for the
same tx (H2==H4); the last HASH must equal its REHASH (final frame).

Writes results/phase4-<backend>-<workload>.json per cycle and appends a
markdown table to results/phase4-results.md. Terminates only the demo
process it started, by exact PID.
"""
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ADB = os.environ.get("ADB",
                     "/home/dflanag3/.local/opt/android-sdk/platform-tools/adb")
SERIAL = os.environ.get("PHONE_SERIAL", "192.168.1.163:5555")
SENDER_LOG = ROOT / "results" / "live-g975-sender.log"
RESULTS = ROOT / "results"
DEMO = ROOT / "tools" / "x11_move_demo"
SWEEP = [(3700, 350), (4100, 450), (4500, 550), (4900, 500), (5300, 450),
         (5700, 350), (5300, 600), (4900, 700), (4500, 500), (4100, 400),
         (3800, 300), (3600, 250)]
BACKENDS = [("legacy", ["--es", "backend", "legacy", "--es", "hash", "1"]),
            ("canvas", ["--es", "hash", "1"]),
            ("gl", ["--es", "backend", "gl", "--es", "hash", "1"])]
MARK = "USBMARK"
FRAME_PX = 3120 * 1440


def adb(*args, timeout=30):
    return subprocess.run([ADB, "-s", SERIAL] + list(args),
                          capture_output=True, text=True, timeout=timeout)


def adb_bin(*args, timeout=30):
    return subprocess.run([ADB, "-s", SERIAL] + list(args),
                          capture_output=True, timeout=timeout)


def sender_pid():
    out = subprocess.run(["pgrep", "-f", "frame_sender --mode tiles"],
                         capture_output=True, text=True).stdout.split()
    return int(out[0]) if out else None


def cpu_ticks(pid):
    with open(f"/proc/{pid}/stat") as f:
        parts = f.read().rsplit(")", 1)[1].split()
    return int(parts[11]) + int(parts[12])  # utime + stime


def marker(name):
    adb("shell", "log", "-t", MARK, f"P4 {name}")


def logcat_lines():
    return adb("shell", "logcat", "-d", "-v", "time").stdout.splitlines()


def logcat_slice(m1, m3):
    lines = logcat_lines()
    i1 = i3 = None
    for i, ln in enumerate(lines):
        if f"P4 {m1}" in ln:
            i1 = i
        if f"P4 {m3}" in ln:
            i3 = i
    if i1 is None or i3 is None or i3 < i1:
        return []
    return lines[i1:i3 + 1]


def ts(ln):
    m = re.match(r"\d+-\d+ (\d+):(\d+):(\d+)\.(\d+)", ln)
    if not m:
        return None
    h, mi, s, ms = (int(g) for g in m.groups())
    return h * 3600 + mi * 60 + s + ms / 1000.0


def run_cycle(backend, extras, workload):
    name = f"{backend}-{workload}"
    adb("shell", "am", "force-stop", "com.usbdisplay.receiver")
    time.sleep(0.5)
    marker(f"{name}-pre")
    adb("shell", "am", "start", "-n",
        "com.usbdisplay.receiver/.ReceiverActivity", *extras)
    deadline = time.time() + 30
    connected = False
    while time.time() < deadline:
        lines = logcat_lines()
        i0 = None
        for i, ln in enumerate(lines):
            if f"P4 {name}-pre" in ln:
                i0 = i
        out = "\n".join(lines[i0:]) if i0 is not None else ""
        if "connected to host through ADB reverse" in out and \
                re.search(r"HASH tx=\d+ kind=full", out):
            connected = True
            break
        time.sleep(0.5)
    if not connected:
        return {"error": "receiver did not connect/resync"}
    pid = sender_pid()
    with open(SENDER_LOG, "rb") as f:
        f.seek(0, os.SEEK_END)
        off_m1 = f.tell()
    t_m1 = time.time()
    cpu_m1 = cpu_ticks(pid)
    demo = None
    if workload == "sweep":
        demo = subprocess.Popen([str(DEMO), "show", "3400", "200"],
                                stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL)
        time.sleep(1.5)
        marker(f"{name}-m1")
        for x, y in SWEEP:
            subprocess.run([str(DEMO), "move", str(x), str(y)],
                           capture_output=True, timeout=10)
            time.sleep(0.18)
        marker(f"{name}-m2")
        time.sleep(3.0)
    else:
        marker(f"{name}-m1")
        time.sleep(8.0)
        marker(f"{name}-m2")
        marker(f"{name}-m3")
        time.sleep(0.2)
    t_m3 = time.time()
    cpu_m3 = cpu_ticks(pid)
    with open(SENDER_LOG, "rb") as f:
        f.seek(off_m1)
        sender_slice = f.read().decode(errors="replace")
    lines = logcat_slice(f"{name}-m1", f"{name}-m2")
    pre_lines = logcat_slice(f"{name}-pre", f"{name}-m1")
    if workload == "static":
        lines += logcat_slice(f"{name}-m2", f"{name}-m3")
    img = adb_bin("exec-out", "screencap", "-p", timeout=30).stdout
    screencap = RESULTS / f"phase4-{name}.png"
    with open(screencap, "wb") as f:
        f.write(img)
    if demo is not None:
        demo.terminate()
        try:
            demo.wait(timeout=5)
        except subprocess.TimeoutExpired:
            demo.kill()
    cpuinfo = adb("shell", "dumpsys", "cpuinfo").stdout
    m = re.search(r"(\d+(?:\.\d+)?)%\s+\d+/com\.usbdisplay\.receiver",
                  cpuinfo)
    phone_cpu = float(m.group(1)) if m else None

    caps = len(re.findall(r"^CAPHASH seq=", sender_slice, re.M))
    txs = re.findall(r"^TX tx=(\d+) ", sender_slice, re.M)
    refs = {int(a): h for a, h in re.findall(
        r"^REFHASH tx=(\d+) kind=\w+ (?:rects=\d+ )?hash=([0-9a-f]{16})",
        sender_slice, re.M)}
    hashes, present_hashes = {}, {}
    presents = copied_px = upload_bytes = wire_bytes = 0
    gpu_uploads = 0
    base = None
    for ln in lines:
        m2 = re.search(r"HASH tx=(\d+) kind=\w+ rects=\d+ hash=([0-9a-f]{16})", ln)
        if m2:
            hashes[int(m2.group(1))] = m2.group(2)
        m2 = re.search(r"PRESENTHASH gen=(\d+) src=\w+ hash=([0-9a-f]{16})", ln)
        if m2:
            present_hashes[int(m2.group(1))] = m2.group(2)
        m3 = re.search(r"CANVASMETRIC .*presents=(\d+) copied_rects=\d+ "
                       r"copied_pixels=(\d+) .*bytes=(\d+)", ln)
        if m3:
            presents = int(m3.group(1)); copied_px = int(m3.group(2))
            wire_bytes = int(m3.group(3))
        m4 = re.search(r"METRIC tx_rate=[\d.]+ presented_rate=[\d.]+ "
                       r"rect_rate=[\d.]+ throughput_mbps=[\d.]+.*"
                       r"presented=(\d+) rects=\d+ bytes=(\d+)", ln)
        if m4:
            presents = int(m4.group(1)); wire_bytes = int(m4.group(2))
        m5 = re.search(r"GLMETRIC committed_rate=[\d.]+ applied=(\d+) "
                       r"uploaded_bytes=(\d+) throughput_mbps=[\d.]+ "
                       r"rect_rate=[\d.]+ rects=\d+ bytes=(\d+)", ln)
        if m5:
            presents = int(m5.group(1)); upload_bytes = int(m5.group(2))
            wire_bytes = int(m5.group(3))
        m6 = re.search(r"GPUUPLOAD gen=\d+ rects=\d+.*bytes=\d+ batches=\d+ "
                       r"upload_bytes=(\d+)", ln)
        if m6:
            gpu_uploads += 1
            upload_bytes = max(upload_bytes, int(m6.group(1)))
        if base is None:
            mb = re.search(r"(CANVASMETRIC|METRIC|GLMETRIC)", ln)
            if mb:
                base = {"presents": presents, "copied": copied_px,
                        "wire": wire_bytes, "upload": upload_bytes}
    wall_list = [ts(ln) for ln in lines if ts(ln) is not None]
    wall = (max(wall_list) - min(wall_list)) if len(wall_list) >= 2 else None
    if base is None:
        base = {"presents": 0, "copied": 0, "wire": 0, "upload": 0}
    presents_d = gpu_uploads if backend == "gl" \
        else presents - base["presents"]
    wire_d = wire_bytes - base["wire"]
    if backend == "legacy":
        copied_px = presents_d * FRAME_PX
    elif backend == "gl":
        copied_px = upload_bytes - base["upload"]
    else:
        copied_px = copied_px - base["copied"]
    # receiver committedGen restarts per process; the sender's tx counter
    # does not. The first HASH line after this cycle's pre-marker is gen 1,
    # so tx(gen) = first_tx + (gen - 1).
    first_tx = None
    for ln in pre_lines:
        m2 = re.search(r"HASH tx=(\d+) ", ln)
        if m2:
            first_tx = int(m2.group(1))
            break
    h2h4 = 0
    h4_bad = []
    for g, h in present_hashes.items():
        if first_tx is None:
            continue
        tx = first_tx + (g - 1)
        if tx in refs:
            if refs[tx] == h:
                h2h4 += 1
            else:
                h4_bad.append(g)
    last_ok = None
    if hashes:
        lt = max(hashes)
        last_ok = lt in refs and refs[lt] == hashes[lt]
    res = {
        "backend": backend, "workload": workload,
        "wall_s": round(wall, 2) if wall else None,
        "captures": caps,
        "captures_per_s": round(caps / wall, 2) if wall else None,
        "transactions": len(txs),
        "tx_per_s": round(len(txs) / wall, 2) if wall else None,
        "presentations": presents_d,
        "presented_per_s": round(presents_d / wall, 2) if wall else None,
        "wire_bytes_delta": wire_d,
        "wire_mbps": round(wire_d * 8 / wall / 1e6, 2) if wall else None,
        "present_pixel_bytes": copied_px,
        "host_cpu_pct": round((cpu_m3 - cpu_m1) / 100.0 / (t_m3 - t_m1) * 100, 1),
        "phone_cpu_pct": phone_cpu,
        "h4_presented_txs": len(present_hashes),
        "h2_h4_match": h2h4, "h2_h4_mismatch": h4_bad[:5],
        "final_frame_hash_ok": last_ok,
        "screencap": screencap.name,
    }
    with open(RESULTS / f"phase4-{name}.json", "w") as f:
        json.dump(res, f, indent=2)
    return res


def main():
    rows = []
    for backend, extras in BACKENDS:
        for workload in ("static", "sweep"):
            res = run_cycle(backend, extras, workload)
            if "error" in res:
                print(f"{backend}/{workload}: ERROR {res['error']}",
                      file=sys.stderr)
                continue
            rows.append(res)
            print(json.dumps(res))
    md = RESULTS / "phase4-results.md"
    new = not md.exists()
    with open(md, "a") as f:
        if new:
            f.write("\n| backend | workload | wall s | cap/s | tx/s | "
                    "presented/s | wire MiB/s | present px | host CPU % | "
                    "phone CPU % | H2==H4 | final hash |\n")
            f.write("|---|---|---|---|---|---|---|---|---|---|---|---|\n")
        for r in rows:
            f.write(f"| {r['backend']} | {r['workload']} | {r['wall_s']} | "
                    f"{r['captures_per_s']} | {r['tx_per_s']} | "
                    f"{r['presented_per_s']} | "
                    f"{round(r['wire_bytes_delta'] / 1048576 / (r['wall_s'] or 1), 2)} | "
                    f"{r['present_pixel_bytes']} | {r['host_cpu_pct']} | "
                    f"{r['phone_cpu_pct']} | {r['h2_h4_match']}/"
                    f"{r['h4_presented_txs']} | {r['final_frame_hash_ok']} |\n")
    print(f"wrote {md}")


if __name__ == "__main__":
    main()
