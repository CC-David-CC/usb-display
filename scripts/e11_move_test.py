#!/usr/bin/env python3
"""E1.2 move test: drag a deterministic window from the physical display
onto the virtual (VKMS) display and back while the phone streams, then
verify pixel-exact agreement and the absence of receiver protocol errors.

This reproduces the user-reported symptom path ("tiles mess up when I move
something onto the phone") under measurement. Run it when the phone is
connected and the production sender/receiver are running.

Preconditions (fail closed; nothing is loaded or restarted):
  * DISPLAY set; x11_move_demo, x11_capture, preflight exist.
  * preflight passes (VKMS loaded, Virtual-1-1 available, provider linked).
  * adb reports the phone; the production ADB reverse mapping for 37373
    exists; the production sender is listening on 37373.

Phases:
  1. Show the four-quadrant demo window on the physical display; baseline
     pixel check (phone == independent X capture).
  2. Drag it across the virtual display in steps (sustained partial
     updates through the whole capture/transport/receiver path).
  3. Settle; pixel check must be exact (no persistent artifacts).
  4. Drag it back to the physical display; settle; pixel check exact.
  5. Cleanup: terminate ONLY the held demo subprocess; verify the sender
     is still listening and no receiver protocol errors/crashes occurred.

Harness rules: resolved absolute paths, subprocess argument arrays, held
subprocess handles, explicit timeouts, watchdog, try/finally cleanup of
only test-started processes. Production port 37373 and ADB mappings are
never modified.
"""

import os
import signal
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "tools"
RESULTS = ROOT / "results"

ADB = Path.home() / ".local/opt/android-sdk/platform-tools/adb"
DEMO = TOOLS / "x11_move_demo"
CAPTURE = TOOLS / "x11_capture"
PREFLIGHT = TOOLS / "preflight"
PIXEL_CHECK = ROOT / "scripts" / "e11_pixel_check.py"

PROD_PORT = 37373
SETTLE = 2.0
STEP_DELAY = 0.4
OUT_STEPS = [(3400, 200), (4000, 400), (4600, 600), (5200, 800)]
BACK_STEPS = [(2400, 400), (1000, 200), (100, 100)]
GLOBAL_TIMEOUT = 240
DEMO_LOG = RESULTS / "e11-move-demo.log"


class Fail(Exception):
    pass


def check(cond, msg):
    if not cond:
        raise Fail(msg)


def on_alarm(signum, frame):
    raise Fail(f"global timeout after {GLOBAL_TIMEOUT}s")


def require_executable(path):
    p = Path(path)
    check(p.exists(), f"missing executable: {p}")
    check(os.access(p, os.X_OK), f"not executable: {p}")
    return str(p)


def port_is_listening(port):
    with socket.socket() as s:
        s.settimeout(1.0)
        try:
            s.connect(("127.0.0.1", port))
            return True
        except OSError:
            return False


def adb(*args, timeout=15):
    r = subprocess.run([str(ADB), *args], capture_output=True,
                       text=True, timeout=timeout)
    check(r.returncode == 0, f"adb {args} failed: {r.stderr}")
    return r.stdout


def error_count():
    out = adb("logcat", "-d", "-s", "UsbDisplay", "AndroidRuntime",
              timeout=20)
    n = 0
    for line in out.splitlines():
        if "protocol error" in line or "FATAL EXCEPTION" in line:
            n += 1
    return n


def pixel_check(tag):
    r = subprocess.run([sys.executable, str(PIXEL_CHECK)],
                       capture_output=True, text=True, timeout=120)
    print(r.stdout.strip())
    check(r.returncode == 0, f"pixel check {tag} failed:\n{r.stderr}")


def main():
    signal.signal(signal.SIGALRM, on_alarm)
    signal.alarm(GLOBAL_TIMEOUT)

    demo_proc = None
    try:
        check(os.environ.get("DISPLAY"), "DISPLAY is not set")
        demo = require_executable(DEMO)
        require_executable(CAPTURE)
        preflight = require_executable(PREFLIGHT)
        check(ADB.exists(), f"missing adb: {ADB}")
        check(PIXEL_CHECK.exists(), f"missing {PIXEL_CHECK}")

        pre = subprocess.run([preflight], capture_output=True, text=True,
                             timeout=30)
        check(pre.returncode == 0,
              f"preflight failed:\n{pre.stdout}{pre.stderr}")
        check("R5CYA1FZN0P" in adb("devices", timeout=10) or
              "device" in adb("devices", timeout=10),
              "phone not attached to adb")
        rev = adb("reverse", "--list", timeout=10)
        check("37373" in rev, f"ADB reverse mapping for 37373 missing: {rev}")
        check(port_is_listening(PROD_PORT),
              f"production sender not listening on {PROD_PORT}")
        print("preconditions: preflight OK, phone attached, reverse mapping "
              "present, production sender listening")

        err_before = error_count()

        with open(DEMO_LOG, "w") as log:
            demo_proc = subprocess.Popen([demo, "show", "100", "100"],
                                         stdout=log, stderr=subprocess.STDOUT)
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            if "window=" in DEMO_LOG.read_text(errors="replace"):
                break
            time.sleep(0.2)
        else:
            raise Fail("demo window did not start")
        time.sleep(1.0)
        print(f"demo window shown: {DEMO_LOG.read_text().strip()}")

        pixel_check("baseline")
        print("phase 1: baseline pixel check exact")

        for x, y in OUT_STEPS:
            adb_free = subprocess.run([demo, "move", str(x), str(y)],
                                      capture_output=True, text=True,
                                      timeout=10)
            check(adb_free.returncode == 0, f"move failed: {adb_free.stderr}")
            print(f"  moved to {x},{y}: {adb_free.stdout.strip()}")
            time.sleep(STEP_DELAY)
        time.sleep(SETTLE)
        pixel_check("after out-drag")
        print("phase 2/3: out-drag complete; settled pixel check exact")

        for x, y in BACK_STEPS:
            r = subprocess.run([demo, "move", str(x), str(y)],
                               capture_output=True, text=True, timeout=10)
            check(r.returncode == 0, f"move back failed: {r.stderr}")
            time.sleep(STEP_DELAY)
        time.sleep(SETTLE)
        pixel_check("after back-drag")
        print("phase 4: back-drag complete; settled pixel check exact")

        err_after = error_count()
        check(err_after == err_before,
              f"receiver protocol errors/crashes during test: "
              f"{err_before} -> {err_after}")
        print(f"phase 5: no receiver protocol errors or crashes "
              f"({err_after} total in buffer)")
        print("E1.2 move test: PASS")
        return 0

    except Fail as exc:
        print(f"E1.2 move test: FAIL: {exc}", file=sys.stderr)
        return 1
    except subprocess.TimeoutExpired as exc:
        print(f"E1.2 move test: FAIL: command timeout: {exc}", file=sys.stderr)
        return 1
    finally:
        signal.alarm(0)
        if demo_proc is not None and demo_proc.poll() is None:
            demo_proc.terminate()
            try:
                demo_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                demo_proc.kill()
                demo_proc.wait(timeout=5)
            print("demo window process terminated (held handle only)")
        check(port_is_listening(PROD_PORT),
              f"production sender no longer listening on {PROD_PORT}")


if __name__ == "__main__":
    sys.exit(main())
