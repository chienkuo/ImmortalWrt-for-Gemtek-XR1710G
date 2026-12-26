#!/usr/bin/env python3
"""One-shot rescue session: auto-send FIP at the XMODEM door, then hand
the same serial port to your keyboard (auto-Enter during countdowns too).

Phase 1: spam 'x' until door prompt + 'C', XMODEM-send the FIP file.
Phase 2: interactive pump. Auto '\\r' every 0.5 s for 40 s (catch
         autoboot / ECNT>), manual typing passes through live.
Ctrl-] quits anytime in phase 2.
"""
import os
import select
import sys
import termios
import time
import tty

import serial

PORT = "/dev/cu.wchusbserial2120"
BAUD = 115200
FILE = sys.argv[1] if len(sys.argv) > 1 else "mtd0-fip126k.bin"
LOG = "rescue_session.log"

ser = serial.Serial(PORT, BAUD, timeout=0.1)
logfile = open(LOG, "ab", buffering=0)


def note(msg):
    logfile.write(f"\n##### {time.strftime('%H:%M:%S')} {msg}\n".encode())
    print(f"[ses] {msg}", flush=True)


def feed(data):
    logfile.write(data)
    os.write(1, data)


def crc16(data):
    crc = 0
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def read_byte(seconds=5):
    end = time.time() + seconds
    while time.time() < end:
        b = ser.read(1)
        if b:
            return b[0]
    return None


def send_file(path):
    data = open(path, "rb").read()
    assert len(data) % 1024 == 0, f"{path} not multiple of 1024"
    total = len(data) // 1024
    seq = 1
    note(f"sending {path}: {total} blocks")
    for i in range(total):
        chunk = data[i * 1024:(i + 1) * 1024]
        pkt = bytes([0x02, seq, 0xFF - seq]) + chunk + crc16(chunk).to_bytes(2, "big")
        ok = False
        for _ in range(10):
            ser.write(pkt)
            ser.flush()
            c = read_byte(5)
            if c == 0x06:
                ok = True
                seq = (seq + 1) & 0xFF
                break
            if c == 0x18:
                note(f"block {i + 1}: receiver CAN")
                return False
            if c is not None and c != 0x06:
                note(f"block {i + 1}: got 0x{c:02x}")
        if not ok:
            note(f"FAILED at block {i + 1}/{total}")
            return False
        if (i + 1) % 64 == 0 or i + 1 == total:
            note(f"progress {(i + 1) * 1024}/{len(data)}")
    ser.write(b"\x04")
    ser.flush()
    c = read_byte(10)
    note(f"EOT answered 0x{c:02x}" if c else "EOT unanswered")
    return c == 0x06


note(f"=== session start; file={FILE}")
print("Phase 1: POWER-CYCLE the router now; 'x' spam active. Ctrl-C aborts.",
      flush=True)
armed_until = 0.0
x_timer = 0.0
t0 = time.time()
sent = False
while time.time() - t0 < 900 and not sent:
    data = ser.read(256)
    now = time.time()
    if now - x_timer > 0.3:
        ser.write(b"x")
        ser.flush()
        x_timer = now
    if not data:
        continue
    feed(data)
    if b"ress" in data:
        armed_until = time.time() + 5
        note("prompt seen -> next C triggers send")
    if time.time() <= armed_until and b"C" in data:
        armed_until = 0.0
        sent = send_file(FILE)
        break

if not sent:
    note("phase 1 did not complete; still entering interactive mode")

print("\n[ses] ===== PHASE 2: INTERACTIVE =====", flush=True)
print("[ses] auto-barrage (CR LF sp Ctrl-C 0 h) for 45 s. WATCH the screen.", flush=True)
print("[ses] target: Hit any key / ECNT> / # / =>", flush=True)
print("[ses] at 'Press x to update firmware': press x ONCE, observe only.", flush=True)
print("[ses] DO NOT SEND ANY FILE at that door. Ctrl-] quits.", flush=True)

old = termios.tcgetattr(sys.stdin)
try:
    tty.setraw(sys.stdin)
    fd_in = sys.stdin.fileno()
    auto_until = time.time() + 45
    last_enter = 0.0
    barrage = [b"\r", b"\n", b" ", b"\x03", b"0", b"h"]
    bi = 0
    while True:
        r, _, _ = select.select([ser.fd, fd_in], [], [], 0.02)
        if ser.fd in r:
            d = ser.read(256)
            if d:
                feed(d)
        if fd_in in r:
            k = os.read(fd_in, 1024)
            if b"\x1d" in k:
                break
            ser.write(k)
            ser.flush()
        now = time.time()
        if now < auto_until and now - last_enter > 0.25:
            ser.write(barrage[bi % len(barrage)])
            ser.flush()
            bi += 1
            last_enter = now
except KeyboardInterrupt:
    pass
finally:
    termios.tcsetattr(sys.stdin, termios.TCSADRAIN, old)
    print("\n[ses] bye", flush=True)
