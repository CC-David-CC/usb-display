#!/usr/bin/env python3
"""E1.1 pixel-correctness check: phone screencap vs independent X capture.

Captures the virtual monitor region with tools/x11_capture (PPM, independent
process/SHM segment) and the phone panel with `adb exec-out screencap`
(raw mode: 16-byte header {width u32, height u32, 1, 1} followed by tightly
packed RGBA8888), then compares every pixel.

The receiver draws our BGRA8888 wire payload into an ARGB_8888 bitmap, so
the phone bytes should match the X ground truth exactly once the channel
order is accounted for; both candidate orders (RGBA / BGRA) are tried and
the better one is reported.

Optionally writes a filtered-0 PNG of the phone capture for the record.
"""

import argparse
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "tools"
RESULTS = ROOT / "results"

W, H = 3120, 1440
TRUTH_PPM = RESULTS / "e11-pixel-truth.ppm"


def fail(msg):
    print(f"pixel check: FAIL: {msg}", file=sys.stderr)
    sys.exit(1)


def read_ppm_rgb(path):
    with open(path, "rb") as f:
        if f.readline().strip() != b"P6":
            fail("truth file is not P6")
        dims = f.readline().split()
        while len(dims) < 3:
            dims += f.readline().split()
        w, h, maxval = int(dims[0]), int(dims[1]), int(dims[2])
        if maxval != 255 or (w, h) != (W, H):
            fail(f"unexpected PPM: {w}x{h} maxval={maxval}")
        data = f.read(w * h * 3)
    if len(data) != w * h * 3:
        fail("truncated PPM")
    return data


def reorder(buf, order):
    """Return bytes regrouped as R,G,B triplets per pixel for comparison."""
    if order == "identity":
        return buf  # already RGB triplet layout (PPM)
    # body layout is 4 bytes/pixel; produce RGB triplets.
    out = bytearray(len(buf) // 4 * 3)
    if order == "rgba":
        out[0::3] = buf[0::4]
        out[1::3] = buf[1::4]
        out[2::3] = buf[2::4]
    else:  # bgra
        out[0::3] = buf[2::4]
        out[1::3] = buf[1::4]
        out[2::3] = buf[0::4]
    return bytes(out)


def compare(truth_rgb, phone_rgb):
    """Row-exact comparison with per-pixel fallback stats."""
    row = W * 3
    exact_rows = 0
    mismatch_pixels = 0
    max_delta = 0
    first = None
    for y in range(H):
        a = truth_rgb[y * row:(y + 1) * row]
        b = phone_rgb[y * row:(y + 1) * row]
        if a == b:
            exact_rows += 1
            continue
        for x in range(0, row, 3):
            d = max(abs(a[x] - b[x]), abs(a[x + 1] - b[x + 1]),
                    abs(a[x + 2] - b[x + 2]))
            if d:
                mismatch_pixels += 1
                if d > max_delta:
                    max_delta = d
                if first is None:
                    first = (x // 3, y, tuple(a[x:x + 3]), tuple(b[x:x + 3]))
    return exact_rows, mismatch_pixels, max_delta, first


def write_png_filter0(path, rgba_body):
    """Minimal PNG encoder (filter 0 per row) for the record."""
    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)

    stride = W * 4
    raw = bytearray()
    for y in range(H):
        raw.append(0)
        raw += rgba_body[y * stride:(y + 1) * stride]
    png = (b"\x89PNG\r\n\x1a\n"
           + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 6, 0, 0, 0))
           + chunk(b"IDAT", zlib.compress(bytes(raw), 6))
           + chunk(b"IEND", b""))
    Path(path).write_bytes(png)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--adb", default=str(Path.home()
                    / ".local/opt/android-sdk/platform-tools/adb"))
    ap.add_argument("--save-png", default=None,
                    help="write the phone capture to this PNG path")
    ap.add_argument("--tolerance-pixels", type=float, default=0.0001,
                    help="max mismatched-pixel fraction for PASS")
    args = ap.parse_args()

    capture = str(TOOLS / "x11_capture")
    if not Path(capture).exists():
        fail(f"missing {capture}")

    t0 = time.monotonic()
    cap = subprocess.run([capture, "capture", "3240", "0", str(W), str(H),
                          str(TRUTH_PPM)],
                         capture_output=True, text=True, timeout=30)
    if cap.returncode != 0:
        fail(f"x11_capture failed: {cap.stdout}{cap.stderr}")
    truth = read_ppm_rgb(TRUTH_PPM)
    print(f"X truth captured in {time.monotonic() - t0:.2f}s "
          f"({len(truth):,} RGB bytes)")

    t0 = time.monotonic()
    raw = subprocess.run([args.adb, "exec-out", "screencap"],
                         capture_output=True, timeout=30)
    if raw.returncode != 0:
        fail(f"screencap failed: {raw.stderr.decode(errors='replace')}")
    data = raw.stdout
    if len(data) != 16 + W * H * 4:
        fail(f"screencap raw size {len(data)} != {16 + W * H * 4}")
    width, height, f1, f2 = struct.unpack("<IIII", data[:16])
    if (width, height) != (W, H):
        fail(f"screencap header dimensions {(width, height)}")
    body = data[16:]
    print(f"phone screencap captured in {time.monotonic() - t0:.2f}s "
          f"(header {width}x{height} {f1} {f2}; {len(body):,} pixel bytes)")

    best = None
    for order in ("rgba", "bgra"):
        phone_rgb = reorder(body, order)
        exact_rows, mism, max_delta, first = compare(truth, phone_rgb)
        frac = mism / (W * H)
        print(f"order {order.upper()}: exact rows {exact_rows}/{H}, "
              f"mismatched pixels {mism}/{W * H} ({100.0 * frac:.4f}%), "
              f"max channel delta {max_delta}")
        if first:
            print(f"  first mismatch: x={first[0]} y={first[1]} "
                  f"screen={first[2]} phone={first[3]}")
        if best is None or mism < best[1]:
            best = (order, mism, max_delta, exact_rows, first)

    order, mism, max_delta, exact_rows, first = best
    total = W * H
    if mism <= total * args.tolerance_pixels:
        print(f"pixel check: PASS ({order.upper()} order; "
              f"{total - mism:,}/{total:,} pixels exact)")
    else:
        print(f"pixel check: FAIL (best order {order.upper()}: "
              f"{mism:,}/{total:,} pixels differ, max delta {max_delta})",
              file=sys.stderr)
        sys.exit(1)

    if args.save_png:
        write_png_filter0(args.save_png, body)
        print(f"phone capture saved: {args.save_png}")


if __name__ == "__main__":
    main()
