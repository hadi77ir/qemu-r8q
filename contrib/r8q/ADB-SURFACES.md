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

## 4. persist / param / sec_efs / cache / omr partitions (verified persist, hypothesis rest)

Stock `persist.img` unsparsed and listed: ext4 containing only `sensors/` — Qualcomm persist, no property files, no usb config. `param` holds boot/splash/recovery configuration (up_param images, debug-level style fields on Samsung generally); no primary evidence of a usb/adb field, and ABL-side consumption would be bootloader state, not Android config. `sec_efs`/`efs` hold factory/modem identity data. `cache`/`omr` are update/OMC staging. None has a known consumer that sets `persist.sys.usb.config` or starts adbd. Smallest arm: strings/grep sweep of param/sec_efs/cache/omr from the stock disk for `usb`, `adb`, `debug` keys before any boot arm; a hit with a plausible consumer is required to proceed.

## 5. Live CDC ACM AT surface (hypothesis, smallest live arm)

Stock enumeration already exposes CDC ACM (0x84 intr, 0x83/0x02 data) plus vendor conn_gadget ff/40/2 (run239). On Samsung Galaxy devices the ACM interface is the modem AT port (ssudmdm; galaxy-at-tool documents AT access over 04e8:6860 MTP mode, keyguard-inactive gated). AT command sets on Samsung include device/service commands beyond 3GPP modem control; whether any toggles USB debugging or usb config on this build is unverified. Our modem is simulated, so AT handling, if present, is AP-side (RIL/atfwd style) or absent truthfully. Smallest arm: stock boot through daemon, send `AT\r`, `ATI\r`, `AT+DEVCONINFO\r` to ACM data endpoints via usb-peer, record response/stall/silence. Read-only commands only. A live AT parser is a new guest-control surface; silence closes it.

## 6. Live MTP surface (verified present, no known writer)

MTP bulk/interrupt endpoints enumerate and bind. MTP can write files to shared storage (CE/media), but no known stock consumer turns a media file into a persistent prop or settings change. Smallest arm: none unless a Samsung service watching shared storage for config is identified.

## 7. Input surface to Settings toggle (hypothesis, larger)

The stock-faithful route remains driving Settings developer options (USB debugging + OEM unlock toggle) with modelled touch/keys. Touch is UNKNOWN/absent in the matrix; display/composer is alive. This needs a touch model (I2C/TLMM evidence) plus UI automation against SystemUI/Settings, then surfaces 1/2 get written by the guest itself. Largest arm, only stock-faithful one besides deferred path 2.

## Ranking

1. Surface 5 AT probe: one stock boot, read-only, decisive either way.
2. Surface 4 strings sweep: offline, minutes, closes four partitions.
3. Surface 3 vendor rc grep: offline when vendor extracted.
4. Surface 7 touch model: real work, stock-faithful, schedule after AT verdict.
Surfaces 1/2/6: blocked or no writer; revisit only via 5/7.
