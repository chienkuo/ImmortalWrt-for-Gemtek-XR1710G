#!/usr/bin/env python3
"""Two-door restore, one session:
  A) cold boot -> 'Press x' (bricked-chain door): XMODEM mtd0-fip126k.bin
     -> runs BL2 chain from SRAM, device warm-reboots
  B) 'Press x to update firmware' (RAM-BL2 flash door): XMODEM
     mtd0-head512k.bin -> BL2 writes it to flash @0
  then: interactive + auto-barrage, power-cycle, catch ECNT>.
Ctrl-] quits interactive phase.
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
FIP_A = "mtd0-fip126k.bin"
IMG_B = "mtd0-head512k.bin"
LOG = "door_session.log"

ser = serial.Serial(PORT, BAUD, timeout=0.05)
logfile = open(LOG, "ab", buffering=0)


def note(msg):
    logfile.write(f"\n##### {time.strftime('%H:%M:%S')} {msg}\n".encode())
    print(f"\n[door] {msg}\n", flush=True)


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
    assert len(data) % 1024 == 0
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
        if not ok:
            note(f"FAILED at block {i + 1}/{total}")
            return False
        if (i + 1) % 128 == 0 or i + 1 == total:
            note(f"progress {(i + 1) * 1024}/{len(data)}")
    ser.write(b"\x04")
    ser.flush()
    c = read_byte(10)
    note(f"EOT answered {'0x%02x' % c if c is not None else 'silence'}")
    return c == 0x06


def arm_and_send(label, path):
    time.sleep(0.3)
    ser.write(b"x")
    ser.flush()
    c = read_byte(15)
    note(f"{label}: reply after x = {'C' if c == 0x43 else repr(chr(c)) if c else 'nothing'}")
    if c == 0x43 or c is None:
        return send_file(path)
    note(f"{label}: unexpected reply, not auto-sending")
    return False


note(f"=== two-door session; A={FIP_A} B={IMG_B}")
print("POWER-CYCLE the router now. Door A first, then door B automatically.",
      flush=True)

done_a = done_b = False
t0 = time.time()
buf = b""
pending = None          # b'A' or b'B' decided
pend_until = 0.0
while time.time() - t0 < 900 and not (done_a and done_b):
    d = ser.read(64)
    now = time.time()
    if not d:
        d = b""
    if d:
        feed(d)
        buf = (buf + d)[-400:]
    # decide after seeing 'ress'
    if pending is None and b"ress" in buf:
        # wait briefly for the rest of the line to disambiguate
        pending = "?"
        pend_until = now + 0.6
    if pending is not None and now > pend_until:
        kind = "B" if b"irmware" in buf else "A"
        if kind == "A" and not done_a:
            note("door A detected")
            done_a = arm_and_send("A", FIP_A)
            if not done_a:
                note("door A send failed; will retry on next prompt")
        elif kind == "B" and not done_b:
            note("door B detected (update firmware)")
            done_b = arm_and_send("B", IMG_B)
        buf = b""
        pending = None
        pend_until = 0.0

print("\n[door] ===== INTERACTIVE =====", flush=True)
print("[door] after 512K accepted: POWER-CYCLE, MASH Enter when DRAM log ends.",
      flush=True)
print("[door] target: Hit any key / ECNT>. Ctrl-] quits.", flush=True)

old = termios.tcgetattr(sys.stdin)
try:
    tty.setraw(sys.stdin)
    fd_in = sys.stdin.fileno()
    auto_until = time.time() + 90
    last = 0.0
    i = 0
    barrage = [b"\r", b"\n", b" ", b"\x03"]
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
        if now < auto_until and now - last > 0.25:
            ser.write(barrage[i % 4])
            ser.flush()
            i += 1
            last = now
except KeyboardInterrupt:
    pass
finally:
    termios.tcsetattr(sys.stdin, termios.TCSADRAIN, old)
    print("\n[door] bye", flush=True)
