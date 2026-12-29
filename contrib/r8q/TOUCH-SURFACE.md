# r8q touch surface (ADB-SURFACES surface 7)

Goal: scripted taps drive stock Settings to Developer options, guest writes OEM-unlock ability + USB-debugging state itself. No guessed tap sequence is claimed working; UI coordinates need a framebuffer/screenshot surface first.

## Configuration: panel=/touch=/lcd-id= machine parameters

The fitted panel+touch pairing is an explicit board configuration, not quirk toggles: `-machine r8q,panel=<panel>,touch=<touch>[,lcd-id=<hex>]`. Default (no `panel=`): historical behaviour, no DSI panel-id surface, ABL cmdline `lcd_id=0`, no SE5 device unless `tsp-se5-*` quirks ask. The `dsi-panel-id-*`/`tsp-se5-*` quirks remain aliases for the original two pairings when `panel=` is unset; combining both surfaces is refused. The resolved configuration is pinned in vmstate (`r8q-panel` section): a snapshot resumes only under the same panel/touch/lcd-id, mismatch fails load naming both. `contrib/r8q/r8q-snapshot.py --panel/--touch/--lcd-id` passes the parameters to capture and resume; both must match.

Parameters: `panel` = `none|ams646yd01|ams646yb01|ams646uj10|pba`; `touch` = `none|nack|stm-fts5cu56a|zinitix-zt7650|zinitix-zt7650m|melfas|st-fts-se13`; `lcd-id` selects a revision within the evidenced set for the pair (0 = pair default). Invalid or evidence-less combinations are refused at machine init with the named reason (unknown name, lcd-id outside the pair set, touch driver lcdtype gate, dtbo-disabled, unmodelled, lcd_id unknown). Metrics to read a configuration back: startup log `r8q panel: panel=<p> touch=<t> lcd_id=0x<id>`, bounded `r8q-dsi:` trace (DMA ctrl/buffer/packet, RDBK, first-touch regs) under any panel with nonzero lcd_id, XBL seclog `read_ddi_id`/`response_size`/`update_cmdline_ddi_id`, kernel cmdline `lcd_id=`, touch probe lines at guest t≈31.3, `sec_touchscreen` registration.

## Configuration matrix (evidence)

Panel evidence is the XBL DisplayDxe panel list (stage 221 seclog): [0] EA8079B_AMS646YB01 expect lcd_id 800040/800041/800042, [1] S6E3FC3_AMS646YD01 expect 805080/805081/80000a, EA8076A_AMS646UJ10 init seen with expect list unreached, PBA_BOOTING_FHD lcd_id ffffff. Touch gates are the Samsung kernel drivers: STM FTS5CU56A accepts lcdtype 805080/805081 only; Zinitix ZT7650 accepts (lcdtype>>8)=8000, ZT7650M 8040. Which controller is fitted on a given unit is unknown from ingredients; each row simulates one fitted variant.

| panel | touch | lcd_id (default first) | SE5 slave | state |
|---|---|---|---|---|
| none | none | 0 (no surface) | absent | default |
| none | nack | 0 | both NACK | selectable |
| ams646yd01 | stm-fts5cu56a | 805080, 805081 | STM 0x49 | selectable, fresh-arm run283 |
| ams646yd01 | zinitix-zt7650 | 80000a | Zinitix 0x20 | selectable, fresh-arm run283 |
| ams646yd01 | zinitix-zt7650m | 804000 (low byte unverified) | Zinitix 0x20, ZT7650 protocol machine | selectable, fresh-arm run283 |
| ams646yb01 | zinitix-zt7650 | 800040, 800041, 800042 | Zinitix 0x20 | selectable, fresh-arm run283 |
| ams646yd01 / ams646yb01 | none / nack | pair set above | absent / both NACK | selectable (panel-only) |
| pba | none / nack | ffffff | absent / both NACK | selectable; both touch drivers reject ffffff |
| ams646yb01 | stm-fts5cu56a | — | — | refused: STM gate has no YB01 lcd_id |
| ams646uj10 | any | unknown | — | refused: lcd_id unknown, no guessing |
| any | melfas | — | — | refused: dtbo `mms_ts@48` disabled, unmodelled |
| any | st-fts-se13 | — | — | refused: dtbo fragment 57 SE13 variant unmodelled |
| pba | stm/zinitix | — | — | refused: no evidenced pairing |

## Controller identity (verified, stock dtbo + r8q.config)

Dual-source panel, both drivers built in (`CONFIG_TOUCHSCREEN_STM_FTS5CU56A=y`, `CONFIG_TOUCHSCREEN_ZINITIX_ZT7650=y`, `CONFIG_INPUT_SEC_SECURE_TOUCH=y`); selection is by probe/`ss_touch` (`samsung,ss_touch`, numbers=1) and the lcdtype gate above.

- Fragment 176 targets `qupv3_se5_i2c` (kona-qupv3.dtsi: `i2c@994000`, GIC_SPI 606, pins gpio12/13 function qup5): `touchscreen@20` compatible `zinitix,zt_ts_device`, chip ZT7650, firmware `tsp_zinitix/zt7650_r8.bin`, x/y resolution 0x438/0x960 (1080x2400), irq_gpio 15 flags 0x2008; `touchscreen@49` compatible `stm,fts_touch`, firmware `tsp_stm/fts5cu56a_r8.bin`, max_coords 0xfff/0xfff, irq_gpio 15 flags 0x2008, avdd from `tsp_ldo_en` (fixed regulator 3.0 V, gpio92, boot-on). Both status ok. `mms_ts@48` (Melfas) status disabled.
- Fragment 57 targets `qupv3_se13_i2c` (`i2c@a94000`, GIC_SPI 358): `st_fts@49` compatible `st,fts`, interrupts 39/0x2008, reset-gpio 38, x/y-flip, `qcom,i2c-touch-active=st,fts`. SE5 dual-source is the r8q-project fragment; SE13 is the unmodelled second variant above.
- Keys: fragment 175 `gpio_keys` volume_up only (gpios phandle cell 3, linux code 0x73=115 KEY_VOLUMEUP, debounce 15 ms); power is PON/sec-sysinput, already alive in guest.

## Driver protocol depth (verified, Samsung kernel source)

Sparse-added `drivers/input/touchscreen` in `~/workspace/ingredients/samsung-sm8250-kernel` (LineageOS lineage-22.2 pin, drift vs stock HYJ1 labelled). STM: `stm/fts5cu56a/fts_ts.c` (+ `fts_fwu.c`, `fts_sec.c`), compatible `stm,fts_touch`; probe gates on `fts_read_chip_id` (reg `FTS_READ_DEVICE_ID`, 5-byte reply, ID0/ID1 check) and `fts_read_chip_id_hw` (0xFA 0x20..., 8-byte reply), then sysinfo/sponge reads, firmware update path, TCLM, event FIFO reads (`FTS_EVENT_SIZE` records). Zinitix: `zinitix/zt7650/zinitix_ts.c` (~10.4k lines), compatible `zinitix,zt_ts_device`, own register/firmware/calibration flow. Neither is a simple coordinate register file. Full event-path emulation is evidence-backed from driver source but is a multi-slice model (chip-id, sysinfo, fw-version/update refusal handling, interrupt event records, suspend/resume, AOD/FOD modes).

## Panel-id read path (stage 221, live-proven)

The reader is XBL DisplayDxe `read_ddi_id`, not ABL: set-maximum-return `01 00 37 80`, then DCS reads `da/db/dc 01 06 a0` (embedded header [data0, data1, type, flags], DMA ctrl 0x14000000, one packet per DMA), polling INT_CTRL for DMA_DONE BIT(0)|BTA_DONE BIT(20), then ACK_ERR + RDBK DATA3-0. The first model parsed [type, data0, ...] with BTA at BIT(5): XBL timed out, `lcd_id=0xffffff`, PBA panel. With header/BTA/INT fixed the reply still extracted zero (`response_size: 0`) for every RDBK packing, ACK_ERR, FIFO, INT and DMA-writeback variant (run262-277); disassembly of the stock XBL HAL showed it validates the MIPI header ECC byte in software (short datatypes at RDBK buffer+12, long 1a/1c scanned from +10). With correct ECC (run278): `response_size: 2`, id1/2/3 = 80/50/80, panel matched, 1080x2400, cmdline `lcd_id=0x805080`. Kernel only re-reads manufacture ID for PBA/EINVAL cmdline values, not `lcd_id=0`, so the fresh-boot capture is the only exercise path; resume arms from a post-ABL snapshot cannot move the gate (run259).

## Model plan (slices, each proof-gated)

1. DONE stage 217: GENI slave ops table, SE5 instance 0x994000/SPI 606, TLMM gpio15/92, opt-in quirks.
2. DONE stage 219/221: DSI0/DSI1 panel-ID surface at 0xae94000/0xae96000 (embedded + non-embedded DMA, set-maximum-return, short/long RDBK with ECC, DMA/BTA completion, bounded trace), now driven by panel=/touch=/lcd-id= with quirks as aliases; qtest per configuration (`/r8q/panel-config`).
3. DONE stage 219: both controller state machines from Samsung driver source. STM FTS5CU56A: READY/corruption/version/chip-id, echo events, calibration/clear/scanmode, sysinfo/NVM/sponge windows, event FIFO, IC interrupt gate, gpio15 level. Zinitix ZT7650: checksum/version/chip-revision/EEPROM/node-count registers, reset/touch-mode/clear-int, sponge window, queued point-info frames, gpio15 pending until clear-int. Non-fitted controller remains truthful NACK. Simulated firmware identities and finger geometry are labelled in code; firmware-update flash protocols are not modelled. Injection: `-chardev socket,id=tsp,path=...,server=on,wait=off -global sm8250-geni-i2c.tsp-chardev=tsp`, text lines `tap X Y`, `down X Y`, `move X Y`, `up`, `swipe X1 Y1 X2 Y2 [STEPS]` in 1080x2400 panel pixels; hw-sim `inject_touch` step, `--tsp` socket and `scenarios/touch-tap.json`.
4. Observation surface: framebuffer dump (composer/gralloc buffer or simplefb-style readback) so Settings screens are visible; only then map tap coordinates from evidence, script OEM toggle + USB debugging, verify guest-written persistent prop + enumeration gains adb interface.

## Exact stop / options for Augustus

Exact stop is recorded per stage in BOOTCHAIN-STATUS.md (stage 222: GENI RX_LAST latched for every RX length, run284 resume arms deliver READY/chip-id/version to guest on STM and Zinitix pairings, sec_touchscreen at t≈31.4 both). Fitted controller remains unknown, ZT7650M lcd_id low byte and AMS646UJ10 lcd_id unverified, SE13/Melfas unmodelled, firmware-update flash paths and AOD/FOD/gesture/secure-touch modes unmodelled, no screenshot surface for Settings coordinates — that framebuffer evidence is the next surface before any tap mapping.
