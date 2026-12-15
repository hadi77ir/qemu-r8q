# r8q stock bootchain: fetch status and inventory

Date: 2026-12-15 (worker C). Device: Augustus's SM-G781B/DS,
AP/CP `G781BXXSIHYJ1`, CSC `G781BOLMIHYJ1` (multi-CSC **OLM**).
No Samsung/Qualcomm/Apple binaries in this repo, ever: stock images
live outside it (`~/workspace/ingredients/r8q-stock/`), only
names/sizes/hashes/provenance are recorded here.

## Fetch outcome: NOT fetched yet (exact state)

BL-only selective fetch was attempted; it did **not** complete and no
BL file exists locally. What was established, in order:

1. `samloader` was not installed. Installed samloader-rs **2.2.0**
   prebuilt linux-x86_64 from the official GitHub release into
   `~/workspace/tools/samloader-rs/`; zip sha256 verified against the
   release digest
   (`f6029dcce75b8a66acc1975529085c53903f7cdb35505e0ac0a973f2652480ff`).
   No IMEI/serial is required by this tool (identifier-free FUS
   requests since PR #1, merged 2026-03-09) and none was used.
2. `samloader check-update --model SM-G781B --region OLM` **panics**:
   `Failed to parse version.xml` (and `history.xml` without `--all`).
   Cause: OLM is the multi-CSC package code, not a FUS sales code;
   FUS returns 403 AccessDenied for `firmware/OLM/SM-G781B/version.xml`.
   The OLM package covers sales codes GLB, XTC, MM1, SIN, STH, XSP,
   OPS, TEL, VAU, XSA, THL, XME; the BL component is identical for
   all of them.
3. `samloader check-update --model SM-G781B --region XSP --all`
   works and confirms FUS latest for the OLM family is exactly
   Augustus's build:
   `G781BXXSIHYJ1/G781BOLMIHYJ1/G781BXXSIHYJ1/G781BXXSIHYJ1`.
   (A HYJ4 build is mentioned by third-party listings for some CSC
   families; FUS still serves HYJ1 as latest for XSP/OLM, and HYJ1
   is the target matching the device.)
4. **Blocker in the released tool:** samloader 2.2.0's `download`
   subcommand has no `--select` flag (verified in `--help`); selective
   component extraction exists only on upstream `main`, unreleased,
   and there is no Rust toolchain on this host to build it. A plain
   `samloader download` would pull the full ~7.04 GB package, which
   is out of bandwidth budget, so it was not run.
5. Workaround attempted: a minimal protocol-equivalent ranged client
   (`~/workspace/tools/samloader-rs/fus-bl-fetch.py`, outside this
   repo; FUS auth + BinaryInform + HTTP Range + AES-128-ECB decrypt,
   following the samloader-rs `fus` crate) that fetches only the zip
   central directory and the `BL_*` entry's byte range (~75 MB).
   BinaryInform succeeded and matches published listings exactly:
   - file `SM-G781B_4_20251001194002_o0xpay1o67_fac.zip.enc4`
   - encrypted size 7,036,901,744 B, MODEL_PATH `/neofus/910/`,
     DEVICE_MODEL_TYPE 9, region XSP.
   The subsequent ranged download **timed out on the socket**
   (single connection, 120 s timeout) before writing any file, and
   the approval covering that download lapsed. Per instructions it
   was **not retried**. `~/workspace/ingredients/r8q-stock/` still
   contains only `BOOTCHAIN-RESEARCH.md`.

### To finish the fetch (needs Augustus's approval to retry)

Either (a) re-approve the ranged BL fetch (~75 MB; script above,
ideally with smaller chunks / parallel ranges / longer timeout), or
(b) approve installing a Rust toolchain to build samloader-rs main
and use `samloader download --model SM-G781B --region XSP --select bl`
(toolchain download is larger than the BL itself), or (c) Augustus
supplies the BL tar from a package he already has. Expected BL file
(from FUS package contents via public listings, unverified locally):
`BL_G781BXXSIHYJ1_G781BXXSIHYJ1_MQB101886612_REV00_user_low_ship_MULTI_CERT.tar.md5`,
74.59 MB.

## BL member inventory

**Not yet inventoried** — no BL tar has been obtained, so there are
no verified member sizes/hashes to record. The expected member set
(kona-generic, unverified for r8q) is tabulated in
`~/workspace/ingredients/r8q-stock/BOOTCHAIN-RESEARCH.md` §1:
`xbl`, `xbl_config`, `abl`, `tz`, `hyp`, `aop`, `devcfg`, `cmnlib`,
`cmnlib64`, `keymaster`, `qupfw`, `storsec`, `uefisecapp`, `imagefv`,
`vbmeta`, `up_param`, plus Samsung misc (`sec`, `apdp`, `msadp`,
`multiimgoem`, `multiimgqti`, `featenabler`, `vaultkeeper`?) —
usually as `*.elf.lz4` / `*.mbn.lz4` / `*.img.lz4` inside the tar.
Once fetched: `tar -tvf`, verify the appended `.md5`, extract outside
the repo, and record each member's size + sha256 here (hashes only).

First checks once BL lands (from BOOTCHAIN-RESEARCH.md §2/§4):
`readelf -Wl xbl.elf` (EDK2 segment load address, kona-generic
expectation `0x9fc00000`), `readelf -Wl abl.elf`, and the tar listing
against the expected set above.

## Locally verified ingredients (LineageOS, outside repo)

`~/workspace/ingredients/r8q/`, LineageOS 24.0 nightly 20261212 r8q:

| File | Size (B) | sha256 |
|---|---:|---|
| boot.img | 67,108,864 | `e1b37f10f55d520c8914fcabd2c939a2f103d257969722f927622a4776122579` |
| dtbo.img | 8,388,608 | `81fd68030207a7db3836f6e2352ab22f39bc80bdd8c77b0724dac37fd58e7c18` |
| recovery.img | 82,694,144 | `5a35be4a864eacfb9709d4f924076b726f18e4c8cb910cc4677bbfc59ac772dc` |
| vbmeta.img | 8,192 | `663e4e744406359d4fe5fb39b60aee79c2d07874d56e5786ff3c2879cfff2706` |
| super_empty.img | 4,644 | `1ba50b964ac6d8eefa5009456f358d530805658142cc921eec8bcf24c79792e3` |

Plus the 1.3 GB LineageOS zip. Stock `super` partition size
10,292,822,016 B (droidius docs/18). Stock bootchain partition
sizes/order are **not** verified until the BL tar / PIT is in hand;
`r8q-user-lun.example.json` marks its placeholders as such.
