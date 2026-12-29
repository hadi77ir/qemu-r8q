# Stock hardware exercise gate (Augustus, 2026-12-24)

Exercise all hardware-relevant features in stock ROM before
GSI, complete end-to-end emulation. GSI paused; AVB-disable
choice stands for later. Evidence: W1 resume96-w1.log
(slowhost16, boot_completed t=201.8), W0 resume94.log.
Live hw97 2026-12-24: resume97-hw.log slowhost16 W1 disk,
boot_completed t=190.0, observed to guest t=215.2 cap
4200s wall; system_server/SystemUI/dialer up. No guest
shell surface (adbd gadget -19, no network): logcat/
dumpsys probes unavailable, sec_log + QMP only; QMP
screendump hangs under -display none. Replay verdicts:
core PASS, voice FAIL crash-loop + radio ABSENT (ISehRadio
could-not-find x131, ril exits 46), camera FAIL (provider
SIGSEGV t=203.1, cameraserver SIGABRT t=209.6, no camera
devices line), USB ABSENT (dwc3 configfs -19), wifi
qca_cld3 modprobe status 1, factory_ssc loop, RTC
2019-12-24 stale (host 2026; PMIC RTC refresh modelled,
guest offset/snapshot cause unproven).
Logs are init-filtered; service alive != function works.
Scripted simulation: hw-sim.py replay|live|matrix with
scenarios/{core,voice-call,camera-capture}.json; injections
fabric sensor/key/modem/camera/audio events + QMP key/
screendump; assertions log/service/frame; ABSENT is a
first-class truthful verdict, silent fake success is FAIL.

| Feature | Verdict | Evidence / gap |
|---|---|---|
| Display/composer/GPU | PASS-alive, render UNKNOWN | SF/composer/allocator/bootanim/gpu alive; FB scanout, GMU HFI + CP PM4 fence, no rendering |
| Touch/keys | UNKNOWN/absent | sec-sysinput alive, PON input, volume_up sec_input lines, no touch probe lines; dual-source ZT7650@0x20/FTS5CU56A@0x49 on GENI SE5 0x994000 SPI606 IRQ gpio15 (TOUCH-SURFACE.md stage216), fitted part unknown, SE5 unmodelled |
| Sensors | FAIL SSC loop | sensors HAL alive, factory_ssc x14 loop; SLPI/GLINK absent |
| Camera capture | FAIL crash | provider SIGSEGV, cameraserver SIGABRT; CCI queues+sensor slaves+TLMM subset landed opt-in quirk cam-cci-tlmm (cci0 0x0ac4f000 verified, cci1/SPI unverified), qtest; CSIPHY/IFE absent, live probe owed host return |
| Audio | UNKNOWN-alive | audio HAL/audioserver alive, no stream evidence; ADSP/SoundWire absent |
| Voice call | FAIL/absent | ril loop, ISehRadio absent; PCIe2 RC+SDX55/MHI rings model + QMI synthetic-SIM backend (DMS/UIM/NAS/VOICE) + modem-chardev bridge (mhi-qmi-bridge.py routes QMI chan pair, other chans dropped truthfully) landed opt-in quirk pcie2-sdx55-mhi, qtest 42/42 + bridge/sim smoke; stock QMI chan ids not yet trace-confirmed (bridge args, no defaults); live stock probe owed host return, IPA/ADSP voice path still absent |
| Wi-Fi | ABSENT hw | qca_cld3 modprobe status 1; PCIe/QCA6390 stub reads 0 |
| Bluetooth | FAIL W1 | bluetooth HAL x8 signal 9; no controller/firmware |
| Modem/RIL/SIM | FAIL crash loop | ril/dataadpl/cass loops, rmnet modprobe fails, IPA ACK only |
| GNSS | UNKNOWN/absent | gnss/lowi alive, no fix; modem/SLPI absent |
| NFC | UNKNOWN, vendor HAL FAIL | nfc_hal start failed then late; QUP I2C absent |
| Fingerprint/face | UNKNOWN/absent | HALs alive, no enrol/auth; SPI/I2C absent |
| Haptics | UNKNOWN/absent | vibrator HAL alive, no vibration; I2C absent |
| Battery/thermal | PASS-alive, values UNKNOWN | health/thermal/power alive; PMIC presets, TSENS fixed 30C |
| USB/Odin/DeX | PASS enumeration, adb ABSENT | run239 live EP0 complete 04e8:6860 MTP+CDC ACM+vendor ff/40/02, SET_ADDRESS/SET_CONFIG seen; no adb iface in mtp,conn_gadget; adb-config disk (stage205) refused locked/green PUBLIC_KEY_REJECTED run241, no boot; Odin/DeX unproven |
| UFS/storage | PASS | ufshcd, metadata mount, vold, persistent W1; ICE ACK only, RPMB unproven |
| RTC | FAIL time | rtc0 registered, clock 2019 stale on resume |
| Watchdog | PASS boot, bite absent | softdog petted under dilation; no expiry/bark model |
| RPMh/clocks/regulators | PASS boot, effects nullified | ACK complete, identity presets, no voltage/clock effects |
| TZ/HYP/secure | PASS services, enforcement UNKNOWN | qseecom/keymaster/gatekeeper alive, FBE persists; SMMU/xPU no enforcement, auth stub |

Missing transports behind most gaps: PCIe (wifi/bt/modem),
remoteproc/GLINK (modem/SLPI/ADSP/GNSS), QUP I2C/SPI+TLMM
(touch/NFC/fingerprint/haptics/camera sensors), DWC3
(USB/Odin/DeX). Next: live hw-sim run past boot_completed
with logcat radio + dumpsys media.camera/telecom/audio,
fabric/QMP injections, frame assertions; then model
transports in dependency order. Principle (Augustus, 2026-12-24): full hardware emulation
+ simulation across stock, LineageOS, Halium and mainline
kernel proves the grounds for the work. Matrix is
per-target (stock / LineageOS / Halium / mainline): same
scripted scenarios each target, pass on one does not cover
others. Current matrix column = stock only; LineageOS,
Halium, mainline columns owed. Mining licence does not
restrict reading/learning; shipped tree is clean-room
reimplementation for incompatible code, no blind copy.
Gate: W2 GSI stays paused
until this matrix is exercised live and gaps are either
fixed or labelled truthful-absent with Augustus's call.

Android emulator mining (goldfish/ranchu, 2026-12-24):
stock HALs never bind ranchu HALs; value is host backends
behind standard wire protocols or frame/value sources.
Take as external Apache processes: rootcanal (BT HCI),
casimir (NFC NCI) with thin UART/I2C shims. Backend
reference: Cuttlefish modem simulator behind MHI/QMI,
virtual-scene frame source behind CCI/CSIPHY/IFE, sensor
physical model behind SLPI-QMI, NMEA behind QMI location.
GSI-only: gfxstream, virtio-snd, virtio-wifi, goldfish
HALs. Nothing there: DWC3 gadget, MHI/PCIe endpoint, IFE,
SLPI, ADSP, watchdog — clean-room from mainline/vendor
source. Apache backends run separate processes, not linked
into GPL QEMU; reading unrestricted, no blind copy.
