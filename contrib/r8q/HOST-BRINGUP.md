# r8q host bring-up checklist (Augustus x86_64 / 16 GiB host)

What the existing Droidius host container
(`droidius-host/`: Debian trixie-slim, `mem_limit: 14g`, `./work:/work`
on the 160 GB disk, SSH on `127.0.0.1:2222` via Tailscale) needs added
so it can **build this QEMU fork and run the `r8q` machine with
display/touch/audio**, not just run Debian's stock `qemu-system-arm`.
Deltas are additive; nothing below removes or replaces what is there.

Status key: `[ ]` to do on the host, `[x]` already true in the shipped
container. Sizes measured on the dev VM: source tree 171 MiB + `.git`
45 MiB, one aarch64-softmmu build dir 457 MiB (headless config; a
fuller config is larger, budget 2 GiB).

## 1. Already in the container (no change)

- [x] `qemu-system-arm`, `qemu-utils`, `qemu-efi-aarch64` (stock QEMU
      for reference/virt proofs; the fork is built from source, §3)
- [x] `gcc-aarch64-linux-gnu`, `build-essential`, `clang`,
      `ninja-build`, `cmake`, `pkg-config`, `git`, `python3`
- [x] Mesa/VirGL *runtime* (`libgl1-mesa-dri`, `mesa-vulkan-drivers`,
      `libvirglrenderer1`, `libegl1`, `libgbm1`,
      `qemu-system-modules-opengl`) — enough to *run* GL, not to
      *compile* against it (§2)
- [x] `tmux`/`screen`, SSH key-only login, `work/` volume layout,
      `seccomp=unconfined` + `SYS_ADMIN` (userns proofs)
- [x] Go 1.27.5 + optional NDK r29 (Droidius builder; unused by QEMU)

## 2. Dockerfile delta: QEMU build dependencies

Append to the existing `apt-get install` list (or add a second
`RUN apt-get update && apt-get install -y --no-install-recommends …`
layer after it). Grouped by what breaks without them:

```dockerfile
# --- qemu-r8q build deps (see contrib/r8q/HOST-BRINGUP.md) ---
RUN apt-get update && apt-get install -y --no-install-recommends \
    meson python3-venv python3-pip \
    libglib2.0-dev libpixman-1-dev libfdt-dev flex bison \
    libcapstone-dev \
    libaio-dev liburing-dev libnuma-dev libseccomp-dev \
    libslirp-dev \
    libgtk-3-dev libsdl2-dev libvncserver-dev \
    libpulse-dev libasound2-dev \
    libvirglrenderer-dev libepoxy-dev libdrm-dev libgbm-dev \
    libegl-dev libgles-dev \
    libusb-1.0-0-dev libusbredirparser-dev \
    libgnutls28-dev libcurl4-gnutls-dev \
    device-tree-compiler gdb-multiarch ccache \
 && rm -rf /var/lib/apt/lists/*
```

Why each group:

| Packages | Needed for |
|---|---|
| `meson python3-venv` | QEMU 11.1 needs meson ≥ 1.5.0; configure creates its own venv, which needs `python3-venv` (ensurepip) or it fails/slow-paths. Verify `meson --version` after build; if trixie's is ever too old, `pip install meson` into a venv and put it first on `PATH`. |
| `libglib2.0-dev libpixman-1-dev libfdt-dev flex bison` | Hard requirements: GLib, pixman (display surface), libfdt (DTB), lexer/parser generators. Build stops without these. |
| `libcapstone-dev` | Disassembly in monitor/gdbstub (`-d in_asm`); optional but wanted for boot-chain tracing. |
| `libaio-dev liburing-dev libnuma-dev libseccomp-dev` | Block AIO/io_uring, NUMA, seccomp sandbox. Optional; cheap. |
| `libslirp-dev` | User-mode networking (`-netdev user`) for virtio-net dev fallback. Without it, no slirp. |
| `libgtk-3-dev libsdl2-dev libvncserver-dev` | Display backends. VNC is the primary path over Tailscale (§5); GTK/SDL for a local session. The dev-VM build has all three disabled — the host should not. |
| `libpulse-dev libasound2-dev` | Audio backends for the r8q PCM harness (`-audiodev pa`/`alsa`). Without them only `none`/`wav` exist. |
| `libvirglrenderer-dev libepoxy-dev libdrm-dev libgbm-dev libegl-dev libgles-dev` | `virtio-gpu-gl` / egl-headless / Venus compile side (runtime libs already present). |
| `libusb-1.0-0-dev libusbredirparser-dev` | USB host passthrough + redirection (Odin/fastboot stage later; DWC3 is still a stub). |
| `libgnutls28-dev libcurl4-gnutls-dev` | TLS/curl block + VNC crypto; QEMU warns/degrades without. |
| `device-tree-compiler gdb-multiarch ccache` | `dtc` for dev DTBs, aarch64 gdb for `-s -S`, ccache to keep rebuilds inside the RAM/disk budget. |

Not needed: Rust (`rust` option defaults disabled in 11.1), docs
toolchain (build with `--disable-docs`), `qemu-system-x86` (guest is
aarch64; host arch is irrelevant under TCG).

## 3. Compose delta

Ready-made override: [`host/docker-compose.r8q.yml`](host/docker-compose.r8q.yml)

```sh
docker compose -f docker-compose.yml \
               -f /path/to/qemu-r8q/contrib/r8q/host/docker-compose.r8q.yml \
               up -d --build
```

What it adds, and the checks before first start:

- [ ] `shm_size: 1gb` — 1080×2400 surface + virgl exceed the 64 MiB
      default `/dev/shm`.
- [ ] `/dev/dri` device — **only if the host has it**; compose refuses
      to start listing an absent device. Check `ls /dev/dri` on host.
- [ ] `/dev/snd` device — same caveat; skip if no host audio
      (`-audiodev wav` capture still verifies the harness, §5).
- [ ] `group_add` with **host numeric GIDs** for `render`/`video`/
      `audio` (`getent group render video audio` on the host).
      Names would resolve against the container's `/etc/group` and
      silently not match.
- [ ] Ports `127.0.0.1:5900` (VNC) and `127.0.0.1:1234` (gdbstub),
      loopback only, reached through the Tailscale SSH tunnel.
      **Never publish VNC/gdb beyond loopback** — neither has real
      auth (VNC password is not a boundary).
- [ ] Keep `mem_limit: 14g`. Do **not** raise it to 16g: the host OS +
      Docker + page cache need the remainder, and §6 budgets inside
      14 GiB.
- [ ] `/dev/kvm` deliberately **not** added: an aarch64 guest on an
      x86_64 host is TCG-only, KVM cannot accelerate it. Add only if
      x86 guests share the container.
- [ ] `/dev/bus/usb`, `/dev/net/tun` left commented until the
      Odin-gadget / tap stages actually need them.

## 4. Clone + build (inside container, on the 160 GB disk)

```sh
mkdir -p /work/repo && cd /work/repo
git clone <qemu-r8q remote> qemu-r8q   # branch: droidius-r8q
cd qemu-r8q && git checkout droidius-r8q
mkdir build && cd build
../configure --target-list=aarch64-softmmu \
    --enable-gtk --enable-sdl --enable-vnc \
    --enable-slirp --enable-virglrenderer --enable-opengl \
    --audio-drv-list=pa,alsa \
    --disable-docs --disable-werror
ninja -j"$(nproc)"
```

- [ ] `meson` on `PATH` inside the container (`ninja` alone fails at
      regeneration with "Could not detect Ninja" if meson re-runs
      without its venv/ninja visible — keep the apt `ninja-build`).
- [ ] Build while no 8 GiB guest is running (§6); link steps are the
      RAM peak. `ccache` on (`export CC="ccache cc"`) for rebuilds.
- [ ] Expected warning, not an error:
      `sm8250: no cortex-a77 CPU model … modelling Kryo 585 Gold/Prime
      cores as cortex-a76`.

## 5. Run recipes (display / touch / audio / camera harness)

Headless bring-up (serial console, no display):

```sh
./qemu-system-aarch64 -M r8q -m 4G -smp 8 \
    -kernel Image -dtb sm8250-r8q-dev.dtb \
    -append "earlycon=pl011,mmio32,0x0b108000 console=ttyAMA0" \
    -drive file=rootfs.img,format=raw,if=none,id=ufsroot \
    -device ufs-lu,bus=ufs0,drive=ufsroot,lun=0 \
    -serial mon:stdio -display none -d unimp
```

Display + touch over VNC (panel 1080×2400; VNC pointer = touch):

```sh
./qemu-system-aarch64 -M r8q -m 4G -smp 8 \
    -kernel Image -dtb sm8250-r8q-dev.dtb \
    -vnc 127.0.0.1:0,password=on \
    -monitor stdio -serial none
# from your machine: ssh -L 5900:127.0.0.1:5900 <host>, then VNC to localhost:5900
```

Audio harness to host speakers, or to a WAV file for verification
(the device has no `audiodev` property wired by the machine; it picks
the **default** backend, i.e. the first `-audiodev`):

```sh
-audiodev pa,id=aud0            # host PulseAudio/PipeWire via /dev/snd + socket
-audiodev wav,id=aud0,path=/work/images/r8q-audio.wav   # capture, no device needed
-audiodev none,id=aud0          # consume + drop; POS/IRQ still advance
```

Notes that bite otherwise:

- `-m` must exceed ~512 MiB or the splash-FB carve-out
  (`0x9c000000`, 35 MiB) has no DRAM behind it; default is the full
  8 GiB SKU.
- `-display none` still creates the graphic console: QMP
  `screendump` works headless and is how the qtest verifies scanout.
- Touch/audio/camera register maps at `0x70000000+` are **invented
  harness maps**, not hardware maps (real parts: I2C/SPI/SoundWire/
  CSI-2). No stock driver talks to them; they exist for a harness /
  shim driver. Camera frames are synthetic (gradient + frame counter).
- Touch IRQ is SPI `0xd0`, the TLMM summary line, as a placeholder —
  if/when a TLMM model drives it too, one of them must move.

## 6. Resource budget (16 GiB host, 14 GiB container limit)

| Consumer | Budget |
|---|---|
| Guest RAM (default `-m 8G`) | 8 GiB + 35 MiB splash FB + device overhead |
| Guest RAM (dev default `-m 4G`) | 4 GiB — use this unless testing the 8 GiB SKU layout |
| QEMU build (`ninja -j$(nproc)`, link peak) | ~2–4 GiB transient; never concurrent with an 8 GiB guest |
| Droidius builder / NDK / IPSW extraction | rest of the 14 GiB; extraction is the other peak |
| Disk (`/work`, 160 GB) | tree+build ~2 GiB, UFS LUN images sparse (example ~11.6 GB apparent / 151 MB on disk), IPSW 11.44 GB + extracted system dominates |

Rule of thumb: **build or boot-big, not both at once.**

## 7. Verification checklist (expected results)

Run inside the container after §4; all of these pass on the dev VM:

- [ ] `./qemu-system-aarch64 -machine help | grep r8q`
      → `r8q  Samsung Galaxy S20 FE 5G (SM-G781B, r8q, SM8250)`
- [ ] `meson test --no-rebuild qtest-aarch64/r8q-test` in `build/`
      → 37/37 subtests (topology, display/touch/audio/camera
      harness, stubs, sysbus-ufs, quirk preset/vmstate pins)
- [ ] `python3 contrib/r8q/test_make_ufs_image.py` → 13 tests OK
- [ ] Monitor probe (`-M r8q -m 512M -display none -monitor stdio`):
      `xp /4wx 0x1d84000` → CAP `0x0107021f`, VER `0x410`;
      `xp /4wx 0x70000000` → `0x46545335` ('FTS5');
      `xp /4wx 0x70010000` → `0x43533335` ('CS35');
      `xp /4wx 0x70020000` → `0x43414d30` ('CAM0');
      `xp /8wx 0xae84000` → panel `0x53364533`, 1080, 2400,
      FB base `0x9c000000`
- [ ] No-audiodev probe (the one path qtest cannot reach, since
      libqtest injects `-audio none`): start with **no** `-audiodev`;
      machine must still boot (audio is best-effort, never fails
      init). If no default backend can be created it logs
      `r8q-audio-cs35l41: no audio backend … PCM will be consumed
      and dropped` under `-d unimp`; if a default backend exists,
      the harness simply uses it.
- [ ] VNC: connect through the SSH tunnel, see the 1080×2400 panel,
      pointer press registers as touch (guest harness / `-d unimp`
      IRQ activity).
- [ ] `python3 contrib/r8q/make-ufs-image.py --verify -o <lun.img>`
      → `GPT primary+backup CRCs OK` before attaching any LUN.

## 8. Explicitly not in this checklist

Stock boot chain (PBL/XBL/TZ/HYP/ABL), RPMh, GENI UART, DWC3 gadget,
PCIe Wi-Fi/modem, KGSL — separate tracks; the machine stubs those
truthfully (`-d unimp` logs) and this checklist only covers building
and running what exists today.

## 9. Stock boot to system_server (stage 89, faster host)

The dev cell (1.5 CPU) cannot finish zygote preload: stage 89
resume (slowhost, smp4, shift3, cap 2400) froze at guest
t=333.4 with zygote/SurfaceFlinger/BootAnimation alive, no
preload timeout, system_server/boot_completed not reached, and
no MMIO hotspot left (apss-clk reads 2, catch-all ~0.4M) --
pure single-thread icount TCG throughput.  Do not patch the
stock 30000 ms preload timeout.  On the EliteDesk (i5-10400,
32 GiB) or x86_64/16 GiB host the same resume has several
times the single-thread TCG budget.

Use the slowhost preset, not plain stock: it carries CNTFRQ
dilation plus ack-ram and APSS timer batching (stages 86-89);
plain stock reintroduces ~95M catch-all ack traps.  The
resolved quirk set is pinned in vmstate, so the snapshot and
`--quirks` must match exactly; a mismatch fails vmstate load
-- recapture (684 s on the cell), do not tweak flags around it.

Ingredients are user-supplied stock material, never in this
repo.  Copy privately (rsync/scp over Tailscale), preserving
sparseness (disk.img is 32 GB apparent, sparse):

```sh
mkdir -p ~/ingredients/r8q-stock/bl
rsync -aS --info=progress2 \
  <dev>:~/workspace/ingredients/r8q-stock/ufs-disk-32g-persist \
  <dev>:~/workspace/ingredients/r8q-stock/kernel-entry-smp4-slowhost89.vmstate.gz \
  ~/ingredients/r8q-stock/
rsync -a <dev>:~/workspace/ingredients/r8q-stock/bl/xbl.elf \
  ~/ingredients/r8q-stock/bl/
sha256sum ~/ingredients/r8q-stock/kernel-entry-smp4-slowhost89.vmstate.gz
# 204f9ff4ff68b7176e476af87a9693d53586b689fd0e1e02c0e0e20941bf5e95
# keep a pristine fallback before the first persistent run:
cp -a --sparse=always ~/ingredients/r8q-stock/ufs-disk-32g-persist \
  ~/ingredients/r8q-stock/ufs-disk-32g-persist.pristine
```

The persistent disk carries first-boot caches (decompressed
APEXes, dexopt/FBE state); resume it persistent so caches keep
compounding -- snapshot mode discards them.  One writer only:
never run two resumes against the same persistent directory.

Preflight first (seconds, guest not started, disk untouched;
fails on missing ingredients, snapshot hash, geometry slices,
or a quirks spec this binary rejects):

```sh
cd ~/qemu-r8q   # branch droidius-r8q, built per section 4
python3 contrib/r8q/r8q-snapshot.py check \
  --qemu $PWD/build/qemu-system-aarch64 \
  --ingredients ~/ingredients/r8q-stock \
  --snapshot ~/ingredients/r8q-stock/kernel-entry-smp4-slowhost89.vmstate.gz \
  --snapshot-sha256 204f9ff4ff68b7176e476af87a9693d53586b689fd0e1e02c0e0e20941bf5e95 \
  --ufs-disk ~/ingredients/r8q-stock/ufs-disk-32g-persist \
  --ufs-mode persistent --smp 4 --icount-shift 3 \
  --quirks stock-hyj1-slowhost \
  --no-breakpoints --poll 15 --cap 1700 --after-init 100000
```

Then resume with the same arguments:

```sh
timeout 1800 python3 contrib/r8q/r8q-snapshot.py resume \
  --qemu $PWD/build/qemu-system-aarch64 \
  --ingredients ~/ingredients/r8q-stock \
  --snapshot ~/ingredients/r8q-stock/kernel-entry-smp4-slowhost89.vmstate.gz \
  --ufs-disk ~/ingredients/r8q-stock/ufs-disk-32g-persist \
  --ufs-mode persistent --smp 4 --icount-shift 3 \
  --quirks stock-hyj1-slowhost \
  --no-breakpoints --poll 15 --cap 1700 --after-init 100000
```

Success markers in the runner output: `starting service
'surfaceflinger'`, BootAnimation comm, then
`sys.boot_completed=1` (runner stops itself there).  Report
guest t of zygote start, SF start and boot_completed, plus
wall time.  If preload still times out, report the zygote
timeout line and guest t at cap; the next lever is host
throughput, not guest patches.

Measured non-levers, do not add: MTTCG/no-icount
(`thread=multi,tb-size=1024`) was worse on the cell (stage 86:
guest clock tracks wall, early-init hung); `tb-size=512` under
icount was worse in a bounded A/B (2026-12-23, snapshot-mode
disk, cap 210 s: guest t=183.3 vs 199.5 default, single
sample each).  icount shift3 is the working point (shift2
starves timers, stage 86).
