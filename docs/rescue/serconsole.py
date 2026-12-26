#!/usr/bin/env python3
"""Interactive serial console: keyboard passthrough both directions.
Power-cycle the router here; mash Enter/Space/Ctrl-C when the log first
appears; then type commands (help / printenv / flash ...) freely.
Ctrl-] quits."""
import os
import select
import sys
import termios
import tty

import serial

PORT = "/dev/cu.wchusbserial2120"
ser = serial.Serial(PORT, 115200, timeout=0.02)
logf = open("console_live.log", "ab", buffering=0)

print(f"live console {PORT} 115200 — Ctrl-] quits", flush=True)
old = termios.tcgetattr(sys.stdin)
try:
    tty.setraw(sys.stdin)
    fd_in = sys.stdin.fileno()
    while True:
        r, _, _ = select.select([ser.fd, fd_in], [], [], 0.02)
        if ser.fd in r:
            d = ser.read(256)
            if d:
                os.write(1, d)
                logf.write(d)
        if fd_in in r:
            k = os.read(fd_in, 1024)
            if b"\x1d" in k:      # Ctrl-]
                break
            ser.write(k)
            ser.flush()
except KeyboardInterrupt:
    pass
finally:
    termios.tcsetattr(sys.stdin, termios.TCSADRAIN, old)
    print("\nbye", flush=True)
