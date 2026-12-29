# RPMB provisioning paths

Stock r8q boot state: ABL reads Qualcomm `DeviceInfo` (`ANDROID-BOOT!` magic, `is_unlocked` at +0x0d) from tamper-evident RPMB/TZ storage. Locked/green refuses edited or unsigned vbmeta (`HASH_MISMATCH`, `IsUnlocked (0)`, Odin wait, stages 207-210 in `BOOTCHAIN-STATUS.md`). The RPMB key is generated and held by TZ (BKSecApp/VaultKeeper); the guest never sends `PROGRAM_AUTH_KEY` in the emulator, and the provisioning gate that would make TZ program its key is unidentified. Four paths were considered; path 3 is implemented and used, paths 1 and 2 are documented for anyone who wants them, path 2 is deferred until after the delivered GSI.

## Path 1: learn TZ's derived RPMB key

Reverse-engineer the BKSecApp key derivation from emulated fuse inputs, recover the exact key TZ uses, then MAC result frames correctly and seed any `DeviceInfo` content.

Not pursued further: it is proprietary TZ reverse engineering against a moving target, the derivation inputs on real hardware include per-device secrets the emulator does not have, and success would prove little about stock behaviour beyond this one key. Anyone choosing it should start from the stage 208/209 evidence: `LoadBKSecApp` succeeds, `bksecapp_send_cmd cmd_id=37` is the failing call, guest RPMB traffic is `READ_WRITE_COUNTER` frames only.

## Path 2: make TZ provision its own key (stock-faithful, deferred)

Satisfy, evidence-backed, whatever gate stops BKSecApp from programming its key into the RPMB W-LUN, so provisioning, MACs, and `DeviceInfo` consumption are all real stock behaviour. This is the only stock-faithful path.

Not pursued further now: stage 210 modelled the QFPROM corrected-region mirror (real fidelity, kept) and the gate still did not open; remaining candidates are factory fuse rows beyond sec.elf, the security-control region at 0x786000, or BKSecApp internal state, none identified evidence-backed, and guessed fuse values are not modelled. Deferred until after the delivered GSI; recorded in Droidius `docs/STATUS.md` deferred list and ledger stage 213.

## Path 3: relax emulated UFS RPMB to accept any MAC (chosen)

The deviation lives in our device model, not in ABL/TZ: the emulated UFS RPMB W-LUN stops verifying request-frame MACs. ABL and TZ run unmodified. This is an option on the UFS drive, off by default; stock behaviour is the default.

### Parameters

- `-global sysbus-ufs.rpmb-accept-any-mac=on` (or device property `rpmb-accept-any-mac=true`): enable the deviation. Implies `rpmb=on`. `rpmb-accept-any-key` is a deprecated alias (stage 208 name).
- `-global sysbus-ufs.rpmb-seed=<file>`: load a host file into RPMB region 0 at realize (e.g. a `DeviceInfo` blob with `is_unlocked=1`). Separate explicit option, never implied by accept-any-mac. Seeding is itself a labelled deviation: the content is host-supplied, not device state.
- Machine quirk `ufs-rpmb-wlun` enables the W-LUN model itself (`lu_enable=1`, SECURITY PROTOCOL IN/OUT); it implies neither seed nor accept-any-mac.

### Behaviour when on

- No-key gate dropped: counter reads, auth reads, and auth writes succeed without a programmed key.
- Request MACs are not verified; the write-counter check on auth writes is not enforced.
- Write counter still increments once per accepted auth write and is reported in result frames.
- Result frames are MAC'd only when the model knows a key (guest-programmed). With an unknown TZ key the result MAC field echoes the request frame's MAC field, so a guest that MAC'd its request sees a MAC it produced itself; a guest verifying result MACs over the result content can still reject the frame, and that rejection is stock guest behaviour, reported not hidden.
- Realize logs a warning naming the deviation; vmstate carries a subsection pinning it, so a snapshot taken with it on loads with it on.

### Metrics

- Trace event `ufs_rpmb_frame` (region/req/addr/blkcnt/counter/result/key_set/any_mac; never key, data, or nonce) shows every frame the guest sends and the result returned.
- ABL seclog lines `IsUnlocked`, `RPMB_CHECK_PROV`, `bksecapp_send_cmd cmd_id=37` status are the acceptance metrics: the deviation is only useful if those move.

### Configuration example

```sh
-global sysbus-ufs.rpmb-seed=/work/oem/devinfo-unlocked.bin \
-global sysbus-ufs.rpmb-accept-any-mac=on
# plus machine quirk ufs-rpmb-wlun in the quirks list
```

## Path 4: provision our key and patch TZ/ABL in RAM

Program a model-chosen key into RPMB and patch TZ/ABL in RAM so the guest accepts it (or skips the check). Not pursued: it modifies the very firmware whose stock behaviour the emulator exists to prove, so a boot through it proves less than path 3, where only our storage model deviates and every guest instruction is stock.
