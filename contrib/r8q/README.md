# contrib/r8q — r8q (SM-G781B / SM8250 kona) bootchain tooling

Helpers for modelling Augustus's Galaxy S20 FE 5G (SM-G781B/DS,
CSC OLM, build `G781BXXSIHYJ1`) in this QEMU fork: whole stock boot
chain (PBL → XBL → TZ/HYP → ABL/UEFI → kernel) from emulated UFS,
with a mainline-kernel target. Design background:
`docs/system/arm/r8q-design-notes.md`; stock-package research:
`~/workspace/ingredients/r8q-stock/BOOTCHAIN-RESEARCH.md`; fetch
state and hashes: [BOOTCHAIN-STATUS.md](BOOTCHAIN-STATUS.md).

**Hard rule:** no Samsung/Qualcomm/Apple binaries in this repo.
Partition images live outside it (`~/workspace/ingredients/…`);
only scripts, manifests (names/sizes) and hashes are recorded here.

## Commit style

Linux style, as Linus Torvalds would accept:
`subsystem(module): imperative summary` (e.g.
`hw/arm(cp): model ringbuffer PM4 fence and preemption
switch`, `hw/core(quirks): add registry, presets and
migrated gates`) (at most 75 chars, no stage prefix, no
trailing period), blank line, body wrapped at about 75
explaining why/problem first, then what changed, evidence
and verification, exact stop/next if relevant; trailers
`Fixes: <hash> (subject)` when fixing a prior commit and
`Signed-off-by: Julius <julius@droidius.local>`.  One
logical change per commit; stage numbers live in the body
and BOOTCHAIN-STATUS.md.  Template:
`commit-template.txt`; gate: `check-commit-msg.py`
(commit-msg hook shape, or `--range <rev-range>`).
Pushed history is not rewritten.

## Files

- `make-ufs-image.py` — builds a raw GPT image for one UFS LUN from
  a JSON manifest + a directory of `<name>.img` files. 512- or
  4096-byte logical blocks, 1 MiB partition alignment, deterministic
  GUIDs, sparse output, refuses to overwrite, `--verify` CRC-checks
  an existing image's primary+backup GPT.
- `r8q-user-lun.example.json` — example user-LUN manifest:
  LineageOS boot/dtbo/vbmeta/recovery/super sizes (verified) plus
  clearly-marked placeholder stock bootchain partitions
  (xbl/xbl_config/abl/tz/hyp/aop/devcfg) to be replaced from the
  stock PIT/BL listing once fetched.
- `BOOTCHAIN-STATUS.md` — BL fetch status (not fetched yet; exact
  blocker and retry options), expected BL contents, verified
  LineageOS ingredient hashes.

## Recipe 1: build a user-LUN image

```sh
cd ~/workspace/qemu-r8q
# LineageOS partitions present, stock bootchain zero-filled for now:
python3 contrib/r8q/make-ufs-image.py \
    --manifest contrib/r8q/r8q-user-lun.example.json \
    --images ~/workspace/ingredients/r8q \
    --allow-missing-images \
    -o ~/workspace/ingredients/r8q/user-lun.img
python3 contrib/r8q/make-ufs-image.py --verify \
    -o ~/workspace/ingredients/r8q/user-lun.img
```

The example image is ~11.6 GB apparent / ~151 MB on disk (sparse;
`super` is mostly zeros). For a mainline-only LUN, copy the manifest,
drop the stock bootchain entries, and point `boot`/`dtbo`/`super` at
your own images (or drop them too and boot kernel+dtb directly,
recipe 2). Once the stock BL package is fetched and extracted
outside the repo, put the decompressed `xbl.img`, `abl.img`, … in the
images directory, fix the placeholder sizes in the manifest from the
PIT, and rebuild without `--allow-missing-images`.

## Recipe 2: mainline kernel + dtb + UFS LUN (bring-up target)

This is the pragmatic first milestone: no stock firmware in the
loop. The `r8q` machine (SM8250 SoC model) is under construction in
this fork; check `qemu-system-aarch64 -machine r8q,help` for the
exact property names in your build — the shape is:

```sh
qemu-system-aarch64 \
    -machine r8q \
    -cpu cortex-a77 -smp 8 -m 6G \
    -kernel ~/workspace/ingredients/mainline/Image \
    -dtb    ~/workspace/ingredients/mainline/sm8250-samsung-r8q.dtb \
    -append "console=ttyMSM0,115200 root=/dev/sda15 rootwait" \
    -drive file=~/workspace/ingredients/r8q/user-lun.img,format=raw,if=none,id=ufs0 \
    -device ufs-lu,drive=ufs0,lun=0 \
    -serial mon:stdio -display none
```

Notes: DRAM base is `0x80000000`; the GENI UART console is at
`0x988000` (serial0, SPI 0x25b) — mainline `ttyMSM0` needs the GENI
SE model, which is on the critical path because the vendor 4.19
kernel has no usable console at all (`console=null`, no
virtio/PL011/8250). RAM: the device has 8 GiB but this host has
~7.8 GiB total, so 6 GiB (or overcommit) for local runs. Root device
numbering depends on your manifest order — count partitions, or use
`root=PARTUUID=` with the deterministic GUID printed by
`make-ufs-image.py --verify`.

## Recipe 3: stock chain (goal state, not yet runnable)

Target: PBL stub loads XBL from the UFS boot/user LUN GPT; XBL
brings up clocks/PMIC/DDR (stubbed), loads TZ/HYP/ABL; Samsung ABL
(EDK2 + LinuxLoader + Odin download mode) verifies vbmeta, picks
DTB+dtbo, loads boot.img, jumps to the kernel at NS EL1. Ingredients
needed: stock BL package (see BOOTCHAIN-STATUS.md — **not fetched
yet**, approval needed to retry the ~75 MB BL-only fetch), LineageOS
or stock boot/dtbo/vbmeta/super (LineageOS set already local).

### Where the chain stops today, in order

1. **No stock BL images** — xbl/abl/tz/hyp/aop/devcfg are
   zero-filled placeholders in the LUN image. Nothing stock can run
   until the BL fetch completes.
2. **PBL is mask ROM** — it cannot be shipped; an open PBL stub
   firmware (EL3, reads GPT from the UFS model, loads XBL, fakes
   QFPROM auth/unlocked state, EDL fallback home) must be written,
   or XBL entered directly with PBL-established state faked.
3. **XBL_SEC/SBL1 device surface** — DDR training, SPMI/PMIC
   sequencing, GCC PLL lock polling, RPMh/AOP handshake via
   SMEM/cmd-db. Faithful boot most likely stops here first,
   silently (retail ABL/XBL UART is usually disabled; observability
   is QEMU MMIO/SMC tracing).
4. **TZ/HYP** — real binaries need auth + full SMC surface;
   stub EL3 firmware (PSCI + SCM dispatch, log every FID) and
   entering ABL at EL1 with no EL2 unblocks sooner.
5. **ABL surface** — HOB list fabrication if SBL1 is skipped, UFS
   DXE driver polling the UFSHCI/QMP PHY model (host at
   `0x1d84000`, SPI 0x109), SPMI PON/keys, GOP framebuffer at
   `0x9c000000`, AVB decision with unlocked-state stubs (refusal
   into Odin download mode is itself a success milestone), USB DWC3
   gadget for Odin.
6. **Kernel handoff** — vendor 4.19 kernel is silent without GENI
   UART + RPMh/SPMI/UFS models; mainline kernel (recipe 2) is the
   observable target.

### Stub PBL/TZ/HYP plan

- **PBL stub** (open firmware we write, EL3 secure, core 0): minimal
  UFS+GPT reader, load `xbl` partition, present QFPROM fuse state as
  unlocked/dev consistently (fuses + IMEM cookies + vbmeta flags +
  `verifiedbootstate=orange`), jump to XBL entry. Failure path =
  EDL (9008) stub over USB gadget.
- **TZ stub** (EL3 resident firmware, not C inside QEMU): PSCI
  (CPU_ON/OFF for cpu1-7), SCM dispatch returning
  success/not-supported per service with FID logging, PAS/QSEECom/
  RPMB/keymaster stubs added only as ABL/kernel actually call them.
  Keeps the door open to running the real `tz` later.
- **HYP stub**: initially none — enter EDK2/ABL at NS EL1, no EL2;
  add a pass-through EL2 stub only if ABL/kernel HVC probing blocks.
  Real `hyp` (QHEE) is a later, optional fidelity step.
- **AOP/RPMh**: never run AOP firmware; emulate RSC TCS mailboxes
  as accept-and-complete with ACK IRQs, populate a plausible cmd-db
  (`0x80860000`), log votes. Same pattern for SPMI/PMIC, GCC, TLMM:
  register-file stubs whose status bits read back ready/locked,
  promoted to real models only when a stage blocks on them.
  UnimplementedDevice logging (`-d unimp`) drives the order.

Milestone ladder: mainline kernel to console (recipe 2) → EDK2/ABL
entry under stubs → ABL splash/download screen via GOP → ABL reads
GPT+vbmeta+boot from emulated UFS, AVB decision logged → kernel jump
with DTB/cmdline captured → vendor-kernel SoC surface. Faithful
PBL→XBL_SEC/SBL1 tracing in parallel once BL images land.
