# r8q strict validation: design / reference spec

Date: 2026-12-16. Base: branch `droidius-r8q`, HEAD `b4f024e`
("hw/ufs: sync-completion for stock firmware, doorbell ordering"),
after `eff651f` (NEXT-SURFACES). **Docs only, no code.** A parallel
SMPS track was editing `hw/arm/sm8250.c` when this was written; this
file deliberately touches nothing else.

Goal (Augustus): the emulation surface should *catch bad guest
implementations* — a guest driver/shim that would fail, hang, or
corrupt state on real SM8250 hardware should fail loudly here, with
the guest PC named — while stock firmware (SBL1/ABL/kernel), which
is the reference implementation, keeps booting exactly as today.

Reference behaviour is taken from, in priority order:

1. **Observed stock behaviour** in this repo: `BOOTCHAIN-STATUS.md`,
   `NEXT-SURFACES.md`, comments/log evidence in `hw/arm/sm8250.c`,
   `hw/ufs/ufs.c`, `hw/arm/r8q-peripherals.c` (+ header).
2. **Mainline Linux driver semantics** for the same blocks
   (`spmi-pmic-arb`, `rpmh-rsc`, `clk-branch`, `qcom-geni-se`,
   `pinctrl-msm`, `dwc3`, `ufs-qcom`/UFSHCI JESD223, `qcom_spmi-
   regulator`, `qcom-spmi-pmic`). Facts only, no code copied.
3. **Omamobile / DTB facts** already recorded in the design notes
   (addresses, SPIs, PMIC inventory).

There is **no r8q kernel source locally** (ingredients are boot/
dtbo/super images only), so "stock kernel reference" here means
mainline driver semantics + observed stock-firmware behaviour.
Where the two disagree, observed stock wins and the disagreement
is recorded as a false-positive risk (§6), not silently enforced.

## 1. Principles

1. **Strictness is a lens, not a behaviour change.** In log/warn
   mode the guest-visible result of every access is bit-identical
   to today (ACK ones-masks, sync UFS completion, regfile
   readback). Validation only *observes and reports*. The single
   exception is assert mode (§2), which is opt-in and never the
   stock-boot default.
2. **Never break the reference.** Any rule that fires on a clean
   stock boot to the current stop point is by definition wrong
   (model gap or false rule) until proven otherwise. Rules are
   promoted to assert-eligible only after a stock run + qtest
   prove they stay silent on stock (§8).
3. **Hardware truth, not driver style.** Enforce what silicon
   enforces: reserved bits ignored-or-fault, ordering the FSM
   requires, alignment DMA requires, ack semantics the IRQ line
   requires. Do not enforce mainline-driver habits (e.g. exact
   poll counts, RMW patterns) that stock firmware legitimately
   differs from.
4. **Every violation names the guest.** Rule id, peripheral,
   register/offset, access size/value, guest PC (and EL/security
   state where available), vCPU, and a one-line "hardware would…"
   consequence. Async completions (UFS sendback, DMA, timers)
   must stash the *originating* doorbell/command PC at issue
   time; a violation reported from a bottom half with no origin
   PC is a model bug.
5. **Nullified ≠ unvalidated.** Where hardware effect is
   nullified (regulator rails, DDR training, clock gating), the
   *software-visible contract* is still validated: sequence,
   readback, status transitions. Nullification removes the
   physics, not the protocol.
6. **Invented harness maps validate against themselves.**
   Touch/audio/camera/MDSS-harness registers at `0x70000000+`
   are not hardware maps; strict rules there check the
   documented harness contract in `r8q-peripherals.h`, and must
   be labelled `harness` so nobody mistakes them for silicon
   rules. Real parts sit behind I2C/SPI/SoundWire/CSI-2 and get
   strict rules only when those buses are modelled.

## 2. Modes and severity

Proposed machine property (not yet implemented):
`-machine r8q,strict-validation=off|warn|assert`, plus optional
per-block override `strict-<block>=off|warn|assert` and an
error-injection selector (§7). Defaults:

| Run type | Default | Why |
|---|---|---|
| `stock-boot=on` | `warn` | Stock is the reference; collect violations, never stop it. Assert only by explicit request. |
| kernel/harness dev | `warn` | Same lens; developer opts into `assert` for their own driver. |
| qtest | `assert` per-test | Conformance tests (§8) expect specific rule ids. |

Severity levels (rule property, independent of mode):

| Sev | Meaning | warn mode | assert mode |
|---|---|---|---|
| S0 info | Legal but noteworthy (unpreset PMIC read, unmodelled offset, poll-spin) | log once / rate-limited | log |
| S1 warn | Reserved-bit write, RO-register write, wrong access size, ignored-by-hw field | `LOG_GUEST_ERROR` | log, continue |
| S2 error | Ordering/state violation hw would fail or hang on: doorbell before enable, command while busy, IRQ ack of nothing, DMA descriptor malformed | `LOG_GUEST_ERROR` + counter | stop VM (`vm_stop`/assert) with violation record |
| S3 fatal | Would corrupt: DMA into MMIO/secure/carveout, descriptor ring overwrite of in-flight slot, write to fused/RO identity | `LOG_GUEST_ERROR` + counter | stop VM; also stop in warn if `strict-fatal-stop=on` |

Rate limiting: identical (rule, PC) pairs log first + count,
summarised at exit / on monitor query. Polling rules (§3) are
always aggregated, never per-iteration. A run summary
(`strict: N violations, M rules, first at PC …`) is printed on
VM exit in warn/assert so a stock-boot regression is visible
without grepping the log.

Violation record format (single line, greppable):

```
strict[S2] ufs.doorbell-before-enable pc=0x148xxxxx el=1 ns cpu=0
  reg=UTRLDBR off=0x58 size=4 val=0x1 hw="doorbell ignored, slot never completes"
```

## 3. Cross-cutting rules (all peripherals)

| Rule class | Check | Sev |
|---|---|---|
| Access size/alignment | MMIO access size not in register's legal set (most SM8250 blocks: 4-byte only; SPMI/PMIC bytes via arbiter only); unaligned MMIO | S1 (S2 if size truncates a command) |
| Reserved bits | Write with reserved bits set where mainline/spec defines the mask; read-modify-write that flips reserved bits from reset value | S1 |
| RO / WO | Write to RO ID/status; read of WO FIFO/ack register | S1 |
| Ordering | Enable-before-config, config-after-enable, doorbell-before-descriptor, ack-before-status-read where hw requires it (per-block tables) | S2 |
| State machine | Command issued while previous command active and hw has no queue; trigger bit re-written while busy; reset while DMA active | S2 |
| Polling/timing | Poll loop exceeding a generous bound (e.g. >10⁶ reads of same status with no intervening write/timer advance) → S0 spin report with PC; *never* S2: stock SBL1 polls against a host-time timer and TCG speed varies (UFS race, `b4f024e`). Timing rules detect livelock, they do not enforce deadlines. | S0 |
| DMA alignment/range | Descriptor base alignment (per-block), buffer alignment, length 0 / overflow, address in MMIO window, secure TZ RAM, or outside DRAM+carveouts, ring index ≥ depth | S2, S3 if MMIO/secure |
| IRQ ack | Ack/clear of a source not pending; level IRQ left asserted after ack (model bug or guest acked wrong register — distinguish); enabling IRQ with stale pending not cleared first | S1/S2 |
| Readback | Write-then-read mismatch on bits defined R/W (catches guest writing wrong block/offset, and model ones-mask pollution — see GCC §5.3) | S0/S1 |
| Unmodelled access | Access to catch-all ACK window / stub with no named model: S0 with address, aggregated — this is the promotion queue, already `LOG_UNIMP` today | S0 |

## 4. Per-peripheral rules

### 4.1 UFS (`0x1d84000`, SPI 0x109; PHY `0x1d87000`, ICE `0x1d90000`)

Model today: real UFSHCI core (`hw/ufs/ufs.c`), sysbus wrapper,
sync-completion in stock mode. Strict rules are therefore mostly
descriptor/protocol checks at doorbell time, origin PC = doorbell
write.

| Rule | Reference | Sev |
|---|---|---|
| HCE/UCRDY: doorbell or UIC command before host enable + controller ready | UFSHCI; stock relies on pre-enabled HCE/UCRDY today — rule must accept the pre-enabled state as legal (§6) | S2 |
| UTRLBA/UTMRLBA alignment (1 KiB list), UCD base 128 B aligned, PRDT offset/length in DWORDs, response offset/length sane, OCS preset invalid (0x0f) before doorbell | JESD223 descriptor format | S2 |
| PRDT entry: DBC = byte-count−1, reserved DW zero, buffer 4 B aligned (block transfers 4096-aligned in practice; warn only below 4 B), total PRDT bytes vs CDB transfer length mismatch | JESD223 / `ufs-qcom` | S1/S2 |
| DD (data direction) vs CDB opcode direction; CT (command type) legal values; I-bit vs IE (interrupt enable) consistency | JESD223 | S2 |
| Doorbell bit for slot already RUNNING; doorbell bits beyond NUTRS; clearing UTRLRSR/UTMRLRSR while slots active | UFSHCI; current model drops busy bit — strict logs it instead of silently | S2 |
| IS write-1-to-clear: clearing bits not set (S1); polling IS.UTRCS without ever clearing → next completion masked (S0 spin/ack report) | UFSHCI | S0/S1 |
| UIC command (DME GET/SET) while UIC busy; attribute ID outside known set → S0 (vendor attrs legal) | UFSHCI/UniPro stub | S0/S2 |
| Query request: opcode/IDN/index malformed, descriptor size > buffer | UFS spec; RPMB LU is INQUIRY-only today — RPMB data access is S0 "unmodelled", not guest error | S0/S2 |
| Task-management doorbell for nonexistent task tag | UFSHCI | S2 |
| DMA into ICE window / MMIO / secure carveout | §3 | S3 |

False-positive guard: sync-completion makes every command
complete before SBL1's first IS poll (verified 20/20). Strict
mode must not reintroduce async timing or flag "completed too
fast"; completion-before-poll is legal hardware behaviour.

### 4.2 SPMI arbiter + PMIC (`0x0c440000` cnfg, APID `0x0c600000`, EE `0x0e600000/+0x0e700000`)

| Rule | Reference | Sev |
|---|---|---|
| Command word decode: opc = val>>27 ∈ {EXT_WRITEL 0, EXT_READL 1, EXT_WRITE 2, RESET 3, SLEEP 4, SHUTDOWN 5, WAKEUP 6, AUTHENTICATE 7, MSTR_READ 8, MSTR_WRITE 9, EXT_READ 13, WRITE 14, READ 15, ZERO_WRITE 16}; bc = val&0x7 (byte_count−1 ≤ 7) | mainline `spmi-pmic-arb.c` fmt_cmd. **Known gap:** current model decodes write by bit26 and len by `val&0xf` (NEXT-SURFACES §4); SBL1 sets bit26, mainline-format guests won't. Strict decode must accept both and flag only words legal under neither, until the opcode fix lands — then bit26-only becomes S1. | S1/S2 |
| WDATA written before CMD (write ch) / RDATA read before STATUS.DONE (read ch); CMD re-issued on channel with previous txn not DONE | arbiter channel regs CMD+0/CONFIG+4/STATUS+8/WDATA+0x10/RDATA+0x18 | S2 |
| STATUS FAILURE/DENIED/DROPPED bits: model never sets them today; guest must still handle — error injection (§7) sets them, strict checks guest acks by next CMD, not by writing STATUS | arbiter STATUS bits 0..3 | S1 |
| APID map (cnfg+0x900) / ownership (cnfg+0x700) written after channels in use, or PPID pointing at slave/periph with no preset and never probed → S0 unpreset-access report | v5 arbiter; SBL1 writes map itself (observed) | S0/S1 |
| PMIC regfile: write to RO identity (type/subtype @+0x04/+0x05), write to unimplemented peripheral (type reads 0 on hw; model presets regulators/PON/PBS only), regulator voltage/enable write sequence (enable before voltage set → S0, rails nullified) | `qcom-spmi-pmic.c`, `qcom_spmi-regulator.c` 510 subtypes (observed SBL1 creator asserts) | S0/S1 |
| PBS RAM (periph 0x70): stream write/read at 0x48/0x4c without pointer/mode set at 0x40..0x42 first; overrun of RAM size | observed SBL1 `pm_pbs_ram_image_verify` | S2 |
| Observer (EE) channel used for write, APID channel for read, channel index ≥512, stride confusion (EE 0x80 vs APID 0x10000) | v5 channel layout | S2 |

### 4.3 GCC / RPMh (`0x00100000/0x1f0000`; RSC `0x18200000`, DRV stride 0x10000)

| Rule | Reference | Sev |
|---|---|---|
| CBCR: enable bit0 set then poll CLK_OFF(bit31)/FSM(bits30:28, ON=2) — flag guest that polls the wrong polarity only if it spins (§3 poll rule, S0); flag write of FSM/CLK_OFF status bits (RO) | mainline `clk-branch.h`. **Model gap:** ones=bit30 reads FSM=4, disable-wait would hang; strict must not blame guest for model FSM until stateful CBCR lands (NEXT-SURFACES §4). | S0/S1 |
| RCG: cfg update bit0 written without source/divider config change, or second update while first not self-cleared | qcom RCG semantics; current global self-clear-bit0 is wrong for CBCR readback — split by register class first | S1 |
| PLL lock poll at observed `0x189004` bit31; writing PLL config while enabled | observed stock | S0/S1 |
| GDSC: SW_COLLAPSE(bit0) toggle without PWR_ON(bit31) poll; access to domain registers while collapsed (once modelled) | mainline gdsc | S1/S2 |
| RPMh TCS: CONTROL(+0x14) trigger with CMD_ENABLE(+0x1c) = 0; trigger while STATUS(+0x18)=busy(0); >16 cmds/TCS; cmd ADDR not a cmd-db resource (S0 until cmd-db fabricated); IRQ_STATUS(+0x04) W1C of unset bit; WAIT_FOR_CMPL mask ⊄ CMD_ENABLE | mainline `rpmh-rsc.c` (TCS base DRV+0xd00, stride 0x2a0, cmd stride 20). **Known gap:** current trigger decode `(off&0xfff)==0x28` + bit29 ack at page base does not match this map and SBL1 polls `0x18280000` (outside apps DRVs). Strict RPMh rules stay S0/log-only until the log-first mapping run in NEXT-SURFACES §5 identifies SBL1's convention. Enforcing mainline TCS layout against SBL1 today would be a false positive by construction. | S0→S2 after mapping |
| Vote sanity: regulator/clock vote data with reserved bits, slave-id (addr bits19:16) unknown → S0 | cmd-db format | S0/S1 |

### 4.4 GENI UART / QUP SEs (console `0x988000`, SBL1 `0xa90000+0x700` TX FIFO)

No chardev GENI model yet; SBL1 output is decoded from unimp
log. Rules apply when the model lands; until then accesses are
S0 unmodelled with FIFO-write decoding preserved.

| Rule | Reference | Sev |
|---|---|---|
| M_CMD0 (+0x600): opcode bits31:27 legal for UART (START_TX=1, START_RX…), params bits26:0; second M_CMD while previous not CMD_DONE and no CANCEL/ABORT via M_CMD_CTRL (+0x604 bits2/1) | mainline `qcom-geni-se.h` | S2 |
| TX FIFO (+0x700) write with no active START_TX, or > FIFO depth (HW_PARAM) without watermark IRQ handling; RX FIFO (+0x780) read when empty | GENI SE; SBL1 writes 4 ASCII bytes LE per write — byte/halfword FIFO writes are legal, do not flag size | S1/S2 |
| IRQ ack via M_IRQ_CLEAR (+0x618) / S_IRQ_CLEAR (+0x648) only; writing M_IRQ_STATUS (+0x610) directly; clearing CMD_DONE before reading TX_FIFO_STATUS (+0x800) word count | GENI IRQ layout | S1 |
| Watermark regs (+0x80c/+0x810) value > FIFO depth (mask bits5:0); DMA mode (+0x258) enabled with FIFO-mode command sequence mixed | GENI SE | S1/S2 |
| Clock config (GENI_SER_M_CLK_CFG +0x48) changed mid-transfer | GENI SE | S1 |

### 4.5 TLMM / GPIO (`0x0f000000/0x1000000`, SPI 0xd0 summary)

Sparse ACK today. Pin regs stride 0x1000/pin: ctl+0, io+4,
intr_cfg+8, intr_status+0xc (mainline `pinctrl-msm` layout;
kona pin count/functions from DTB/Omamobile, verify before
enforcing counts).

| Rule | Reference | Sev |
|---|---|---|
| Pin index beyond ngpios; access at non-register offset within pin stride (only +0/+4/+8/+0xc legal) | pinctrl-msm | S1/S2 |
| ctl: mux function > pin's function count (needs kona table — S0 until imported), drive/pull reserved encodings | pinctrl-msm ctl bits (mux@2, pull@0, drv@6 class layout; exact kona bits to verify) | S0/S1 |
| io: output value written while pin muxed to peripheral function (legal, S0) vs direction OE bit inconsistent with ctl | pinctrl-msm | S0 |
| intr_cfg: detection type change while raw status latched and not cleared after (mainline clears status in set_type); intr target not apps processor; enabling summary IRQ with stale per-pin status | pinctrl-msm irq chip | S1/S2 |
| IRQ ack: clearing intr_status bit0 for pin not pending; level-type pin acked without source deassert → re-fire report | TLMM summary SPI 208; note touch harness placeholder also claims SPI 0xd0 — strict must flag double-driver of the line as model conflict, not guest error | S1 |

### 4.6 DWC3 USB (`0x0a600000/0x100000`, SPI 0x85; core regs +0xc100 globals, +0xc700 device)

Stub today (ABL fastboot/Odin gadget is the first real user).
Rules for when gadget model lands; host-mode (xHCI regs
+0x0..0x7fff) rules only if host mode is ever modelled.

| Rule | Reference | Sev |
|---|---|---|
| Event buffer: GEVNTADRLO/HI (+0xc400/+0xc404 per buffer, stride 0x10) alignment (buffer DMA-coherent, size multiple of 4, GEVNTSIZ +0xc408), reprogramming address/size while GEVNTCOUNT (+0xc40c) nonzero and INTMASK (GEVNTSIZ bit31) clear | mainline `dwc3/core.h`, gadget driver | S2 |
| Event ack: GEVNTCOUNT written with value > pending count or not multiple of 4; IRQ left asserted with count=0 (model) vs count>0 unacked (guest) | DWC3 event ring | S1/S2 |
| DEPCMD (+0xc80c+ep*0x10): PAR2/PAR1/PAR0 (+0xc800/+0xc804/+0xc808) written after CMDACT (bit10) set; second command while CMDACT; command code legal set (DEPSTARTCFG/DEPCFG/STARTTRANSFER/ENDTRANSFER…); STARTTRANSFER TRB address alignment (16 B TRB) and HWO bit set in TRB before command | DWC3 gadget | S2 |
| DCTL RUN_STOP (bit31) set before DEVTEN/event buffer/endpoint config; DALEPENA (+0xc720) enabling unconfigured endpoint; GCTL PRTCAP role switch while connected | DWC3 core | S2 |
| Qualcomm glue (outside core window): PHY/clock/reset sequence via GCC/RPMh before core access — S0 until glue modelled | `dwc-usb3-msm` | S0 |

### 4.7 Display / touch / audio / camera harness

Display: MDSS `0x0ae00000/0x84208` stub + splash FB
`0x9c000000/0x2300000` scanout (1080x2400, stride 4320) +
harness regs at MDSS+0x84000. Touch/audio/camera: invented
maps at `0x70000000/0x70010000/0x70020000`, SPIs 0xd0/302/303.

| Rule | Contract | Sev |
|---|---|---|
| FB writes outside splash carveout; FB_FORMAT write >2; IRQ_STATUS ack (W1C bit0) when not pending; vsync IRQ enabled but never acked (aggregated) | header harness map | S1/S0 |
| Touch: write to RO ID/STATUS/X/Y/PRESSURE/MAX_*; IRQ_ACK write ≠1; reading X/Y without STATUS pending (S0, legal polling) | header | S1/S0 |
| Audio: CTRL run set with DMA_ADDR unaligned (4 B), DMA_LEN not multiple of PERIOD, PERIOD 0, RATE/CHANNELS changed while running (applies next start — S0), ring address in MMIO/secure (S3), IRQ_ACK when no period pending | header PCM ring | S1/S2/S3 |
| Camera: CTRL run/single-shot with BUF_ADDR unaligned, WIDTH/HEIGHT 0 or >4096, STRIDE < WIDTH*4, FPS outside 1..120, SENSOR >3, buffer in MMIO/secure or overlapping MDSS FB (S0 warn — may be intentional preview), frame-done IRQ never acked | header synth camera | S1/S2/S3 |
| Stub blocks (KGSL, CAMCC/VIDEOCC, MAX77705, fingerprint, NFC, SLPI, PCIe windows): any access S0 aggregated with name; write-then-readback mismatch beyond 4 KiB regfile S0 (model limit, not guest) | `r8q-peripherals.c` honesty rules | S0 |

When real SDE/DSI, I2C touch, SoundWire codec, or CAMSS models
replace harness maps, harness rules retire with the map; do not
carry invented-register rules onto hardware registers.

## 5. Conformance summary (what "exact per stock reference" means)

A guest implementation is conformant iff, in assert mode, a full
run produces zero S2/S3 and no unexplained S1. Stock SBL1 to the
current stop, ABL, and the stock kernel are the conformance
oracles in that order; each new stage reached adds its violation
baseline (expected: S0 unmodelled accesses only) to
BOOTCHAIN-STATUS before any rule it triggers may be promoted.

## 6. False-positive risks (must not break SBL1/ABL)

Known, specific, and already observed — each needs an explicit
allowance in the rule, not a global exemption:

1. **SPMI bit26 write decode / len `val&0xf`** (§4.2): SBL1's
   command word differs from mainline fmt. Accept both until
   opcode fix; flag neither.
2. **RPMh trigger/ack convention** (§4.3): SBL1 polls
   `0x18280000`, outside mainline apps-RSC map. Log-only until
   mapped from a race-free run.
3. **GCC ones-mask pollution**: bit30 ones make FSM read 4 and
   is_enabled readback wrong; readback rules (§3) must mask
   ones bits per block or they flag every stock CBCR access.
   Same for SPMI STATUS ones=1 (DONE always) and RPMh bit29.
4. **Pre-enabled UFS** HCE/UCRDY, pre-set PMIC presets, PBS RAM,
   devcfg count nullification stub, PBL callback magics, zero
   QFPROM: guest code legitimately skips init steps the model
   already did. Ordering rules check *state*, not that the guest
   personally performed each step.
5. **Polling against host-time timer** (1/4 nominal 19.2 MHz):
   poll counts and timeouts are host-speed artefacts. No
   deadline rules; spin detection bound must be huge and S0.
6. **Sync UFS completion**: completion before first poll, IRQ
   possibly never observed by polling guest. No "must take
   IRQ" rules in stock mode.
7. **Catch-all ACK window** (`0x0/0x20000000`, sparse regfile):
   stock writes control regs and verifies readback on blocks
   with no model (e.g. SMMU/xPU at `0x1dc1010`). Unmodelled =
   S0 promotion queue, never S1/S2, and readback there passes
   by construction.
8. **ABL/EDK2 habits**: UEFI drivers poll, use 64-bit MMIO,
   reprogram event buffers/UFS lists left by SBL1, and touch
   GOP FB before display clocks. Size/ordering rules need
   ABL-stage baseline before promotion; 8-byte access to ACK
   windows is currently legal in the model (`max_access_size=8`,
   impl 4) and must stay legal until a block is modelled
   register-accurately.
9. **Secure-world accesses**: XBL_SEC/TZ at EL3/S-EL1 touch
   blocks NS guests must not. Rules keyed on EL/security state
   must not apply NS restrictions to secure accesses, and
   violation records must say which world faulted.
10. **Allowlist discipline**: any stock-triggered rule that
    cannot be fixed in the model gets a narrow allowlist entry
    (rule + PC range + stage + reason + expiry condition, e.g.
    "until RPMh mapping lands"), reviewed when that condition
    is met. No per-peripheral blanket exemptions.

## 7. Error-injection catalogue

Injection is the dual of validation: deliberately return the
hardware error a correct guest must handle, verify it does.
Selector proposal: `strict-inject=<id>[,<id>...]` with optional
`@count`/`@pc` arming; injection is never on by default and
never in a stock-boot baseline run. Each injection logs
`inject[<id>] pc=…` so guest error paths are attributable.

| Id | Injection | Guest must |
|---|---|---|
| `ufs-ocs-error` | Complete next transfer with OCS = error, IS.UTRCS set | check OCS, not assume success; retry/abort cleanly |
| `ufs-scsi-check` | CHECK CONDITION + sense data on next command | REQUEST SENSE, decode, not loop forever |
| `ufs-timeout` | Withhold completion (async even in sync mode) past guest timeout | timeout, task-management abort, recover slot |
| `ufs-uic-fail` | UIC command completes with error / link down (HCS) | re-link or fail probe gracefully |
| `ufs-query-fail` | Query descriptor read returns error/short | fall back or fail, not parse garbage |
| `spmi-failure` / `spmi-denied` / `spmi-dropped` | STATUS bit1/2/3 instead of DONE on next txn | check STATUS, retry/report; not consume RDATA |
| `spmi-pmic-absent` | Peripheral type reads 0 (unpopulated) | skip device, not assert (cf. SBL1 creator asserts — injection target is guest drivers, not stock) |
| `gcc-pll-nolock` | PLL lock bit never sets | timeout path, not infinite poll |
| `gcc-cbcr-halt` | CBCR CLK_OFF stays set after enable | detect clock failure |
| `rpmh-nocomplete` | TCS STATUS stays busy, no IRQ | vote timeout, not hang |
| `rpmh-irq-only` | Complete via IRQ only, STATUS poll delayed | handle either completion path |
| `geni-tx-overrun` / `geni-rx-err` | M_IRQ_STATUS overrun/illegal-cmd/RX-error bits | clear via IRQ_CLEAR, resync FIFO |
| `tlmm-stuck-irq` | Per-pin status re-latches after ack (level source) | mask pin, not spin in handler |
| `dwc3-event-overflow` | Event ring fills, GEVNTCOUNT saturates | drain + ack count exactly |
| `dwc3-depcmd-fail` | DEPCMD completes with error event | endpoint recovery, no double STARTTRANSFER |
| `harness-audio-underrun` / `camera-frame-drop` / `touch-spurious-irq` | Period/frame IRQ without data; touch IRQ with STATUS=0 | tolerate spurious IRQ, check status first |
| `dma-fault` | Descriptor DMA read/write fails (bad address completion, cf. UFS DMA-read failure completing instead of sticking RUNNING, `b4f024e`) | error completion handling, slot freed |

Injection + strict together give the conformance test: inject,
then assert the guest's recovery itself violates no S2 rule
(e.g. re-doorbelling a slot it never aborted).

## 8. Rollout / patch split

Each step independently revertible, qtest first, stock-boot
baseline re-run before promotion (recipe in BOOTCHAIN-STATUS):

1. `docs: strict-validation spec` — this file.
2. Violation plumbing: rule registry, record format, counters,
   rate limiting, origin-PC capture, machine property
   `strict-validation` (default warn; assert stops on S2+).
   No rules yet; qtest: synthetic violation via test device.
3. UFS descriptor/doorbell rules (§4.1) — model is real, rules
   are exact; qtest per rule (bad alignment, busy slot, DD
   mismatch). Stock baseline must stay zero S1+.
4. SPMI decode tightening + channel ordering (§4.2), landed
   with/next to the NEXT-SURFACES opcode/bc fix so bit26
   allowance can retire in the same series.
5. GCC CBCR state + readback rules; RPMh rules only after the
   NEXT-SURFACES §5 mapping run (log-first, then enforce).
6. GENI UART model + rules; TLMM sparse model + rules
   (kona pin table imported as data with source cited).
7. DWC3 gadget stub/model + event/DEPCMD rules (ABL stage).
8. Harness rules (§4.7) — cheap, do anytime; label `harness`.
9. Error injection (§7) per peripheral, paired with the rule
   series for that peripheral; qtest asserts guest-visible
   error + recovery contract using a synthetic guest sequence.

Explicitly not now: enforcing timing deadlines, mainline-driver
style rules, assert-by-default in stock boot, strict rules for
unmodelled blocks beyond S0 aggregation, pushing anything.

## 9. Sources

- Local: `contrib/r8q/BOOTCHAIN-STATUS.md`,
  `contrib/r8q/NEXT-SURFACES.md`,
  `docs/system/arm/r8q-design-notes.md`, `hw/arm/sm8250.c`,
  `hw/arm/r8q-peripherals.c`, `include/hw/arm/r8q-peripherals.h`,
  `hw/ufs/ufs.c` (HEAD `b4f024e`).
- Mainline semantics cited by NEXT-SURFACES §8 (SPMI arbiter,
  RPMh RSC, GCC CBCR, SMEM/IMEM, cmd-db) plus: GENI SE register
  map (`include/linux/soc/qcom/geni-se.h`: M_CMD0 0x600,
  M_IRQ_STATUS/EN/CLEAR 0x610/0x614/0x618, TX/RX FIFO
  0x700/0x780, FIFO status 0x800/0x804, watermarks 0x80c/0x810);
  TLMM pin register layout (`drivers/pinctrl/qcom/pinctrl-msm.c`:
  ctl/io/intr_cfg/intr_status at pin stride 0x1000);
  DWC3 register map (`drivers/usb/dwc3/core.h`: globals 0xc100,
  device 0xc700, GEVNTADRLO/HI/SIZ/COUNT 0xc400.., DEPCMDPAR
  0xc800.., DEPCMD 0xc80c+ep*0x10, DALEPENA 0xc720);
  UFSHCI descriptor format (JESD223: UTRD CT/DD/I, OCS,
  128 B-aligned UCD, PRDT DBC=bytes−1).
- No Samsung/Qualcomm/Apple binaries or kernel source used;
  stock images remain outside the repo.

## 10. Implementation status (2026-12-16, core framework)

Implemented: §8 steps 2-3 and the conservative half of 4-5.

- Core `include/hw/misc/r8q-strict.h` + `hw/misc/r8q-strict.c`
  (unconditional `system_ss`, inert unless enabled): modes
  off|warn|assert (default warn; assert aborts on S2+, S0/S1
  log), severity/kind counters, dedup by (rule, reg, offset,
  PC, expected, actual) with suppression count, exit summary,
  HMP `info r8q-strict`, machine properties
  `strict-validation`, `strict-validation-inject`,
  `strict-validation-poll-limit`, `strict-validation-summary`
  (QOM, qtest-readable). Violation record:
  `strict[S<n>] <periph>.<rule> kind=… pc=… cpu=… reg=…
  off=… expected=… actual=… hw="…"`. EL/security state is not
  in the record yet (generic core, no target headers).
- Helper API: reserved-bits, access width/alignment, RO write,
  unknown offset, DMA alignment/range/overflow (origin-PC),
  IRQ ack (reserved + optional strict-pending), ordering FSM
  (transition + expect), poll-spin tracker (S0, once per
  episode, default bound 5,000,000), error-injection config
  `<peripheral>:<point>[:<count>]`.
- UFS (`hw/ufs/ufs.c`, both transports): FSM
  reset→enabled→link-up→running (pre-enabled starts link-up,
  §6.4), doorbell/UIC-before-enable, busy-slot and
  slot-range doorbell, IS/UTRLCNR ack, IE/HCE/UTRLBA/UTMRLBA/
  UTRLRSR/CONFIG/MCQCONFIG reserved, CAP/VER/HCS-class RO,
  list-base DMA on UTRLRSR enable, DMA overflow/64AS range
  with doorbell origin PC, IS/HCS poll-spin, unknown tail
  offset S0, injection `ufs:is-error` (IS.UE once per count).
- SPMI/GCC ACK stubs (`r8q_strict_ack_access`, called from
  `sm8250_ack_read/write` for gcc/spmi-arbiter/apid/ee only):
  access size, GCC CBCR status-write (full-word only, §6.3),
  SPMI command opcode legal under neither convention (§6.1),
  arbiter PPID-map alignment; injection `gcc:pll-nolock`
  clears PLL lock on the injected read. `spmi:status-error`
  is consumed/logged with no guest-visible NAK yet (GAP S7:
  status error bits unmodelled).
- Not yet: descriptor-content rules (DD/CT/OCS/PRDT, §4.1),
  SPMI channel ordering/PMIC RO, GCC CBCR state, RPMh, GENI,
  TLMM, DWC3, harness rules, per-block mode overrides,
  allowlist, assert subprocess qtest. Stock-boot baseline
  re-run still required before any rule is assert-promoted
  (§8); warn mode cannot change stock behaviour by
  construction (observation only, injection excepted).
