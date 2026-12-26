#!/usr/bin/env python3
"""Final rescue runner.

Auto (XMODEM):  door A 'Press x'            -> mtd0-fip126k.bin  (RAM boot)
                door B 'update firmware'     -> mtd0-head512k.bin (flash @0)
Auto (one key ONLY): at 'stop autoboot' send ONE Enter to halt boot.
From the first 'ECNT>' on: 100% manual passthrough, zero auto keys.
Ctrl-] quits.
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
LOG = "final_session.log"

ser = serial.Serial(PORT, BAUD, timeout=0.05)
logfile = open(LOG, "ab", buffering=0)


def note(msg):
    logfile.write(f"\n##### {time.strftime('%H:%M:%S')} {msg}\n".encode())
    print(f"\n[sess] {msg}\n", flush=True)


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
    note(f"door {label}: reply after x = "
         f"{'C' if c == 0x43 else repr(chr(c)) if c else 'nothing'}")
    if c == 0x43 or c is None:
        return send_file(path)
    return False


note("=== final session start")
print("POWER-CYCLE the router. Script handles door A + door B.", flush=True)

done_a = done_b = False
entered_once = False
manual = False
t0 = time.time()
buf = b""
pending = None
pend_until = 0.0

while not manual and time.time() - t0 < 1200:
    d = ser.read(64)
    now = time.time()
    if d:
        feed(d)
        buf = (buf + d)[-400:]

    if b"ECNT>" in buf:
        manual = True
        buf = b""
        break

    if b"stop autoboot" in buf:
        buf = b""
        if not entered_once:
            entered_once = True
            ser.write(b"\r")
            ser.flush()
            note("autoboot halted with ONE Enter — no more auto keys after ECNT>")

    if pending is None and b"ress" in buf:
        pending = "?"
        pend_until = now + 0.6
    if pending is not None and now > pend_until:
        kind = "B" if b"irmware" in buf else "A"
        if kind == "A" and not done_a:
            note("door A detected")
            done_a = arm_and_send("A", FIP_A)
        elif kind == "B" and not done_b:
            note("door B detected")
            done_b = arm_and_send("B", IMG_B)
        buf = b""
        pending = None
        pend_until = 0.0

print("\n[sess] ############ ECNT> — AUTO INPUT DISABLED FOREVER ############",
      flush=True)
print("[sess] type slowly; Ctrl+U clears a mistyped line; Ctrl-] quits.",
      flush=True)
print("""[sess] --- commands for reference ---
setenv serverip 192.168.0.10
tftpboot 0x81800000 xr1710g-chainloader-slot.bin
flash erase 0x600000 0x100000
flash write 0x600000 0x100000 0x81800000
tftpboot 0x81800000 xr1710g-mtd1-uenv.bin
flash erase 0x200000 0x200000
flash write 0x200000 0x200000 0x81800000
reset
--------------------------------------""", flush=True)

old = termios.tcgetattr(sys.stdin)
try:
    tty.setraw(sys.stdin)
    fd_in = sys.stdin.fileno()
    while True:
        r, _, _ = select.select([ser.fd, fd_in], [], [], 0.05)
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
except KeyboardInterrupt:
    pass
finally:
    termios.tcsetattr(sys.stdin, termios.TCSADRAIN, old)
    print("\n[sess] bye", flush=True)
