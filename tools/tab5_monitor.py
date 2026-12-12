#!/usr/bin/env python3
"""Attach to the M5Stack Tab5 USB-Serial/JTAG console without resetting it.

The Tab5 exposes the ESP32-P4 USB-Serial/JTAG port as /dev/cu.usbmodem*.
Opening that port normally asserts DTR/RTS and the USB-JTAG peripheral resets
the P4 into ROM download mode.  The safe order is:

    open port -> RTS=low -> DTR=low

Driving DTR low first walks through (DTR=0, RTS=1), which is the "chip in
reset" state, and reboots the P4.  Setting RTS first avoids it.

Usage:
    python3 tools/tab5_monitor.py [/dev/cu.usbmodem1101]
    python3 tools/tab5_monitor.py --send "help"   # attach and send one command

SPDX-License-Identifier: MIT
"""
import argparse
import sys
import time

try:
    import serial
except ImportError:
    sys.exit("pyserial is required: use the ESP-IDF python environment")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("port", nargs="?", default="/dev/cu.usbmodem1101")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--send", help="send one line after attaching, then keep reading")
    ap.add_argument("--seconds", type=float, default=0, help="exit after N seconds (0 = forever)")
    args = ap.parse_args()

    s = serial.Serial(args.port, args.baud, timeout=0.2, dsrdtr=False, rtscts=False)
    # IMPORTANT: RTS first, then DTR. Do not swap these two lines.
    s.rts = False
    time.sleep(0.05)
    s.dtr = False

    print(f"attached to {args.port} (RTS=low, DTR=low)", file=sys.stderr, flush=True)
    if args.send:
        time.sleep(0.2)
        s.write((args.send + "\n").encode())

    deadline = time.time() + args.seconds if args.seconds else None
    try:
        while deadline is None or time.time() < deadline:
            data = s.read(4096)
            if data:
                sys.stdout.write(data.decode("utf-8", "replace"))
                sys.stdout.flush()
    except KeyboardInterrupt:
        pass
    finally:
        s.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
