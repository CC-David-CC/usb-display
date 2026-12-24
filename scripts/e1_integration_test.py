#!/usr/bin/env python3
"""E1.1 direct-client integration test (protocol v2 transactions).

Topology (fixed by project requirement):
  * tools/frame_sender --mode tiles is the ONLY TCP server: 127.0.0.1:37384.
  * This script is the TCP client: direct connect, parse the 128-byte v2
    header, dispatch on message_type, buffer each transaction's rectangles,
    and publish a reconstruction only at a verified TX_END marker — the
    same visibility model as the Android receiver.

Protocol v2 (tools/protocol.h):
  * RECT_UPDATE (type 1): one rectangle of BGRA8888 payload; header carries
    transaction_id, rectangle_count, rectangle_index, capture timings.
  * TX_END (type 2): transaction completion marker; no payload;
    rectangle_count/rectangle_index must match the transaction.
  * A transaction = N rectangles + exactly one TX_END. Full-frame sync is a
    1-rectangle transaction flagged FULL_FRAME. Unchanged captures transmit
    nothing (not even TX_END). The first message of every connection must be
    a full-frame rectangle.

Oracle:
  The deterministic source image is tools/x11_pattern covering Virtual-1-1
  (static gradient/checker image). Ground truth is an independent
  x11_capture of the same region (separate process, separate SHM segment)
  taken while the pattern is displayed statically; the reconstructed
  framebuffer must match it byte-exactly. A tolerance-based formula sanity
  check reports how closely the rendered screen matches the x11_pattern
  formula (the X server rendering path may round low channel values) but is
  not the strict oracle.

Covered live here:
  1. Initial full-frame synchronization transaction (byte-exact vs truth;
     nothing visible before its TX_END).
  2. Zero pixel payload for an unchanged framebuffer (static window: no
     rectangles, no TX_END).
  3. Disconnect: sender detects it and invalidates its reference.
  4. Reconnect: first message must be a full-frame rectangle with a newer
     transaction_id; complete resynchronization byte-exact vs truth.
  5. Post-resync static suppression: still zero bytes once settled.

Scenarios 3-6 of the original list (single/multiple changed tiles, edge
tiles, reversion) are covered deterministically by tools/test_tiles.c;
multi-rectangle transaction visibility is covered deterministically by
android/test/TransactionAssemblerTest.java.

Harness rules:
  * Absolute resolved paths; binaries verified to exist and be executable
    before anything starts.
  * subprocess argument arrays only; no compound shell commands.
  * Explicit connect/read/run timeouts; global watchdog.
  * Cleanup in try/finally terminates ONLY processes this test started.
  * Production port 37373, the production sender, and ADB mappings are
    never touched; the test verifies production stays listening.
"""

import os
import signal
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "tools"
RESULTS = ROOT / "results"

SENDER_BIN = TOOLS / "frame_sender"
PATTERN_BIN = TOOLS / "x11_pattern"
CAPTURE_BIN = TOOLS / "x11_capture"
PREFLIGHT_BIN = TOOLS / "preflight"
XDOTool = Path("/usr/bin/xdotool")

HOST, PORT = "127.0.0.1", 37384
PROD_PORT = 37373
W, H = 3120, 1440

# Protocol v2 constants (tools/protocol.h).
HEADER_SIZE = 128
MAGIC, VERSION, FORMAT = 0x55444931, 2, 1
MSG_RECT_UPDATE, MSG_TX_END = 1, 2
FLAG_FULL_FRAME = 1
FULL_PAYLOAD = W * H * 4

CONNECT_TIMEOUT = 10.0
READ_TIMEOUT = 30.0
RUN_TIMEOUT = 30.0
STATIC_WINDOW = 3.0
RESYNC_STATIC_WINDOW = 2.0
READY_TIMEOUT = 20.0
GLOBAL_TIMEOUT = 240

TRUTH_PPM = RESULTS / "e1-integration-truth.ppm"
PATTERN_LOG = RESULTS / "e1-integration-pattern.log"
SENDER_LOG = RESULTS / "e1-integration-sender.log"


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


def wait_for_log(path, marker, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            if marker in Path(path).read_text(errors="replace"):
                return True
        except OSError:
            pass
        time.sleep(0.1)
    return False


def recv_exact(sock, n, timeout, what):
    sock.settimeout(timeout)
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(min(65536, n - len(buf)))
        if not chunk:
            raise Fail(f"connection closed while reading {what}")
        buf += chunk
    return bytes(buf)


def read_message(sock, timeout, what):
    """Read one protocol v2 message: 128-byte header + payload (if any)."""
    header = recv_exact(sock, HEADER_SIZE, timeout, what + " header")
    magic, version, header_size, format_, message_type = struct.unpack(
        ">IIIII", header[0:20])
    check((magic, version, header_size, format_) == (MAGIC, VERSION,
          HEADER_SIZE, FORMAT),
          f"{what}: bad header magic/version/size/format "
          f"(magic={magic:#x} version={version} size={header_size} "
          f"format={format_})")
    check(message_type in (MSG_RECT_UPDATE, MSG_TX_END),
          f"{what}: unknown message_type {message_type}")
    flags, transaction_id, sequence = struct.unpack(">QQQ", header[24:48])
    capture_realtime_ns, capture_monotonic_ns, capture_ns, convert_ns = \
        struct.unpack(">QQQQ", header[48:80])
    rectangle_count, rectangle_index = struct.unpack(">II", header[80:88])
    x, y, width, height = struct.unpack(">iiII", header[88:104])
    frame_width, frame_height = struct.unpack(">II", header[104:112])
    (payload_bytes,) = struct.unpack(">Q", header[112:120])
    if message_type == MSG_RECT_UPDATE:
        check(payload_bytes == width * height * 4,
              f"{what}: payload size {payload_bytes} != {width * height * 4}")
        payload = recv_exact(sock, payload_bytes, timeout, what + " payload")
    else:
        check(payload_bytes == 0, f"{what}: TX_END carries {payload_bytes} payload bytes")
        check(rectangle_count > 0 and rectangle_index == rectangle_count,
              f"{what}: invalid TX_END count={rectangle_count} "
              f"index={rectangle_index}")
        payload = b""
    return {
        "message_type": message_type, "flags": flags,
        "transaction_id": transaction_id, "sequence": sequence,
        "capture_realtime_ns": capture_realtime_ns,
        "capture_monotonic_ns": capture_monotonic_ns,
        "capture_ns": capture_ns, "convert_ns": convert_ns,
        "rectangle_count": rectangle_count, "rectangle_index": rectangle_index,
        "x": x, "y": y, "width": width, "height": height,
        "frame_width": frame_width, "frame_height": frame_height,
        "payload": payload,
    }


class ClientReceiver:
    """Mirrors the Android TransactionAssembler + persistent framebuffer
    visibility model: rectangles are applied to a staging buffer; the
    reconstruction becomes visible only at a verified TX_END. Any protocol
    violation is fatal for the connection (as on the receiver)."""

    def __init__(self):
        self.staging = bytearray(FULL_PAYLOAD)
        self.visible = None
        self.connected = False
        self.first_of_connection = True
        self.active_tx = -1
        self.expected_count = 0
        self.received_count = 0
        self.last_tx_id = 0        # per connection (reset on connect)
        self.completed = 0
        self.applied = 0
        self.last_sequence = 0

    def connection_started(self):
        self.connected = True
        self.first_of_connection = True
        self.active_tx = -1
        self.expected_count = 0
        self.received_count = 0
        self.last_tx_id = 0

    def connection_ended(self):
        self.connected = False
        self.active_tx = -1

    def error(self, reason):
        raise Fail(f"protocol violation: {reason}")

    def feed(self, m):
        if not self.connected:
            self.error("message outside of a connection")
        if m["transaction_id"] <= self.last_tx_id:
            self.error(f"non-monotonic transaction_id {m['transaction_id']} "
                       f"(last={self.last_tx_id})")
        self.last_sequence = m["sequence"]
        if m["message_type"] == MSG_RECT_UPDATE:
            self._feed_rect(m)
        else:
            self._feed_tx_end(m)

    def _feed_rect(self, m):
        if self.first_of_connection:
            if not (m["flags"] & FLAG_FULL_FRAME):
                self.error("first message of connection is not a full-frame rectangle")
            self.first_of_connection = False
        if self.active_tx != -1:
            if m["transaction_id"] != self.active_tx:
                self.error(f"transaction {self.active_tx} incomplete when "
                           f"{m['transaction_id']} started")
            if m["rectangle_index"] != self.received_count:
                self.error(f"non-contiguous rectangle_index: got "
                           f"{m['rectangle_index']} expected {self.received_count}")
        else:
            if m["rectangle_count"] <= 0:
                self.error(f"rectangle update with rectangle_count="
                           f"{m['rectangle_count']}")
            self.active_tx = m["transaction_id"]
            self.expected_count = m["rectangle_count"]
            self.received_count = 0
        x, y, w, h = m["x"], m["y"], m["width"], m["height"]
        fw, fh = m["frame_width"], m["frame_height"]
        check((fw, fh) == (W, H), f"frame dimensions {(fw, fh)}")
        check(0 <= x and 0 <= y and x + w <= fw and y + h <= fh,
              f"rectangle out of bounds ({x},{y},{w},{h})")
        # The wire payload is tightly packed rows of the rectangle
        # (protocol.h). Applying it to the strided persistent framebuffer
        # must scatter row by row, exactly as the Android receiver does;
        # a contiguous write only lands correctly for full-width
        # rectangles and silently corrupts every partial rectangle.
        w4 = m["width"] * 4
        payload = m["payload"]
        for row in range(m["height"]):
            dst = ((y + row) * W + x) * 4
            self.staging[dst:dst + w4] = payload[row * w4:(row + 1) * w4]
        self.applied += 1
        self.received_count += 1

    def _feed_tx_end(self, m):
        if self.active_tx == -1:
            self.error("TX_END without an active transaction")
        if m["transaction_id"] != self.active_tx:
            self.error(f"TX_END transaction mismatch: {m['transaction_id']} "
                       f"vs active {self.active_tx}")
        if (m["rectangle_count"] != self.expected_count
                or m["rectangle_index"] != self.expected_count):
            self.error(f"TX_END count mismatch: header count="
                       f"{m['rectangle_count']} index={m['rectangle_index']} "
                       f"expected={self.expected_count}")
        if self.received_count != self.expected_count:
            self.error(f"TX_END with incomplete rectangle set: received="
                       f"{self.received_count} expected={self.expected_count}")
        self.last_tx_id = self.active_tx
        self.active_tx = -1
        self.expected_count = 0
        self.received_count = 0
        self.completed += 1
        self.visible = bytearray(self.staging)  # the only visibility point


def read_transaction(sock, client, timeout, what, max_messages=100000):
    """Read messages until the active transaction completes. Returns the
    TX_END message."""
    for n in range(max_messages):
        m = read_message(sock, timeout, f"{what} message {n + 1}")
        client.feed(m)
        if m["message_type"] == MSG_TX_END:
            return m
    raise Fail(f"{what}: transaction exceeded {max_messages} messages")


def ppm_to_payload(data, w, h):
    """Convert x11_capture P6 RGB PPM data to wire BGRA8888 (alpha=255)."""
    out = bytearray(w * h * 4)
    for y in range(h):
        row = data[y * w * 3:(y + 1) * w * 3]
        base = y * w * 4
        rowout = out[base:base + w * 4]
        rowout[0::4] = row[2::3]
        rowout[1::4] = row[1::3]
        rowout[2::4] = row[0::3]
        rowout[3::4] = b"\xff" * w
        out[base:base + w * 4] = rowout
    return bytes(out)


def read_ppm_payload(path):
    with open(path, "rb") as f:
        check(f.readline().strip() == b"P6", "truth file is not P6")
        dims = f.readline().split()
        while len(dims) < 3:
            dims += f.readline().split()
        w, h, maxval = int(dims[0]), int(dims[1]), int(dims[2])
        check(maxval == 255, "unexpected PPM maxval")
        # The dims loop consumed the maxval token; pixel data starts now.
        data = f.read(w * h * 3)
    check(len(data) == w * h * 3, "truncated PPM")
    check((w, h) == (W, H), f"truth dimensions {(w, h)}")
    return ppm_to_payload(data, w, h)


def formula_payload(w, h):
    """Byte reproduction of tools/x11_pattern.c on an 888 visual."""
    r_plane = bytes((x * 255) // (w - 1) for x in range(w))
    b_planes = []
    for phase in (0, 1):
        row = bytearray()
        for bx in range(w // 120):
            row += bytes([255 if ((bx + phase) & 1) else 0]) * 120
        check(len(row) == w, "checker plane width")
        b_planes.append(bytes(row))
    out = bytearray(h * w * 4)
    for y in range(h):
        g = (y * 255) // (h - 1)
        base = y * w * 4
        rowout = out[base:base + w * 4]
        rowout[0::4] = b_planes[(y // 120) & 1]
        rowout[1::4] = bytes([g]) * w
        rowout[2::4] = r_plane
        rowout[3::4] = b"\xff" * w
        out[base:base + w * 4] = rowout
    return bytes(out)


def compare_stats(a, b, w, h):
    """Compare two payload-format buffers: exact rows, mismatched pixels,
    max per-pixel channel delta, first mismatch."""
    exact_rows = 0
    mismatch_pixels = 0
    max_delta = 0
    first = None
    row_bytes = w * 4
    for y in range(h):
        ra = a[y * row_bytes:(y + 1) * row_bytes]
        rb = b[y * row_bytes:(y + 1) * row_bytes]
        if ra == rb:
            exact_rows += 1
            continue
        for x in range(w):
            oa = x * 4
            delta = max(abs(ra[oa] - rb[oa]), abs(ra[oa + 1] - rb[oa + 1]),
                        abs(ra[oa + 2] - rb[oa + 2]))
            if delta:
                mismatch_pixels += 1
                if delta > max_delta:
                    max_delta = delta
                if first is None:
                    first = (x, y, tuple(ra[oa:oa + 4]), tuple(rb[oa:oa + 4]))
    return exact_rows, mismatch_pixels, max_delta, first


def first_difference(a, b):
    for i in range(0, len(a), 4):
        if a[i:i + 4] != b[i:i + 4]:
            x, y = (i // 4) % W, (i // 4) // W
            return (i, x, y, a[i:i + 4], b[i:i + 4])
    return None


def port_is_listening(port):
    with socket.socket() as s:
        s.settimeout(1.0)
        try:
            s.connect((HOST, port))
            return True
        except OSError:
            return False


def log_tail(path, n=10):
    try:
        return Path(path).read_text(errors="replace").splitlines()[-n:]
    except OSError:
        return []


def main():
    signal.signal(signal.SIGALRM, on_alarm)
    signal.alarm(GLOBAL_TIMEOUT)

    sender_proc = None
    pattern_proc = None
    sock = None
    try:
        # --- Precondition checks (fail closed; never load modules). ---
        check(os.environ.get("DISPLAY"), "DISPLAY is not set")
        sender = require_executable(SENDER_BIN)
        pattern = require_executable(PATTERN_BIN)
        capture = require_executable(CAPTURE_BIN)
        preflight = require_executable(PREFLIGHT_BIN)
        xdotool = require_executable(XDOTool)
        print(f"binaries verified: sender={sender} pattern={pattern} "
              f"capture={capture} preflight={preflight}")

        pre = subprocess.run([preflight], capture_output=True, text=True,
                             timeout=RUN_TIMEOUT)
        check(pre.returncode == 0,
              f"preflight failed (rc={pre.returncode}):\n{pre.stdout}{pre.stderr}")
        print("preflight: OK (VKMS loaded, Virtual-1-1 available, "
              "provider association verified)")

        with socket.socket() as probe:
            probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            try:
                probe.bind((HOST, PORT))
            except OSError:
                raise Fail(f"test port {PORT} already in use")

        # Park the pointer on the physical display: no cursor in capture.
        subprocess.run([xdotool, "mousemove", "100", "100"], timeout=5, check=True)

        # --- Deterministic source image. ---
        with open(PATTERN_LOG, "w") as log:
            pattern_proc = subprocess.Popen([pattern], stdout=log,
                                            stderr=subprocess.STDOUT)
        check(wait_for_log(PATTERN_LOG, "window=", READY_TIMEOUT),
              "x11_pattern did not start")
        check("x=3240 y=0 width=3120 height=1440" in PATTERN_LOG.read_text(),
              "pattern window geometry unexpected")
        time.sleep(0.5)

        # --- Independent screen truth (separate process, separate SHM). ---
        cap = subprocess.run(
            [capture, "capture", "3240", "0", str(W), str(H), str(TRUTH_PPM)],
            capture_output=True, text=True, timeout=RUN_TIMEOUT)
        check(cap.returncode == 0,
              f"x11_capture failed (rc={cap.returncode}):\n{cap.stdout}{cap.stderr}")
        truth = read_ppm_payload(TRUTH_PPM)
        print(f"screen truth captured: {TRUTH_PPM.name} "
              f"({len(truth):,} payload bytes)")

        # Formula sanity (reported, tolerance-based; not the strict oracle).
        formula = formula_payload(W, H)
        exact_rows, mism_px, max_delta, first = compare_stats(truth, formula, W, H)
        total_px = W * H
        sanity_ok = (max_delta <= 4 and
                     mism_px <= total_px * 0.01)
        print(f"formula sanity: exact rows {exact_rows}/{H}, "
              f"mismatched pixels {mism_px}/{total_px} "
              f"({100.0 * mism_px / total_px:.4f}%), max channel delta {max_delta}")
        if first:
            print(f"  first formula mismatch: x={first[0]} y={first[1]} "
                  f"screen={first[2]} formula={first[3]}")
        check(sanity_ok,
              "screen content does not look like the deterministic pattern "
              f"(max_delta={max_delta}, mism_px={mism_px})")

        # --- The sender: the only TCP server in this test. ---
        with open(SENDER_LOG, "w") as log:
            sender_proc = subprocess.Popen(
                [sender, "--mode", "tiles", "--fps", "60", "--port", str(PORT)],
                stdout=log, stderr=subprocess.STDOUT)
        check(wait_for_log(SENDER_LOG, "listening on", READY_TIMEOUT),
              f"sender did not start listening; log tail: {log_tail(SENDER_LOG)}")
        time.sleep(0.3)
        check(sender_proc.poll() is None,
              f"sender exited during startup (rc={sender_proc.returncode}); "
              f"log tail: {log_tail(SENDER_LOG)}")

        client = ClientReceiver()
        bytes_received = 0

        # Phase 1: initial full-frame synchronization transaction.
        sock = socket.create_connection((HOST, PORT), timeout=CONNECT_TIMEOUT)
        client.connection_started()
        first_msg = read_message(sock, READ_TIMEOUT, "initial")
        bytes_received += HEADER_SIZE + len(first_msg["payload"])
        check(first_msg["message_type"] == MSG_RECT_UPDATE,
              "initial message is not a rectangle update")
        check(first_msg["flags"] & FLAG_FULL_FRAME,
              "initial rectangle is not flagged FULL_FRAME")
        check((first_msg["x"], first_msg["y"], first_msg["width"],
               first_msg["height"]) == (0, 0, W, H),
              "initial full-frame rectangle unexpected")
        client.feed(first_msg)
        check(client.visible is None,
              "full-frame rectangle became visible before TX_END")
        end = read_transaction(sock, client, READ_TIMEOUT, "initial tx")
        bytes_received += HEADER_SIZE
        check(client.completed == 1 and client.received_count == 0,
              "initial transaction state unexpected")
        diff = first_difference(bytes(client.visible), truth)
        if diff is not None:
            raise Fail(f"initial framebuffer mismatch vs screen truth at byte "
                       f"{diff[0]} (x={diff[1]},y={diff[2]}): "
                       f"got {diff[3]} expected {diff[4]}")
        first_tx_id = client.last_tx_id
        print(f"PASS phase 1: initial full-frame transaction (tx {first_tx_id}, "
              f"1 rectangle, TX_END sequence {end['sequence']}); "
              f"{HEADER_SIZE + FULL_PAYLOAD + HEADER_SIZE:,} bytes; "
              f"reconstructed framebuffer byte-exact vs independent screen "
              f"capture; capture_ns={first_msg['capture_ns']:,} "
              f"convert_ns={first_msg['convert_ns']:,}")

        # Phase 2: unchanged framebuffer => zero pixel payload, no TX_END.
        phase2_bytes = 0
        sock.settimeout(STATIC_WINDOW)
        try:
            while True:
                chunk = sock.recv(65536)
                if not chunk:
                    raise Fail("connection closed during static window")
                phase2_bytes += len(chunk)
        except socket.timeout:
            pass
        check(phase2_bytes == 0,
              f"static window received {phase2_bytes} bytes; expected 0")
        sender_text = SENDER_LOG.read_text(errors="replace")
        check("receiver disconnected by peer" not in sender_text,
              "sender reported a disconnect during the static window")
        print(f"PASS phase 2: zero pixel payload over {STATIC_WINDOW}s static "
              f"window (0 rectangles, 0 TX_END, 0 bytes)")

        # Phase 3: disconnect; the sender must notice and invalidate.
        tx_before = client.last_tx_id
        seq_before = client.last_sequence
        client.connection_ended()
        sock.close()
        sock = None
        check(wait_for_log(SENDER_LOG, "receiver disconnected by peer", 10.0),
              "sender did not detect the disconnect")
        print("PASS phase 3: sender detected disconnect and invalidated "
              "reference state")

        # Phase 4: reconnect => first message must be a full-frame
        # transaction with a strictly newer transaction_id.
        sock = socket.create_connection((HOST, PORT), timeout=CONNECT_TIMEOUT)
        client.connection_started()
        first_msg = read_message(sock, READ_TIMEOUT, "reconnect")
        bytes_received += HEADER_SIZE + len(first_msg["payload"])
        check(first_msg["message_type"] == MSG_RECT_UPDATE
              and (first_msg["flags"] & FLAG_FULL_FRAME),
              "reconnect first message is not a full-frame rectangle")
        check(first_msg["transaction_id"] > tx_before,
              f"reconnect transaction_id {first_msg['transaction_id']} not "
              f"newer than {tx_before}")
        check(first_msg["sequence"] > seq_before,
              f"reconnect sequence {first_msg['sequence']} not newer than "
              f"{seq_before}")
        check((first_msg["x"], first_msg["y"], first_msg["width"],
               first_msg["height"]) == (0, 0, W, H),
              "reconnect full-frame rectangle unexpected")
        client.feed(first_msg)
        read_transaction(sock, client, READ_TIMEOUT, "reconnect tx")
        bytes_received += HEADER_SIZE
        check(client.visible is not None, "resync transaction did not complete")
        diff = first_difference(bytes(client.visible), truth)
        if diff is not None:
            raise Fail(f"resynchronized framebuffer mismatch vs screen truth "
                       f"at byte {diff[0]} (x={diff[1]},y={diff[2]}): "
                       f"got {diff[3]} expected {diff[4]}")
        print(f"PASS phase 4: reconnect full-frame resync (tx "
              f"{first_msg['transaction_id']}, sequence {client.last_sequence}); "
              f"byte-exact vs screen truth")

        # Phase 5: post-resync suppression — the reference is valid again.
        phase5_bytes = 0
        sock.settimeout(RESYNC_STATIC_WINDOW)
        try:
            while True:
                chunk = sock.recv(65536)
                if not chunk:
                    raise Fail("connection closed during post-resync window")
                phase5_bytes += len(chunk)
        except socket.timeout:
            pass
        check(phase5_bytes == 0,
              f"post-resync window received {phase5_bytes} bytes; expected 0")
        sock.close()
        sock = None
        print(f"PASS phase 5: zero bytes over {RESYNC_STATIC_WINDOW}s "
              f"post-resync static window")

        # Sender-side counters for the report.
        last_progress = None
        for line in SENDER_LOG.read_text(errors="replace").splitlines():
            if line.startswith("capture="):
                last_progress = line
        print(f"sender counters (last progress line): {last_progress}")
        print(f"client totals: transactions={client.completed} "
              f"rectangles={client.applied} bytes_received={bytes_received:,}")

        # Production preservation check.
        check(port_is_listening(PROD_PORT),
              f"production port {PROD_PORT} is no longer listening")
        print(f"production preserved: port {PROD_PORT} still listening; "
              f"ADB mappings untouched")
        print("E1.1 integration: PASS")
        return 0

    except Fail as exc:
        print(f"E1.1 integration: FAIL: {exc}", file=sys.stderr)
        if sender_proc is not None:
            print("sender log tail:", file=sys.stderr)
            for line in log_tail(SENDER_LOG):
                print("  " + line, file=sys.stderr)
        return 1
    except subprocess.TimeoutExpired as exc:
        print(f"E1.1 integration: FAIL: command timeout: {exc}", file=sys.stderr)
        return 1
    finally:
        signal.alarm(0)
        if sock is not None:
            try:
                sock.close()
            except OSError:
                pass
        # Terminate ONLY the processes this test started, by handle.
        for name, proc in (("sender", sender_proc), ("pattern", pattern_proc)):
            if proc is not None and proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
        time.sleep(0.3)
        if port_is_listening(PORT):
            print(f"WARNING: test port {PORT} still accepting connections",
                  file=sys.stderr)


if __name__ == "__main__":
    sys.exit(main())
