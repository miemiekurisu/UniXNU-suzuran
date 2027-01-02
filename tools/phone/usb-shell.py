#!/usr/bin/env python3
"""Hold the NativeUsbDevice console open and take commands from a FIFO.

The device only moves its log while somebody is reading the bulk IN
endpoint. usb-cmd.py opens and closes the port per command, so between two
calls the endpoint sits without a reader and the queued transfer goes
stale. This tool keeps one reader alive for the whole session and takes
command lines from a named pipe. It also survives the controller
re-attaching, which drops the old file descriptor with ENXIO.

    mkfifo /tmp/usbcmd
    usb-shell.py -p /dev/cu.usbmodem2112401 -o /tmp/console.log --cmd-fifo /tmp/usbcmd
    echo "@@help" > /tmp/usbcmd
"""
import argparse
import errno
import os
import select
import termios
import threading
import time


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


class Link(object):
    def __init__(self, path, sink):
        self.path = path
        self.sink = sink
        self.fd = None
        self.lock = threading.Lock()

    def say(self, text):
        self.sink.write(("--- " + text + " ---\n").encode())

    def attach(self):
        while True:
            try:
                fd = open_port(self.path)
            except OSError as exc:
                self.say("open %s failed: %s" % (self.path, exc))
                time.sleep(0.5)
                continue
            with self.lock:
                self.fd = fd
            self.say("attached to %s" % self.path)
            return fd

    def detach(self, fd, why):
        with self.lock:
            self.fd = None
        try:
            os.close(fd)
        except OSError:
            pass
        self.say("detached: %s" % why)

    def reader(self):
        fd = None
        while True:
            if fd is None:
                fd = self.attach()
            try:
                ready, _, _ = select.select([fd], [], [], 0.2)
            except OSError as exc:
                self.detach(fd, exc)
                fd = None
                continue
            if not ready:
                continue
            try:
                chunk = os.read(fd, 4096)
            except OSError as exc:
                if exc.errno in (errno.ENXIO, errno.EIO, errno.ENODEV):
                    self.detach(fd, exc)
                    fd = None
                    time.sleep(0.3)
                    continue
                time.sleep(0.05)
                continue
            if not chunk:
                time.sleep(0.05)
                continue
            self.sink.write(chunk)

    def sender(self, fifo_path):
        fifo = None
        pending = b""
        while True:
            if fifo is None:
                try:
                    fifo = os.open(fifo_path, os.O_RDONLY | os.O_NONBLOCK)
                except OSError:
                    time.sleep(0.2)
                    continue
            ready, _, _ = select.select([fifo], [], [], 0.5)
            if not ready:
                continue
            try:
                data = os.read(fifo, 512)
            except OSError:
                continue
            if not data:
                os.close(fifo)
                fifo = None
                continue
            pending += data
            while b"\n" in pending:
                line, pending = pending.split(b"\n", 1)
                line = line.strip()
                if not line:
                    continue
                if not line.startswith(b"@@"):
                    line = b"@@" + line
                with self.lock:
                    fd = self.fd
                if fd is None:
                    self.say("dropped command while detached: %s" % line)
                    continue
                try:
                    os.write(fd, line + b"\n")
                    self.say("sent %s" % line)
                except OSError as exc:
                    self.say("send failed: %s" % exc)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("-p", "--port", required=True)
    parser.add_argument("-o", "--out", required=True)
    parser.add_argument("--cmd-fifo", required=True)
    args = parser.parse_args()

    sink = open(args.out, "ab", buffering=0)
    sink.write(("--- usb-shell start %s ---\n" % time.ctime()).encode())
    link = Link(args.port, sink)
    threading.Thread(target=link.sender, args=(args.cmd_fifo,), daemon=True).start()
    link.reader()


if __name__ == "__main__":
    main()
