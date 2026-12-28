#!/usr/bin/env python3
"""Unattended guest-USB daemon for qemu-r8q.

Watches the DWC3 virtual-host bridge, enumerates the guest
gadget when it pulls up, serves it over USB/IP for a
vhci-hcd host, and hands adb to the container over a local
TCP endpoint speaking the adb daemon protocol, so no
per-boot host sudo is needed for shell access:

    adb connect 127.0.0.1:5555
    adb shell

States (status file, never faked): down (no bridge socket
/ QEMU), booting (cable attached, no pullup), up (pullup,
enumerating), enumerated (USB/IP serving; adb absent or
unusable, reason in status), adb-ready (guest CNXN done,
adb endpoint proxying).  Pullup loss / guest reboot /
bridge death cable-cycles and re-enumerates with backoff.
While a USB/IP client has the device imported the host
owns it: the container adb endpoint refuses new sessions
truthfully instead of two hosts driving one gadget.

adb AUTH (ro.adb.secure) is reported as adb state
"auth-required": the daemon holds no signing key and
never pretends a session exists.  An adb-bearing config
with ro.adb.secure=0 (or a pre-authorized key, future
work) reaches adb-ready unattended.

Reuses usbip-peer.py Bridge/Server and usb-peer.py Peer /
enumerate_gadget read-only; owns no model state.
"""
import argparse
import errno
import fcntl
import importlib.util
import json
import os
import signal
import socket
import struct
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))


def _load(name, filename):
    spec = importlib.util.spec_from_file_location(
        name, os.path.join(HERE, filename))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


ui = _load("usbip_peer", "usbip-peer.py")
up = ui.up

ADB_CNXN, ADB_AUTH, ADB_OPEN, ADB_OKAY, ADB_WRTE, ADB_CLSE = (
    0x4e584e43, 0x48545541, 0x4e45504f, 0x59414b4f,
    0x45545257, 0x45534c43)
ADB_VERSION = 0x01000000
ADB_MAXDATA = 256 * 1024
STATES = ("down", "booting", "up", "enumerated", "adb-ready")


def adb_packet(cmd, arg0, arg1, payload=b""):
    return struct.pack("<IIIIII", cmd, arg0, arg1, len(payload),
                       sum(payload) & 0xffffffff,
                       cmd ^ 0xffffffff) + payload


def parse_adb_packets(buf):
    """Split complete adb packets off buf -> (packets, rest).

    Packet is (cmd, arg0, arg1, payload).  A bad magic or
    checksum raises ValueError: the stream is desynced and
    the session must drop, never guess.
    """
    packets = []
    while len(buf) >= 24:
        cmd, arg0, arg1, ln, csum, magic = struct.unpack(
            "<IIIIII", buf[:24])
        if magic != (cmd ^ 0xffffffff):
            raise ValueError(f"adb bad magic cmd={cmd:#x}")
        if len(buf) < 24 + ln:
            break
        payload = buf[24:24 + ln]
        if sum(payload) & 0xffffffff != csum:
            raise ValueError("adb bad checksum")
        packets.append((cmd, arg0, arg1, payload))
        buf = buf[24 + ln:]
    return packets, buf


def find_adb_iface(info):
    if not info:
        return None
    for iface in info.get("interfaces", []):
        if (iface["class"], iface["subclass"],
                iface["protocol"]) == (0xff, 0x42, 1):
            eps = {bool(e["addr"] & 0x80): e["addr"] & 0x7f
                   for e in iface["endpoints"]}
            if True in eps and False in eps:
                return {"interface": iface["number"],
                        "ep_in": eps[True], "ep_out": eps[False]}
    return None


def make_bridge(path):
    """usbip-peer Bridge with a bounded connect wait.

    Bridge.__init__ uses Peer defaults (connect_wait 1900s,
    for peers started before QEMU); a daemon must fail fast
    and retry on its own backoff instead.
    """
    bridge = ui.Bridge.__new__(ui.Bridge)
    bridge.peer = up.Peer(path, timeout=30.0, connect_wait=2.0)
    bridge.lock = threading.Lock()
    bridge.info = None
    bridge.max_packet = {}
    return bridge


class DaemonServer(ui.Server):
    """USB/IP server reporting import state to the daemon.

    Overrides _import only to replace usbip-peer's inline
    re-arm with a daemon cable-cycle, so one state machine
    owns enumeration.
    """

    def __init__(self, bridge, busid, daemon):
        super().__init__(bridge, busid)
        self.daemon = daemon
        self.ready = False

    def _import(self, conn, busid, addr):
        with self.state_lock:
            ok = (busid == self.busid and self.ready
                  and not self.imported
                  and self.bridge.info is not None)
            if ok:
                self.imported = True
                info = self.bridge.info
        if not ok:
            conn.sendall(struct.pack(">HHI", ui.VERSION,
                                     ui.OP_REP_IMPORT, 1))
            return
        self.daemon.on_usbip_import(addr)
        conn.sendall(struct.pack(">HHI", ui.VERSION,
                                 ui.OP_REP_IMPORT, 0) +
                     ui.device_struct(info, self.busid, False))
        try:
            self._urb_loop(conn)
        finally:
            with self.state_lock:
                self.imported = False
                self.ready = False
            self.daemon.on_usbip_release()


class AdbProxy:
    """Guest adbd connection + local adb-protocol endpoint.

    One guest CNXN, many local clients (adb connect).
    Stream ids are remapped both ways; WRTE/OKAY flow
    control is forwarded, never synthesized, except the
    CNXN reply to local clients (guest banner passed
    through).  Guest AUTH -> state auth-required, no fake
    session.
    """

    def __init__(self, daemon):
        self.daemon = daemon
        self.state = "absent"   # absent|connecting|ready|
        #                         auth-required|error|busy
        self.reason = "no adb interface in guest config"
        self.banner = b""
        self.ep_in = self.ep_out = None
        self._abort = threading.Event()
        self._reader = None
        self._lock = threading.Lock()
        self._streams = {}      # guest_local -> stream dict
        self._next_guest = 1
        self._next_daemon = 1
        self._buf = b""
        self._pending = []
        self.sessions = 0

    # -- guest side -------------------------------------------------
    def start(self, bridge, iface, timeout=30.0):
        self.stop()
        self.ep_in, self.ep_out = iface["ep_in"], iface["ep_out"]
        self.state, self.reason = "connecting", ""
        self._abort = threading.Event()
        self._buf = b""
        self._pending = []
        try:
            self._guest_send(bridge, adb_packet(
                ADB_CNXN, ADB_VERSION, ADB_MAXDATA, b"host::\0"))
            deadline = time.time() + timeout
            while time.time() < deadline:
                pkt = self._guest_recv_one(
                    bridge, max(0.1, deadline - time.time()))
                if pkt is None:
                    break
                cmd, _a0, _a1, payload = pkt
                if cmd == ADB_CNXN:
                    self.banner = payload
                    self.state = "ready"
                    self.reason = ""
                    self._reader = threading.Thread(
                        target=self._guest_reader,
                        args=(bridge, self._abort), daemon=True)
                    self._reader.start()
                    return True
                if cmd == ADB_AUTH:
                    self.state = "auth-required"
                    self.reason = (
                        "guest adbd sent AUTH token; daemon "
                        "holds no signing key (set "
                        "ro.adb.secure=0 in guest config or "
                        "pre-authorize a key)")
                    return False
            self.state = "error"
            self.reason = "adb CNXN timeout"
        except (IOError, ConnectionError, OSError,
                ValueError) as e:
            self.state = "error"
            self.reason = f"adb CNXN failed: {e}"
        return False

    def stop(self):
        self._abort.set()
        reader = self._reader
        if reader is not None and reader.is_alive() and \
                reader is not threading.current_thread():
            # A lingering reader would steal the next CNXN
            # reply after re-enumeration.
            reader.join(timeout=2.0)
        self._reader = None
        with self._lock:
            streams = list(self._streams.values())
            self._streams.clear()
        for s in streams:
            self._close_client(s)
        if self.state != "absent":
            self.state = "absent"
            self.reason = "no adb interface in guest config"
        self.banner = b""

    def _guest_send(self, bridge, data):
        st, _ = bridge.transfer(self.ep_out, ui.DIR_OUT, data,
                                len(data), 0, self._abort)
        if st is None or st < 0:
            raise IOError(f"adb bulk out status={st}")

    def _guest_recv_one(self, bridge, timeout, abort=None):
        # Slice the wait so stop() interrupts a reader blocked
        # in NAK polling; re-issuing the IN request after an
        # aborted poll is the same retry the bridge itself
        # does on NAK.  abort is the reader's generation
        # event: a stopped reader must not revive when start()
        # installs a fresh event.
        if abort is None:
            abort = self._abort
        deadline = time.time() + timeout
        while True:
            packets, self._buf = parse_adb_packets(self._buf)
            self._pending.extend(packets)
            if self._pending:
                return self._pending.pop(0)
            if abort.is_set() or time.time() >= deadline:
                return None
            slice_abort = threading.Event()
            timer = threading.Timer(
                min(0.5, max(0.01, deadline - time.time())),
                slice_abort.set)
            timer.start()
            try:
                st, chunk = bridge.transfer(
                    self.ep_in, ui.DIR_IN, b"", 65536, 0,
                    slice_abort)
            finally:
                timer.cancel()
            if st is not None and st < 0:
                raise IOError(f"adb bulk in status={st}")
            if chunk:
                self._buf += chunk

    def _guest_reader(self, bridge, abort):
        try:
            while not abort.is_set():
                pkt = self._guest_recv_one(bridge, 3600.0, abort)
                if pkt is None:
                    continue
                self._dispatch_guest(bridge, pkt)
        except (IOError, ConnectionError, OSError,
                ValueError) as e:
            if not abort.is_set():
                self.state = "error"
                self.reason = f"adb guest stream lost: {e}"
                self.daemon.on_adb_lost(str(e))

    def _dispatch_guest(self, bridge, pkt):
        cmd, arg0, arg1, payload = pkt
        with self._lock:
            stream = self._streams.get(arg1)
            if stream is not None and cmd == ADB_OKAY:
                stream["guest_remote"] = arg0
        if stream is None:
            return
        if cmd in (ADB_OKAY, ADB_WRTE):
            self._client_send(stream, adb_packet(
                cmd, stream["daemon_id"], stream["client_local"],
                payload))
        elif cmd == ADB_CLSE:
            self._client_send(stream, adb_packet(
                ADB_CLSE, stream["daemon_id"],
                stream["client_local"]))
            with self._lock:
                self._streams.pop(arg1, None)

    # -- local client side ------------------------------------------
    def handle_client(self, conn, addr, bridge):
        try:
            if self.state != "ready":
                self.daemon.log(
                    f"adb client {addr} refused: {self.state} "
                    f"({self.reason})")
                self._refuse(conn)
                return
            if self.daemon.usbip_imported:
                self.daemon.log(
                    f"adb client {addr} refused: USB/IP "
                    "imported, host owns gadget")
                self._refuse(conn)
                return
            conn.settimeout(3600.0)
            buf = b""
            streams = {}
            while not self._abort.is_set():
                packets, buf = parse_adb_packets(buf)
                for cmd, arg0, arg1, payload in packets:
                    if cmd == ADB_CNXN:
                        conn.sendall(adb_packet(
                            ADB_CNXN, ADB_VERSION, ADB_MAXDATA,
                            self.banner or b"device::\0"))
                        with self._lock:
                            self.sessions += 1
                    elif cmd == ADB_OPEN:
                        stream = self._open_stream(
                            conn, arg0, payload, bridge)
                        if stream:
                            streams[arg0] = stream
                    elif cmd in (ADB_WRTE, ADB_OKAY, ADB_CLSE):
                        stream = streams.get(arg0)
                        if stream is None:
                            continue
                        self._guest_send(bridge, adb_packet(
                            cmd, stream["guest_local"],
                            stream.get("guest_remote", 0),
                            payload))
                        if cmd == ADB_CLSE:
                            with self._lock:
                                self._streams.pop(
                                    stream["guest_local"], None)
                            streams.pop(arg0, None)
                chunk = conn.recv(65536)
                if not chunk:
                    break
                buf += chunk
        except (ConnectionError, OSError, ValueError) as e:
            self.daemon.log(f"adb client {addr} gone: {e}")
        finally:
            conn.close()

    @staticmethod
    def _refuse(conn):
        # Drain the client's CNXN before close so refusal is
        # a clean EOF, not a RST from unread data.
        try:
            conn.shutdown(socket.SHUT_WR)
            conn.settimeout(0.2)
            while conn.recv(4096):
                pass
        except OSError:
            pass

    def _open_stream(self, conn, client_local, payload, bridge):
        with self._lock:
            guest_local = self._next_guest
            daemon_id = self._next_daemon
            self._next_guest += 1
            self._next_daemon += 1
            stream = {"client_local": client_local,
                      "daemon_id": daemon_id,
                      "guest_local": guest_local,
                      "guest_remote": 0, "conn": conn,
                      "send_lock": threading.Lock()}
            self._streams[guest_local] = stream
        try:
            self._guest_send(bridge, adb_packet(
                ADB_OPEN, guest_local, 0, payload))
        except (IOError, OSError):
            with self._lock:
                self._streams.pop(guest_local, None)
            conn.sendall(adb_packet(ADB_CLSE, daemon_id,
                                    client_local))
            return None
        return stream

    def _client_send(self, stream, data):
        try:
            with stream["send_lock"]:
                stream["conn"].sendall(data)
        except OSError:
            pass

    @staticmethod
    def _close_client(stream):
        try:
            stream["conn"].close()
        except OSError:
            pass


class GuestUsbDaemon:
    def __init__(self, cfg, bridge_factory=make_bridge,
                 log=None):
        self.cfg = cfg
        self.bridge_factory = bridge_factory
        self.log = log or (lambda m: print(
            f"guest-usb-daemon: {m}", flush=True))
        self.state = "down"
        self.since = time.time()
        self.bridge = None
        self.server = None
        self.adb = AdbProxy(self)
        self.usbip_imported = False
        self.attached = False
        self.last_error = ""
        self.backoff = cfg["backoff_min"]
        self.next_try = 0.0
        self.counters = {"enumerations": 0, "cable_cycles": 0,
                         "reconnects": 0, "usbip_imports": 0}
        self.stop_event = threading.Event()
        self._listeners = []
        self._step_lock = threading.RLock()

    # -- status ------------------------------------------------------
    def _set_state(self, state, why=""):
        if state != self.state:
            self.log(f"{self.state} -> {state}"
                     + (f" ({why})" if why else ""))
            self.state = state
            self.since = time.time()
        self.write_status()

    def status(self):
        info = self.bridge.info if self.bridge else None
        return {
            "state": self.state,
            "since": self.since,
            "updated_at": time.time(),
            "bridge_socket": self.cfg["socket"],
            "guest": ({k: info.get(k) for k in (
                "vid", "pid", "manufacturer", "product",
                "serial", "config_value")} | {
                "interfaces": [
                    {k: i[k] for k in ("number", "class",
                                       "subclass", "protocol")}
                    for i in info["interfaces"]]})
            if info else None,
            "usbip": {"listen": self.cfg["usbip_listen"],
                      "busid": self.cfg["busid"],
                      "ready": bool(self.server
                                    and self.server.ready),
                      "imported": self.usbip_imported},
            "adb": {"state": self.adb.state,
                    "reason": self.adb.reason,
                    "listen": self.cfg["adb_listen"],
                    "ep_in": self.adb.ep_in,
                    "ep_out": self.adb.ep_out,
                    "sessions": self.adb.sessions},
            "counters": dict(self.counters),
            "last_error": self.last_error,
        }

    def write_status(self):
        path = self.cfg.get("status_file")
        if not path:
            return
        tmp = path + ".tmp"
        try:
            with open(tmp, "w") as f:
                json.dump(self.status(), f, indent=1)
                f.write("\n")
            os.replace(tmp, path)
        except OSError as e:
            self.log(f"status write failed: {e}")

    # -- usbip hooks -------------------------------------------------
    def on_usbip_import(self, addr):
        self.usbip_imported = True
        self.counters["usbip_imports"] += 1
        self.log(f"USB/IP imported by {addr}; host owns "
                 "gadget, container adb paused")
        self.write_status()

    def on_usbip_release(self):
        self.usbip_imported = False
        self.log("USB/IP client gone; cable-cycling gadget")
        self._cycle("usbip release")

    def on_adb_lost(self, why):
        self.last_error = why
        if self.state == "adb-ready":
            self._set_state("enumerated", why)

    # -- lifecycle ---------------------------------------------------
    def _cycle(self, why):
        """Detach cable, drop enumeration, back to booting.

        Called from the USB/IP handler thread on release as
        well as the state loop; serialize with step().
        """
        with self._step_lock:
            self._cycle_locked(why)

    def _cycle_locked(self, why):
        self.adb.stop()
        if self.server:
            with self.server.state_lock:
                self.server.ready = False
        if self.bridge:
            self.bridge.disarm()
            self.bridge.info = None
        self.attached = False
        self.counters["cable_cycles"] += 1
        self._set_state("booting", why)

    def _drop_bridge(self, why):
        self.adb.stop()
        if self.server:
            with self.server.state_lock:
                self.server.ready = False
        if self.bridge:
            try:
                self.bridge.peer.sock.close()
            except OSError:
                pass
        self.bridge = None
        self.server = None
        self.attached = False
        self.last_error = why
        self.next_try = time.time() + self.backoff
        self.backoff = min(self.backoff * 2,
                           self.cfg["backoff_max"])
        self._set_state("down", why)

    def _poll_pullup_event(self):
        """Consume a pending EVENT frame, if any.

        Transactions consume events themselves; between them
        a pullup-off frame would sit unread and the daemon
        would claim enumerated forever.  Peek under the
        bridge lock: a pending REPLY belongs to a transaction
        (which holds the lock while reading), so anything
        visible here is an EVENT.
        """
        bridge = self.bridge
        if bridge is None:
            return None
        poll = getattr(bridge, "poll_pullup", None)
        if poll is not None:      # synthetic bridges in tests
            return poll()
        peer = bridge.peer
        with bridge.lock:
            peer.sock.settimeout(0.05)
            try:
                hdr = peer.sock.recv(16, socket.MSG_PEEK)
                if len(hdr) < 16:
                    return peer.pullup
                _magic, _ver, op, _ep, _fl, _ln, _seq = \
                    struct.unpack("<IBBBBII", hdr)
                if op != up.EVENT:
                    return peer.pullup
                _op, _ep, flags, _seq, _data = \
                    peer._recv_frame()
                peer.events.append(flags)
                peer.pullup = (flags == 1)
                return peer.pullup
            except (socket.timeout, TimeoutError,
                    BlockingIOError):
                return peer.pullup
            finally:
                peer.sock.settimeout(30.0)

    def step(self):
        """One state-machine iteration (short waits only)."""
        with self._step_lock:
            self._step()

    def _step(self):
        now = time.time()
        if self.state == "down":
            if now < self.next_try:
                return
            if not os.path.exists(self.cfg["socket"]):
                self.next_try = now + self.cfg["poll_s"]
                self.write_status()
                return
            try:
                self.bridge = self.bridge_factory(
                    self.cfg["socket"])
            except (OSError, ConnectionError) as e:
                self._drop_bridge(f"bridge connect: {e}")
                return
            self.counters["reconnects"] += 1
            self.backoff = self.cfg["backoff_min"]
            self.server = DaemonServer(
                self.bridge, self.cfg["busid"], self)
            self._set_state("booting", "bridge connected")
            return

        if self.state == "booting":
            if now < self.next_try:
                return
            try:
                if not self.attached:
                    st, _ = self.bridge.peer.cmd(
                        up.ATTACH, 0, 1)  # HS cable first
                    if st not in (up.OK, up.QUEUED):
                        raise IOError(
                            f"attach {up.STATUS[st]}")
                    self.attached = True
                if self.bridge.peer.wait_pullup(
                        self.cfg["poll_s"]):
                    self._set_state("up", "pullup")
            except (IOError, ConnectionError, OSError) as e:
                self._drop_bridge(str(e))
            return

        if self.state == "up":
            try:
                info = up.enumerate_gadget(self.bridge.peer)
            except (IOError, ConnectionError, OSError) as e:
                self.last_error = f"enumerate: {e}"
                self._cycle(self.last_error)
                self.next_try = time.time() + self.backoff
                return
            self.bridge.info = info
            self.bridge.max_packet = {
                e["addr"]: e["max_packet"] & 0x7ff
                for i in info["interfaces"]
                for e in i["endpoints"]}
            self.counters["enumerations"] += 1
            with self.server.state_lock:
                self.server.ready = True
            self.log(
                f"enumerated {info['vid']}:{info['pid']} "
                f"{info.get('product')} interfaces="
                f"{[(i['class'], i['subclass']) for i in info['interfaces']]}")
            iface = find_adb_iface(info)
            if iface is None:
                self.adb.state = "absent"
                self.adb.reason = ("no adb interface in guest "
                                   "config; USB/IP serving "
                                   "MTP/ACM/vendor")
                self._set_state("enumerated", self.adb.reason)
            elif self.adb.start(self.bridge, iface,
                                self.cfg["adb_timeout"]):
                self._set_state("adb-ready",
                                "guest CNXN complete")
            else:
                self._set_state("enumerated", self.adb.reason)
            return

        if self.state in ("enumerated", "adb-ready"):
            try:
                pullup = self._poll_pullup_event()
            except (ConnectionError, OSError) as e:
                self._drop_bridge(str(e))
                return
            if pullup is False and not self.usbip_imported:
                self._cycle("pullup lost (guest reboot?)")
            else:
                self.write_status()
            return

    # -- servers -----------------------------------------------------
    def _listen(self, spec, handler, name):
        host, _, port = spec.rpartition(":")
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind((host or "127.0.0.1", int(port)))
        srv.listen(8)
        srv.settimeout(0.5)
        self._listeners.append(srv)
        self.log(f"{name} listening on {spec}")

        def accept_loop():
            while not self.stop_event.is_set():
                try:
                    conn, addr = srv.accept()
                except (socket.timeout, TimeoutError):
                    continue
                except OSError:
                    return
                threading.Thread(target=handler,
                                 args=(conn, addr),
                                 daemon=True).start()
        threading.Thread(target=accept_loop, daemon=True).start()
        return srv

    def start_servers(self):
        def usbip_handler(conn, addr):
            if self.server is None:
                # No guest yet: truthful empty devlist /
                # refused import, as usbip-peer would.
                try:
                    ver, code, _ = struct.unpack(
                        ">HHI", ui.Server._recvn(conn, 8))
                    if code == ui.OP_REQ_DEVLIST:
                        conn.sendall(struct.pack(
                            ">HHII", ui.VERSION,
                            ui.OP_REP_DEVLIST, 0, 0))
                    elif code == ui.OP_REQ_IMPORT:
                        ui.Server._recvn(conn, 32)
                        conn.sendall(struct.pack(
                            ">HHI", ui.VERSION,
                            ui.OP_REP_IMPORT, 1))
                except (ConnectionError, OSError):
                    pass
                finally:
                    conn.close()
                return
            self.server._handle(conn, addr)

        def adb_handler(conn, addr):
            self.adb.handle_client(conn, addr, self.bridge)

        self._listen(self.cfg["usbip_listen"], usbip_handler,
                     "usbip")
        self._listen(self.cfg["adb_listen"], adb_handler, "adb")

    def run(self):
        self.start_servers()
        self.write_status()
        while not self.stop_event.is_set():
            try:
                self.step()
            except Exception as e:  # daemon must not die
                self.last_error = f"step: {e!r}"
                self.log(self.last_error)
                self._drop_bridge(self.last_error)
            self.stop_event.wait(self.cfg["poll_s"])
        self.shutdown()

    def shutdown(self):
        self.log("shutting down; detaching cable")
        self.adb.stop()
        if self.bridge:
            self.bridge.disarm()
        for srv in self._listeners:
            try:
                srv.close()
            except OSError:
                pass
        self._set_state("down", "daemon stopped")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--socket", default="/work/usb0.sock",
                    help="R8VH bridge unix socket (QEMU chardev)")
    ap.add_argument("--usbip-listen", default="0.0.0.0:3240",
                    help="USB/IP listen host:port (busid 1-1)")
    ap.add_argument("--adb-listen", default="127.0.0.1:5555",
                    help="adb daemon-protocol endpoint; "
                         "adb connect <this>")
    ap.add_argument("--busid", default="1-1")
    ap.add_argument("--status-file",
                    default="/work/guest-usb-daemon.status.json")
    ap.add_argument("--lock-file",
                    default="/work/guest-usb-daemon.lock")
    ap.add_argument("--poll-s", type=float, default=1.0,
                    help="state poll interval seconds")
    ap.add_argument("--backoff-min", type=float, default=2.0)
    ap.add_argument("--backoff-max", type=float, default=60.0)
    ap.add_argument("--adb-timeout", type=float, default=30.0,
                    help="guest CNXN wait seconds")
    args = ap.parse_args()

    lock_fd = os.open(args.lock_file, os.O_CREAT | os.O_RDWR)
    try:
        fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        print("guest-usb-daemon: another instance holds "
              f"{args.lock_file}", flush=True)
        return 1
    os.write(lock_fd, f"{os.getpid()}\n".encode())

    cfg = {"socket": args.socket,
           "usbip_listen": args.usbip_listen,
           "adb_listen": args.adb_listen, "busid": args.busid,
           "status_file": args.status_file,
           "poll_s": args.poll_s,
           "backoff_min": args.backoff_min,
           "backoff_max": args.backoff_max,
           "adb_timeout": args.adb_timeout}
    daemon = GuestUsbDaemon(cfg)
    for sig in (signal.SIGTERM, signal.SIGINT):
        signal.signal(sig, lambda *_: daemon.stop_event.set())
    daemon.run()
    return 0


if __name__ == "__main__":
    sys.exit(main())
