# r8q sensors, keys, USB both ways (Augustus, 2026-12-20)

Requirement: drive whole sensors, send hardware keys,
connect USB devices to guest, and export guest as USB
device via USB-IP/libusb/unix socket so Odin and Samsung
DeX work. Design: droidius docs/28 extension. This file
is the qemu-r8q side; docs only, boot track untouched.

## Current state

- DWC3 usb0 0x0a600000, usb1 0x0a800000: ACK stubs only.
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
2. DWC3 gadget core (usb0): endpoint model + configfs
   function observation; unix-socket bridge protocol.
   Proof: scripted peer enumerates adb/mtp.
3. USB-IP bridge export. Proof: Heimdall PIT read.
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
