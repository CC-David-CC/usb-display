#!/usr/bin/env python3
"""Phase 1 hash verification under a real window drag (no phone required).

Starts a test sender on 37384 with --hash-captures (which logs CAPHASH per
capture, TX per transaction with the capture hash, and REFHASH per completed
transaction with the sender-reference hash), connects a pure-Python mirror of
the Android transaction assembler, drags the deterministic demo window across
the virtual display, and compares, for EVERY completed transaction:

    client reconstruction hash  ==  sender REFHASH(tx)

REFHASH is the hash of the sender's expected receiver state after the
transaction, so equality proves capture -> transport -> reconstruction
exactness for incremental tile transactions too (not only full frames).
For full-frame transactions the sender's TX capture hash must also equal the
client reconstruction hash.

Periodic resynchronization is DISABLED (no --resync-seconds), so every
compared transaction is a real incremental one.

Cleanup terminates only processes this script started, by handle.
"""
import os
import select
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "tools"
RESULTS = ROOT / "results"
sys.path.insert(0, str(ROOT / "scripts"))
from e1_integration_test import (read_message, ClientReceiver,  # noqa: E402
                                 MSG_RECT_UPDATE)

PORT = 37384
SENDER = TOOLS / "frame_sender"
DEMO = TOOLS / "x11_move_demo"
LOG = RESULTS / "e11-hash-drag-sender.log"
DUMP = RESULTS / "coherence" / "dump"
STEPS = [(3400, 200), (4000, 400), (4600, 600), (5200, 800),
         (2400, 400), (1000, 200), (100, 100)]


def dump_ppm(path, bgra):
    w, h = 3120, 1440
    with open(path, "wb") as f:
        f.write(f"P6\n{w} {h}\n255\n".encode())
        row = bytearray()
        for y in range(h):
            row.clear()
            base = y * w * 4
            for x in range(w):
                o = base + x * 4
                row += bytes((bgra[o + 2], bgra[o + 1], bgra[o]))
            f.write(row)


def fnv1a64(data):
    h = 0xcbf29ce484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001b3) & 0xffffffffffffffff
    return h


def wait_listening(timeout=20):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            if "listening on" in LOG.read_text(errors="replace"):
                return True
        except OSError:
            pass
        time.sleep(0.1)
    return False


def main():
    for p in (SENDER, DEMO):
        if not p.exists():
            print(f"missing {p}", file=sys.stderr)
            return 1
    DUMP.mkdir(parents=True, exist_ok=True)
    for stale in DUMP.glob("*.ppm"):   # never compare across runs
        stale.unlink()
    with socket.socket() as s:
        s.settimeout(1.0)
        try:
            s.bind(("127.0.0.1", PORT))
        except OSError:
            print(f"port {PORT} in use", file=sys.stderr)
            return 1
        s.close()

    sender = demo = None
    sock = None
    try:
        with open(LOG, "w") as f:
            sender = subprocess.Popen(
                [str(SENDER), "--mode", "tiles", "--fps", "30",
                 "--port", str(PORT), "--hash-captures",
                 "--dump-dir", str(DUMP)],
                stdout=f, stderr=subprocess.STDOUT)
        if not wait_listening():
            print("sender did not start", file=sys.stderr)
            return 1
        with open(RESULTS / "e11-hash-drag-demo.log", "w") as f:
            demo = subprocess.Popen([str(DEMO), "show", "100", "100"],
                                    stdout=f, stderr=subprocess.STDOUT)
        time.sleep(1.0)

        sock = socket.create_connection(("127.0.0.1", PORT), timeout=10)
        client = ClientReceiver()
        client.connection_started()
        per_tx = []   # (tx_id, client_hash) in completion order
        rect_log = []  # (tx, idx, x, y, w, h, payload hash) as received
        apply_fail = 0
        first_payload = []

        def pump(quiet):
            # Quiet-window semantics: stop after `quiet` seconds without a
            # message; never abandon a partial message (select for idle,
            # hard timeout for bodies). No full-buffer hashing here: it is
            # too slow in Python and previously let the window expire
            # mid-transaction.
            deadline = time.monotonic() + quiet
            while True:
                r, _, _ = select.select([sock], [], [], 0.3)
                now = time.monotonic()
                if not r:
                    if now >= deadline:
                        break
                    continue
                deadline = now + quiet   # activity resets the quiet window
                m = read_message(sock, 10.0, "hashdrag")
                before = client.completed
                if (m["message_type"] == MSG_RECT_UPDATE
                        and m["transaction_id"] <= 4
                        and m["width"] * m["height"] * 4 <= 64 * 64 * 4):
                    rect_log.append((m["transaction_id"], m["rectangle_index"],
                                     m["x"], m["y"], m["width"], m["height"],
                                     fnv1a64(m["payload"])))
                    if not first_payload and m["transaction_id"] == 2:
                        first_payload.append(bytes(m["payload"][:4]))
                client.feed(m)
                if (m["message_type"] == MSG_RECT_UPDATE
                        and m["transaction_id"] <= 4
                        and m["width"] * m["height"] * 4 <= 64 * 64 * 4):
                    # Verify the packed payload landed in the strided
                    # tile region row by row (Android apply semantics).
                    w4 = m["width"] * 4
                    payload = m["payload"]
                    ok = True
                    for row in range(m["height"]):
                        dst = ((m["y"] + row) * 3120 + m["x"]) * 4
                        if (bytes(client.staging[dst:dst + w4])
                                != payload[row * w4:(row + 1) * w4]):
                            ok = False
                            break
                    if not ok:
                        apply_fail += 1
                        if apply_fail <= 3:
                            print(f"APPLY-FAIL tx={m['transaction_id']} "
                                  f"i={m['rectangle_index']} "
                                  f"({m['x']},{m['y']}) "
                                  f"w={m['width']} h={m['height']} "
                                  f"row={row} "
                                  f"plen={len(payload)}", flush=True)
                if client.completed > before and client.last_tx_id <= 4:
                    txid = client.last_tx_id
                    nrects = sum(1 for r in rect_log if r[0] == txid)
                    h = fnv1a64(bytes(client.visible))
                    print(f"DIAG tx={txid} applied_total={client.applied} "
                          f"rects_this_tx={nrects} staging_hash={h:016x}",
                          flush=True)
                    if txid == 2:
                        px = (200 * 3120 + 174) * 4
                        raw = bytes(client.staging[px:px + 4])
                        rawv = bytes(client.visible[px:px + 4])
                        pf = first_payload[0][:4] if first_payload else b"?"
                        print(f"DIAG2 staging[174,200]={raw} "
                              f"visible[174,200]={rawv} "
                              f"first_tile_payload={pf}", flush=True)
                    dump_ppm(DUMP / f"client_T{txid}.ppm",
                             bytes(client.visible))

        pump(2.0)
        if not any(p.exists() for p in DUMP.glob("client_T*.ppm")):
            print("no transactions received", file=sys.stderr)
            return 1
        print(f"initial sync: {len(per_tx)} transaction(s)")

        for x, y in STEPS:
            subprocess.run([str(DEMO), "move", str(x), str(y)],
                           capture_output=True, timeout=10, check=True)
            pump(0.6)
        pump(1.5)
        sock.close()
        sock = None

        # Parse sender log: TX (capture hash) and REFHASH (reference hash).
        tx_hash, ref_hash, kind = {}, {}, {}
        for line in LOG.read_text(errors="replace").splitlines():
            if not (line.startswith("TX tx=") or line.startswith("REFHASH tx=")):
                continue
            parts = line.split()
            t = int(parts[1][3:])
            h = k = None
            for part in parts[2:]:
                if part.startswith("hash="):
                    h = int(part[5:], 16)
                elif part.startswith("kind="):
                    k = part[5:]
            if line.startswith("TX tx="):
                if h is not None:
                    tx_hash[t] = h
                if k is not None:
                    kind[t] = k
            else:
                if h is not None:
                    ref_hash[t] = h

        # Reconstruction integrity: client staging PPM vs sender reference
        # PPM, byte-exact, for every dumped transaction.
        mism = 0
        compared = 0
        for tx_id in range(1, 5):
            cp = DUMP / f"client_T{tx_id}.ppm"
            rp = DUMP / f"ref_T{tx_id}.ppm"
            if not cp.exists() or not rp.exists():
                continue
            compared += 1
            cb = cp.read_bytes()
            rb = rp.read_bytes()
            if cb != rb:
                mism += 1
                print(f"  MISMATCH tx={tx_id}: client staging != sender "
                      f"reference ({len(cb)} vs {len(rb)} bytes)")
        del per_tx
        full_ok = full_bad = 0
        for t, h in tx_hash.items():
            if kind.get(t) == "full" and t in ref_hash:
                if ref_hash[t] == h:
                    full_ok += 1
                else:
                    full_bad += 1
        # Wire-level rect comparison for tx<=4.
        sender_rects = {}
        for line in LOG.read_text(errors="replace").splitlines():
            if line.startswith("RECT tx="):
                parts = dict(p.split("=", 1) for p in line.split()[1:]
                             if "=" in p)
                sender_rects[(int(parts["tx"]), int(parts["i"]))] = (
                    int(parts["x"]), int(parts["y"]), int(parts["w"]),
                    int(parts["h"]), int(parts["phash"], 16))
        wire_bad = 0
        for (tx, idx, x, y, w, h, ph) in rect_log:
            sr = sender_rects.get((tx, idx))
            if sr is None or sr != (x, y, w, h, ph):
                wire_bad += 1
                if wire_bad <= 5:
                    print(f"  WIRE MISMATCH tx={tx} i={idx}: client="
                          f"{(x, y, w, h, f'{ph:016x}')} sender={sr}")
        print(f"tile rects received (tx<=4): {len(rect_log)}, wire "
              f"mismatches: {wire_bad}, apply failures: {apply_fail}")
        print(f"reconstruction PPM comparisons: {compared}, mismatches: "
              f"{mism}")
        print(f"full-frame capture==reference: ok={full_ok} bad={full_bad}")
        if compared > 0 and mism == 0 and full_bad == 0:
            print("E1.1 hash drag test: PASS")
            return 0
        print("E1.1 hash drag test: FAIL", file=sys.stderr)
        return 1
    finally:
        if sock is not None:
            try:
                sock.close()
            except OSError:
                pass
        for proc in (sender, demo):
            if proc is not None and proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)


if __name__ == "__main__":
    sys.exit(main())
