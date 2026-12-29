# Adb surfaces outside vbmeta coverage

Context: edited `product/build.prop` (`persist.sys.usb.config=mtp,conn_gadget,adb`, stage 205) is refused locked/green (run241), and RPMB path 3 accept-any-mac is necessary not sufficient (run253, stage 213). This file records every other surface that could put `adb` into the guest USB config without touching ABL/TZ, labelled verified or hypothesis, with the smallest next arm for each. No guessed values; nothing here is implemented yet.

## What vbmeta covers (verified on stock ingredients)

`vbmeta.img` descriptors name: boot, dtbo, optics, prism, product, recovery, vendor (plus chained/hashtree logical partitions in super). Not covered: persist, param, sec_efs, efs, misc, metadata, cache, omr, spu, steady, persistent, keystore, userdata. Editing an uncovered partition cannot trip `HASH_MISMATCH`; whether anything reads a usb/adb setting from it is the question per surface below.

## 1. `/data/property/persistent_properties` (verified format, blocked offline)

AOSP init stores `persist.*` props as a protobuf file `/data/property/persistent_properties` (system/core/init/persistent_properties.cpp), loaded after build.prop defaults, so a stored `persist.sys.usb.config=mtp,conn_gadget,adb` would override product build.prop. Legacy per-file props in `/data/property/` are still read by the same code (root-owned, mode-checked, then migrated). Both live in device-encrypted storage: `/data` is metadata-encrypted (dm-default-key, key in the `metadata` partition wrapped by KeyMint/TZ) and FBE DE keys are stored wrapped under `/data/misc/vold/user_keys/de/`. Offline edit therefore needs keys only the guest TZ can unwrap; in the emulator those keys exist and the guest decrypts userdata every boot (W0/W1), but no host-side surface exposes them. Smallest arm: none offline. This surface becomes reachable only through a guest-side writer (surfaces 5-7) or shell itself.

## 2. Settings `adb_enabled` / UsbDeviceManager override (verified location, blocked offline)

UsbDeviceManager reads `persist.sys.usb.config` for default functions and reconciles with `Settings.Global.ADB_ENABLED`; the setting lives in the settings provider database under CE storage (`/data/system/users/0/`), credential-encrypted, strictly worse than surface 1 offline. Whether Samsung's UsbDeviceManager strips `adb` from the config when the setting is 0 is unverified on this build; it is risk (2) from stage 205 and only testable once an adb-bearing config boots. Smallest arm: none until config boots; then observe enumeration vs setting.

## 3. Kernel cmdline / bootconfig / misc BCB (verified no consumer)

`androidboot.*` becomes `ro.boot.*` only; no init/vendor rc hook on this build reads a usb-config boot prop (stage 205 assessment, vendor `init.qcom.usb.rc` keys off `sys.usb.config`/`persist.sys.usb.config` only). Bootconfig lives in vendor_boot/boot images, both vbmeta-covered. `misc` holds the bootloader control block (boot-recovery command, slot/recovery fields; stock `misc.bin` strings confirm BCB + signer metadata) — no usb/adb field known. Smallest arm: none; closed unless vendor rc grep on extracted vendor image finds a `ro.boot.*usb*` consumer (cheap check, do it when vendor is extracted for other work).

## 4. persist / param / sec_efs / cache / omr partitions (closed stage 215)

Stock `persist.img` unsparsed and listed: ext4 containing only `sensors/` — Qualcomm persist, no property files, no usb config. `param` holds boot/splash/recovery configuration (up_param images, debug-level style fields on Samsung generally); no primary evidence of a usb/adb field, and ABL-side consumption would be bootloader state, not Android config. `sec_efs`/`efs` hold factory/modem identity data. `cache`/`omr` are update/OMC staging. None has a known consumer that sets `persist.sys.usb.config` or starts adbd. Sweep done stage 215 on stock disk ranges: param 61 nonzero bytes, no hits; omr no hits; sec_efs only `usb_hw_param`/`usb_hw_param.log` filename; cache hits are logs plus a USBSettings.apk dalvik-cache listing; persist/misc none. No usb/adb prop consumer. Closed.

## 5. Live CDC ACM AT surface (closed stage 215, absent)

Stock enumeration already exposes CDC ACM (0x84 intr, 0x83/0x02 data) plus vendor conn_gadget ff/40/2 (run239). On Samsung Galaxy devices the ACM interface is the modem AT port (ssudmdm; galaxy-at-tool documents AT access over 04e8:6860 MTP mode, keyguard-inactive gated). AT command sets on Samsung include device/service commands beyond 3GPP modem control; whether any toggles USB debugging or usb config on this build is unverified. Our modem is simulated, so AT handling, if present, is AP-side (RIL/atfwd style) or absent truthfully. Probed run254 via `at-probe.py` (read-only allowlist, state-changing commands refused): enumeration 04e8:6860, CDC setup ok, bulk OUT ok, AT/ATI/AT+DEVCONINFO all silence (bulk IN NAK). Guest log: acm function enabled/linked but `vendor.atfwd` cannot start, `/vendor/bin/ATFWD-daemon` missing in stock vendor; modem is simulated, so no AP-side AT parser exists. Closed. Samsung AT usb-debug/service commands documented elsewhere (AT+USBDEBUG old models, AT+SWATD/ACTIVATE) were not executed and have no parser to reach here.

## 6. Live MTP surface (verified present, no known writer)

MTP bulk/interrupt endpoints enumerate and bind. MTP can write files to shared storage (CE/media), but no known stock consumer turns a media file into a persistent prop or settings change. Smallest arm: none unless a Samsung service watching shared storage for config is identified.

## 7. Input surface to Settings toggle (researched stage 216)

The stock-faithful route remains driving Settings developer options (USB debugging + OEM unlock toggle) with modelled touch/keys; surfaces 1/2 then get written by the guest itself. Controller identity, bus, IRQ, protocol depth, model slices, and exact stop: `TOUCH-SURFACE.md`. Summary: dual-source Zinitix ZT7650 @0x20 / STM FTS5CU56A @0x49 on GENI SE5 I2C 0x994000 SPI 606, IRQ gpio15, fitted part unknown, SE5 unmodelled, no screenshot surface yet. Largest arm, only stock-faithful one besides deferred path 2.

## Ranking

1. Surface 7 touch model: real work, stock-faithful, next after AT/sweep closure.
2. Surface 3 vendor rc grep: offline when vendor extracted.
Surfaces 4/5 closed stage 215.
Surfaces 1/2/6: blocked or no writer; revisit only via 5/7.
