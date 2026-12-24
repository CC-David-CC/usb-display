#!/usr/bin/env python3
"""E1 drag triage: three-way comparison at settle during a controlled drag.

Starts a SECOND production sender on test port 37384 (production 37373 and
the phone receiver are untouched), connects a pure-Python direct client
(no GPU involved) that mirrors the Android transaction model, drags the
demo window onto the virtual display, settles, then compares at the same
moment:
  * X truth (independent x11_capture)      - server-side ground truth
  * Python client reconstruction           - capture+transport+diff layer
  * phone screencap (raw RGBA)             - receiver+GPU+panel layer

Interpretation:
  client == X, phone != X   -> receiver/GPU-side fault
  client != X               -> sender/capture-side fault (phone follows it)

Cleanup terminates only processes this script started, by handle.
"""
import os
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "tools"
RESULTS = ROOT / "results"
sys.path.insert(0, str(ROOT / "scripts"))
from e1_integration_test import read_message, ClientReceiver  # noqa: E402

ADB = Path.home() / ".local/opt/android-sdk/platform-tools/adb"
SENDER = TOOLS / "frame_sender"
DEMO = TOOLS / "x11_move_demo"
CAPTURE = TOOLS / "x11_capture"
PORT = 37384
PROD_PORT = 37373
W, H = 3120, 1440
STEPS = [(3400, 200), (4000, 400), (4600, 600), (5200, 800)]


def fail(msg):
    print(f"drag triage: FAIL: {msg}", file=sys.stderr)
    sys.exit(1)


def wait_log(path, marker, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            if marker in Path(path).read_text(errors="replace"):
                return True
        except OSError:
            pass
        time.sleep(0.1)
    return False


def wire_from_ppm(path):
    f = open(path, "rb")
    if f.readline().strip() != b"P6":
        fail("truth not P6")
    d = f.readline().split()
    while len(d) < 3:
        d += f.readline().split()
    w, h = int(d[0]), int(d[1])
    if (w, h) != (W, H):
        fail(f"truth dims {(w, h)}")
    rgb = f.read(w * h * 3)
    out = bytearray(w * h * 4)
    out[0::4] = rgb[2::3]
    out[1::4] = rgb[1::3]
    out[2::4] = rgb[0::3]
    out[3::4] = b"\xff" * (w * h)
    return bytes(out)


def phone_rgba():
    r = subprocess.run([str(ADB), "exec-out", "screencap"],
                       capture_output=True, timeout=30)
    data = r.stdout
    if len(data) != 16 + W * H * 4:
        fail(f"phone capture size {len(data)}")
    w, h, _, _ = struct.unpack("<IIII", data[:16])
    if (w, h) != (W, H):
        fail(f"phone dims {(w, h)}")
    return data[16:]


def save_png(path, rgba):
    import struct as _s
    import zlib as _z
    def chunk(tag, d):
        c = _s.pack(">I", len(d)) + tag + d
        return c + _s.pack(">I", _z.crc32(tag + d) & 0xffffffff)
    raw = bytearray()
    for y in range(H):
        raw.append(0)
        raw += rgba[y * W * 4:(y + 1) * W * 4]
    Path(path).write_bytes(
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", _s.pack(">IIBBBBB", W, H, 8, 6, 0, 0, 0))
        + chunk(b"IDAT", _z.compress(bytes(raw), 6)) + chunk(b"IEND", b""))


def diff_bytes(a, b):
    n = 0
    for y in range(H):
        o = y * W * 4
        if a[o:o + W * 4] != b[o:o + W * 4]:
            n += 1
    return n


def main():
    for p in (SENDER, DEMO, CAPTURE, ADB):
        if not p.exists():
            fail(f"missing {p}")
    # Do NOT connect-probe the production port: the sender's accept queue
    # is depth-1 and it does not accept while a client is attached, so a
    # stray probe would wedge the queue. Check via ss/ps instead.
    r = subprocess.run(["ss", "-ltn"], capture_output=True, text=True,
                       timeout=10)
    if f"127.0.0.1:{PROD_PORT}" not in r.stdout:
        fail(f"production sender not listening on {PROD_PORT}")

    sender_proc = demo_proc = None
    sock = None
    try:
        log = RESULTS / "e11-triage-sender.log"
        extra = os.environ.get("TRIAGE_SENDER_EXTRA", "")
        cmd = [str(SENDER), "--mode", "tiles", "--fps", "30",
               "--port", str(PORT)]
        if extra:
            cmd += extra.split()
        with open(log, "w") as f:
            sender_proc = subprocess.Popen(cmd, stdout=f,
                                           stderr=subprocess.STDOUT)
        if not wait_log(log, "listening on", 20):
            fail("second sender did not start")
        with open(RESULTS / "e11-triage-demo.log", "w") as f:
            demo_proc = subprocess.Popen([str(DEMO), "show", "100", "100"],
                                         stdout=f, stderr=subprocess.STDOUT)
        if not wait_log(RESULTS / "e11-triage-demo.log", "window=", 20):
            fail("demo window did not start")
        time.sleep(1.0)

        sock = socket.create_connection(("127.0.0.1", PORT), timeout=10)
        client = ClientReceiver()
        client.connection_started()

        def pump(timeout):
            # Elapsed-time bounded: a continuous stream (e.g. periodic
            # full-frame resync firehose) must not keep pump() alive past
            # its window, or the triage never reaches the settle phase.
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                remaining = max(0.1, deadline - time.monotonic())
                sock.settimeout(min(remaining, 5.0))
                try:
                    m = read_message(sock, min(remaining, 5.0), "triage")
                    client.feed(m)
                except socket.timeout:
                    break

        pump(3.0)  # initial full frame
        if client.visible is None:
            fail("no initial full frame from second sender")

        for x, y in STEPS:
            subprocess.run([str(DEMO), "move", str(x), str(y)],
                           capture_output=True, timeout=10, check=True)
            pump(0.4)
        time.sleep(2.0)
        pump(1.0)  # let client catch up at settle

        def grab_truth(name):
            path = RESULTS / f"e11-triage-{name}.ppm"
            cap = subprocess.run(
                [str(CAPTURE), "capture", "3240", "0", str(W), str(H),
                 str(path)], capture_output=True, text=True, timeout=30)
            if cap.returncode != 0:
                fail(f"x11_capture failed: {cap.stderr}")
            return wire_from_ppm(path)

        truth1 = grab_truth("truth1")
        phone = phone_rgba()
        time.sleep(1.0)
        truth2 = grab_truth("truth2")
        time.sleep(1.0)
        truth3 = grab_truth("truth3")
        pump(0.5)

        d_t1t2 = diff_bytes(truth1, truth2)
        d_t2t3 = diff_bytes(truth2, truth3)
        d_client = diff_bytes(client.visible, truth1)
        d_phone = diff_bytes(phone, truth1)
        d_cp = diff_bytes(client.visible, phone)
        print(f"settle-time differing rows (of {H}):")
        print(f"  truth1 vs truth2 (stability): {d_t1t2}")
        print(f"  truth2 vs truth3 (stability): {d_t2t3}")
        print(f"  python client vs X truth1   : {d_client}")
        print(f"  phone vs X truth1           : {d_phone}")
        print(f"  client vs phone             : {d_cp}")
        sender_line = ""
        for line in (RESULTS / "e11-triage-sender.log").read_text(
                errors="replace").splitlines():
            if line.startswith("capture="):
                sender_line = line
        print(f"  second-sender counters: {sender_line}")
        print(f"  client applied rectangles: {client.applied}, "
              f"transactions: {client.completed}")
        save_png(RESULTS / "e11-triage-client.png", client.visible)
        save_png(RESULTS / "e11-triage-phone.png", phone)
        if d_t1t2 or d_t2t3:
            print("VERDICT: X truth NOT stable at settle (screen still "
                  "changing or capture tearing)")
        elif d_client == 0 and d_phone != 0:
            print("VERDICT: receiver/GPU-side fault (capture+transport clean)")
        elif d_client != 0:
            print("VERDICT: sender/capture-side fault (receiver follows it)")
        else:
            print("VERDICT: all three agree at settle")
        return 0
    finally:
        if sock is not None:
            try:
                sock.close()
            except OSError:
                pass
        for proc in (sender_proc, demo_proc):
            if proc is not None and proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
        r = subprocess.run(["ss", "-ltn"], capture_output=True, text=True,
                           timeout=10)
        if f"127.0.0.1:{PROD_PORT}" in r.stdout:
            print("production sender still listening")
        else:
            print("WARNING: production sender no longer listening",
                  file=sys.stderr)


if __name__ == "__main__":
    sys.exit(main())
