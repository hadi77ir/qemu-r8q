#!/usr/bin/env python3
"""USB/IP server frontend for the DWC3 virtual-host bridge.

Exports the emulated r8q gadget as a USB/IP device (TCP 3240)
so any host with vhci-hcd sees it as a real USB device:
MTP, CDC ACM and vendor functions bind their normal drivers.
adb appears only when the guest config carries an adb
function (separate gate; mtp,conn_gadget has none).

Protocol: kernel Documentation/usb/usbip_protocol.rst
(v1.1.1, 0x0111, all fields big-endian) and
drivers/usb/usbip/{vhci_hcd,stub_rx}.c semantics:
OP_REQ_DEVLIST 0x8005 / OP_REP_DEVLIST 0x0005,
OP_REQ_IMPORT 0x8003 / OP_REP_IMPORT 0x0003, then
USBIP_CMD_SUBMIT 1 / RET_SUBMIT 3, CMD_UNLINK 2 /
RET_UNLINK 4 on the import connection.  vhci serves
SET_ADDRESS at enqueue and never transmits it, so this
server enumerates the guest itself first (descriptors in
devlist/import replies are the guest's own, never
fabricated) and the guest keeps that address/config;
the importing host re-reads descriptors and re-issues
SET_CONFIGURATION over forwarded control transfers.

NAK from the bridge (no guest TRB queued) is host polling:
retry with the bridge lock released between attempts, so
an idle interrupt-IN never starves control/bulk traffic.
STALL maps to -EPIPE, pullup loss to -ENODEV, unlink of a
pending URB to RET_UNLINK -ECONNRESET with no RET_SUBMIT.
Isochronous is truthfully rejected (-EOPNOTSUPP): the
bridge has no iso, and the guest config has no iso eps.
"""
import argparse
import errno
import importlib.util
import os
import socket
import struct
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location(
    "usb_peer", os.path.join(HERE, "usb-peer.py"))
up = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(up)

VERSION = 0x0111
OP_REQ_DEVLIST, OP_REP_DEVLIST = 0x8005, 0x0005
OP_REQ_IMPORT, OP_REP_IMPORT = 0x8003, 0x0003
CMD_SUBMIT, CMD_UNLINK, RET_SUBMIT, RET_UNLINK = 1, 2, 3, 4
DIR_OUT, DIR_IN = 0, 1
SPEED_HIGH = 3  # enum usb_device_speed; bridge ATTACH is HS
URB_SHORT_NOT_OK = 0x0001
URB_ZERO_PACKET = 0x0040
POLL_S = 0.05
CONTROL_TIMEOUT_S = 180.0


def _pad(s, n):
    b = s.encode()[:n - 1]
    return b + b"\0" * (n - len(b))


class Bridge:
    """R8VH bridge as a submit-level gadget.

    control(setup, data_out, abort) -> (status, data_in)
    transfer(ep, direction, data_out, length, flags, abort)
        -> (status, data_in)
    status is 0 or a negative errno; abort is an Event set
    on unlink/disconnect, polled between NAK retries.
    """

    def __init__(self, path):
        self.peer = up.Peer(path)
        self.lock = threading.Lock()
        self.info = None
        self.max_packet = {}

    def arm(self, wait_pullup=900.0):
        """Attach cable, wait pullup, enumerate; cache info."""
        st, _ = self.peer.cmd(up.ATTACH, 0, 1)  # HS
        if st not in (up.OK, up.QUEUED):
            raise IOError(f"attach status={up.STATUS[st]}")
        if not self.peer.wait_pullup(wait_pullup):
            raise IOError("no pullup (truthful absent)")
        self.info = up.enumerate_gadget(self.peer)
        self.max_packet = {
            e["addr"]: e["max_packet"] & 0x7ff
            for i in self.info["interfaces"]
            for e in i["endpoints"]}
        return self.info

    def disarm(self):
        try:
            self.peer.cmd(up.DETACH, retries=4)
        except (IOError, ConnectionError, socket.timeout):
            pass
        self.info = None

    def _frame(self, op, ep, payload=b""):
        """One bridge transaction; lock held only for it."""
        with self.lock:
            seq = self.peer._send(op, ep, 0, payload)
            while True:
                rop, _rep, status, rseq, data = \
                    self.peer._recv_frame()
                if rop == up.EVENT:
                    self.peer.events.append(status)
                    self.peer.pullup = (status == 1)
                    continue
                if rop == up.REPLY and rseq == seq:
                    return status, data

    def _poll(self, op, ep, payload, abort, deadline=None):
        """Retry NAK/NOT_ATTACHED; abort/deadline bounded."""
        not_attached = 0
        while True:
            if abort is not None and abort.is_set():
                return None, b""
            st, data = self._frame(op, ep, payload)
            if st in (up.OK, up.QUEUED):
                return st, data
            if st == up.STALL:
                return -errno.EPIPE, b""
            if st == up.OVERFLOW:
                return -errno.EOVERFLOW, b""
            if st == up.BAD:
                return -errno.EINVAL, b""
            # NAK: guest TRB not queued yet, host polls.
            # NOT_ATTACHED: pullup may still be settling
            # after attach/reset; persistent means gone.
            not_attached = not_attached + 1 \
                if st == up.NOT_ATTACHED else 0
            if not_attached > 40:
                return -errno.ENODEV, b""
            if deadline is not None and time.time() > deadline:
                return -errno.ETIMEDOUT, b""
            if abort is not None:
                if abort.wait(POLL_S):
                    return None, b""
            else:
                time.sleep(POLL_S)

    def control(self, setup, data_out, abort):
        bm, _req, _val, _idx, wlen = struct.unpack(
            "<BBHHH", setup)
        deadline = time.time() + CONTROL_TIMEOUT_S
        st, _ = self._poll(up.SETUP, 0, setup, abort, deadline)
        if st is None or st < 0:
            return st, b""
        if bm & 0x80:  # data IN, status OUT
            data = b""
            while len(data) < wlen:
                want = wlen - len(data)
                st, chunk = self._poll(
                    up.DATA_IN_REQ, 0x80,
                    struct.pack("<I", want), abort, deadline)
                if st is None or st < 0:
                    return st, b""
                if not chunk:
                    break
                data += chunk
                if len(chunk) < want:
                    break  # short packet ends data stage
            st, _ = self._poll(up.DATA_OUT, 0, b"", abort,
                               deadline)
            if st is None or st < 0:
                return st, b""
            return 0, data
        # data OUT (maybe none), status IN
        for off in range(0, len(data_out), 16384):
            st, _ = self._poll(up.DATA_OUT, 0,
                               data_out[off:off + 16384],
                               abort, deadline)
            if st is None or st < 0:
                return st, b""
        st, _ = self._poll(up.DATA_IN_REQ, 0x80,
                           struct.pack("<I", 0), abort, deadline)
        if st is None or st < 0:
            return st, b""
        return 0, b""

    def transfer(self, ep, direction, data_out, length,
                 flags, abort):
        if direction == DIR_IN:
            data = b""
            while len(data) < length:
                want = min(length - len(data), 65536)
                st, chunk = self._poll(
                    up.DATA_IN_REQ, ep | 0x80,
                    struct.pack("<I", want), abort)
                if st is None or st < 0:
                    return st, b""
                if not chunk:
                    break
                data += chunk
                if len(chunk) < want:
                    break  # short packet
            if flags & URB_SHORT_NOT_OK and len(data) < length:
                return -errno.EREMOTEIO, data
            return 0, data
        for off in range(0, max(len(data_out), 1), 16384):
            st, _ = self._poll(up.DATA_OUT, ep,
                               data_out[off:off + 16384], abort)
            if st is None or st < 0:
                return st, b""
        mp = self.max_packet.get(ep, 0)
        if flags & URB_ZERO_PACKET and mp and \
                len(data_out) % mp == 0:
            st, _ = self._poll(up.DATA_OUT, ep, b"", abort)
            if st is None or st < 0:
                return st, b""
        return 0, b""


def device_struct(info, busid, with_interfaces):
    dev = bytes.fromhex(info["device_desc"])
    cfg = bytes.fromhex(info["config_desc"])
    vid, pid, bcd = struct.unpack("<HHH", dev[8:14])
    ifaces = []
    seen = set()
    for i in info["interfaces"]:
        if i["number"] in seen:
            continue
        seen.add(i["number"])
        ifaces.append(i)
    out = _pad("/sys/devices/qemu-r8q/usb1/" + busid, 256)
    out += _pad(busid, 32)
    out += struct.pack(">IIIHHHBBBBBB", 1, 1, SPEED_HIGH,
                       vid, pid, bcd, dev[4], dev[5], dev[6],
                       info["config_value"], dev[17], cfg[4])
    if with_interfaces:
        for i in ifaces[:cfg[4]]:
            out += struct.pack("BBBB", i["class"],
                               i["subclass"], i["protocol"], 0)
    return out


class Server:
    def __init__(self, bridge, busid="1-1"):
        self.bridge = bridge
        self.busid = busid
        self.state_lock = threading.Lock()
        self.imported = False
        self.ready = bridge.info is not None

    def serve(self, host, port):
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind((host, port))
        srv.listen(8)
        print(f"usbip-peer: {self.busid} on {host}:{port}",
              flush=True)
        while True:
            conn, addr = srv.accept()
            threading.Thread(target=self._handle,
                             args=(conn, addr),
                             daemon=True).start()

    @staticmethod
    def _recvn(conn, n):
        buf = b""
        while len(buf) < n:
            chunk = conn.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("client closed")
            buf += chunk
        return buf

    def _handle(self, conn, addr):
        try:
            ver, code, _status = struct.unpack(
                ">HHI", self._recvn(conn, 8))
            if ver != VERSION:
                print(f"usbip-peer: bad version {ver:#x}",
                      flush=True)
                return
            if code == OP_REQ_DEVLIST:
                self._devlist(conn)
            elif code == OP_REQ_IMPORT:
                busid = self._recvn(conn, 32).split(b"\0")[0]
                self._import(conn, busid.decode(), addr)
            else:
                print(f"usbip-peer: bad op {code:#x}", flush=True)
        except (ConnectionError, socket.timeout, OSError) as e:
            print(f"usbip-peer: {addr} {e}", flush=True)
        finally:
            conn.close()

    def _devlist(self, conn):
        with self.state_lock:
            ready = self.ready and self.bridge.info is not None
            info = self.bridge.info
        if not ready:
            conn.sendall(struct.pack(">HHII", VERSION,
                                     OP_REP_DEVLIST, 0, 0))
            return
        conn.sendall(struct.pack(">HHII", VERSION,
                                 OP_REP_DEVLIST, 0, 1) +
                     device_struct(info, self.busid, True))

    def _import(self, conn, busid, addr):
        with self.state_lock:
            ok = (busid == self.busid and self.ready
                  and not self.imported
                  and self.bridge.info is not None)
            if ok:
                self.imported = True
                info = self.bridge.info
        if not ok:
            conn.sendall(struct.pack(">HHI", VERSION,
                                     OP_REP_IMPORT, 1))
            return
        print(f"usbip-peer: import {busid} by {addr}",
              flush=True)
        conn.sendall(struct.pack(">HHI", VERSION,
                                 OP_REP_IMPORT, 0) +
                     device_struct(info, self.busid, False))
        try:
            self._urb_loop(conn)
        finally:
            with self.state_lock:
                self.imported = False
                self.ready = False
            print("usbip-peer: client gone, re-arming gadget",
                  flush=True)
            # Cable cycle so the next import enumerates a
            # clean gadget, as replugging hardware would.
            try:
                self.bridge.disarm()
                self.bridge.arm()
                with self.state_lock:
                    self.ready = True
                print("usbip-peer: re-armed", flush=True)
            except (IOError, ConnectionError, OSError) as e:
                print(f"usbip-peer: re-arm failed: {e}",
                      flush=True)

    def _urb_loop(self, conn):
        send_lock = threading.Lock()
        active = {}       # seqnum -> abort Event
        completed = set()
        tombstones = {}  # unlink_seq -> reply seq, pre-submit
        max_submit = -1
        state_lock = threading.Lock()
        ep_locks = {}
        gone = threading.Event()

        def send(data):
            with send_lock:
                conn.sendall(data)

        def ret_submit(seq, status, data, num_packets):
            send(struct.pack(">IIIIIiiIii8s", RET_SUBMIT, seq,
                             0, 0, 0, status, len(data), 0,
                             num_packets, 0, b"") + data)

        def ret_unlink(seq, status):
            send(struct.pack(">IIIIIi24s", RET_UNLINK, seq,
                             0, 0, 0, status, b""))

        def ep_lock(ep, direction):
            with state_lock:
                return ep_locks.setdefault((ep, direction),
                                           threading.Lock())

        def run_submit(seq, direction, ep, flags, length,
                       num_packets, setup, payload, abort):
            # Serialize per endpoint; control on ep0 too.
            # Acquire with abort checks so an unlinked queued
            # URB never wedges the endpoint behind it.
            lock = ep_lock(ep, direction)
            while not lock.acquire(timeout=0.05):
                if abort.is_set() or gone.is_set():
                    return
            try:
                if abort.is_set() or gone.is_set():
                    return
                if num_packets >= 0:
                    status, data = -errno.EOPNOTSUPP, b""
                elif ep == 0:
                    status, data = self.bridge.control(
                        setup, payload, abort)
                else:
                    status, data = self.bridge.transfer(
                        ep, direction, payload, length,
                        flags, abort)
            except (ConnectionError, OSError) as e:
                print(f"usbip-peer: bridge {e}", flush=True)
                status, data = -errno.ENODEV, b""
                gone.set()
            finally:
                lock.release()
            with state_lock:
                active.pop(seq, None)
                completed.add(seq)
                if len(completed) > 8192:
                    completed.clear()
                unlinked = abort.is_set()
            if unlinked or gone.is_set() and status is None:
                return  # RET_UNLINK already answers it
            if status is None:
                return
            if direction == DIR_OUT:
                data = b""
                actual = length if status == 0 else 0
                send(struct.pack(
                    ">IIIIIiiIii8s", RET_SUBMIT, seq, 0, 0, 0,
                    status, actual, 0, num_packets, 0, b""))
            else:
                ret_submit(seq, status, data, num_packets)

        try:
            while True:
                hdr = self._recvn(conn, 48)
                (cmd, seq, _devid, direction, ep, a, b, c, d,
                 _interval, setup) = struct.unpack(
                    ">IIIIIiiiiI8s", hdr)
                if cmd == CMD_SUBMIT:
                    flags, length, _sf, num_packets = a, b, c, d
                    payload = b""
                    if direction == DIR_OUT and length > 0:
                        payload = self._recvn(conn, length)
                    if num_packets > 0:
                        self._recvn(conn, num_packets * 16)
                    with state_lock:
                        max_submit = max(max_submit, seq)
                        early = tombstones.pop(seq, None)
                        abort = threading.Event()
                        if not early:
                            active[seq] = abort
                    if early is not None:
                        # vhci tx order can put UNLINK before
                        # its SUBMIT; answer only the unlink.
                        with state_lock:
                            completed.add(seq)
                        ret_unlink(early, -errno.ECONNRESET)
                        continue
                    threading.Thread(
                        target=run_submit,
                        args=(seq, direction, ep, flags, length,
                              num_packets, setup, payload,
                              abort), daemon=True).start()
                elif cmd == CMD_UNLINK:
                    unlink_seq = a
                    with state_lock:
                        abort = active.pop(unlink_seq, None)
                        known = unlink_seq in completed
                        early = (abort is None and not known
                                 and unlink_seq > max_submit)
                        if early:
                            tombstones[unlink_seq] = seq
                    if abort is not None:
                        abort.set()
                        ret_unlink(seq, -errno.ECONNRESET)
                    elif early:
                        pass  # answered when the submit lands
                    else:
                        ret_unlink(seq, 0)
                else:
                    print(f"usbip-peer: bad cmd {cmd}",
                          flush=True)
                    return
        except (ConnectionError, OSError):
            pass
        finally:
            gone.set()
            with state_lock:
                for abort in active.values():
                    abort.set()


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--socket", default="/work/usb0.sock",
                    help="R8VH bridge unix socket")
    ap.add_argument("--listen", default="0.0.0.0:3240")
    ap.add_argument("--busid", default="1-1")
    ap.add_argument("--wait-pullup", type=float, default=900.0)
    args = ap.parse_args()
    bridge = Bridge(args.socket)
    info = bridge.arm(args.wait_pullup)
    print(f"usbip-peer: guest {info['vid']}:{info['pid']} "
          f"{info.get('product')} interfaces="
          f"{[(i['class'], i['subclass']) for i in info['interfaces']]}",
          flush=True)
    host, _, port = args.listen.rpartition(":")
    Server(bridge, args.busid).serve(host or "0.0.0.0",
                                     int(port))
    return 0


if __name__ == "__main__":
    sys.exit(main())
