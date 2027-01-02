#!/usr/bin/env python3
"""Follow the NativeUsbDevice console and fire the @@ dump sequence the moment the
link comes up.

NativeUsbDevice keeps the kernel log in memory until the host attaches, so the
cdc-acm port only appears about 220 s into the boot, and on v61 the device side
stopped pulling D+ 24 s later.  Twenty-four seconds is not enough to type anything,
so this script arms on the first heartbeat, waits for the current line to finish,
and then sends the dumps back to back.  Everything read is appended to the log
together with attach/detach/stall markers, so a console that dies mid-boot still
records when it died and what the last reply was.

Usage:
    python3 boot-collect.py -o /tmp/console65.log
    python3 boot-collect.py -o /tmp/console65.log --no-commands
    python3 boot-collect.py -o /tmp/x.log --commands "@@ver" "@@pipe"
"""
import argparse
import glob
import os
import select
import termios
import time

DEFAULT_COMMANDS = ("@@ver", "@@ldo", "@@cpu", "@@mem", "@@pipe", "@@pp", "@@chg", "@@fb show")


def ports():
    return sorted(glob.glob("/dev/cu.usbmodem*"))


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


class Tee:
    def __init__(self, path, limit):
        self.file = open(path, "ab", buffering=0)
        self.limit = limit
        self.bytes = 0

    def note(self, text):
        stamp = time.strftime("%H:%M:%S")
        self.file.write(("\n[[boot-collect %s %s]]\n" % (stamp, text)).encode())

    def feed(self, data):
        self.file.write(data)
        self.bytes += len(data)

    def full(self):
        return self.bytes >= self.limit


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("-o", "--output", default="/tmp/boot-collect.log")
    parser.add_argument("--seconds", type=float, default=1800.0)
    parser.add_argument("--gap", type=float, default=1.2, help="seconds between two commands")
    parser.add_argument("--settle", type=float, default=0.8, help="seconds to wait after arming")
    parser.add_argument("--stall", type=float, default=30.0, help="seconds without data before noting a stall")
    parser.add_argument("--commands", nargs="*", default=list(DEFAULT_COMMANDS))
    parser.add_argument("--no-commands", action="store_true")
    parser.add_argument("--max-bytes", type=int, default=64 << 20,
                        help="stop once this many bytes of console have been written")
    args = parser.parse_args()

    tee = Tee(args.output, args.max_bytes)
    tee.note("start, output %s, %s" % (args.output, "no commands" if args.no_commands else "%d command(s)" % len(args.commands)))
    end = time.time() + args.seconds
    fd = None
    path = None
    armed = False
    pending = [] if args.no_commands else list(args.commands)
    next_send = 0.0
    attached_at = 0.0
    last_data = time.time()
    stalled = False
    tail = b""

    while time.time() < end:
        if fd is None:
            found = ports()
            if not found:
                time.sleep(0.5)
                continue
            path = found[0]
            try:
                fd = open_port(path)
            except OSError as exc:
                tee.note("open %s failed: %s" % (path, exc))
                time.sleep(1.0)
                continue
            attached_at = time.time()
            last_data = attached_at
            stalled = False
            tee.note("attached %s" % path)

        ready, _, _ = select.select([fd], [], [], 0.2)
        if ready:
            chunk = None
            try:
                chunk = os.read(fd, 4096)
            except BlockingIOError:
                pass
            except OSError as exc:
                # A dead tty reports the same error on every select() until it is closed, and the
                # first version of this script wrote sixty-four million notes and four gigabytes.
                tee.note("read error: %s, closing the port" % exc)
                try:
                    os.close(fd)
                except OSError:
                    pass
                fd = None
                armed = False
                tail = b""
                time.sleep(1.0)
                continue
            if chunk:
                tee.feed(chunk)
                if tee.full():
                    tee.note("reached %d bytes, stopping" % args.max_bytes)
                    break
                last_data = time.time()
                stalled = False
                tail = (tail + chunk)[-8192:]
                if not armed and b"NativeUsb: alive" in tail:
                    armed = True
                    next_send = last_data + args.settle
                    tee.note("armed %.1f s after attach" % (last_data - attached_at))
            elif chunk == b"":
                try:
                    os.close(fd)
                except OSError:
                    pass
                fd = None
                armed = False
                tail = b""
                tee.note("detached %s after %.1f s" % (path, time.time() - attached_at))
                time.sleep(0.5)
                continue

        if fd is not None and armed and pending and time.time() >= next_send:
            if tail.endswith(b"\n") or (time.time() - last_data) > 1.0:
                command = pending.pop(0)
                try:
                    os.write(fd, (command + "\n").encode())
                except OSError as exc:
                    tee.note("write %s failed: %s, requeueing" % (command, exc))
                    pending.insert(0, command)
                    try:
                        os.close(fd)
                    except OSError:
                        pass
                    fd = None
                    armed = False
                    continue
                tee.note("sent %s, %d left" % (command, len(pending)))
                next_send = time.time() + args.gap

        if fd is not None and not stalled and (time.time() - last_data) > args.stall:
            stalled = True
            tee.note("no data for %.0f s, port still open" % (time.time() - last_data))

    if fd is not None:
        try:
            os.close(fd)
        except OSError:
            pass
    tee.note("done, %d command(s) left unsent" % len(pending))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
