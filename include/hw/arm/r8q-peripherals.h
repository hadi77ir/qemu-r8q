/*
 * Samsung Galaxy S20 FE 5G (r8q, SM8250/kona) peripheral models.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Worker D deliverable.  The machine/SoC worker calls
 * r8q_peripherals_init() once, after the GIC exists.  Everything here is
 * created as sysbus devices and mapped into system memory; no device
 * needs to be instantiated by the machine code itself.
 *
 * Honesty rules for this file (Augustus: "match r8q drivers ...
 * functional where feasible, truthful stub logging elsewhere"):
 *
 *  - Addresses/SPI numbers taken from the r8q DTB memory map in
 *    R8Q-RESEARCH.md (design notes) are marked [DTB].
 *  - Devices whose real interface is I2C/SPI/PCIe firmware (touch,
 *    charger, fingerprint, NFC, sensors, audio codec, camera ISP) get
 *    an INVENTED, documented MMIO "bring-up harness" register map in a
 *    free window (0x70000000+).  These maps are NOT hardware-accurate
 *    and no stock driver will talk to them; they exist so a harness /
 *    future driver shim can exercise the functional core (touch input,
 *    PCM playback, synthetic camera frames) today.  Every such device
 *    says so in its log output and in the comments below.
 *  - Pure stubs log every access with the device name via
 *    qemu_log_mask(LOG_UNIMP, ...) and are mapped at overlap priority
 *    -1000, so a real model added later (or by another worker) mapped
 *    at the same address transparently wins.
 */
#ifndef HW_ARM_R8Q_PERIPHERALS_H
#define HW_ARM_R8Q_PERIPHERALS_H

#include "system/memory.h"
#include "hw/core/irq.h"

/*
 * r8q_peripherals_init:
 * @sysmem: system memory region (currently unused except as a sanity
 *          anchor; devices map via sysbus, which targets system memory).
 *          Kept in the signature so the machine worker can pass what it
 *          has and so a future alias-based framebuffer can use it.
 * @spi:    array of GIC SPI irq lines, spi[i] = GIC SPI i
 *          (INTID i + 32), or NULL for "no interrupts wired".
 *          If non-NULL it MUST have at least R8Q_PERIPH_SPI_MIN entries;
 *          the highest SPI used below is R8Q_SPI_CAMERA (303), next to
 *          the documented KGSL SPI 0x12c = 300 [DTB], so any array sized
 *          for the DTB map (>= 0x2a2 entries for the GPU SMMU) is fine.
 */
#define R8Q_PERIPH_SPI_MIN 320
void r8q_peripherals_init(MemoryRegion *sysmem, qemu_irq *spi);

/* ------------------------------------------------------------------ */
/* Display: S6E3FC3 panel (1080x2400) behind MDSS/SDE + DSI [DTB]     */
/* ------------------------------------------------------------------ */
#define R8Q_MDSS_BASE        0x0ae00000ULL /* [DTB] size 0x84208     */
#define R8Q_MDSS_SIZE        0x00085000ULL /* rounded, < DISPCC      */
#define R8Q_SPI_MDSS         0x53          /* [DTB] 83               */
/* cont-splash framebuffer reserved in DRAM by ABL [DTB] */
#define R8Q_SPLASH_FB_BASE   0x9c000000ULL
#define R8Q_SPLASH_FB_SIZE   0x02300000ULL
#define R8Q_PANEL_WIDTH      1080
#define R8Q_PANEL_HEIGHT     2400
#define R8Q_PANEL_BPP        4             /* 32bpp                  */
#define R8Q_PANEL_STRIDE     (R8Q_PANEL_WIDTH * R8Q_PANEL_BPP)
/*
 * The framebuffer is a dedicated RAM region mapped over the splash
 * carve-out at overlap priority 1 (shadowing whatever DRAM the machine
 * put there).  Guest writes to 0x9c000000 land in this RAM and the
 * graphic console scans it out directly (zero-copy pixman surface), so
 * ABL splash / a simplefb-style kernel driver writing XRGB/RGBA pixels
 * there is visible.  It is NOT part of the machine RAM block (no
 * migration/balloon accounting) -- coordinator note.
 *
 * MDSS register window: logging stub + a few invented harness regs at
 * the very end of the window (real MDSS regs are NOT modelled; reads
 * return stored values, initially 0, and log as unimplemented):
 *   +0x84000 FB_FORMAT  rw  0=RGBA8888 bytes (default, Android),
 *                           1=BGRA8888 bytes, 2=XRGB8888 (LE word)
 *   +0x84004 PANEL_ID   ro  'S6E3' (0x53364533) -- panel label only
 *   +0x84008 FB_WIDTH   ro  1080
 *   +0x8400c FB_HEIGHT  ro  2400
 *   +0x84010 FB_BASE_LO ro  low 32 bits of R8Q_SPLASH_FB_BASE
 *   +0x84014 VSYNC_COUNT ro frames presented by gfx_update
 *   +0x84018 IRQ_STATUS rw  bit0: vsync (set on each gfx_update if
 *                           IRQ_ENABLE bit0; write-1-to-clear)
 *   +0x8401c IRQ_ENABLE rw  bit0: raise SPI 83 on vsync
 */
#define R8Q_MDSS_HARNESS_OFF 0x84000ULL
/* DSI controllers (kona-sde.dtsi): ctrl0 0xae94000/0x400,
 * ctrl1 0xae96000/0x400 -- outside the MDSS window above,
 * previously catch-all ACK regfile.  Panel-ID read surface
 * modelled only under dsi-panel-id-{stm,zinitix} quirks;
 * quirk-off this region is a plain stored regfile. */
#define R8Q_DSI_BASE         0x0ae94000ULL
#define R8Q_DSI_REGION_SIZE  0x2400ULL /* ctrl0 + gap + ctrl1 */

/* ------------------------------------------------------------------ */
/* Invented harness window: 0x70000000..0x700fffff.                   */
/* Free per the DTB map (PCIe config windows 0x60000000/0x64000000,   */
/* DRAM at 0x80000000); nothing in the notes occupies it.  All maps   */
/* below are invented for bring-up, NOT hardware register maps.       */
/* ------------------------------------------------------------------ */
#define R8Q_HARNESS_BASE     0x70000000ULL

/* Touch: FTS5CU56A (real part: I2C/SPI + TLMM GPIO irq).  Functional
 * core: QEMU absolute-pointer input handler -> last x/y/pressure +
 * irq.  SPI 0xd0 is the TLMM summary irq [DTB] -- placeholder: if the
 * TLMM model also drives SPI 208 the coordinator must pick another
 * line for one of them (level irq, two drivers would fight). */
#define R8Q_TOUCH_BASE       (R8Q_HARNESS_BASE + 0x00000)
#define R8Q_TOUCH_SIZE       0x1000ULL
#define R8Q_SPI_TOUCH        0xd0          /* [DTB] TLMM, placeholder */
/* invented regs:
 *   +0x00 ID        ro  'FTS5' 0x46545335
 *   +0x04 STATUS    ro  bit0: touch down, bit1: event pending
 *   +0x08 X         ro  0..1079
 *   +0x0c Y         ro  0..2399
 *   +0x10 PRESSURE  ro  0..255 (255 while down, 0 when up; QEMU
 *                       pointer has no real pressure)
 *   +0x14 EVENT_SEQ ro  increments per input sync
 *   +0x18 IRQ_ACK   wo  write 1: clear pending + deassert irq
 *   +0x1c MAX_X     ro  1079
 *   +0x20 MAX_Y     ro  2399
 */

/* Audio: CS35L41 amp + WCD938x codec (real: I2C/SoundWire + ADSP).
 * Functional core: PCM ring in guest RAM -> QEMU audio backend.
 * SPI invented (next to KGSL's documented 300). */
#define R8Q_AUDIO_BASE       (R8Q_HARNESS_BASE + 0x10000)
#define R8Q_AUDIO_SIZE       0x1000ULL
#define R8Q_SPI_AUDIO        302           /* invented placeholder   */
/* invented regs (S16LE PCM):
 *   +0x00 ID         ro  'CS35' 0x43533335
 *   +0x04 CTRL       rw  bit0: run (start/stop DMA playback)
 *   +0x08 STATUS     ro  bit0: running, bit1: backend voice open,
 *                        bit2: period irq pending
 *   +0x0c DMA_ADDR_LO rw ring base in guest RAM (4-byte aligned)
 *   +0x10 DMA_ADDR_HI rw
 *   +0x14 DMA_LEN    rw  ring length in bytes (multiple of period)
 *   +0x18 PERIOD     rw  bytes per period / irq (default 4096)
 *   +0x1c POS        ro  byte offset of next byte to play in ring
 *   +0x20 RATE       rw  sample rate Hz (default 48000; applied on
 *                        next CTRL 0->1 transition)
 *   +0x24 CHANNELS   rw  1 or 2 (default 2)
 *   +0x28 IRQ_ACK    wo  write 1: clear period irq
 *   +0x2c VOLUME     rw  0..255 (default 255; stored + applied)
 * Playback model: a 10 ms virtual timer copies up to one period from
 * the ring into the audio backend and raises the irq per period
 * crossed.  It is a harness, not sample-accurate DMA.
 */

/* Camera: imx616 / s5k3l6 / imx555 / hi847 sensors behind CAMSS ISP
 * (real: CSI-2 + I2C).  Functional core: synthetic frame generator
 * writing a test pattern into a guest RAM buffer.  SPI invented. */
#define R8Q_CAMERA_BASE      (R8Q_HARNESS_BASE + 0x20000)
#define R8Q_CAMERA_SIZE      0x1000ULL
#define R8Q_SPI_CAMERA       303           /* invented placeholder   */
/* invented regs:
 *   +0x00 ID          ro  'CAM0' 0x43414d30
 *   +0x04 CTRL        rw  bit0: run (generate frames at FPS),
 *                         bit1: single-shot (write 1, self-clearing)
 *   +0x08 STATUS      ro  bit0: running, bit1: frame-done irq pending
 *   +0x0c BUF_ADDR_LO rw  frame buffer in guest RAM
 *   +0x10 BUF_ADDR_HI rw
 *   +0x14 WIDTH       rw  pixels (default 640, max 4096)
 *   +0x18 HEIGHT      rw  pixels (default 480, max 4096)
 *   +0x1c STRIDE      rw  bytes/row (default WIDTH*4)
 *   +0x20 FRAME_COUNT ro  frames generated since reset
 *   +0x24 SENSOR      rw  0=imx616 1=s5k3l6 2=imx555 3=hi847
 *                         (label only; pattern identical, tint differs)
 *   +0x28 IRQ_ACK     wo  write 1: clear frame-done irq
 *   +0x2c FPS         rw  frames/sec when running (default 30, 1..120)
 * Pattern: RGBA8888 gradient (R=x, G=y, B=frame&0xff) with the frame
 * counter encoded in the first row's pixels -- enough for a harness to
 * verify DMA + frame progression.  NOT a sensor/ISP model.
 */

/* ------------------------------------------------------------------ */
/* Truthful stubs (own logging stub, name property, priority -1000)   */
/* ------------------------------------------------------------------ */
/* QCA6390 Wi-Fi/BT: PCIe0 [DTB ctrl + config window; window size is
 * an assumption -- notes give base only, 16 MiB stays clear of the
 * modem window at 0x64000000].  No PCIe function is modelled: config
 * reads return the stub regfile (0), which a PCIe enumerator would
 * read as "no device" -- truthful for now. */
#define R8Q_QCA6390_CTRL     0x01c00000ULL /* [DTB] PCIe0            */
#define R8Q_QCA6390_CTRL_SZ  0x3000ULL
#define R8Q_QCA6390_WIN      0x60000000ULL /* [DTB]                  */
#define R8Q_QCA6390_WIN_SZ   0x01000000ULL /* assumed                */
/* SDX55 modem: PCIe1 ctrl + MHI window [bases as assigned; NOTE the
 * design notes list config windows 0x60000000/0x40000000/0x64000000
 * for PCIe0/1/2 respectively, which would put 0x64000000 on PCIe2
 * (ctrl 0x1c10000), and sm8250.c stubs it that way.  Coordinator to
 * confirm which root complex the modem hangs off; the stub is
 * priority -1000 either way, so both namings coexist and log.]
 * No modem firmware, no MHI, no GLINK -- accesses log. */
#define R8Q_SDX55_CTRL       0x01c08000ULL /* [DTB] PCIe1            */
#define R8Q_SDX55_CTRL_SZ    0x3000ULL
#define R8Q_SDX55_WIN        0x64000000ULL /* [DTB]                  */
#define R8Q_SDX55_WIN_SZ     0x01000000ULL /* assumed                */
/* KGSL Adreno 650 GPU [DTB].  No GPU execution; zap-shader/TZ auth
 * not modelled.  SPI 0x12c documented but never raised by the stub. */
#define R8Q_KGSL_BASE        0x03d00000ULL /* [DTB]                  */
#define R8Q_KGSL_SIZE        0x40000ULL
#define R8Q_SPI_KGSL         0x12c         /* [DTB] 300, unused      */
/* Clock controllers [DTB]: register file only, no clock gating. */
#define R8Q_CAMCC_BASE       0x0ad00000ULL
#define R8Q_VIDEOCC_BASE     0x0abf0000ULL
#define R8Q_CC_SIZE          0x10000ULL
/* Harness-window stubs for I2C/SPI parts (invented addresses):
 *   MAX77705 charger/fuel-gauge: +0x08 battery % (87), +0x0c mV
 *     (4120), +0x10 status (bit0 charging=0, bit1 present=1)
 *   SLPI sensors: +0x08.. accel xyz mg (0,0,1000), +0x14.. gyro
 *     mdps (0,0,0), +0x20 light lux (120), +0x24 proximity (0=far)
 *   fingerprint GW9558 / NFC SN100U: ID + status 0 (not enrolled /
 *     no field) -- reads beyond the common stub header return 0.
 * Common stub header: +0x00 'R8QS', +0x04 kind, +0x08.. kind values,
 * writes stored in a 4 KiB regfile and read back. */
#define R8Q_MAX77705_BASE    (R8Q_HARNESS_BASE + 0x30000)
#define R8Q_FINGERPRINT_BASE (R8Q_HARNESS_BASE + 0x40000)
#define R8Q_NFC_BASE         (R8Q_HARNESS_BASE + 0x50000)
#define R8Q_SLPI_BASE        (R8Q_HARNESS_BASE + 0x60000)
#define R8Q_STUB_HARNESS_SZ  0x1000ULL

#endif /* HW_ARM_R8Q_PERIPHERALS_H */
