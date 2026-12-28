# r8q sensors, keys, USB both ways (Augustus, 2026-12-20)

Requirement: drive whole sensors, send hardware keys,
connect USB devices to guest, and export guest as USB
device via USB-IP/libusb/unix socket so Odin and Samsung
DeX work. Design: droidius docs/28 extension. This file
is the qemu-r8q side; docs only, boot track untouched.

## Current state

- DWC3 usb0 0x0a600000: device-mode core behind quirk
  `dwc3-gadget-core` (stage 98); virtual USB host peer
  behind quirk `dwc3-virtual-host` (implies the core, in
  no preset): connect/reset/setup GEVNT events, EP0
  control + bulk IN/OUT over TRB DMA, chardev bridge
  protocol below. usb1 0x0a800000: stub (stock-disabled).
- Sensors/keys: static models; fabric daemon landed in
  droidius (`provider/internal/fabric`, `cmd/fabricd`):
  CBOR unix socket, inject.sensor/inject.key/query/drain.
- Display/touch: VNC leg planned; fabric keys are the
  physical-button leg (power/volume chord = Odin entry).

## Landing order (each proof-gated, docs/27 exactness)

1. Fabric consumers: sensor-hub + TLMM/PMIC key GPIOs
   poll fabricd socket (machine props `-global
   r8q.fabric-socket=…`); absent socket = today's static
   behaviour, labelled. Proof: injected accel + power
   long-press visible to stock kernel.
2. DWC3 gadget core + virtual host (usb0): landed,
   qtest `/r8q/dwc3-virtual-host` scripted peer does
   attach/reset, EP0 descriptor + SET_ADDRESS shapes,
   bulk OUT/IN, NAK/held/stall, detach. Proof owed on
   host: scripted peer enumerates stock adb/mtp gadget.
3. Bridge daemon: protocol below to USB-IP (vhci) or
   raw-gadget export. Proof: `adb shell`, Heimdall PIT
   read (Odin mode gadget).
4. Odin flash into snapshot LUNs only. Proof: flash +
   reboot into flashed image.
5. DWC3 host mode (usb1) on QEMU USB host stack:
   usb-host/storage/net/hid passthrough into guest.
6. DeX dock sidecar: DP-alt-mode display export, dock
   HID/audio gadget functions, attach/detach event.
7. libusb/raw-gadget bridge for a physical cable via
   Pi/Orange Pi UDC.

Role per DWC3 instance is a machine property, default
usb0=gadget (stock), usb1=host. Gadget VID/PID/serial
come from guest configfs, never invented by bridge.

## Virtual-host bridge protocol

Enable: `-machine r8q,quirks=.../dwc3-virtual-host`
(compose onto the boot preset) plus a chardev peer:

    -chardev socket,id=usb0,path=/tmp/r8q-usb0.sock,server=on,wait=off
    -global sm8250-dwc3.chardev=usb0

No chardev or no ATTACH = truthful no-cable core.
Frames: 16-byte little-endian header + payload:
magic `R8VH`, version u8=1, op u8, ep u8 (USB endpoint
address), flags u8, payload length u32 (<= 65536),
sequence u32 (echoed in replies).

Bridge to QEMU: ATTACH=1 (flags = DSTS speed code
0 SS, 1 HS, 2 FS; HS recommended), DETACH=2, RESET=3,
SETUP=4 (8-byte payload), DATA_OUT=5 (OUT ep, payload,
zero length = status/ZLP), DATA_IN_REQ=6 (IN ep,
payload u32 wanted, zero = status stage).
QEMU to bridge: REPLY=0x81 (flags = status, payload =
IN data), EVENT=0x82 (flags 1 pullup-on, 2 pullup-off;
sent on connect with current state and on transitions).
Status: 0 OK, 1 NAK (no TRB; retry), 2 STALL,
3 NOT_ATTACHED (no cable/pullup down), 4 OVERFLOW,
5 BAD, 6 QUEUED (OUT held until guest queues a TRB).

Bridge rules: ATTACH after PULLUP_ON (or before; events
announce when both hold); drive enumeration as a USB
host (setup, data, status stages; SET_ADDRESS is the
guest driver's DCFG write, bridge just does the status
stage); poll IN endpoints, retry on NAK; keep DATA_OUT
packets <= 16 KiB (held-buffer bound); on reconnect,
if pullup is on, RESET to re-enumerate. Guest-visible
semantics: USBRESET+CONNDONE on attach, DISCONNECT on
detach/peer close, XferComplete/XferNotReady endpoint
events, TRB HWO/remaining-size writeback, SETSTALL
honoured, setup clears EP0 stall. Labelled
simplifications: one host packet completes the TRB(s)
it touches, OUT before TRB is held (NAK-retry
equivalent), speed is bridge-chosen, no SOF/link-state
timing, no isochronous. Vmstate: subsection only under
the quirk; chardev/partial frame not migrated.

## USB/IP frontend

`usbip-peer.py` exports the gadget over USB/IP (TCP 3240,
busid `1-1`) so a vhci-hcd host sees a real USB device and
binds MTP/CDC-ACM/vendor drivers normally. It enumerates
the guest itself first (devlist/import descriptors are the
guest's own); vhci never transmits SET_ADDRESS, so the
guest keeps that address/config and the importing host
re-reads descriptors and re-issues SET_CONFIGURATION over
forwarded control transfers. NAK is host polling with the
bridge lock released between attempts; STALL is -EPIPE,
pullup loss -ENODEV, unlink -ECONNRESET with no RET_SUBMIT,
iso -EOPNOTSUPP (no iso in bridge or guest config).
Client disconnect cable-cycles and re-enumerates the gadget.

    # where the bridge socket lives (container or host
    # via the /work mount):
    usbip-peer.py --socket /work/usb0.sock
    # importing host (EliteDesk host kernel has
    # CONFIG_USBIP_VHCI_HCD=m; container has no modules):
    sudo modprobe vhci-hcd
    sudo pacman -S usbip usbutils   # if tools absent
    usbip list -r <server-host>
    sudo usbip attach -r <server-host> -b 1-1
    lsusb   # 04e8:6860 SAMSUNG_Android

adb appears only with an adb-bearing guest config
(mtp,conn_gadget has none); MTP/ACM/vendor work today.
Next proof: live attach + lsusb + MTP/ACM driver bind on
the EliteDesk host, then `adb shell` once the guest
config carries adb, Heimdall PIT read in Odin mode.

## Guest USB daemon (unattended)

`guest-usb-daemon.py` watches the bridge socket, attaches
the cable, enumerates on pullup, serves USB/IP as above,
and hands adb to the container over a local TCP endpoint
speaking the adb daemon protocol — no per-boot host sudo:

    # container (or guest-usb-daemon.service user unit):
    guest-usb-daemon.py --socket /work/usb0.sock
    # then, once status says adb-ready:
    adb connect 127.0.0.1:5555
    adb shell

States in `--status-file` JSON (atomic, updated each
poll): `down` no bridge socket/QEMU, `booting` cable
attached no pullup, `up` pullup enumerating, `enumerated`
USB/IP serving with adb absent/unusable (reason field),
`adb-ready` guest CNXN complete. Pullup loss, guest
reboot, bridge death, and USB/IP client disconnect all
cable-cycle and re-enumerate with backoff. While a USB/IP
client has the device imported the host owns the gadget
and the container adb endpoint refuses new sessions
(clean EOF, logged) rather than two hosts driving one
gadget; it resumes after release + re-enumeration. Guest
AUTH (`ro.adb.secure`) reports adb state `auth-required`:
the daemon holds no signing key and never fakes a
session; `ro.adb.secure=0` in an adb-bearing config (or a
future pre-authorized key) reaches `adb-ready` alone.
Before enumeration, USB/IP devlist is truthfully empty
and import refused; the adb endpoint refuses likewise.

Parameters: `--socket` bridge unix socket;
`--usbip-listen` default `0.0.0.0:3240`, `--busid` `1-1`;
`--adb-listen` default `127.0.0.1:5555` (localhost only:
adb is unauthenticated shell, never expose it);
`--status-file`, `--lock-file` (single instance, flock;
second instance exits 1); `--poll-s` state interval;
`--backoff-min/--backoff-max` reconnect backoff seconds,
doubling; `--adb-timeout` guest CNXN wait. Metrics in
status JSON: guest VID/PID/product/serial/interfaces,
usbip ready/imported, adb state/reason/endpoints/
sessions, counters (enumerations, cable_cycles,
reconnects, usbip_imports), last_error, state since.
Reading them: enumerations should track guest boots;
cable_cycles above boots means pullup flapping or USB/IP
churn; reconnects above boots means bridge/QEMU restarts.

Host attach unit `guest-usb-host-attach.service` is
Augustus-installed (sudo, vhci-hcd already modprobed);
exact commands are in the unit file header. Container
unit `guest-usb-daemon.service` is Julius-owned. Tests:
`test_guest_usb_daemon.py` synthetic guest (state
machine, adb shell proxy id remapping, AUTH truthful,
pullup-loss cycle, USB/IP import pausing container adb).
