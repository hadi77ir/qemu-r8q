#!/usr/bin/env python3
"""Route the MHI QMI channel pair between QEMU and qmi-sim.py.

QEMU side (sm8250-pcie2-sdx55-mhi modem-chardev): frames of
u32be length (incl. channel byte) + u8 channel + payload.
Sim side (qmi-sim.py CLI): u32be length + one QMUX frame.

Only the configured QMI outbound channel reaches the sim and
sim answers return on the inbound channel.  Every other MHI
channel (DIAG, SAHARA, RMNET, ...) is dropped with a stderr
note: no peer is modelled for it, never a fake answer.  The
stock QMI channel ids are not yet trace-confirmed, so they are
required arguments, not defaults.

Usage:
  qemu ... -chardev socket,id=modem,path=/tmp/modem.sock,\
server=on,wait=off \
    -global sm8250-pcie2-sdx55-mhi.modem-chardev=modem
  mhi-qmi-bridge.py --socket /tmp/modem.sock --qmi-out N
  (--qmi-in defaults to N ^ 1, the MHI pair convention)
"""
import argparse
import os
import select
import socket
import struct
import subprocess
import sys
import time

FRAME_MAX = 1 << 20


def frame(payload):
    return struct.pack(">I", len(payload)) + payload


class Router:
    """Byte-stream router; feed_* return frames for the peer."""

    def __init__(self, qmi_out, qmi_in, log):
        self.qmi_out = qmi_out
        self.qmi_in = qmi_in
        self.log = log
        self.qemu_buf = b""
        self.sim_buf = b""
        self.dropped = 0

    @staticmethod
    def _take(buf):
        """(payload, rest) or (None, buf) if incomplete/bad."""
        if len(buf) < 4:
            return None, buf
        (length,) = struct.unpack(">I", buf[:4])
        if not length or length > FRAME_MAX:
            raise ValueError("bad frame length %d" % length)
        if len(buf) < 4 + length:
            return None, buf
        return buf[4:4 + length], buf[4 + length:]

    def feed_qemu(self, data):
        """QEMU frames -> sim frames (QMI outbound only)."""
        self.qemu_buf += data
        out = []
        while True:
            payload, self.qemu_buf = self._take(self.qemu_buf)
            if payload is None:
                return out
            chan, body = payload[0], payload[1:]
            if chan == self.qmi_out:
                out.append(frame(body))
            else:
                self.dropped += 1
                self.log("drop MHI chan %d (%d B): no peer modelled"
                         % (chan, len(body)))

    def feed_sim(self, data):
        """Sim QMUX frames -> QEMU frames on the inbound chan."""
        self.sim_buf += data
        out = []
        while True:
            payload, self.sim_buf = self._take(self.sim_buf)
            if payload is None:
                return out
            out.append(frame(bytes([self.qmi_in]) + payload))


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--socket", required=True,
                    help="QEMU modem chardev unix socket path")
    ap.add_argument("--qmi-out", type=int, required=True,
                    help="MHI outbound QMI channel id")
    ap.add_argument("--qmi-in", type=int,
                    help="MHI inbound QMI channel id (default out^1)")
    ap.add_argument("--sim", default=os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "qmi-sim.py"),
        help="qmi-sim.py path")
    ap.add_argument("--sim-arg", action="append", default=[],
                    help="extra qmi-sim.py argument (repeatable)")
    args = ap.parse_args()
    qmi_in = args.qmi_out ^ 1 if args.qmi_in is None else args.qmi_in

    # Bridge may start before QEMU creates the socket.
    deadline = time.time() + 1900.0
    while True:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            sock.connect(args.socket)
            break
        except (FileNotFoundError, ConnectionRefusedError):
            sock.close()
            if time.time() > deadline:
                raise
            time.sleep(0.5)
    sim = subprocess.Popen(
        [sys.executable, args.sim] + args.sim_arg,
        stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    router = Router(args.qmi_out, qmi_in,
                    lambda m: print("mhi-qmi-bridge:", m,
                                    file=sys.stderr, flush=True))
    fds = {sock.fileno(): ("qemu", sock),
           sim.stdout.fileno(): ("sim", sim.stdout)}
    try:
        while True:
            ready, _, _ = select.select(list(fds), [], [])
            for fd in ready:
                kind, src = fds[fd]
                data = os.read(fd, 65536)
                if not data:
                    return 0 if kind == "qemu" else 1
                if kind == "qemu":
                    for out in router.feed_qemu(data):
                        sim.stdin.write(out)
                    sim.stdin.flush()
                else:
                    for out in router.feed_sim(data):
                        sock.sendall(out)
    except (ValueError, BrokenPipeError, ConnectionResetError) as e:
        print("mhi-qmi-bridge:", e, file=sys.stderr)
        return 1
    finally:
        sim.terminate()
        sock.close()


if __name__ == "__main__":
    sys.exit(main())
