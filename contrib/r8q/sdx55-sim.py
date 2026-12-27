#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""SDX55 as separate simulated hardware (own process).

Boundary: this process is the modem.  QEMU models only the AP
side (PCIe2 root complex, TLMM/PDC pins, MHI host rings) and
proxies endpoint state from here; it must not invent modem
readiness.  If this process is absent or dead, the endpoint is
absent: mdm2ap-status low, WAKE# high, link down, no QMI.

Wire protocol (same framing as the QEMU modem chardev):
  u32be length (incl. channel byte) + u8 channel + payload
  channel 0..127: MHI channel payload, both directions
  channel 255:    control, UTF-8 JSON object per frame

Control in (AP -> modem): ap2mdm_status, ap2mdm_errfatal,
perst_asserted, ltssm_en, bhi_image {addr,size,seq},
mhi_state {state}, tick {virtual_ms}, reset, query_state,
inject_errfatal.  Control out (modem -> AP): state reports
{power,boot,link,mhi,ee,mdm2ap_status,mdm2ap_errfatal,
wake_n,link_ready,bhi_ack,virtual_ms,counters} on every
transition and on query_state; drop reports for payloads the
modem truthfully does not answer.

State is three independent axes, as on hardware:
  power: off | on          (ap2mdm-status / errfatal pins)
  boot:  off | pbl | sbl | fw_load | amss | rddm | error
  link:  down | up         (boot>=sbl, PERST# released,
                            LTSSM enabled by AP)
  mhi:   reset | ready | m0 | m1 | m2 | m3 (AP-driven,
                            accepted only with link up)
mdm2ap-status rises only at amss; WAKE# (active low) asserts
at sbl, when the endpoint can answer PCIe.  While the link
stays down WAKE# re-edges every --wake-reedge-ms (labelled
model parameter): a single falling edge latched low across
esoc PON trials is acked once and the host wake handler
no-ops on later trials (run143/144), so each trial window
needs a fresh edge after AP2MDM, before IMG_XFER_FAIL.  Both timings and
the boot delays are labelled model parameters (--pbl-ms,
--sbl-ms, --fw-ms), not measured SDX55 values.  Time is
virtual: it advances only via tick control frames, so runs
are deterministic and snapshot-resumable by replaying state.

Firmware: hard boundary (Augustus) -- full simulation only.
No modem computer is emulated and no stock modem partition
or firmware is ever executed, read, or shipped.  A BHI
transfer is a descriptor only (addr/size/seq; image bytes
are never fetched), acknowledged after --fw-ms as a
synthetic boot-stage transition.  Without a BHI descriptor
the modem stays in sbl (or
--boot-to-amss for a preloaded-image configuration, labelled
as such in state reports).  QMI (qmi-sim.py Modem, synthetic
SIM) answers only in amss with link up and MHI M0.  Channel
identity is stock DT (kona-mhi.dtsi): QMI0 14 UL/15 DL and
QMI1 16/17 are QMUX UCI pairs (run200: never STARTed, no
client), IPCR 20 UL/21 DL is QRTR (mhi_qrtr, net-id 3) and
carries QMI services bare (no QMUX, no CTL allocation) plus
SSCTL (service 43, version 2, SDX55M instance 0x10 from
kona.dtsi qcom,ssctl-instance-id); IP_CTRL 18/19 is not QMI.
DIAG/QDSS/DCI/DUN/RMNET_CTL/IP_HW and every other channel is
counted, logged and dropped, never faked.  Every MHI frame
is logged to stderr (chan/len/head) so a live run settles
what the guest actually sends.

Usage:
  sdx55-sim.py --socket /work/modem.sock --qmi-out 14
  sdx55-sim.py --stdio --qmi-out 14   (tests / parent wiring)
"""
import argparse
import importlib.util
import json
import os
import socket
import struct
import sys
import time

CONTROL_CHAN = 255
FRAME_MAX = 1 << 20
# EE presented to host: endpoint-up awaiting firmware is
# PBL (0); stock mhi_async_power_up rejects EE=SBL (1)
# with -EIO (run154/155 disassembly), accepting
# PBL/AMSS/PASS-THRU/EDL.  First BHI descriptor ack
# advances EE to SBL; host ready/M0 then advances to
# AMSS (run161: no second BHI, BHIE numseg=0, guest
# waits AMSS and retry power_up rejects EE=SBL).
EE = {"off": 0, "pbl": 0, "sbl": 0, "fw_load": 1, "amss": 2,
      "rddm": 3, "error": 3}
MHI_STATES = ("reset", "ready", "m0", "m1", "m2", "m3")
IPCR_UL, IPCR_DL = 20, 21          # kona-mhi.dtsi IPCR pair
# QRTR v1 (net/qrtr/af_qrtr.c): 32 B le32 header
# version/type/src_node/src_port/confirm_rx/size/dst_node/
# dst_port; ctrl payload qrtr_ctrl_pkt {cmd, service,
# instance, node, port} le32s, instance = version |
# instance_id << 8 (drivers/soc/qcom/qmi_interface.c).
QRTR_DATA, QRTR_HELLO, QRTR_BYE = 1, 2, 3
QRTR_NEW_SERVER, QRTR_DEL_SERVER = 4, 5
QRTR_DEL_CLIENT, QRTR_RESUME_TX, QRTR_PING = 6, 7, 9
QRTR_NEW_LOOKUP, QRTR_DEL_LOOKUP = 10, 11
QRTR_PORT_CTRL = 0xfffffffe
# (service, version, instance_id, port): synthetic SIM QMI
# services + SSCTL.  Ports are ours to choose (< ctrl port).
QRTR_SERVICES = (
    (2, 1, 1, 0x102),              # DMS
    (3, 1, 1, 0x103),              # NAS
    (9, 1, 1, 0x109),              # VOICE
    (11, 1, 1, 0x10b),             # UIM
    (43, 2, 0x10, 0x12b),          # SSCTL, SDX55M instance
)
SSCTL = 43
# Sahara (kona-mhi.dtsi SAHARA 2 UL/3 DL, mhi,ee=BIT(1)
# SBL only): after BHI sbl1, real SBL pulls the boot chain
# from mdm_helper/ks over Sahara before AMSS.  Declaring
# AMSS on M0 alone (run161 shortcut) leaves mdm_helper's
# image transfer unserved: it notifies ESOC_IMG_XFER_FAIL
# via esoc ioctl (run211 mdm_notify x0=5 caller
# esoc_dev_ioctl+0x668), esoc escalates PRIMARY_CRASH and
# SSR cycles to panic.  The sim therefore dwells in SBL
# and speaks Sahara target: HELLO -> HELLO_RESP ->
# READ_DATA -> data -> END_OF_IMAGE -> DONE -> DONE_RESP,
# then AMSS.  Image payload is counted and discarded
# unparsed, never stored or executed; one bounded prefix
# request stands for the transfer (labelled model choice,
# image id from the downstream mdm_helper table).
SAHARA_UL, SAHARA_DL = 2, 3
SAHARA_HELLO, SAHARA_HELLO_RESP = 1, 2
SAHARA_READ_DATA, SAHARA_EOI = 3, 4
SAHARA_DONE, SAHARA_DONE_RESP = 5, 6
SAHARA_IMAGE = 6                   # apps.mbn in ks table
SAHARA_READ_LEN = 4096
# EFS sync (kona-mhi.dtsi EFS 10 UL/11 DL, AMSS): modem
# periodically hands NV/EFS regions to mdm_helper ks -m
# via Sahara memory-debug; unanswered, mdm_helper
# notifies IMG_XFER_FAIL and esoc SSR cycles.  Sim offers
# one small synthetic region, never real NV data.
EFS_UL, EFS_DL = 10, 11
SAHARA_RESET, SAHARA_RESET_RESP = 7, 8
SAHARA_MEM_DEBUG, SAHARA_MEM_READ = 9, 10
EFS_TABLE_ADDR, EFS_REGION_ADDR = 0x1000, 0x2000
EFS_REGION_LEN = 512


def _load_qmi():
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                        "qmi-sim.py")
    spec = importlib.util.spec_from_file_location("qmi_sim", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


qmi = _load_qmi()


def frame(chan, payload):
    return struct.pack(">I", len(payload) + 1) + bytes([chan]) + payload


def control_frame(obj):
    return frame(CONTROL_CHAN, json.dumps(obj, sort_keys=True).encode())


class Sdx55:
    """Modem state machine.  feed_* return wire frames to AP."""

    def __init__(self, qmi_out, qmi_in=None, pbl_ms=50, sbl_ms=200,
                 fw_ms=100, boot_to_amss=False, inject_incoming=None,
                 wake_reedge_ms=1000):
        self.qmi_out = qmi_out
        self.qmi_in = qmi_out ^ 1 if qmi_in is None else qmi_in
        self.pbl_ms, self.sbl_ms, self.fw_ms = pbl_ms, sbl_ms, fw_ms
        self.boot_to_amss = boot_to_amss
        self.inject_incoming = inject_incoming
        self.wake_reedge_ms = wake_reedge_ms
        self.virtual_ms = 0
        self.counters = {"qmi_rx": 0, "qmi_tx": 0, "dropped": 0,
                         "power_cycles": 0, "bhi_images": 0, "wake_edges": 0,
                         "qrtr_rx": 0, "qrtr_tx": 0}
        self._last_reported = None
        self._reset_state()

    def _reset_state(self):
        self.power = "off"
        self.boot = "off"
        self.mhi = "reset"
        self.ap2mdm_status = False
        self.ap2mdm_errfatal = False
        self.perst_asserted = True
        self.ltssm_en = False
        self.errfatal = False
        self.bhi = None          # {addr,size,seq} while loading
        self.bhi_ack = None      # last acked seq
        self.ee_stage = 0        # 0 PBL, 1 SBL, 2 AMSS
        self.deadline = None     # (virtual_ms, next_boot)
        self.modem = None        # qmi.Modem, born at amss
        self.wake_epoch = None   # virtual_ms WAKE# first fell
        self.qrtr_ap_node = None  # learned from guest HELLO
        self.qrtr_last_announce = None
        self.qrtr_data_seen = False
        self.ssctl_seen = False
        # AP-side services announced to the modem node
        # (run209: NEW_SERVER x102, previously dropped as
        # unmodelled): (service, instance) -> (node, port).
        # The modem is a client of some of these (RMTFS/EFS
        # class); recording them is the first step, using
        # them comes only with identified service semantics.
        self.qrtr_ap_services = {}
        # Modem node: DT mhi_qrtr qcom,net-id = 3 (run202:
        # node 0 announcements delivered on ER2 but no QMI
        # DATA and SSR cycle persisted; net-id is the only
        # DT-given identity for this transport).
        self.qrtr_node = 3
        self.sahara_stage = "idle"  # idle|efs-hello|efs-*
        self.sahara_bytes = 0
        self._efs_table = b""

    # -- derived outputs -------------------------------------------
    @property
    def link(self):
        if (self.power == "on" and self.boot in
                ("sbl", "fw_load", "amss") and
                not self.perst_asserted and self.ltssm_en):
            return "up"
        return "down"

    @property
    def mdm2ap_status(self):
        return self.boot == "amss" and not self.errfatal

    @property
    def wake_n(self):
        # WAKE# active low: asserted (0) once endpoint can
        # answer PCIe (sbl onward), released when off/error.
        # Link down: re-edge per trial window (asserted and
        # released halves) so the host handler sees a fresh
        # falling edge each esoc trial; link up: steady low.
        if self.boot not in ("sbl", "fw_load", "amss"):
            return 1
        # AMSS: WAKE# stays asserted while the modem is up.
        # Re-edging across PERST/SSR cycles (run200: 1 s
        # toggling for minutes of wall time) storms the host
        # wake handler; re-edge is only for pre-AMSS PON
        # trials where a latched edge was acked once.
        if self.link == "up" or not self.wake_reedge_ms \
                or self.boot == "amss":
            return 0
        epoch = self.wake_epoch or 0
        phase = (self.virtual_ms - epoch) // self.wake_reedge_ms
        return 0 if phase % 2 == 0 else 1

    def state(self):
        return {
            "type": "state", "power": self.power, "boot": self.boot,
            "link": self.link, "mhi": self.mhi,
            "ee": self.ee_stage if self.boot in
            ("sbl", "fw_load", "amss") else EE[self.boot],
            "mdm2ap_status": self.mdm2ap_status,
            "mdm2ap_errfatal": self.errfatal,
            "wake_n": self.wake_n,
            "link_ready": self.link == "up",
            "bhi_ack": self.bhi_ack,
            "boot_to_amss": self.boot_to_amss,
            "virtual_ms": self.virtual_ms,
            "counters": dict(self.counters),
        }

    def _report(self, force=False):
        # Dedupe: AP pin re-drives must not ping-pong state
        # reports through TLMM back into control sync.
        st = self.state()
        key = (st["power"], st["boot"], st["link"], st["mhi"],
               st["mdm2ap_status"], st["mdm2ap_errfatal"],
               st["wake_n"], st["link_ready"], st["bhi_ack"])
        if not force and key == self._last_reported:
            return []
        self._last_reported = key
        return [control_frame(st)]

    # -- boot sequencing -------------------------------------------
    def _schedule(self, delay_ms, next_boot, base_ms=None):
        base = self.virtual_ms if base_ms is None else base_ms
        self.deadline = (base + delay_ms, next_boot)

    def _power_on(self):
        self.power = "on"
        self.boot = "pbl"
        self.errfatal = False
        self.counters["power_cycles"] += 1
        self._schedule(self.pbl_ms, "sbl")

    def _power_off(self):
        keep = (self.ap2mdm_status, self.ap2mdm_errfatal,
                self.perst_asserted, self.ltssm_en)
        self._reset_state()
        (self.ap2mdm_status, self.ap2mdm_errfatal,
         self.perst_asserted, self.ltssm_en) = keep

    def _advance(self, next_boot, when_ms):
        self.boot = next_boot
        if next_boot == "sbl":
            self.wake_epoch = when_ms
            self.counters["wake_edges"] += 1
        self.deadline = None
        if next_boot == "sbl" and self.boot_to_amss:
            self._schedule(self.sbl_ms, "amss", base_ms=when_ms)
        elif next_boot == "amss":
            self.ee_stage = 2
            self.modem = qmi.Modem(
                inject_incoming=self.inject_incoming)
            if self.mhi == "reset":
                self.mhi = "ready"
        elif next_boot == "fw_load":
            self._schedule(self.fw_ms,
                           "amss" if self.ee_stage else "sbl")
            # bhi_ack emitted when fw_load completes, below.

    def _tick(self, virtual_ms):
        out = []
        if virtual_ms < self.virtual_ms:
            return [control_frame({"type": "error",
                                   "error": "tick backwards"})]
        self.virtual_ms = virtual_ms
        while self.deadline and self.deadline[0] <= virtual_ms:
            when, next_boot = self.deadline
            if self.boot == "fw_load" and next_boot in ("sbl", "amss"):
                self.bhi_ack = self.bhi["seq"] if self.bhi else None
                self.bhi = None
                self.ee_stage = 2 if next_boot == "amss" else 1
            self._advance(next_boot, when)
            out += self._report()
        if self.wake_n == 0 and self.link == "down" and \
                self.boot in ("sbl", "fw_load"):
            epoch = self.wake_epoch or 0
            edges = (virtual_ms - epoch) // \
                (2 * self.wake_reedge_ms) + 1 \
                if self.wake_reedge_ms else 1
            self.counters["wake_edges"] = max(
                self.counters["wake_edges"], edges)
        out += self._report()
        # Re-announce QRTR services until SSCTL talks:
        # DMS data alone does not prove sysmon lookup saw
        # the table (run225: DMS answered, no SSCTL packet,
        # notif-timeout panic wall1447).
        # announcements racing qrtr-ns/sysmon lookup
        # registration are lost (run202/203: delivered, no
        # DATA), real AMSS service registration is not a
        # single instant either.
        if (self.qrtr_ap_node is not None
                and not self.ssctl_seen
                and self.boot == "amss" and self.link == "up"
                and self.mhi == "m0"
                and (self.qrtr_last_announce is None
                     or virtual_ms - self.qrtr_last_announce
                     >= 5000)):
            self.qrtr_last_announce = virtual_ms
            out += self._qrtr_announce()
        return out

    # -- control input ----------------------------------------------
    def feed_control(self, obj):
        kind = obj.get("type")
        if kind == "tick":
            return self._tick(int(obj["virtual_ms"]))
        if kind == "query_state":
            return self._report(force=True)
        if kind == "reset":
            self._power_off()
            return self._report()
        if kind == "inject_errfatal":
            if self.power == "on":
                self.errfatal = True
                self.boot = "error"
                self.modem = None
            return self._report()
        if kind == "ap2mdm_status":
            self.ap2mdm_status = bool(obj["level"])
        elif kind == "ap2mdm_errfatal":
            self.ap2mdm_errfatal = bool(obj["level"])
        elif kind == "perst_asserted":
            self.perst_asserted = bool(obj["level"])
            if self.perst_asserted:
                self.mhi = "reset"
            return self._report()
        elif kind == "ltssm_en":
            self.ltssm_en = bool(obj["level"])
            return self._report()
        elif kind == "bhi_image":
            if self.boot != "sbl":
                return [control_frame({
                    "type": "error", "error": "bhi_image outside sbl",
                    "boot": self.boot})]
            self.bhi = {"addr": int(obj["addr"]),
                        "size": int(obj["size"]),
                        "seq": int(obj.get("seq", 0))}
            self.counters["bhi_images"] += 1
            self.boot = "fw_load"
            self._schedule(self.fw_ms,
                           "amss" if self.ee_stage else "sbl")
            return self._report()
        elif kind == "mhi_state":
            want = obj["state"]
            if want not in MHI_STATES:
                return [control_frame({"type": "error",
                                       "error": "bad mhi state"})]
            if want != "reset" and self.link != "up":
                return [control_frame({
                    "type": "error",
                    "error": "mhi_state with link down",
                    "want": want})]
            self.mhi = want
            out = self._report()
            if want in ("ready", "m0") and self.boot == "sbl" \
                    and self.ee_stage == 1 \
                    and self.sahara_stage == "idle":
                # Dwell in SBL: esoc queues req=1 (IMG) at
                # first power-on (run217 queuereq x0=1,
                # caller mdm4x_do_first_power_on+0x100) and
                # mdm_helper/ks serves it over Sahara
                # chan2/3 (EE BIT(1)); jumping to AMSS on
                # M0 removes those devices and mdm_helper
                # notifies IMG_XFER_FAIL ~15 guest-s later.
                # HELLO queues in the model pending ring
                # until the guest STARTs chan3.
                self.sahara_stage = "hello"
                out.append(frame(SAHARA_DL, struct.pack(
                    "<12I", SAHARA_HELLO, 48, 2, 1, 0x400, 0,
                    0, 0, 0, 0, 0, 0)))
                print("sdx55-sim: sahara HELLO mode=0",
                      file=sys.stderr, flush=True)
            if want == "m0" and self.boot == "amss" \
                    and self.sahara_stage in ("idle", "done"):
                self.sahara_stage = "efs-hello"
                out.append(frame(EFS_DL, struct.pack(
                    "<12I", SAHARA_HELLO, 48, 2, 1, 0x400, 2,
                    0, 0, 0, 0, 0, 0)))
                print("sdx55-sim: efs sahara HELLO mode=2",
                      file=sys.stderr, flush=True)
            return out
        else:
            return [control_frame({"type": "error",
                                   "error": "unknown control",
                                   "kind": kind})]
        # ap2mdm pins: power sequencing.
        if self.ap2mdm_status and not self.ap2mdm_errfatal:
            if self.power == "off":
                self._power_on()
        elif self.power == "on":
            self._power_off()
        return self._report()

    # -- QRTR peer (IPCR) -------------------------------------------
    def _qrtr_pkt(self, ptype, src_port, dst_node, dst_port,
                  payload=b"", confirm_rx=0):
        hdr = struct.pack("<8I", 1, ptype, self.qrtr_node,
                          src_port, confirm_rx, len(payload),
                          dst_node, dst_port)
        self.counters["qrtr_tx"] += 1
        return frame(IPCR_DL, hdr + payload)

    def _qrtr_ctrl(self, cmd, service=0, instance=0, node=0,
                   port=0):
        return struct.pack("<5I", cmd, service, instance, node,
                           port)

    def _qrtr_announce(self):
        """HELLO reply + NEW_SERVER for every synthetic service.
        Without this the AP name service never learns a modem
        node, sysmon SSCTL/ril lookups time out and esoc SSR
        cycles the modem (run200 notify 9 x3, then panic)."""
        ap = self.qrtr_ap_node
        # Control announcements are broadcast (guest HELLO
        # dst -1:ctrl); downstream ipc_router forwards
        # NEW_SERVER to the name service from broadcast.
        out = [self._qrtr_pkt(QRTR_HELLO, QRTR_PORT_CTRL, ap,
                              QRTR_PORT_CTRL,
                              self._qrtr_ctrl(QRTR_HELLO))]
        for svc, ver, inst, port in QRTR_SERVICES:
            out.append(self._qrtr_pkt(
                QRTR_NEW_SERVER, QRTR_PORT_CTRL, 0xffffffff,
                QRTR_PORT_CTRL,
                self._qrtr_ctrl(QRTR_NEW_SERVER, svc,
                                ver | inst << 8,
                                self.qrtr_node, port)))
        return out

    def _ssctl(self, payload):
        """SSCTL bare QMI: restart/shutdown/subsys-event get a
        success result; failure-reason reports none.  Anything
        else is a truthful invalid-command error.

        Shutdown (0x21) and subsys-event (0x23) also get the
        READY indication under the same message id
        (QMI_SSCTL_*_READY_IND_V02): vendor sysmon-qmi waits
        for that ack after the response, and without it the
        SSR notifier times out and panics (run224: cvpss
        event=3 AFTER_SHUTDOWN, panic wall1672).  The
        indication carries no TLVs, as in mainline
        qcom_sysmon ssctl_shutdown_ind_ei (decoded_size 0).
        """
        try:
            msg = qmi.decode_bare(SSCTL, 0, payload)
        except ValueError:
            print("sdx55-sim: ssctl undecodable len=%d"
                  % len(payload), file=sys.stderr, flush=True)
            return []
        print("sdx55-sim: ssctl msg=%#x txn=%d tlvs=%s"
              % (msg.msg_id, msg.txn,
                 [(hex(t.type), t.value.hex())
                  for t in msg.tlvs]),
              file=sys.stderr, flush=True)
        self.ssctl_seen = True
        if msg.msg_id in (0x20, 0x21, 0x23):
            resp = qmi.Message(SSCTL, 0, qmi.RESP, msg.txn,
                               msg.msg_id, [qmi.result_tlv()],
                               from_modem=True)
        elif msg.msg_id == 0x22:
            resp = qmi.Message(SSCTL, 0, qmi.RESP, msg.txn,
                               msg.msg_id,
                               [qmi.result_tlv(),
                                qmi.TLV(0x10, b"\x00")],
                               from_modem=True)
        else:
            resp = qmi.Message(
                SSCTL, 0, qmi.RESP, msg.txn, msg.msg_id,
                [qmi.result_tlv(qmi.ERR_INVALID_QMI_CMD)],
                from_modem=True)
        out = [qmi.encode_bare(resp)]
        if msg.msg_id in (0x21, 0x23):
            ind = qmi.Message(SSCTL, 0, qmi.IND, 0,
                              msg.msg_id, [], from_modem=True)
            out.append(qmi.encode_bare(ind))
        return out

    def _feed_qrtr(self, payload):
        if len(payload) < 32:
            self.counters["dropped"] += 1
            return [control_frame({
                "type": "drop", "chan": IPCR_UL,
                "len": len(payload), "reason": "short QRTR hdr"})]
        (ver, ptype, src_node, src_port, confirm_rx, size,
         dst_node, dst_port) = struct.unpack_from("<8I", payload)
        body = payload[32:32 + size]
        self.counters["qrtr_rx"] += 1
        print("sdx55-sim: qrtr type=%d src=%d:%d dst=%d:%d "
              "confirm=%d len=%d" % (ptype, src_node, src_port,
                                     dst_node, dst_port,
                                     confirm_rx, len(body)),
              file=sys.stderr, flush=True)
        if ptype != QRTR_DATA and len(body) >= 20:
            cmd, svc, inst, node, port = \
                struct.unpack_from("<5I", body)
            print("sdx55-sim: qrtr ctrl cmd=%d svc=%d "
                  "inst=%#x node=%d port=%d"
                  % (cmd, svc, inst, node, port),
                  file=sys.stderr, flush=True)
        if ver != 1:
            self.counters["dropped"] += 1
            return [control_frame({
                "type": "drop", "chan": IPCR_UL,
                "reason": "QRTR version %d unmodelled" % ver})]
        out = []
        if ptype == QRTR_HELLO:
            self.qrtr_ap_node = src_node
            self.qrtr_last_announce = self.virtual_ms
            # Guest HELLO dst is broadcast -1 (run201 trace:
            # src 1:ctrl dst -1:ctrl); modem node stays 3.
            if dst_node and dst_node != 0xffffffff:
                self.qrtr_node = dst_node
            out += self._qrtr_announce()
        elif ptype == QRTR_DATA:
            self.qrtr_data_seen = True
            svc = next((s for s, v, i, p in QRTR_SERVICES
                        if p == dst_port), None)
            if svc is None:
                self.counters["dropped"] += 1
                out.append(control_frame({
                    "type": "drop", "chan": IPCR_UL,
                    "reason": "QRTR DATA to unknown port %d"
                              % dst_port}))
            else:
                self.counters["qmi_rx"] += 1
                if svc == SSCTL:
                    replies = self._ssctl(body)
                else:
                    try:
                        m = qmi.decode_bare(svc, 0, body)
                        print("sdx55-sim: qmi svc=%d msg=%#x "
                              "txn=%d tlvs=%s"
                              % (svc, m.msg_id, m.txn,
                                 [(hex(t.type),
                                   t.value.hex())
                                  for t in m.tlvs]),
                              file=sys.stderr, flush=True)
                    except ValueError:
                        pass

                    try:
                        replies = self.modem.handle_bare(
                            svc, 0, body)
                    except ValueError as e:
                        replies = []
                        out.append(control_frame({
                            "type": "drop", "chan": IPCR_UL,
                            "reason": "bad QMI svc %d: %s"
                                      % (svc, e)}))
                for resp in replies:
                    self.counters["qmi_tx"] += 1
                    out.append(self._qrtr_pkt(
                        QRTR_DATA, dst_port, src_node, src_port,
                        resp))
        elif ptype == QRTR_PING:
            out.append(self._qrtr_pkt(QRTR_PING, QRTR_PORT_CTRL,
                                      src_node, src_port, body))
        elif ptype in (QRTR_NEW_SERVER, QRTR_DEL_SERVER,
                       QRTR_NEW_LOOKUP, QRTR_DEL_LOOKUP):
            # AP name service forwards its service table to
            # the modem node; record it (logged above with
            # svc/inst/node/port) instead of dropping it.
            if len(body) >= 20:
                _cmd, svc, inst, node, port = \
                    struct.unpack_from("<5I", body)
                if ptype == QRTR_NEW_SERVER:
                    self.qrtr_ap_services[(svc, inst)] = \
                        (node, port)
                elif ptype == QRTR_DEL_SERVER:
                    self.qrtr_ap_services.pop((svc, inst), None)
        elif ptype in (QRTR_BYE, QRTR_DEL_CLIENT,
                       QRTR_RESUME_TX):
            pass                    # truthful no-op, logged above
        else:
            self.counters["dropped"] += 1
            out.append(control_frame({
                "type": "drop", "chan": IPCR_UL,
                "reason": "QRTR type %d unmodelled" % ptype}))
        if confirm_rx:
            out.append(self._qrtr_pkt(
                QRTR_RESUME_TX, QRTR_PORT_CTRL, src_node,
                QRTR_PORT_CTRL,
                self._qrtr_ctrl(QRTR_RESUME_TX, node=src_node,
                                port=src_port)))
        return out

    # -- Sahara target (SBL image transfer) -------------------------
    def _feed_sahara(self, payload):
        # Payload bytes are never logged, stored or parsed.
        if self.sahara_stage == "read":
            self.sahara_bytes += len(payload)
            self.sahara_stage = "eoi"
            print("sdx55-sim: sahara data %d B discarded, EOI"
                  % len(payload), file=sys.stderr, flush=True)
            return [frame(SAHARA_DL, struct.pack(
                "<4I", SAHARA_EOI, 16, SAHARA_IMAGE, 0))]
        if len(payload) < 8:
            self.counters["dropped"] += 1
            return [control_frame({
                "type": "drop", "chan": SAHARA_UL,
                "reason": "short Sahara packet"})]
        cmd, length = struct.unpack_from("<2I", payload)
        print("sdx55-sim: sahara cmd=%d len=%d stage=%s"
              % (cmd, length, self.sahara_stage),
              file=sys.stderr, flush=True)
        if cmd == SAHARA_HELLO_RESP and \
                self.sahara_stage == "hello":
            self.sahara_stage = "read"
            return [frame(SAHARA_DL, struct.pack(
                "<5I", SAHARA_READ_DATA, 20, SAHARA_IMAGE, 0,
                SAHARA_READ_LEN))]
        if cmd == SAHARA_DONE and self.sahara_stage == "eoi":
            self.sahara_stage = "done"
            out = [frame(SAHARA_DL, struct.pack(
                "<3I", SAHARA_DONE_RESP, 12, 1))]
            self._advance("amss", self.virtual_ms)
            print("sdx55-sim: sahara done, AMSS (%d B total)"
                  % self.sahara_bytes, file=sys.stderr,
                  flush=True)
            return out + self._report()
        self.counters["dropped"] += 1
        return [control_frame({
            "type": "drop", "chan": SAHARA_UL,
            "reason": "Sahara cmd %d in stage %s"
                      % (cmd, self.sahara_stage)})]

    def _feed_efs(self, payload):
        if len(payload) < 8:
            self.counters["dropped"] += 1
            return [control_frame({
                "type": "drop", "chan": EFS_UL,
                "reason": "short Sahara packet"})]
        cmd, length = struct.unpack_from("<2I", payload)
        print("sdx55-sim: efs cmd=%d len=%d stage=%s"
              % (cmd, length, self.sahara_stage),
              file=sys.stderr, flush=True)
        if cmd == SAHARA_HELLO_RESP and \
                self.sahara_stage == "efs-hello":
            self.sahara_stage = "efs-table"
            entry = struct.pack("<3I20s20s", 0,
                                EFS_REGION_ADDR,
                                EFS_REGION_LEN,
                                b"synthetic-efs", b"efs1.bin")
            self._efs_table = entry
            return [frame(EFS_DL, struct.pack(
                "<4I", SAHARA_MEM_DEBUG, 16, EFS_TABLE_ADDR,
                len(entry)))]
        if cmd == SAHARA_MEM_READ and len(payload) >= 16:
            addr, want = struct.unpack_from("<2I", payload, 8)
            if addr == EFS_TABLE_ADDR:
                data = self._efs_table[:want]
            elif addr == EFS_REGION_ADDR:
                data = bytes(EFS_REGION_LEN)[:want]
            else:
                data = bytes(want)
            return [frame(EFS_DL, data)]
        if cmd == SAHARA_RESET:
            self.sahara_stage = "efs-done"
            print("sdx55-sim: efs sync done",
                  file=sys.stderr, flush=True)
            return [frame(EFS_DL, struct.pack(
                "<2I", SAHARA_RESET_RESP, 8))]
        self.counters["dropped"] += 1
        return [control_frame({
            "type": "drop", "chan": EFS_UL,
            "reason": "EFS Sahara cmd %d stage %s"
                      % (cmd, self.sahara_stage)})]

    # -- MHI payload --------------------------------------------------
    def feed_mhi(self, chan, payload):
        # Sahara payload head is firmware bytes: never log it.
        head = "discarded" if chan == SAHARA_UL else \
            payload[:32].hex()
        print("sdx55-sim: mhi chan=%d len=%d head=%s boot=%s "
              "link=%s mhi=%s" % (chan, len(payload), head,
                                  self.boot, self.link,
                                  self.mhi),
              file=sys.stderr, flush=True)
        if chan == SAHARA_UL:
            return self._feed_sahara(payload)
        if chan == EFS_UL:
            return self._feed_efs(payload)
        if chan not in (self.qmi_out, IPCR_UL):
            self.counters["dropped"] += 1
            return [control_frame({
                "type": "drop", "chan": chan, "len": len(payload),
                "reason": "no peer modelled for channel"})]
        if not (self.boot == "amss" and self.link == "up"
                and self.mhi == "m0" and self.modem is not None):
            self.counters["dropped"] += 1
            return [control_frame({
                "type": "drop", "chan": chan, "len": len(payload),
                "reason": "modem not ready", "boot": self.boot,
                "link": self.link, "mhi": self.mhi})]
        if chan == IPCR_UL:
            return self._feed_qrtr(payload)
        self.counters["qmi_rx"] += 1
        out = []
        for resp in self.modem.handle_frame(payload):
            self.counters["qmi_tx"] += 1
            out.append(frame(self.qmi_in, resp))
        return out

    def feed_frame(self, chan, payload):
        if chan == CONTROL_CHAN:
            try:
                obj = json.loads(payload.decode())
            except (ValueError, UnicodeDecodeError) as e:
                return [control_frame({"type": "error",
                                       "error": "bad control json",
                                       "detail": str(e)})]
            return self.feed_control(obj)
        return self.feed_mhi(chan, payload)


class Framer:
    def __init__(self):
        self.buf = b""

    def feed(self, data):
        self.buf += data
        out = []
        while len(self.buf) >= 4:
            (length,) = struct.unpack(">I", self.buf[:4])
            if not length or length > FRAME_MAX:
                raise ValueError("bad frame length %d" % length)
            if len(self.buf) < 4 + length:
                break
            payload = self.buf[4:4 + length]
            self.buf = self.buf[4 + length:]
            out.append((payload[0], payload[1:]))
        return out


def serve(sim, read, write):
    framer = Framer()
    write(control_frame(sim.state()))
    while True:
        data = read(65536)
        if not data:
            return 0
        for chan, payload in framer.feed(data):
            for out in sim.feed_frame(chan, payload):
                write(out)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--socket", help="QEMU modem chardev socket")
    ap.add_argument("--stdio", action="store_true",
                    help="frames on stdin/stdout")
    ap.add_argument("--qmi-out", type=int, required=True,
                    help="MHI outbound QMI channel id (host->modem)")
    ap.add_argument("--qmi-in", type=int,
                    help="MHI inbound QMI channel id (default out^1)")
    ap.add_argument("--pbl-ms", type=int, default=50)
    ap.add_argument("--sbl-ms", type=int, default=200)
    ap.add_argument("--fw-ms", type=int, default=100)
    ap.add_argument("--wake-reedge-ms", type=int, default=1000,
                    help="WAKE# re-edge period while link down "
                         "(0 = latched, run143 behaviour)")
    ap.add_argument("--boot-to-amss", action="store_true",
                    help="preloaded firmware: sbl -> amss without "
                         "BHI (labelled in state reports)")
    ap.add_argument("--inject-incoming",
                    help="inject incoming call from NUMBER")
    args = ap.parse_args()
    sim = Sdx55(args.qmi_out, args.qmi_in, args.pbl_ms, args.sbl_ms,
                args.fw_ms, args.boot_to_amss, args.inject_incoming,
                args.wake_reedge_ms)
    if args.stdio:
        return serve(sim, lambda n: os.read(0, n),
                     lambda b: os.write(1, b))
    if not args.socket:
        ap.error("--socket or --stdio required")
    # Modem may start before QEMU creates the socket; retry
    # with linear backoff, never block on operator input.
    deadline = time.time() + 1900.0
    delay = 0.5
    while True:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            sock.connect(args.socket)
            break
        except (FileNotFoundError, ConnectionRefusedError):
            sock.close()
            if time.time() > deadline:
                raise
            time.sleep(delay)
            delay = min(delay + 0.5, 30.0)
    try:
        return serve(sim, sock.recv, sock.sendall)
    finally:
        sock.close()


if __name__ == "__main__":
    sys.exit(main())
