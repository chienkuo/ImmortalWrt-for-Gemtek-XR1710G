#!/usr/bin/env python3
"""XR1710G BL2 XMODEM FIP loader — built to the receiver's exact spec.

Receiver: atf-airoha plat/ecnt xmodem.c (xmodem_receive)
  - solicits with 'C'; packet in reply to 'C' => CRC16 mode (locked forever)
  - SOH=128 / STX=1024 accepted any time; header <SOH|STX> <seq> <~seq>
  - seq: plain increment mod 256, starts at 1; dup (seq-1) silently re-ACKed
  - 1 s inter-byte timeout per solicit; host must send promptly after ACK
  - desync (seq not expected, not prev) => abort with CAN CAN CAN
  - EOT => flush, ACK, then BL2 checks FIP TOC and boots BL31+U-Boot

Usage: ./venv/bin/python xr_send_fip.py [--preloader]
"""
import sys
import time

import serial

PORT = "/dev/cu.wchusbserial2120"
_args = [a for a in sys.argv[1:] if not a.startswith("--")]
if _args:
    FILE = _args[0]
else:
    FILE = "an7581-gemtek-xr1710g-preloader.bin" if "--preloader" in sys.argv \
        else "an7581-gemtek-xr1710g-bl31-u-boot.fip"
BAUD = 115200
LOG = "rescue5.log"

ser = serial.Serial(PORT, BAUD, timeout=0.1)
logfile = open(LOG, "ab", buffering=0)


def note(msg):
    logfile.write(f"\n##### {time.strftime('%H:%M:%S')} {msg}\n".encode())
    print(f"[send] {msg}", flush=True)


def feed(data):
    logfile.write(data)
    sys.stdout.write(data.decode(errors="replace"))
    sys.stdout.flush()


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
    assert len(data) % 1024 == 0, f"{path} not a multiple of 1024!"
    total = len(data) // 1024
    seq = 1
    note(f"sending {path}: {total} x STX/1024 blocks, CRC16")
    for i in range(total):
        chunk = data[i * 1024:(i + 1) * 1024]
        pkt = bytes([0x02, seq, 0xFF - seq]) + chunk + crc16(chunk).to_bytes(2, "big")
        ok = False
        for attempt in range(10):
            ser.write(pkt)
            ser.flush()
            c = read_byte(5)
            if c == 0x06:                       # ACK
                ok = True
                seq = (seq + 1) & 0xFF          # <-- increment, mod 256
                break
            if c is None:
                note(f"block {i + 1}: silence, resend {attempt + 1}")
                continue
            if c == 0x18:
                note(f"block {i + 1}: receiver CAN — session aborted")
                return False
            note(f"block {i + 1}: got 0x{c:02x}, resend {attempt + 1}")
        if not ok:
            note(f"FAILED at block {i + 1}/{total}")
            return False
        if (i + 1) % 64 == 0 or i + 1 == total:
            note(f"progress {(i + 1) * 1024}/{len(data)}")
    ser.write(b"\x04")                          # EOT
    ser.flush()
    c = read_byte(10)
    if c == 0x06:
        note("EOT acked — BL2 now validates FIP TOC and boots")
        return True
    note(f"EOT answered with {c and hex(c)} (watch console)")
    return True


note(f"open {PORT} @{BAUD}; target file: {FILE}")
print("Power on / reset the router. 'x' spam active. Ctrl-C aborts.", flush=True)

armed_until = 0.0
x_timer = 0.0
t0 = time.time()
done = False
while time.time() - t0 < 1500 and not done:
    data = ser.read(256)
    now = time.time()
    if now - x_timer > 0.3:
        ser.write(b"x")
        ser.flush()
        x_timer = now
    if not data:
        continue
    feed(data)
    if b"Press" in data or b"press" in data:
        armed_until = time.time() + 5
        note("prompt seen -> next C triggers send")
    if time.time() <= armed_until and b"C" in data:
        armed_until = 0.0
        done = send_file(FILE)

if done:
    t1 = time.time()
    while time.time() - t1 < 180:
        d = ser.read(256)
        if d:
            feed(d)
note("done")
