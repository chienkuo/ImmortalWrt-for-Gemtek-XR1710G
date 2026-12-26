#!/usr/bin/env python3
"""Serial-line full restore via U-Boot loadx (xmodem) — no network needed.

Writes ONLY the two broken regions, from sha256-verified 2026-11-14 backups:
  chainloader @ 0x600000 len 0x100000  <- mtd3-backup.bin (1 MiB)
  uenv        @ 0x200000 len 0x200000  <- mtd1-backup.bin  (2 MiB)
UBI (0x700000+, config + cal data) is NEVER touched.

Requires: router sitting at ECNT> with final_session/serconsole CLOSED.
Run bare: ./venv/bin/python serial_restore.py
"""
import os
import sys
import time

import serial

PORT = "/dev/cu.wchusbserial2120"
BAUD = 115200
LOG = "serial_restore.log"

ser = serial.Serial(PORT, BAUD, timeout=0.05)
logfile = open(LOG, "ab", buffering=0)
buf = b""


def log(b):
    logfile.write(b if isinstance(b, bytes) else b.encode())


def note(m):
    log(f"\n##### {time.strftime('%H:%M:%S')} {m}\n")
    print(f"\n[fix] {m}\n", flush=True)


def pump(drain=False):
    global buf
    d = ser.read(4096)
    if d:
        log(d)
        os.write(1, d)
        buf = (buf + d)[-8192:]
        if drain:
            buf = b""


def expect(pat, timeout=30, echo=True):
    global buf
    end = time.time() + timeout
    while time.time() < end:
        pump()
        if pat.encode() in buf:
            buf = b""
            return True
        if not echo:
            time.sleep(0.01)
    return False


def cmd(line, expect_pat="ECNT>", timeout=40):
    note(f">>> {line}")
    time.sleep(0.2)
    ser.reset_input_buffer()
    global buf
    buf = b""
    ser.write(line.encode() + b"\r")
    ser.flush()
    if expect_pat is None:
        for _ in range(30):
            pump()
            time.sleep(0.1)
        return True
    if expect(expect_pat, timeout):
        return True
    note(f"!!! no '{expect_pat}' after {timeout}s — inspect above, then Ctrl-C")
    input("[fix] press Enter to continue anyway, or Ctrl-C to abort: ")
    return True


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


def send_xmodem_once(path, blk):
    """blk = 1024 (STX) or 128 (SOH)."""
    data = open(path, "rb").read()
    pad = (-len(data)) % blk
    if pad:
        data += b"\x1a" * pad
    total = len(data) // blk
    seq = 1
    hdr = 0x02 if blk == 1024 else 0x01
    note(f"xmodem({blk}B) sending {path}: {total} blocks")
    for i in range(total):
        chunk = data[i * blk:(i + 1) * blk]
        pkt = bytes([hdr, seq, 0xFF - seq]) + chunk + crc16(chunk).to_bytes(2, "big")
        ok = False
        for _ in range(10):
            ser.write(pkt)
            ser.flush()
            c = read_byte(10)
            if c == 0x06:
                ok = True
                seq = (seq + 1) & 0xFF
                break
            if c == 0x18:
                note(f"block {i + 1}: CAN")
                return False
            if c is None:
                note(f"block {i + 1}: silence, resend")
        if not ok:
            note(f"FAILED at block {i + 1}/{total}")
            return False
        if (i + 1) % (2048 // blk) == 0 or i + 1 == total:
            note(f"progress {(i + 1) * blk}/{len(data)}")
    for _ in range(2):
        ser.write(b"\x04")
        ser.flush()
        if read_byte(10) == 0x06:
            break
    note("EOT done; waiting for Total Size")
    return expect("Total Size", 20)


def send_xmodem(path):
    if send_xmodem_once(path, 1024):
        return True
    note("1K mode failed — retrying whole file at 128B blocks")
    time.sleep(0.5)
    return send_xmodem_once(path, 128)


def restore_partition(img, addr, length):
    cmd("dcache off", "ECNT>", 10)
    cmd("loadx", "C", 20)          # bare loadx -> uses env loadaddr=0x81800000
    if not send_xmodem(img):
        note(f"xmodem of {img} FAILED — abort partition step")
        return False
    cmd(f"flash erase {addr} {length}", "ECNT>", 120)
    cmd(f"flash write {addr} {length} 0x81800000", "ECNT>", 180)
    return True


note("=== serial restore start (mtd3@0x600000, mtd1@0x200000 ONLY) ===")
if not expect("ECNT>", 10):
    ser.write(b"\r")
    ser.flush()
if not expect("ECNT>", 15):
    note("not at ECNT> prompt — put it there (Ctrl+C) and rerun")
    sys.exit(1)
buf = b""

restore_partition("mtd3-backup.bin", "0x600000", "0x100000")
restore_partition("mtd1-backup.bin", "0x200000", "0x200000")

cmd("printenv", "Environment size", 20)
note("all writes done. Now resetting; watch for chainloader + http_recovery.")
ser.write(b"reset\r")
ser.flush()
note("PASSTHROUGH MODE — no more automated keys. Ctrl-C exits.")
try:
    while True:
        pump()
except KeyboardInterrupt:
    pass
note("bye")
