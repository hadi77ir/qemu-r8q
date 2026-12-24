# Stock hardware exercise gate (Augustus, 2026-12-24)

Exercise all hardware-relevant features in stock ROM before
GSI, complete end-to-end emulation. GSI paused; AVB-disable
choice stands for later. Evidence: W1 resume96-w1.log
(slowhost16, boot_completed t=201.8), W0 resume94.log.
Logs are init-filtered; service alive != function works.
Scripted simulation: hw-sim.py replay|live|matrix with
scenarios/{core,voice-call,camera-capture}.json; injections
fabric sensor/key/modem/camera/audio events + QMP key/
screendump; assertions log/service/frame; ABSENT is a
first-class truthful verdict, silent fake success is FAIL.

| Feature | Verdict | Evidence / gap |
|---|---|---|
| Display/composer/GPU | PASS-alive, render UNKNOWN | SF/composer/allocator/bootanim/gpu alive; FB scanout, GMU HFI + CP PM4 fence, no rendering |
| Touch/keys | UNKNOWN/absent | sec-sysinput alive, PON input, no touch lines; TLMM/QUP unimplemented, FTS harness not stock-visible |
| Sensors | FAIL SSC loop | sensors HAL alive, factory_ssc x14 loop; SLPI/GLINK absent |
| Camera capture | FAIL crash | provider SIGSEGV t=197.8, cameraserver SIGABRT; CAMCC/CPAS ACK only, no CCI sensor/CSIPHY/IFE/DMA. Capture impossible today; dumpsys media.camera probe owed |
| Audio | UNKNOWN-alive | audio HAL/audioserver alive, no stream evidence; ADSP/SoundWire absent |
| Voice call | FAIL/absent | ril-daemon x22 crash-loop, ISehRadio never registers (x112 could-not-find), IMS channel dead, SDX55 stub no PCIe/MHI/GLINK, no SIM. Truthful-absent dial test owed via logcat radio |
| Wi-Fi | ABSENT hw | qca_cld3 modprobe status 1; PCIe/QCA6390 stub reads 0 |
| Bluetooth | FAIL W1 | bluetooth HAL x8 signal 9; no controller/firmware |
| Modem/RIL/SIM | FAIL crash loop | ril/dataadpl/cass loops, rmnet modprobe fails, IPA ACK only |
| GNSS | UNKNOWN/absent | gnss/lowi alive, no fix; modem/SLPI absent |
| NFC | UNKNOWN, vendor HAL FAIL | nfc_hal start failed then late; QUP I2C absent |
| Fingerprint/face | UNKNOWN/absent | HALs alive, no enrol/auth; SPI/I2C absent |
| Haptics | UNKNOWN/absent | vibrator HAL alive, no vibration; I2C absent |
| Battery/thermal | PASS-alive, values UNKNOWN | health/thermal/power alive; PMIC presets, TSENS fixed 30C |
| USB/Odin/DeX | FAIL gadget | configfs dwc3 failed -19; DWC3 ACK stubs, gadget/host/Odin/DeX planned |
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
transports in dependency order. Gate: W2 GSI stays paused
until this matrix is exercised live and gaps are either
fixed or labelled truthful-absent with Augustus's call.
