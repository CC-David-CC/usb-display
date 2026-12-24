#!/usr/bin/env bash
# Host-runnable deterministic tests for the pure-Java protocol/transaction
# classes (no Android SDK required).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$ROOT/android/app/src/main/java/com/usbdisplay/receiver"
OUT="$ROOT/android/build/test"
mkdir -p "$OUT"
javac -d "$OUT" \
    "$SRC/FrameMessage.java" \
    "$SRC/TransactionAssembler.java" \
    "$SRC/PresentationSlots.java" \
    "$ROOT/android/test/TransactionAssemblerTest.java" \
    "$ROOT/android/test/PresentationSlotsTest.java"
java -cp "$OUT" com.usbdisplay.receiver.TransactionAssemblerTest
java -cp "$OUT" com.usbdisplay.receiver.PresentationSlotsTest
