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

Run254 mean log (stage 217 re-read): both drivers probe at guest t=31.336 on bus 5 (`zt_ts_device 5-0020`, `fts_touch 5-0049`) and fail before any I2C transfer: `i2c_geni 994000.i2c: Invalid proto 0` (no SE5 model, FW_REVISION read 0), then both gate on panel identity — `lcd is not attached 0`, FTS `failed(-19)`. Driver source: FTS accepts lcdtype 0x805080/0x805081, Zinitix accepts (lcdtype>>8) 0x8000/0x8040; lcdtype is `get_lcd_attached("GET")`, fed by ABL cmdline `lcd_id=0x000000` (panel ID read over DSI, unmodelled). Fitted-part selection is therefore panel-ID-encoded, and ACK-id slaves cannot move either probe until the LCD_ID surface presents a real panel id. SE13 (0xa94000) has no model. Display/composer alive, panel 1080x2400, but no framebuffer dump/screenshot surface is wired, so Settings UI state cannot be observed or coordinates derived.

## Model plan (slices, each proof-gated)

1. DONE stage 217: GENI slave ops table, SE5 instance 0x994000/SPI 606 behind quirks `tsp-se5-i2c` (NACK both) / `tsp-se5-zinitix` / `tsp-se5-stm` (ACK-id one), opt-in, no preset; SE5 implies TLMM, tsp-irq to gpio15 in, tsp_ldo_en gpio92 observed. r8q-test 49/49 incl. unchanged MAX77705 regression.
2. Fitted-part determination: ACK-id arms (run255) plus LCD_ID surface. Panel id selects the driver (FTS 0x805080/81 vs Zinitix 0x8000xx/0x8040xx); which id r8q stock ABL reads from the fitted panel is the evidence needed — DSI panel-ID model, or Augustus reads panel/touch info from his unit's service menu. One controller modelled, other truthfully absent.
3. Chip-id + sysinfo slice for the chosen controller from driver source, qtest per register exchange, live arm names next probe stop. Iterate event FIFO + IRQ gpio15 (TLMM input) until input device registers; coordinate injection via QMP/fabric chardev, hw-sim tap/swipe scenario, matrix row updated truthfully.
4. Observation surface: framebuffer dump (composer/gralloc buffer or simplefb-style readback) so Settings screens are visible; only then map tap coordinates from evidence, script OEM toggle + USB debugging, verify guest-written persistent prop + enumeration gains adb interface.

## Exact stop / options for Augustus

Evidence is sufficient to start slice 1-2, not to claim a working touch model this arm: fitted controller unknown, SE5 instance + slave refactor owed, protocol depth multi-slice, no screenshot surface. Alternatives, labelled deviations, his call: (a) mock evdev/uinput injection via kernel cmdline/module — not stock, needs guest modification vbmeta refuses; (b) QEMU virtio-input tablet on a mainline/dev DT boot only — proves UI automation shape, not stock Settings; (c) continue stock-faithful slices above. Recommendation: (c) slice 1+2 next, (b) only if UI-automation proof is wanted sooner. Path 4/path 2 untouched pending Augustus.
