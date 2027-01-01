#!/usr/bin/env python3
"""Send a command to the NativeUsbDevice console channel and print what comes back.

The kernel presents a CDC-ACM device, so macOS calls it /dev/cu.usbmodem*.  The same
bulk IN endpoint that carries the kernel log also carries the replies; commands are
lines beginning with @@ (see drivers/NativeUsbDevice/NativeUsbDevice.cpp):

    @@help
    @@ver
    @@pp                     dump PP0 (tear check, line counter, wrcount)
    @@ppw 0x1c 1920          write one PP0 register by offset
    @@md 0xfd900000 16       hexdump a register block (whitelisted windows)
    @@echo hello

Usage:
    python3 usb-cmd.py @@pp
    python3 usb-cmd.py -w 5 @@md 0xfdb00000 64
    python3 usb-cmd.py -l            # just follow the console
"""
import argparse
import glob
import os
import select
import sys
import termios
import time


def ports():
    return sorted(glob.glob("/dev/cu.usbmodem*")) + sorted(glob.glob("/dev/tty.usbmodem*"))


def open_port(path):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0
    attrs[1] = 0
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] = 0
    attrs[4] = termios.B115200
    attrs[5] = termios.B115200
    attrs[6][termios.VMIN] = 0
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    return fd


def read_for(fd, seconds):
    end = time.monotonic() + seconds
    out = bytearray()
    while time.monotonic() < end:
        ready, _, _ = select.select([fd], [], [], 0.2)
        if not ready:
            continue
        try:
            chunk = os.read(fd, 4096)
        except BlockingIOError:
            continue
        if not chunk:
            break
        out += chunk
    return bytes(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", nargs="*", help="command to send; @@ is added if missing")
    parser.add_argument("-p", "--port", help="serial device (default: first /dev/cu.usbmodem*)")
    parser.add_argument("-w", "--wait", type=float, default=2.0, help="seconds to read replies (default 2)")
    parser.add_argument("-l", "--listen", action="store_true", help="do not send a command, just read")
    args = parser.parse_args()

    available = ports()
    port = args.port or (available[0] if available else None)
    if port is None:
        print("usb-cmd: no /dev/cu.usbmodem* device; is the cable attached?", file=sys.stderr)
        return 1
    if len(available) > 1 and args.port is None:
        print("usb-cmd: ports: " + " ".join(available), file=sys.stderr)

    fd = open_port(port)
    try:
        if args.command and not args.listen:
            line = " ".join(args.command)
            if not line.startswith("@@"):
                line = "@@" + line
            os.write(fd, (line + "\n").encode())
        data = read_for(fd, args.wait if not args.listen else 1e9)
        sys.stdout.buffer.write(data)
        sys.stdout.buffer.flush()
    except KeyboardInterrupt:
        return 0
    finally:
        os.close(fd)
    return 0


if __name__ == "__main__":
    sys.exit(main())
