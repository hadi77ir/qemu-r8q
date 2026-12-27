# SDX55 separate-hardware simulation

Augustus: modem full simulation, separate hardware. Hard boundary: no modem computer is emulated and no stock modem partition or firmware is ever executed, read, or shipped.

Principle (Augustus, 2026-12-26, applies to modem and every peripheral): full emulation means devices are mapped, proxied, replayed, translated, or simulated — never recreated. Invent the simulator/translator/player/mock as needed; never attempt complete bug-to-bug hardware simulation for anything that is not the main computer. The AP SoC is modelled register-exact where stock drivers demand it; everything behind it (SDX55, MAX77705, camera sensors, USB peer, Bluetooth/NFC backends) is an invented simulation at its wire/protocol boundary, truthful about absence and unmodelled surfaces, never a second emulated computer.

## Boundary

- AP side (QEMU): PCIe2 root complex, PARF/DBI/config/MEM windows, MHI host rings/doorbells, TLMM/PDC pins, clocks/regulators/GDSC as guest drivers program them.
- Modem side (`sdx55-sim.py`, own process): power, boot stage, link readiness, WAKE#/mdm2ap pins, execution environment, BHI descriptor acknowledgement, QMI services (synthetic SIM), call/NAS/UIM state, errfatal.
- QEMU invents no modem readiness under quirk `sdx55-external-sim`: absent/dead peer means mdm2ap-status low, WAKE# high, link down, config all-ones, no QMI answer.
- Legacy internal eSoC model (`esoc-sdx55-handshake` without external quirk) remains for old snapshots/qtests and is labelled a seam, not the modem.

## Wire protocol

Same framing as the QEMU modem chardev: `u32be length (incl. channel byte) + u8 channel + payload`. Channels 0–127 are MHI payloads. Channel 255 is control, one JSON object per frame.

AP → modem: `ap2mdm_status`, `ap2mdm_errfatal`, `perst_asserted`, `ltssm_en`, `bhi_image {addr,size,seq}` (descriptor only; image bytes never fetched), `mhi_state`, `tick {virtual_ms}`, `reset`, `query_state`, `inject_errfatal`.

Modem → AP: `state` reports on every transition and on query (`power`, `boot`, `link`, `mhi`, `ee`, `mdm2ap_status`, `mdm2ap_errfatal`, `wake_n`, `link_ready`, `bhi_ack`, `virtual_ms`, `counters`), plus `drop`/`error` reports. Unmodelled channels (DIAG, SAHARA, RMNET, …) are counted and dropped, never faked.

## State axes

Power, boot, link, and MHI are independent, as on hardware: power `off|on` from ap2mdm pins; boot `off|pbl|sbl|fw_load|amss|rddm|error`; link up only at boot ≥ sbl with PERST# released and LTSSM enabled; MHI `reset|ready|m0..m3` accepted only with link up. mdm2ap-status rises only at `amss`; WAKE# (active low) asserts at `sbl`. QMI answers only in `amss` + link up + MHI M0 on the configured channel pair. Power cycling destroys QMI client state (new synthetic modem instance).

Time is virtual and deterministic: it advances only via `tick` frames from QEMU's virtual clock. Boot delays (`--pbl-ms`, `--sbl-ms`, `--fw-ms`) are labelled model parameters, not measured SDX55 values. `--boot-to-amss` is a labelled preloaded-firmware configuration (sbl → amss without a BHI descriptor); default requires the descriptor.

## Run shape

```sh
taskset -c 10,11 python3 contrib/r8q/sdx55-sim.py \
  --socket /work/modem.sock --qmi-out 14 &
taskset -c 10,11 qemu-system-aarch64 -machine \
  r8q,quirks=.../esoc-sdx55-handshake/sdx55-external-sim \
  -chardev socket,id=modem,path=/work/modem.sock,server=on,wait=off \
  -global sm8250-pcie2-sdx55-mhi.modem-chardev=modem
```

Channel identity is stock DT (`kona-mhi.dtsi`): QMI0 14/15, QMI1 16/17 (QMUX UCI, no client STARTed run200), IPCR 20/21 = QRTR net-id 3 carrying bare QMI + SSCTL 43/v2/instance 0x10, IP_CTRL 18/19 is not QMI. `--qmi-out 14` selects the QMI0 pair; QRTR on IPCR is always modelled. WAKE# re-edges only pre-AMSS; in AMSS it stays asserted across PERST/SSR cycles. Snapshot load re-syncs AP pins/PERST/LTSSM/virtual time to the process and re-queries state; modem state itself is not in vmstate.

## Owed evidence

PCIe esoc-client link-power completion trigger, BHI sequence in stock boot, WAKE#/status timing against real hardware, RMNET/WDS data path, IPA/ADSP voice audio, cmd 73 identity (full TRE logged). Each lands from trace/source evidence, not guessed completion.
