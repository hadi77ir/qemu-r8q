#!/usr/bin/env python3
"""Synthetic QMI modem backend (W1.5): DMS/UIM/NAS/VOICE, synthetic SIM.

Pure-python QMUX codec + stateful modem. No real subscriber: test PLMN
001-01, synthetic ICCID/IMSI/IMEI/MSISDN, labelled in every identity
string the protocol lets us label. Unsupported messages/services get a
truthful QMI error result TLV, never fake success.

Wire format (QMUX, USB/MHI-style transport):
  QMUX header 6 B: IF type 0x01, length u16le (= total-1, excludes IF
  byte), ctrl flag (0x00 host->modem, 0x80 modem->host), service u8,
  client u8. Then service header: flags u8 (request 0, response 2,
  indication 4), transaction u16le, message id u16le, TLV length
  u16le. CTL service (0) instead: flags u8 (request 0, response 1,
  indication 2), transaction u8, message id u16le, TLV length u16le.
  TLV: type u8, length u16le, value. Result TLV 0x02 in responses:
  result u16le (0 success, 1 failure), error u16le.

QRTR/IPCR note: on QRTR (AF_QIPCRTR, IPC router) there is no QMUX
header and no CTL client-id allocation; endpoints are node/port,
services are found via the QRTR name service by (service, instance),
and the payload is exactly the service header + TLVs above. Use
encode_bare()/decode_bare()/Modem.handle_bare() for that framing;
handle_frame() is the QMUX framing a MHI/QMUX bridge would carry.

Message ids: CTL get-version 0x21/get-client 0x22/release 0x23/sync
0x27, DMS get-ids 0x25, NAS signal-strength 0x20/serving-system
0x24/home-network 0x25/signal-info 0x4f, UIM read-transparent 0x20/
get-card-status 0x2f, VOICE dial 0x20/all-call-status-ind 0x2e are
sourced (libqmi/qmicli docs, Wireshark QMI dissector, vendor IDL
summaries). DMS operating-mode 0x2d/0x2e, DMS manufacturer..msisdn
0x21..0x24, DMS UIM iccid 0x3c/imsi 0x43, NAS set-event-report 0x02,
UIM event-registration 0x01/card-status-ind 0x32, VOICE end 0x21/
answer 0x22/get-call-info 0x23/get-all-call-info 0x24/indication-
registration 0x03 and get-supported-messages 0x1e (all services)
follow the same libqmi numbering but were not independently
re-verified here; treat as unverified until checked against libqmi
JSON or a stock trace. TLV layouts likewise follow libqmi.

CLI: stdin/stdout length-prefixed frames for parent MHI-bridge
wiring: u32be length + one QMUX frame, each direction; responses and
indications are emitted as separate frames, flushed. Malformed input
frames produce no response (stderr note only). --selftest runs an
in-process scenario. --inject-incoming NUMBER injects one incoming
call after the first VOICE client allocation.
"""
import argparse, struct, sys
from dataclasses import dataclass, field

CTL, WDS, DMS, NAS, VOICE, UIM = 0, 1, 2, 3, 9, 11
SERVICES = {CTL: "CTL", WDS: "WDS", DMS: "DMS", NAS: "NAS",
            VOICE: "VOICE", UIM: "UIM"}
SUPPORTED = (DMS, NAS, VOICE, UIM)
REQ, RESP, IND = 0, 2, 4            # service-header flags
CTL_REQ, CTL_RESP, CTL_IND = 0, 1, 2

# QMI protocol errors (result TLV)
ERR_NONE, ERR_MALFORMED, ERR_INVALID_CLIENT = 0x00, 0x01, 0x07
ERR_NO_NETWORK, ERR_CALL_FAILED, ERR_OUT_OF_CALL = 0x0D, 0x0E, 0x0F
ERR_MISSING_ARG, ERR_DEVICE_IN_USE = 0x11, 0x17
ERR_OP_DEVICE_UNSUPPORTED, ERR_INVALID_SERVICE = 0x19, 0x1F
ERR_INVALID_ARG, ERR_DEVICE_NOT_READY = 0x30, 0x34
ERR_INVALID_OPERATION, ERR_INVALID_QMI_CMD = 0x46, 0x47

# Synthetic identity: test PLMN 001-01, no real subscriber.
MCC, MNC, PLMN_NAME = 1, 1, "SYNTHETIC-TEST"
ICCID = "8900010100000000001"       # 89 + 00101 + serial, synthetic
IMSI = "001010000000001"
IMEI = "000000000000000"
MSISDN = "+10000000001"
MANUFACTURER, MODEL, REVISION = "r8q-qmi-sim", "SYNTHETIC-SIM", "0.1"
USIM_AID = bytes.fromhex("a0000000871002ffffffffffffffffff")

# Voice call states (libqmi QmiVoiceCallState)
CALL_ORIGINATION, CALL_INCOMING, CALL_CONVERSATION = 1, 2, 3
CALL_ALERTING, CALL_END = 5, 9
MODE_ONLINE, MODE_LOW_POWER, MODE_OFFLINE = 0, 1, 3


@dataclass
class TLV:
    type: int
    value: bytes = b""
    def encode(self):
        return struct.pack("<BH", self.type, len(self.value)) + self.value

def tlv_u8(t, v): return TLV(t, struct.pack("<B", v))
def tlv_u16(t, v): return TLV(t, struct.pack("<H", v))
def tlv_u32(t, v): return TLV(t, struct.pack("<I", v))
def tlv_str(t, s): return TLV(t, s.encode())
def result_tlv(error=ERR_NONE):
    return TLV(0x02, struct.pack("<HH", 0 if error == 0 else 1, error))

def decode_tlvs(data):
    out, off = [], 0
    while off < len(data):
        if off + 3 > len(data):
            raise ValueError("truncated TLV header")
        t, ln = struct.unpack_from("<BH", data, off)
        off += 3
        if off + ln > len(data):
            raise ValueError("truncated TLV value")
        out.append(TLV(t, data[off:off + ln])); off += ln
    return out

def get_tlv(tlvs, t):
    for x in tlvs:
        if x.type == t:
            return x
    return None

def result_error(tlvs):
    """Error code from a response's result TLV, or None if absent."""
    r = get_tlv(tlvs, 0x02)
    if r is None or len(r.value) < 4:
        return None
    return struct.unpack_from("<HH", r.value)[1]


@dataclass
class Message:
    service: int
    client: int = 0
    flags: int = REQ
    txn: int = 0
    msg_id: int = 0
    tlvs: list = field(default_factory=list)
    from_modem: bool = False
    @property
    def is_response(self):
        return self.flags == (CTL_RESP if self.service == CTL else RESP)
    @property
    def is_indication(self):
        return self.flags == (CTL_IND if self.service == CTL else IND)

def _service_bytes(msg):
    body = b"".join(t.encode() for t in msg.tlvs)
    if msg.service == CTL:
        hdr = struct.pack("<BBHH", msg.flags, msg.txn & 0xFF,
                          msg.msg_id, len(body))
    else:
        hdr = struct.pack("<BHHH", msg.flags, msg.txn & 0xFFFF,
                          msg.msg_id, len(body))
    return hdr + body

def encode_bare(msg):
    """QRTR payload: service header + TLVs, no QMUX header."""
    return _service_bytes(msg)

def encode_message(msg):
    """Full QMUX frame."""
    payload = _service_bytes(msg)
    ctrl = 0x80 if msg.from_modem else 0x00
    return struct.pack("<BHBBB", 0x01, len(payload) + 5, ctrl,
                       msg.service, msg.client) + payload

def decode_bare(service, client, data, from_modem=False):
    if service == CTL:
        if len(data) < 6:
            raise ValueError("short CTL header")
        flags, txn, msg_id, ln = struct.unpack_from("<BBHH", data)
        hdr = 6
    else:
        if len(data) < 7:
            raise ValueError("short service header")
        flags, txn, msg_id, ln = struct.unpack_from("<BHHH", data)
        hdr = 7
    if hdr + ln != len(data):
        raise ValueError(f"TLV length {ln} != payload {len(data) - hdr}")
    return Message(service, client, flags, txn, msg_id,
                   decode_tlvs(data[hdr:]), from_modem)

def decode_message(frame):
    """Parse one QMUX frame; ValueError on any inconsistency."""
    if len(frame) < 6:
        raise ValueError("short QMUX header")
    if_type, ln, ctrl, service, client = struct.unpack_from("<BHBBB", frame)
    if if_type != 0x01:
        raise ValueError(f"QMUX IF type {if_type:#x} != 1")
    if ln != len(frame) - 1:
        raise ValueError(f"QMUX length {ln} != frame-1 {len(frame) - 1}")
    return decode_bare(service, client, frame[6:], ctrl == 0x80)


def bcd_swapped(digits):
    """SIM BCD: low nibble first digit, 0xF pad (EF_ICCID form)."""
    d = digits + ("F" if len(digits) % 2 else "")
    return bytes(int(d[i + 1], 16) << 4 | int(d[i], 16)
                 for i in range(0, len(d), 2))

def ef_imsi(imsi=IMSI):
    body = bytes([int(imsi[0]) << 4 | (0x9 if len(imsi) % 2 else 0x1)])
    return bytes([len(body) + len(bcd_swapped(imsi[1:]))]) + \
        body + bcd_swapped(imsi[1:])

SIM_FILES = {0x2FE2: bcd_swapped(ICCID), 0x6F07: ef_imsi()}


@dataclass
class Call:
    call_id: int
    state: int
    direction: int          # 0 MO, 1 MT
    number: str
    call_type: int = 0      # voice


class Modem:
    """Stateful synthetic modem. handle_frame/handle_bare return a
    list of encoded frames (response first, then indications)."""
    def __init__(self, inject_incoming=None):
        self.clients = {s: set() for s in SUPPORTED}
        self.next_client = {s: 1 for s in SUPPORTED}
        self.ind_txn = {s: 0 for s in SUPPORTED}
        self.operating_mode = MODE_ONLINE
        self.calls = {}
        self.next_call_id = 1
        self.inject_incoming = inject_incoming
        self._injected = False

    # -- framing entry points
    def handle_frame(self, frame):
        msg = decode_message(frame)
        return [encode_message(m) for m in self.handle(msg)]

    def handle_bare(self, service, client, data):
        msg = decode_bare(service, client, data)
        return [encode_bare(m) for m in self.handle(msg, bare=True)]

    def handle(self, msg, bare=False):
        if msg.service == CTL:
            return self._ctl(msg)
        if msg.service not in SUPPORTED:
            return [self._error(msg, ERR_INVALID_SERVICE)]
        # QRTR has no client allocation; QMUX clients must allocate.
        if not bare and msg.client not in self.clients[msg.service]:
            return [self._error(msg, ERR_INVALID_CLIENT)]
        handler = {DMS: self._dms, NAS: self._nas,
                   UIM: self._uim, VOICE: self._voice}[msg.service]
        try:
            return handler(msg)
        except (ValueError, struct.error, IndexError):
            return [self._error(msg, ERR_MALFORMED)]

    # -- helpers
    def _resp(self, msg, tlvs=(), error=ERR_NONE):
        flags = CTL_RESP if msg.service == CTL else RESP
        return Message(msg.service, msg.client, flags, msg.txn,
                       msg.msg_id, [result_tlv(error), *tlvs],
                       from_modem=True)

    def _error(self, msg, error):
        return self._resp(msg, error=error)

    def _ind(self, service, msg_id, tlvs):
        """Indication to every allocated client of the service
        (client 1 placeholder when none, e.g. bare/QRTR use)."""
        self.ind_txn[service] = (self.ind_txn[service] + 1) & 0xFFFF
        clients = sorted(self.clients[service]) or [1]
        return [Message(service, c, IND, self.ind_txn[service],
                        msg_id, list(tlvs), from_modem=True)
                for c in clients]

    def _supported(self, msg, ids):
        body = struct.pack("<H", len(ids)) + \
            b"".join(struct.pack("<H", i) for i in ids)
        return [self._resp(msg, [TLV(0x10, body)])]

    @property
    def registered(self):
        return self.operating_mode == MODE_ONLINE

    # -- CTL
    def _ctl(self, msg):
        if msg.msg_id == 0x0021:                    # get version info
            vers = [(s, 1, 0) for s in SUPPORTED]
            body = bytes([len(vers)]) + b"".join(
                struct.pack("<BHH", s, maj, mnr) for s, maj, mnr in vers)
            return [self._resp(msg, [TLV(0x01, body)])]
        if msg.msg_id == 0x0022:                    # get client id
            t = get_tlv(msg.tlvs, 0x01)
            if t is None or len(t.value) < 1:
                return [self._error(msg, ERR_MISSING_ARG)]
            svc = t.value[0]
            if svc not in SUPPORTED:
                return [self._error(msg, ERR_INVALID_SERVICE)]
            cid = self.next_client[svc]
            self.next_client[svc] = cid % 0xFF + 1
            self.clients[svc].add(cid)
            out = [self._resp(msg, [TLV(0x01, bytes([svc, cid]))])]
            if svc == VOICE and self.inject_incoming and not self._injected:
                self._injected = True
                out += self.inject_incoming_call(self.inject_incoming)
            return out
        if msg.msg_id == 0x0023:                    # release client id
            t = get_tlv(msg.tlvs, 0x01)
            if t is None or len(t.value) < 2:
                return [self._error(msg, ERR_MISSING_ARG)]
            svc, cid = t.value[0], t.value[1]
            if svc not in SUPPORTED or cid not in self.clients[svc]:
                return [self._error(msg, ERR_INVALID_CLIENT)]
            self.clients[svc].discard(cid)
            return [self._resp(msg, [TLV(0x01, bytes([svc, cid]))])]
        if msg.msg_id == 0x0027:                    # sync
            return [self._resp(msg)]
        return [self._error(msg, ERR_INVALID_QMI_CMD)]

    # -- DMS
    def _dms(self, msg):
        m = msg.msg_id
        if m == 0x001E:
            return self._supported(msg, [0x1E, 0x21, 0x22, 0x23, 0x24,
                                         0x25, 0x2D, 0x2E, 0x3C, 0x43])
        if m == 0x0021:
            return [self._resp(msg, [tlv_str(0x01, MANUFACTURER)])]
        if m == 0x0022:
            return [self._resp(msg, [tlv_str(0x01, MODEL)])]
        if m == 0x0023:
            return [self._resp(msg, [tlv_str(0x01, REVISION)])]
        if m == 0x0024:
            return [self._resp(msg, [tlv_str(0x01, MSISDN)])]
        if m == 0x0025:                             # get ids
            return [self._resp(msg, [tlv_str(0x11, IMEI)])]
        if m == 0x002D:                             # get operating mode
            return [self._resp(msg, [tlv_u8(0x01, self.operating_mode)])]
        if m == 0x002E:                             # set operating mode
            t = get_tlv(msg.tlvs, 0x01)
            if t is None or len(t.value) < 1:
                return [self._error(msg, ERR_MISSING_ARG)]
            if t.value[0] not in (MODE_ONLINE, MODE_LOW_POWER, MODE_OFFLINE):
                return [self._error(msg, ERR_INVALID_ARG)]
            self.operating_mode = t.value[0]
            out = [self._resp(msg)]
            out += self._ind(NAS, 0x0024, self._serving_tlvs())
            return out
        if m == 0x003C:                             # UIM get ICCID
            return [self._resp(msg, [tlv_str(0x01, ICCID)])]
        if m == 0x0043:                             # UIM get IMSI
            return [self._resp(msg, [tlv_str(0x01, IMSI)])]
        return [self._error(msg, ERR_INVALID_QMI_CMD)]

    # -- NAS
    def _plmn(self):
        name = PLMN_NAME.encode()
        return struct.pack("<HHB", MCC, MNC, len(name)) + name

    def _serving_tlvs(self):
        reg = 1 if self.registered else 0
        attach = 1 if self.registered else 2        # attached/detached
        serving = bytes([reg, attach, attach, 2, 1, 8])  # 3GPP, LTE
        return [TLV(0x01, serving),
                tlv_u8(0x10, 1),                    # roaming off = home
                TLV(0x11, bytes([1, 8])),           # data capability LTE
                TLV(0x12, self._plmn()),
                TLV(0x13, bytes([1, 8, 1]))]        # roaming list LTE/off

    def _nas(self, msg):
        m = msg.msg_id
        if m == 0x001E:
            return self._supported(msg, [0x02, 0x1E, 0x20, 0x24, 0x25, 0x4F])
        if m == 0x0002:                             # set event report
            return [self._resp(msg)] + \
                self._ind(NAS, 0x0024, self._serving_tlvs())
        if m == 0x0020:                             # signal strength
            if not self.registered:
                return [self._error(msg, ERR_NO_NETWORK)]
            return [self._resp(msg, [
                TLV(0x01, struct.pack("<bB", -75, 8)),
                TLV(0x10, bytes([1]) + struct.pack("<bB", -75, 8)),
                TLV(0x17, bytes([1]) + struct.pack("<hB", -95, 8))])]
        if m == 0x0024:                             # serving system
            return [self._resp(msg, self._serving_tlvs())]
        if m == 0x0025:                             # home network
            return [self._resp(msg, [TLV(0x01, self._plmn())])]
        if m == 0x004F:                             # signal info (LTE)
            if not self.registered:
                return [self._error(msg, ERR_NO_NETWORK)]
            lte = struct.pack("<bbhh", -75, -10, -95, 120)
            return [self._resp(msg, [TLV(0x14, lte)])]
        return [self._error(msg, ERR_INVALID_QMI_CMD)]

    # -- UIM
    def _card_status_tlv(self):
        app = bytes([2, 7, 0, 0, 0, 0, len(USIM_AID)]) + USIM_AID + \
            bytes([0, 1, 3, 10, 1, 3, 10])  # USIM ready, PINs disabled
        card = bytes([1, 1, 3, 10, 1]) + app        # present, 1 app
        body = struct.pack("<HHHHB", 0, 0xFFFF, 0xFFFF, 0xFFFF, 1) + card
        return TLV(0x10, body)

    def _uim(self, msg):
        m = msg.msg_id
        if m == 0x001E:
            return self._supported(msg, [0x01, 0x1E, 0x20, 0x2F])
        if m == 0x0001:                             # event registration
            return [self._resp(msg)] + \
                self._ind(UIM, 0x0032, [self._card_status_tlv()])
        if m == 0x002F:                             # get card status
            return [self._resp(msg, [self._card_status_tlv()])]
        if m == 0x0020:                             # read transparent
            f = get_tlv(msg.tlvs, 0x02)
            if f is None or len(f.value) < 2:
                return [self._error(msg, ERR_MISSING_ARG)]
            file_id = struct.unpack_from("<H", f.value)[0]
            content = SIM_FILES.get(file_id)
            if content is None:
                return [self._error(msg, ERR_OP_DEVICE_UNSUPPORTED)]
            off = ln = None
            o = get_tlv(msg.tlvs, 0x03)
            if o is not None and len(o.value) >= 4:
                off, ln = struct.unpack_from("<HH", o.value)
                content = content[off:off + ln] if ln else content[off:]
            read = struct.pack("<H", len(content)) + content
            return [self._resp(msg, [TLV(0x10, bytes([0x90, 0x00])),
                                     TLV(0x11, read)])]
        return [self._error(msg, ERR_INVALID_QMI_CMD)]

    # -- VOICE
    def _call_tlvs(self, calls):
        info = bytes([len(calls)]) + b"".join(bytes(
            [c.call_id, c.state, c.call_type, c.direction, 3, 0, 0])
            for c in calls)                          # mode 3 = LTE
        def numbers(t):
            body = bytes([len(calls)])
            for c in calls:
                n = c.number.encode()
                body += bytes([c.call_id, 0, len(n)]) + n
            return TLV(t, body)
        return [TLV(0x10, info), numbers(0x11), numbers(0x19)]

    def _call_ind(self, call):
        return self._ind(VOICE, 0x002E, self._call_tlvs([call]))

    def inject_incoming_call(self, number):
        """MT call -> incoming indication. Returns Message list;
        empty list if a call already exists (truthful busy)."""
        if self.calls or not self.registered:
            return []
        call = Call(self.next_call_id, CALL_INCOMING, 1, number)
        self.next_call_id = self.next_call_id % 0xFF + 1
        self.calls[call.call_id] = call
        return self._call_ind(call)

    def _voice(self, msg):
        m = msg.msg_id
        if m == 0x001E:
            return self._supported(msg, [0x03, 0x1E, 0x20, 0x21, 0x22,
                                         0x23, 0x24])
        if m == 0x0003:                             # indication reg.
            return [self._resp(msg)]
        if m == 0x0020:                             # dial call
            t = get_tlv(msg.tlvs, 0x01)
            if t is None or not t.value:
                return [self._error(msg, ERR_MISSING_ARG)]
            raw = t.value[1:] if t.value[0] == len(t.value) - 1 else t.value
            number = raw.decode("ascii", "replace").strip()
            if not number:
                return [self._error(msg, ERR_INVALID_ARG)]
            if not self.registered:
                return [self._error(msg, ERR_DEVICE_NOT_READY)]
            if self.calls:
                return [self._error(msg, ERR_DEVICE_IN_USE)]
            ct = get_tlv(msg.tlvs, 0x10)
            call = Call(self.next_call_id, CALL_ORIGINATION, 0, number,
                        ct.value[0] if ct and ct.value else 0)
            self.next_call_id = self.next_call_id % 0xFF + 1
            self.calls[call.call_id] = call
            out = [self._resp(msg, [tlv_u8(0x10, call.call_id)])]
            for state in (CALL_ORIGINATION, CALL_ALERTING,
                          CALL_CONVERSATION):
                call.state = state
                out += self._call_ind(call)
            return out
        if m in (0x0021, 0x0022):                   # end / answer call
            t = get_tlv(msg.tlvs, 0x01)
            if t is None or len(t.value) < 1:
                return [self._error(msg, ERR_MISSING_ARG)]
            call = self.calls.get(t.value[0])
            if call is None:
                return [self._error(msg, ERR_OUT_OF_CALL)]
            if m == 0x0022 and call.state != CALL_INCOMING:
                return [self._error(msg, ERR_INVALID_OPERATION)]
            out = [self._resp(msg)]
            call.state = CALL_END if m == 0x0021 else CALL_CONVERSATION
            out += self._call_ind(call)
            if m == 0x0021:
                del self.calls[call.call_id]
            return out
        if m == 0x0023:                             # get call info
            t = get_tlv(msg.tlvs, 0x01)
            if t is None or len(t.value) < 1:
                return [self._error(msg, ERR_MISSING_ARG)]
            call = self.calls.get(t.value[0])
            if call is None:
                return [self._error(msg, ERR_OUT_OF_CALL)]
            info = bytes([call.call_id, call.state, call.call_type,
                          call.direction, 3, 0, 0])
            n = call.number.encode()
            return [self._resp(msg, [TLV(0x10, info),
                                     TLV(0x11, bytes([0, len(n)]) + n)])]
        if m == 0x0024:                             # get all call info
            return [self._resp(msg, self._call_tlvs(
                list(self.calls.values())))]
        return [self._error(msg, ERR_INVALID_QMI_CMD)]


def _req(modem, service, client, msg_id, tlvs=(), txn=1):
    frame = encode_message(Message(service, client, REQ, txn, msg_id,
                                   list(tlvs)))
    return [decode_message(f) for f in modem.handle_frame(frame)]

def _alloc(modem, service):
    out = _req(modem, CTL, 0, 0x0022, [tlv_u8(0x01, service)])
    assert result_error(out[0].tlvs) == 0, out
    return get_tlv(out[0].tlvs, 0x01).value[1]

def selftest():
    modem = Modem()
    c = {s: _alloc(modem, s) for s in SUPPORTED}
    ids = _req(modem, DMS, c[DMS], 0x0025)[0]
    assert get_tlv(ids.tlvs, 0x11).value.decode() == IMEI
    card = _req(modem, UIM, c[UIM], 0x002F)[0]
    assert result_error(card.tlvs) == 0
    read = _req(modem, UIM, c[UIM], 0x0020,
                [TLV(0x02, struct.pack("<HBH", 0x2FE2, 1, 0x3F00))])[0]
    assert get_tlv(read.tlvs, 0x11).value[2:] == bcd_swapped(ICCID)
    serving = _req(modem, NAS, c[NAS], 0x0024)[0]
    assert get_tlv(serving.tlvs, 0x01).value[0] == 1     # registered
    dial = _req(modem, VOICE, c[VOICE], 0x0020,
                [TLV(0x01, b"+10000000002")])
    states = [get_tlv(m.tlvs, 0x10).value[2] for m in dial[1:]]
    assert states == [CALL_ORIGINATION, CALL_ALERTING, CALL_CONVERSATION], states
    call_id = get_tlv(dial[0].tlvs, 0x10).value[0]
    end = _req(modem, VOICE, c[VOICE], 0x0021, [tlv_u8(0x01, call_id)])
    assert get_tlv(end[1].tlvs, 0x10).value[2] == CALL_END
    bad = _req(modem, DMS, c[DMS], 0x7FFF)[0]
    assert result_error(bad.tlvs) == ERR_INVALID_QMI_CMD
    print("qmi-sim selftest PASS: CTL/DMS/UIM/NAS/VOICE, "
          f"synthetic SIM ICCID={ICCID} IMSI={IMSI} PLMN=001-01")
    return 0


def serve(modem, fin, fout):
    while True:
        hdr = fin.read(4)
        if len(hdr) < 4:
            return 0
        (ln,) = struct.unpack(">I", hdr)
        frame = fin.read(ln)
        if len(frame) < ln:
            return 0
        try:
            out = modem.handle_frame(frame)
        except ValueError as e:
            print(f"qmi-sim: malformed frame dropped: {e}",
                  file=sys.stderr)
            continue
        for f in out:
            fout.write(struct.pack(">I", len(f)) + f)
        fout.flush()

def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--inject-incoming", metavar="NUMBER",
                    help="inject one incoming call after VOICE alloc")
    a = ap.parse_args(argv)
    if a.selftest:
        return selftest()
    return serve(Modem(inject_incoming=a.inject_incoming),
                 sys.stdin.buffer, sys.stdout.buffer)

if __name__ == "__main__":
    sys.exit(main())
