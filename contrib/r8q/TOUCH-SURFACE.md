# r8q touch surface (ADB-SURFACES surface 7)

Goal: scripted taps drive stock Settings to Developer options, guest writes OEM-unlock ability + USB-debugging state itself. No guessed tap sequence is claimed working; UI coordinates need a framebuffer/screenshot surface first.

## Controller identity (verified, stock dtbo + r8q.config)

Dual-source panel, both drivers built in (`CONFIG_TOUCHSCREEN_STM_FTS5CU56A=y`, `CONFIG_TOUCHSCREEN_ZINITIX_ZT7650=y`, `CONFIG_INPUT_SEC_SECURE_TOUCH=y`); which controller is fitted on a given unit is unknown from ingredients, selection is by probe/`ss_touch` (`samsung,ss_touch`, numbers=1).

- Fragment 176 targets `qupv3_se5_i2c` (kona-qupv3.dtsi: `i2c@994000`, GIC_SPI 606, pins gpio12/13 function qup5): `touchscreen@20` compatible `zinitix,zt_ts_device`, chip ZT7650, firmware `tsp_zinitix/zt7650_r8.bin`, x/y resolution 0x438/0x960 (1080x2400), irq_gpio 15 flags 0x2008; `touchscreen@49` compatible `stm,fts_touch`, firmware `tsp_stm/fts5cu56a_r8.bin`, max_coords 0xfff/0xfff, irq_gpio 15 flags 0x2008, avdd from `tsp_ldo_en` (fixed regulator 3.0 V, gpio92, boot-on). Both status ok. `mms_ts@48` (Melfas) status disabled.
- Fragment 57 targets `qupv3_se13_i2c` (`i2c@a94000`, GIC_SPI 358): `st_fts@49` compatible `st,fts`, interrupts 39/0x2008, reset-gpio 38, x/y-flip, `qcom,i2c-touch-active=st,fts`. Which fragment set the stock boot applies for this panel is unverified; SE5 dual-source is the r8q-project fragment, SE13 reads as a second panel variant.
- Keys: fragment 175 `gpio_keys` volume_up only (gpios phandle cell 3, linux code 0x73=115 KEY_VOLUMEUP, debounce 15 ms); power is PON/sec-sysinput, already alive in guest.

## Driver protocol depth (verified, Samsung kernel source)

Sparse-added `drivers/input/touchscreen` in `~/workspace/ingredients/samsung-sm8250-kernel` (LineageOS lineage-22.2 pin, drift vs stock HYJ1 labelled). STM: `stm/fts5cu56a/fts_ts.c` (+ `fts_fwu.c`, `fts_sec.c`), compatible `stm,fts_touch`; probe gates on `fts_read_chip_id` (reg `FTS_READ_DEVICE_ID`, 5-byte reply, ID0/ID1 check) and `fts_read_chip_id_hw` (0xFA 0x20..., 8-byte reply), then sysinfo/sponge reads, firmware update path, TCLM, event FIFO reads (`FTS_EVENT_SIZE` records). Zinitix: `zinitix/zt7650/zinitix_ts.c` (~10.4k lines), compatible `zinitix,zt_ts_device`, own register/firmware/calibration flow. Neither is a simple coordinate register file; a slave that only ACKs chip-id will move the probe stop, not register an input device. Full event-path emulation is evidence-backed from driver source but is a multi-slice model (chip-id, sysinfo, fw-version/update refusal handling, interrupt event records, suspend/resume, AOD/FOD modes), and building the wrong controller first is a real risk while fitted part is unknown.

## Guest evidence today

Stock runs: no touch probe lines in run254 log; only `[sec_input] volume_up wakeup status 0`. SE5 (0x994000) and SE13 (0xa94000) have no model; GENI I2C model exists only as SE0 instance (0x980000, SPI 601) with MAX77705 slaves hardcoded in `hw/arm/sm8250-geni-i2c.c`. Touch IRQ gpio15 needs TLMM input path (TLMM subset exists behind cam-cci-tlmm; gpio15 delivery to guest IRQ unverified). Display/composer alive, panel 1080x2400, but no framebuffer dump/screenshot surface is wired, so Settings UI state cannot be observed or coordinates derived.

## Model plan (slices, each proof-gated)

1. GENI I2C slave refactor: extract slave dispatch from MAX77705-specific code so a second instance at 0x994000/SPI 606 (quirk `tsp-se5-i2c`, opt-in, no preset) serves touch slaves; SE0 behaviour bit-identical, existing qtests green. Unknown addresses NACK truthfully, so the non-fitted controller's driver fails probe exactly as on hardware.
2. Fitted-part determination arm: ACK-only slaves at 0x20 and 0x49 in separate runs, read which driver progresses past chip-id in guest log; or Augustus reads panel/touch info from his unit's service menu. One controller modelled, other truthfully absent.
3. Chip-id + sysinfo slice for the chosen controller from driver source, qtest per register exchange, live arm names next probe stop. Iterate event FIFO + IRQ gpio15 (TLMM input) until input device registers; coordinate injection via QMP/fabric chardev, hw-sim tap/swipe scenario, matrix row updated truthfully.
4. Observation surface: framebuffer dump (composer/gralloc buffer or simplefb-style readback) so Settings screens are visible; only then map tap coordinates from evidence, script OEM toggle + USB debugging, verify guest-written persistent prop + enumeration gains adb interface.

## Exact stop / options for Augustus

Evidence is sufficient to start slice 1-2, not to claim a working touch model this arm: fitted controller unknown, SE5 instance + slave refactor owed, protocol depth multi-slice, no screenshot surface. Alternatives, labelled deviations, his call: (a) mock evdev/uinput injection via kernel cmdline/module — not stock, needs guest modification vbmeta refuses; (b) QEMU virtio-input tablet on a mainline/dev DT boot only — proves UI automation shape, not stock Settings; (c) continue stock-faithful slices above. Recommendation: (c) slice 1+2 next, (b) only if UI-automation proof is wanted sooner. Path 4/path 2 untouched pending Augustus.
