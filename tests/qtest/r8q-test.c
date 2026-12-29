/*
 * QTest testcase for the r8q machine (Samsung Galaxy S20 FE 5G,
 * SM-G781B / SM8250) and its sysbus-ufs boot controller.
 *
 * Covers the invented bring-up harness register maps documented in
 * include/hw/arm/r8q-peripherals.h (display splash framebuffer,
 * touch, audio PCM ring, synthetic camera -- NOT hardware register
 * maps; the real parts sit behind I2C/SPI/SoundWire/CSI-2), the
 * truthful logging stubs, the SoC topology (CPUs/GIC/PL011/
 * virtio-mmio dev window), and a NOP-OUT + READ(10) transfer over
 * the sysbus UFS controller at 0x1d84000, which exercises the
 * system-address-space DMA path that the PCI ufs-test cannot reach.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <sys/socket.h>
#include <sys/un.h>
#include "libqtest-single.h"
#include "block/ufs.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"
#include "qemu/bswap.h"

/* SM8250 / r8q memory map (docs/system/arm/r8q.rst). */
#define DRAM_BASE        0x80000000ULL
#define GIC_DIST_BASE    0x17a00000ULL
#define UFS_BASE         0x01d84000ULL
#define MDSS_BASE        0x0ae00000ULL
#define MDSS_HARNESS     (MDSS_BASE + 0x84000)
#define SPLASH_FB_BASE   0x9c000000ULL
#define SPLASH_FB_SIZE   0x02300000ULL
#define PANEL_WIDTH      1080
#define PANEL_HEIGHT     2400
#define VIRTIO_MMIO_BASE 0x0b100000ULL
#define PL011_BASE       0x0b108000ULL

/* Invented harness window (see r8q-peripherals.h). */
#define TOUCH_BASE       0x70000000ULL
#define AUDIO_BASE       0x70010000ULL
#define CAMERA_BASE      0x70020000ULL
#define CHARGER_BASE     0x70030000ULL
#define FINGERPRINT_BASE 0x70040000ULL
#define NFC_BASE         0x70050000ULL
#define SLPI_BASE        0x70060000ULL

/*
 * Scratch guest RAM for DMA rings/buffers (inside DRAM, clear of
 * the splash framebuffer carve-out at DRAM + 0x1c000000).
 */
#define SCRATCH          (DRAM_BASE + 0x01000000)

static void r8q_start(const char *extra)
{
    g_autofree char *args = g_strdup_printf(
        "-machine r8q -m 512M -smp 2 -display none %s",
        extra ? extra : "");
    qtest_start(args);
}

/* ------------------------------------------------------------------ */
/* Machine topology                                                    */
/* ------------------------------------------------------------------ */

static void test_machine_topology(void)
{
    QDict *resp;
    QList *cpus;
    uint32_t typer;

    qtest_start("-machine r8q -m 512M -smp 8 -display none");

    /*
     * Not qtest_qmp_assert_success_ref(): it unwraps "return" as a
     * QDict, but query-cpus-fast returns a list.
     */
    resp = qtest_qmp(global_qtest, "{'execute': 'query-cpus-fast'}");
    g_assert(qdict_haskey(resp, "return"));
    cpus = qdict_get_qlist(resp, "return");
    g_assert_cmpuint(qlist_size(cpus), ==, 8);
    qobject_unref(resp);

    /*
     * GICv3 distributor: TYPER.ITLinesNumber encodes SPI count.
     * SM8250_NUM_IRQS is 992, so (992 / 32) - 1 = 30.
     */
    typer = readl(GIC_DIST_BASE + 0x4);
    g_assert_cmpuint(typer & 0x1f, ==, 30);

    /* QEMU-only dev window: virtio-mmio slot 0 magic/version/vendor. */
    g_assert_cmphex(readl(VIRTIO_MMIO_BASE + 0x00), ==, 0x74726976);
    g_assert_cmphex(readl(VIRTIO_MMIO_BASE + 0x04), ==, 1);
    g_assert_cmphex(readl(VIRTIO_MMIO_BASE + 0x08), ==, 0); /* no device */
    g_assert_cmphex(readl(VIRTIO_MMIO_BASE + 0x0c), ==, 0x554d4551);

    /* PL011: UARTFR.TXFE (bit 7) set when idle. */
    g_assert_true(readl(PL011_BASE + 0x18) & (1u << 7));

    /* DRAM is writable at its base. */
    writel(DRAM_BASE, 0xdeadbeef);
    g_assert_cmphex(readl(DRAM_BASE), ==, 0xdeadbeef);

    qtest_end();
}

/* ------------------------------------------------------------------ */
/* Display harness                                                     */
/* ------------------------------------------------------------------ */

static void test_display_harness(void)
{
    g_autoptr(GError) err = NULL;
    g_autofree char *dir = g_dir_make_tmp("r8q-test-XXXXXX", &err);
    g_autofree char *ppm = NULL;
    g_autofree char *contents = NULL;
    gsize len = 0;
    const uint8_t *pix;
    uint32_t vsync_before;
    int header_len;

    g_assert_no_error(err);
    r8q_start(NULL);

    /* Harness register block at the tail of the MDSS window. */
    g_assert_cmphex(readl(MDSS_HARNESS + 0x04), ==, 0x53364533); /* S6E3 */
    g_assert_cmpuint(readl(MDSS_HARNESS + 0x08), ==, PANEL_WIDTH);
    g_assert_cmpuint(readl(MDSS_HARNESS + 0x0c), ==, PANEL_HEIGHT);
    g_assert_cmphex(readl(MDSS_HARNESS + 0x10), ==, SPLASH_FB_BASE);
    g_assert_cmpuint(readl(MDSS_HARNESS + 0x00), ==, 0); /* RGBA8888 */

    /* FB_FORMAT is masked to 2 bits. */
    writel(MDSS_HARNESS + 0x00, 0x7);
    g_assert_cmpuint(readl(MDSS_HARNESS + 0x00), ==, 3);
    writel(MDSS_HARNESS + 0x00, 0);

    /* Low MDSS offsets are a stored-value logging stub. */
    writel(MDSS_BASE + 0x10, 0x12345678);
    g_assert_cmphex(readl(MDSS_BASE + 0x10), ==, 0x12345678);

    /* Splash framebuffer RAM: first and last pixels round-trip. */
    writel(SPLASH_FB_BASE, 0x44332211);
    g_assert_cmphex(readl(SPLASH_FB_BASE), ==, 0x44332211);
    writel(SPLASH_FB_BASE + SPLASH_FB_SIZE - 4, 0xaabbccdd);
    g_assert_cmphex(readl(SPLASH_FB_BASE + SPLASH_FB_SIZE - 4),
                    ==, 0xaabbccdd);

    /*
     * Scanout: RGBA bytes 11 22 33 ff at pixel (0,0) must reach the
     * console surface; screendump proves it end to end and must
     * advance VSYNC_COUNT / raise the vsync IRQ status.
     */
    {
        const uint8_t rgba[4] = { 0x11, 0x22, 0x33, 0xff };
        memwrite(SPLASH_FB_BASE, rgba, sizeof(rgba));
    }
    writel(MDSS_HARNESS + 0x1c, 1); /* IRQ_ENABLE.vsync */
    vsync_before = readl(MDSS_HARNESS + 0x14);

    ppm = g_build_filename(dir, "screen.ppm", NULL);
    qtest_qmp_assert_success(global_qtest,
        "{'execute': 'screendump', 'arguments': {'filename': %s}}", ppm);
    g_assert_true(g_file_get_contents(ppm, &contents, &len, &err));
    g_assert_no_error(err);
    /* P6 header: "P6\n1080 2400\n255\n" then 3 bytes/pixel. */
    g_assert_true(g_str_has_prefix(contents, "P6\n"));
    header_len = g_strstr_len(contents, len, "\n255\n") - contents + 5;
    g_assert_cmpuint(len, ==,
                     header_len + PANEL_WIDTH * PANEL_HEIGHT * 3);
    pix = (const uint8_t *)contents + header_len;
    g_assert_cmphex(pix[0], ==, 0x11);
    g_assert_cmphex(pix[1], ==, 0x22);
    g_assert_cmphex(pix[2], ==, 0x33);

    g_assert_cmpuint(readl(MDSS_HARNESS + 0x14), >, vsync_before);
    g_assert_true(readl(MDSS_HARNESS + 0x18) & 1); /* IRQ_STATUS.vsync */
    writel(MDSS_HARNESS + 0x18, 1);                /* write-1-to-clear */
    g_assert_cmpuint(readl(MDSS_HARNESS + 0x18) & 1, ==, 0);
    writel(MDSS_HARNESS + 0x1c, 0);

    g_unlink(ppm);
    g_rmdir(dir);
    qtest_end();
}

/* ------------------------------------------------------------------ */
/* Touch harness                                                       */
/* ------------------------------------------------------------------ */

static void test_touch_harness(void)
{
    uint32_t seq;

    r8q_start(NULL);

    g_assert_cmphex(readl(TOUCH_BASE + 0x00), ==, 0x46545335); /* FTS5 */
    g_assert_cmpuint(readl(TOUCH_BASE + 0x1c), ==, PANEL_WIDTH - 1);
    g_assert_cmpuint(readl(TOUCH_BASE + 0x20), ==, PANEL_HEIGHT - 1);
    g_assert_cmpuint(readl(TOUCH_BASE + 0x04), ==, 0); /* up, no event */
    g_assert_cmpuint(readl(TOUCH_BASE + 0x10), ==, 0); /* pressure */
    seq = readl(TOUCH_BASE + 0x14);

    /*
     * Absolute pointer to mid-panel + left button down, via QMP.
     * x = 16384 * 1079 / 32767 = 539, y = 16384 * 2399 / 32767 = 1199.
     */
    qtest_qmp_assert_success(global_qtest,
        "{'execute': 'input-send-event', 'arguments': {'events': ["
        "{'type': 'abs', 'data': {'axis': 'x', 'value': 16384}},"
        "{'type': 'abs', 'data': {'axis': 'y', 'value': 16384}},"
        "{'type': 'btn', 'data': {'button': 'left', 'down': true}}"
        "]}}");

    g_assert_cmpuint(readl(TOUCH_BASE + 0x08), ==, 539);
    g_assert_cmpuint(readl(TOUCH_BASE + 0x0c), ==, 1199);
    g_assert_cmpuint(readl(TOUCH_BASE + 0x04), ==, 3); /* down|pending */
    g_assert_cmpuint(readl(TOUCH_BASE + 0x10), ==, 255);
    g_assert_cmpuint(readl(TOUCH_BASE + 0x14), >, seq);

    /* IRQ_ACK clears pending, not the down state. */
    writel(TOUCH_BASE + 0x18, 1);
    g_assert_cmpuint(readl(TOUCH_BASE + 0x04), ==, 1);

    qtest_qmp_assert_success(global_qtest,
        "{'execute': 'input-send-event', 'arguments': {'events': ["
        "{'type': 'btn', 'data': {'button': 'left', 'down': false}}"
        "]}}");
    g_assert_cmpuint(readl(TOUCH_BASE + 0x04) & 1, ==, 0);
    g_assert_cmpuint(readl(TOUCH_BASE + 0x10), ==, 0);

    /* Unknown harness offsets read as 0. */
    g_assert_cmpuint(readl(TOUCH_BASE + 0x40), ==, 0);

    qtest_end();
}

/* ------------------------------------------------------------------ */
/* Audio harness                                                       */
/* ------------------------------------------------------------------ */

static void audio_run_and_check(bool expect_voice)
{
    uint32_t status;

    g_assert_cmphex(readl(AUDIO_BASE + 0x00), ==, 0x43533335); /* CS35 */
    g_assert_cmpuint(readl(AUDIO_BASE + 0x18), ==, 4096);      /* PERIOD */
    g_assert_cmpuint(readl(AUDIO_BASE + 0x20), ==, 48000);     /* RATE */
    g_assert_cmpuint(readl(AUDIO_BASE + 0x24), ==, 2);         /* CHANNELS */
    g_assert_cmpuint(readl(AUDIO_BASE + 0x2c), ==, 255);       /* VOLUME */

    /*
     * Clamps/masks: volume saturates, channels != 1 becomes 2,
     * period 0 restores the default, DMA_LEN is 4-byte masked.
     */
    writel(AUDIO_BASE + 0x2c, 999);
    g_assert_cmpuint(readl(AUDIO_BASE + 0x2c), ==, 255);
    writel(AUDIO_BASE + 0x24, 7);
    g_assert_cmpuint(readl(AUDIO_BASE + 0x24), ==, 2);
    writel(AUDIO_BASE + 0x18, 0);
    g_assert_cmpuint(readl(AUDIO_BASE + 0x18), ==, 4096);
    writel(AUDIO_BASE + 0x14, 4099);
    g_assert_cmpuint(readl(AUDIO_BASE + 0x14), ==, 4096);

    /* PCM ring in guest RAM: 4096 bytes, 1024-byte periods. */
    writel(AUDIO_BASE + 0x0c, SCRATCH);
    writel(AUDIO_BASE + 0x10, 0);
    writel(AUDIO_BASE + 0x14, 4096);
    writel(AUDIO_BASE + 0x18, 1024);
    g_assert_cmphex(readl(AUDIO_BASE + 0x0c), ==, SCRATCH);

    writel(AUDIO_BASE + 0x04, 1); /* CTRL.run */
    status = readl(AUDIO_BASE + 0x08);
    g_assert_true(status & 1);                    /* running */
    g_assert_cmpuint(!!(status & 2), ==, expect_voice);

    /* One 10 ms timer tick consumes one period and raises the IRQ. */
    clock_step(11 * 1000 * 1000);
    g_assert_cmpuint(readl(AUDIO_BASE + 0x1c), ==, 1024); /* POS */
    g_assert_true(readl(AUDIO_BASE + 0x08) & 4);           /* irq pending */
    writel(AUDIO_BASE + 0x28, 1);                          /* IRQ_ACK */
    g_assert_cmpuint(readl(AUDIO_BASE + 0x08) & 4, ==, 0);

    /* POS wraps at DMA_LEN. */
    clock_step(31 * 1000 * 1000);
    g_assert_cmpuint(readl(AUDIO_BASE + 0x1c), <, 4096);

    writel(AUDIO_BASE + 0x04, 0); /* stop */
    g_assert_cmpuint(readl(AUDIO_BASE + 0x08) & 1, ==, 0);
    writel(AUDIO_BASE + 0x28, 1); /* ack the latched period IRQ */
    clock_step(20 * 1000 * 1000);
    g_assert_cmpuint(readl(AUDIO_BASE + 0x08) & 4, ==, 0);
}

static void test_audio_harness(void)
{
    /*
     * The device is created without an audiodev property, so it
     * picks the default backend (libqtest injects "-audio none")
     * and opens a voice.  The no-backend drop path therefore
     * cannot be exercised under qtest; it is covered by the
     * manual probe in contrib/r8q/HOST-BRINGUP.md.
     */
    r8q_start("-audiodev none,id=aud0");
    audio_run_and_check(true);
    qtest_end();
}

/* ------------------------------------------------------------------ */
/* Camera harness                                                      */
/* ------------------------------------------------------------------ */

static void test_camera_harness(void)
{
    uint8_t px[4];
    uint32_t frames;

    r8q_start(NULL);

    g_assert_cmphex(readl(CAMERA_BASE + 0x00), ==, 0x43414d30); /* CAM0 */
    g_assert_cmpuint(readl(CAMERA_BASE + 0x14), ==, 640);
    g_assert_cmpuint(readl(CAMERA_BASE + 0x18), ==, 480);
    g_assert_cmpuint(readl(CAMERA_BASE + 0x2c), ==, 30);
    g_assert_cmpuint(readl(CAMERA_BASE + 0x20), ==, 0);

    /* Single-shot 4x2 frame into guest RAM. */
    writel(CAMERA_BASE + 0x0c, SCRATCH);
    writel(CAMERA_BASE + 0x10, 0);
    writel(CAMERA_BASE + 0x14, 4);
    writel(CAMERA_BASE + 0x18, 2);
    writel(CAMERA_BASE + 0x1c, 16);
    writel(CAMERA_BASE + 0x04, 2); /* CTRL.single-shot */
    g_assert_cmpuint(readl(CAMERA_BASE + 0x20), ==, 1);
    g_assert_true(readl(CAMERA_BASE + 0x08) & 2); /* frame-done pending */

    /* First row encodes the frame counter (0) in R of pixels 0..3. */
    memread(SCRATCH, px, 4);
    g_assert_cmphex(px[0], ==, 0);
    g_assert_cmphex(px[3], ==, 0xff);
    /* Pixel (3,1): R=x gradient max, G=y gradient max, B=frame|sensor. */
    memread(SCRATCH + 16 + 12, px, 4);
    g_assert_cmphex(px[0], ==, 255);
    g_assert_cmphex(px[1], ==, 255);
    g_assert_cmphex(px[2], ==, 0);
    g_assert_cmphex(px[3], ==, 0xff);

    writel(CAMERA_BASE + 0x28, 1); /* IRQ_ACK */
    g_assert_cmpuint(readl(CAMERA_BASE + 0x08) & 2, ==, 0);

    /* Sensor select only changes the B tint (frame 1, sensor 1). */
    writel(CAMERA_BASE + 0x24, 1);
    g_assert_cmpuint(readl(CAMERA_BASE + 0x24), ==, 1);
    writel(CAMERA_BASE + 0x04, 2);
    g_assert_cmpuint(readl(CAMERA_BASE + 0x20), ==, 2);
    memread(SCRATCH + 16 + 12, px, 4);
    g_assert_cmphex(px[2], ==, 1 + (1 << 6));
    /* Frame counter now reads 1 in the first pixel. */
    memread(SCRATCH, px, 4);
    g_assert_cmphex(px[0], ==, 1);

    /* Bad geometry (stride < width*4) generates nothing. */
    writel(CAMERA_BASE + 0x1c, 8);
    writel(CAMERA_BASE + 0x04, 2);
    g_assert_cmpuint(readl(CAMERA_BASE + 0x20), ==, 2);
    writel(CAMERA_BASE + 0x1c, 16);

    /* Streaming at 120 fps: virtual time drives frame generation. */
    writel(CAMERA_BASE + 0x2c, 120);
    frames = readl(CAMERA_BASE + 0x20);
    writel(CAMERA_BASE + 0x04, 1); /* CTRL.run */
    g_assert_true(readl(CAMERA_BASE + 0x08) & 1);
    clock_step(100 * 1000 * 1000); /* 100 ms -> ~12 frames at 120 fps */
    g_assert_cmpuint(readl(CAMERA_BASE + 0x20), >, frames + 5);
    writel(CAMERA_BASE + 0x04, 0);
    frames = readl(CAMERA_BASE + 0x20);
    clock_step(100 * 1000 * 1000);
    g_assert_cmpuint(readl(CAMERA_BASE + 0x20), ==, frames);

    qtest_end();
}

/* ------------------------------------------------------------------ */
/* Truthful stubs                                                      */
/* ------------------------------------------------------------------ */

static void test_stubs(void)
{
    r8q_start(NULL);

    /* Common stub header: 'R8QS' + kind. */
    g_assert_cmphex(readl(CHARGER_BASE + 0x00), ==, 0x53385152);
    g_assert_cmpuint(readl(CHARGER_BASE + 0x08), ==, 87);   /* battery % */
    g_assert_cmpuint(readl(CHARGER_BASE + 0x0c), ==, 4120); /* mV */
    g_assert_cmpuint(readl(CHARGER_BASE + 0x10), ==, 2);    /* present */

    g_assert_cmphex(readl(FINGERPRINT_BASE + 0x00), ==, 0x53385152);
    g_assert_cmpuint(readl(FINGERPRINT_BASE + 0x08), ==, 0); /* not enrolled */
    g_assert_cmphex(readl(NFC_BASE + 0x00), ==, 0x53385152);
    g_assert_cmpuint(readl(NFC_BASE + 0x08), ==, 0);         /* no field */

    g_assert_cmpuint(readl(SLPI_BASE + 0x10), ==, 1000); /* accel z, mg */
    g_assert_cmpuint(readl(SLPI_BASE + 0x20), ==, 120);  /* light, lux */
    g_assert_cmpuint(readl(SLPI_BASE + 0x24), ==, 0);    /* proximity far */

    /* Stub regfile stores and reads back writes. */
    writel(SLPI_BASE + 0x40, 0xcafef00d);
    g_assert_cmphex(readl(SLPI_BASE + 0x40), ==, 0xcafef00d);

    qtest_end();
}

/* ------------------------------------------------------------------ */
/* sysbus-ufs                                                          */
/* ------------------------------------------------------------------ */

#define UFS_CMD_DESC   SCRATCH
#define UFS_UTRL       (SCRATCH + 0x10000)
#define UFS_DATA       (SCRATCH + 0x20000)
#define UTP_RSP_OFFSET 1024
#define UTP_PRDT_OFFSET 2048

static bool ufs_sync_completion;

static uint32_t ufs_rreg(uint32_t offset)
{
    return readl(UFS_BASE + offset);
}

static void ufs_wreg(uint32_t offset, uint32_t value)
{
    writel(UFS_BASE + offset, value);
}

static void ufs_wait_is(uint32_t mask)
{
    int i;

    for (i = 0; i < 1000; i++) {
        if (ufs_rreg(A_IS) & mask) {
            return;
        }
        clock_step(100);
    }
    g_assert_not_reached();
}

/* Send one UTP transfer request in slot 0; returns the OCS. */
static uint32_t ufs_send_utrd(uint64_t cmd_desc, uint32_t direction,
                              uint16_t prd_len)
{
    UtpTransferReqDesc utrd = { 0 };
    UtpTransferReqDesc result;

    utrd.header.dword_0 =
        cpu_to_le32(1u << 28 | direction | UFS_UTP_REQ_DESC_INT_CMD);
    utrd.header.dword_2 = cpu_to_le32(UFS_OCS_INVALID_COMMAND_STATUS);
    utrd.command_desc_base_addr_hi = cpu_to_le32(cmd_desc >> 32);
    utrd.command_desc_base_addr_lo = cpu_to_le32(cmd_desc);
    utrd.response_upiu_offset = cpu_to_le16(UTP_RSP_OFFSET / 4);
    utrd.response_upiu_length = cpu_to_le16(sizeof(UtpUpiuRsp));
    utrd.prd_table_offset = cpu_to_le16(UTP_PRDT_OFFSET / 4);
    utrd.prd_table_length = cpu_to_le16(prd_len);
    memwrite(UFS_UTRL, &utrd, sizeof(utrd));

    ufs_wreg(A_UTRLDBR, 1); /* doorbell, slot 0 */
    if (ufs_sync_completion) {
        /*
         * sync-completion: the request is sent back before the
         * doorbell write returns, with no clock stepping: IS.UTRCS
         * already set and UTRLDBR already clear at the first poll.
         */
        g_assert_true(ufs_rreg(A_IS) & FIELD_DP32(0, IS, UTRCS, 1));
        g_assert_cmpuint(ufs_rreg(A_UTRLDBR), ==, 0);
    }
    ufs_wait_is(FIELD_DP32(0, IS, UTRCS, 1));
    ufs_wreg(A_IS, FIELD_DP32(0, IS, UTRCS, 1));

    memread(UFS_UTRL, &result, sizeof(result));
    return le32_to_cpu(result.header.dword_2) & 0xf;
}

/* One QUERY request (flag set/read) in slot 0; returns the response. */
static UtpUpiuRsp ufs_send_query(uint8_t func, uint8_t opcode, uint8_t idn)
{
    UtpUpiuReq req = { 0 };
    UtpUpiuRsp rsp;

    req.header.trans_type = UFS_UPIU_TRANSACTION_QUERY_REQ;
    req.header.query_func = func;
    req.header.task_tag = 0;
    req.qr.opcode = opcode;
    req.qr.idn = idn;
    req.qr.length = UFS_QUERY_DESC_MAX_SIZE;
    memwrite(UFS_CMD_DESC, &req, sizeof(req));
    g_assert_cmpuint(ufs_send_utrd(UFS_CMD_DESC,
                                   UFS_UTP_NO_DATA_TRANSFER, 0),
                     ==, UFS_OCS_SUCCESS);
    memread(UFS_CMD_DESC + UTP_RSP_OFFSET, &rsp, sizeof(rsp));
    g_assert_cmpuint(rsp.header.response, ==, UFS_COMMAND_RESULT_SUCCESS);
    return rsp;
}

/*
 * One SCSI command on LUN 0 with an optional single PRDT entry
 * pointing at UFS_DATA; returns the response UPIU.
 */
static UtpUpiuRsp ufs_send_scsi(const uint8_t *cdb, uint32_t data_len,
                                bool device_to_host)
{
    UtpUpiuReq req = { 0 };
    UtpUpiuRsp rsp;

    if (data_len) {
        UfshcdSgEntry prd = { 0 };

        prd.addr = cpu_to_le64(UFS_DATA);
        prd.size = cpu_to_le32(data_len - 1);
        memwrite(UFS_CMD_DESC + UTP_PRDT_OFFSET, &prd, sizeof(prd));
    }
    req.header.trans_type = UFS_UPIU_TRANSACTION_COMMAND;
    req.header.flags = data_len ? (device_to_host ?
                                   UFS_UPIU_CMD_FLAGS_READ :
                                   UFS_UPIU_CMD_FLAGS_WRITE) : 0;
    req.header.lun = 0;
    req.header.task_tag = 0;
    req.sc.exp_data_transfer_len = cpu_to_be32(data_len);
    memcpy(req.sc.cdb, cdb, UFS_CDB_SIZE);
    memwrite(UFS_CMD_DESC, &req, sizeof(req));
    g_assert_cmpuint(ufs_send_utrd(UFS_CMD_DESC,
                                   data_len ? (device_to_host ?
                                               UFS_UTP_DEVICE_TO_HOST :
                                               UFS_UTP_HOST_TO_DEVICE) :
                                              UFS_UTP_NO_DATA_TRANSFER,
                                   data_len ? 1 : 0),
                     ==, UFS_OCS_SUCCESS);
    memread(UFS_CMD_DESC + UTP_RSP_OFFSET, &rsp, sizeof(rsp));
    return rsp;
}

static void do_test_sysbus_ufs(bool sync_completion)
{
    g_autoptr(GError) err = NULL;
    g_autofree char *dir = g_dir_make_tmp("r8q-ufs-XXXXXX", &err);
    g_autofree char *img = NULL;
    g_autofree char *args = NULL;
    uint32_t cap;
    int fd, i;

    g_assert_no_error(err);

    /* 16 MiB raw LUN image with a known first 4 KiB block. */
    img = g_build_filename(dir, "lun0.img", NULL);
    fd = g_open(img, O_CREAT | O_WRONLY | O_BINARY, 0600);
    g_assert_cmpint(fd, >=, 0);
    {
        g_autofree uint8_t *block = g_malloc(4096);
        for (i = 0; i < 4096; i++) {
            block[i] = i & 0xff;
        }
        g_assert_cmpint(write(fd, block, 4096), ==, 4096);
        g_assert_cmpint(ftruncate(fd, 16 * 1024 * 1024), ==, 0);
    }
    close(fd);

    ufs_sync_completion = sync_completion;
    args = g_strdup_printf(
        "%s"
        "-drive file=%s,format=raw,if=none,id=ufsimg "
        "-device ufs-lu,bus=ufs0,drive=ufsimg,lun=0",
        sync_completion ? "-global sysbus-ufs.sync-completion=on " : "",
        img);
    r8q_start(args);

    /* Controller identity at the SM8250 address. */
    cap = ufs_rreg(A_CAP);
    g_assert_cmpuint(FIELD_EX32(cap, CAP, NUTRS), ==, 31);
    g_assert_cmpuint(FIELD_EX32(cap, CAP, NUTMRS), ==, 7);
    g_assert_cmpuint(FIELD_EX32(cap, CAP, 64AS), ==, 1);
    /* Kona identity: HCI 2.1, crypto supported (CAP.CS). */
    g_assert_cmphex(ufs_rreg(A_VER), ==, 0x210);
    g_assert_cmpuint(FIELD_EX32(cap, CAP, CS), ==, 1);
    /*
     * Qualcomm vendor HW_VERSION (+0xe4, ufs-qcom.h): major 3.
     * Reading 0 made the stock kernel claim the ICE window as
     * dev_ref_clk_ctrl and crypto init fail -16 (stage 64).
     * Read-only: writes ignored.  Vendor regs store (CFG1
     * +0xdc RMW readback); CCAP/CRYPTOCAP preset, ICE version
     * at 0x1d90008 major 3 (crypto-qti ice_check_version).
     */
    g_assert_cmphex(ufs_rreg(0xe4), ==, 3U << 28);
    ufs_wreg(0xe4, 0);
    g_assert_cmphex(ufs_rreg(0xe4), ==, 3U << 28);
    ufs_wreg(0xdc, 1U << 26);
    g_assert_cmphex(ufs_rreg(0xdc), ==, 1U << 26);
    g_assert_cmphex(ufs_rreg(A_CCAP), ==,
                    2 | (31 << 8) | (2 << 24));
    g_assert_cmphex(ufs_rreg(0x104), ==, (8 << 8) | (1 << 16));
    g_assert_cmphex(ufs_rreg(0x108), ==, (8 << 8) | (3 << 16));
    g_assert_cmphex(readl(0x01d90008ULL), ==, (3U << 24) | (1U << 16));

    /*
     * Tail of the 0x3000 kona window decodes but is unimplemented:
     * reads 0, writes ignored (PHY window starts right after).
     */
    g_assert_cmpuint(ufs_rreg(0x2ffc), ==, 0);
    ufs_wreg(0x2ffc, 0xffffffff);
    g_assert_cmpuint(ufs_rreg(0x2ffc), ==, 0);

    /* Enable the host controller (HCE) as a driver would. */
    ufs_wreg(A_HCE, FIELD_DP32(0, HCE, HCE, 1));
    for (i = 0; i < 1000 && !FIELD_EX32(ufs_rreg(A_HCE), HCE, HCE); i++) {
        clock_step(100);
    }
    g_assert_true(FIELD_EX32(ufs_rreg(A_HCE), HCE, HCE));
    g_assert_true(FIELD_EX32(ufs_rreg(A_HCS), HCS, UCRDY));

    /* DME_LINK_STARTUP over UIC. */
    ufs_wreg(A_UCMDARG1, 0);
    ufs_wreg(A_UCMDARG2, 0);
    ufs_wreg(A_UCMDARG3, 0);
    ufs_wreg(A_UICCMD, UFS_UIC_CMD_DME_LINK_STARTUP);
    ufs_wait_is(FIELD_DP32(0, IS, UCCS, 1));
    ufs_wreg(A_IS, FIELD_DP32(0, IS, UCCS, 1));
    g_assert_cmpuint(ufs_rreg(A_UCMDARG2), ==, 0);
    g_assert_true(FIELD_EX32(ufs_rreg(A_HCS), HCS, DP));
    g_assert_true(FIELD_EX32(ufs_rreg(A_HCS), HCS, UTRLRDY));

    /* Transfer list in guest RAM (DMA via system address space). */
    ufs_wreg(A_UTRLBA, UFS_UTRL);
    ufs_wreg(A_UTRLBAU, 0);
    ufs_wreg(A_UTRLRSR, 1);
    ufs_wreg(A_UTRIACR, 0);

    /* NOP OUT. */
    {
        UtpUpiuReq req = { 0 };
        UtpUpiuRsp rsp;

        req.header.trans_type = UFS_UPIU_TRANSACTION_NOP_OUT;
        req.header.task_tag = 0;
        memwrite(UFS_CMD_DESC, &req, sizeof(req));
        g_assert_cmpuint(ufs_send_utrd(UFS_CMD_DESC,
                                       UFS_UTP_NO_DATA_TRANSFER, 0),
                         ==, UFS_OCS_SUCCESS);
        memread(UFS_CMD_DESC + UTP_RSP_OFFSET, &rsp, sizeof(rsp));
        g_assert_cmpuint(rsp.header.trans_type,
                         ==, UFS_UPIU_TRANSACTION_NOP_IN);
    }

    /*
     * Device init handshake, as a driver does after link startup:
     * set fDeviceInit, then poll until the device clears it.
     */
    ufs_send_query(UFS_UPIU_QUERY_FUNC_STANDARD_WRITE_REQUEST,
                   UFS_UPIU_QUERY_OPCODE_SET_FLAG,
                   UFS_QUERY_FLAG_IDN_FDEVICEINIT);
    for (i = 0; i < 1000; i++) {
        UtpUpiuRsp rsp = ufs_send_query(
            UFS_UPIU_QUERY_FUNC_STANDARD_READ_REQUEST,
            UFS_UPIU_QUERY_OPCODE_READ_FLAG,
            UFS_QUERY_FLAG_IDN_FDEVICEINIT);
        if (be32_to_cpu(rsp.qr.value) == 0) {
            break;
        }
        clock_step(100);
    }
    g_assert_cmpint(i, <, 1000);

    /*
     * Device/geometry descriptors must report the attached LU:
     * bNumberLU and total raw capacity are maintained by
     * ufs_add_lu() but ufs_init_hc() also runs on reset, after
     * attach.  Stock DXE UFSDxe installs one BlockIO per
     * bNumberLU, so a reset-zeroed count installs none and
     * TzDxe then cannot find the keymaster partition.
     */
    {
        UtpUpiuRsp rsp = ufs_send_query(
            UFS_UPIU_QUERY_FUNC_STANDARD_READ_REQUEST,
            UFS_UPIU_QUERY_OPCODE_READ_DESC, UFS_QUERY_DESC_IDN_DEVICE);
        DeviceDescriptor desc;

        memcpy(&desc, rsp.qr.data, sizeof(desc));
        g_assert_cmpuint(desc.number_lu, ==, 1);

        rsp = ufs_send_query(UFS_UPIU_QUERY_FUNC_STANDARD_READ_REQUEST,
                             UFS_UPIU_QUERY_OPCODE_READ_DESC,
                             UFS_QUERY_DESC_IDN_GEOMETRY);
        {
            GeometryDescriptor geo;

            memcpy(&geo, rsp.qr.data, sizeof(geo));
            /* 16 MiB in 512-byte units. */
            g_assert_cmpuint(be64_to_cpu(geo.total_raw_device_capacity),
                             ==, 16 * 1024 * 1024 / 512);
        }
    }

    /* Clear Unit Attention, as a driver does on first contact. */
    {
        static const uint8_t sense_cdb[16] = { 0x03 }; /* REQUEST SENSE */
        UtpUpiuRsp rsp = ufs_send_scsi(sense_cdb, 4096, true);

        g_assert_cmpuint(rsp.header.scsi_status, ==, 2); /* CHECK COND. */
    }

    /*
     * READ(10) one 4 KiB block from LUN 0 through a PRDT entry:
     * proves sysbus DMA reads/writes guest RAM end to end.
     */
    {
        static const uint8_t cdb[16] = {
            0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0, /* READ(10), LBA 0, 1 block */
        };
        UtpUpiuRsp rsp = ufs_send_scsi(cdb, 4096, true);
        uint8_t data[4096];

        g_assert_cmpuint(rsp.header.scsi_status, ==, 0); /* GOOD */
        memread(UFS_DATA, data, sizeof(data));
        for (i = 0; i < 4096; i++) {
            g_assert_cmphex(data[i], ==, i & 0xff);
        }
    }

    qtest_end();
    g_unlink(img);
    g_rmdir(dir);
}

static void test_sysbus_ufs(void)
{
    do_test_sysbus_ufs(false);
}

static void test_sysbus_ufs_sync_completion(void)
{
    do_test_sysbus_ufs(true);
}

/* ------------------------------------------------------------------ */
/* Strict-validation conformance                                       */
/*                                                                     */
/* Framework state (2026-12-16, core+wiring in 22ead70): core in     */
/* hw/misc/r8q-strict.c, machine properties                           */
/* strict-validation=off|warn|assert, -inject, -summary (spec         */
/* contrib/r8q/STRICT-VALIDATION.md); checks wired into UFS           */
/* (hw/ufs/ufs.c) and the SPMI/GCC ACK models                         */
/* (r8q_strict_ack_access() in hw/arm/sm8250.c, incl. guest-visible   */
/* gcc:pll-nolock injection); harness models have no check calls.     */
/* These tests assert (a) the guest-visible contract below, which     */
/* must hold in warn mode bit-for-bit, (b) zero S1+ violations in     */
/* the summary on stock-good sequences, in both warn and assert       */
/* mode, and (c) mode/inject property plumbing.  Remaining GAP:       */
/* spmi:status-error injection is consumed/logged but has no          */
/* guest-visible NAK yet; guest-triggerable UFS errors are asserted   */
/* in full.                                                           */
/*                                                                     */
/* STRICT SPEC v0                                                      */
/*  S1 Modes. "warn" (default, what these tests assert): a violation   */
/*     is logged, the guest sees a masked/ignored write or a defined   */
/*     error status, and the host never asserts, hangs, or corrupts    */
/*     adjacent state; the next well-formed sequence succeeds          */
/*     (recovery is part of every bad-access case below).  "assert"    */
/*     (framework): S2+ violations abort the host for developer       */
/*     builds.  Assert mode is qtested here only on stock-good        */
/*     sequences (must not abort, zero S1+); abort-on-violation       */
/*     needs a subprocess test -- GAP.                                */
/*  S2 Zero violations on stock-good sequences: HCE -> UIC link        */
/*     startup -> UTRLBA -> doorbell; SPMI map -> write -> read;       */
/*     GCC CBCR enable -> bounded poll for CLK_OFF(bit31) clear;       */
/*     PL011 TX-ready; harness ID/status reads.  Error/status bits     */
/*     stay clear and every poll completes on the first bounded        */
/*     window, with no retry or reset needed.                          */
/*  S3 Reserved/RO: writes to RO or reserved registers are ignored;    */
/*     reserved bits in a defined RW register read back masked where   */
/*     the model defines the field (HCE, UTRLBA alignment, FB_FORMAT,  */
/*     IRQ_ENABLE, SENSOR, DMA_LEN/PERIOD alignment, VOLUME clamp);    */
/*     unknown harness offsets read 0 and ignore writes.  ACK-model    */
/*     register files (GCC/SPMI/TLMM stubs) store RMW bits by design   */
/*     -- only their ordering/status bits are conformance surface.     */
/*  S4 Ordering: doorbell before HCE/list, CBCR poll before enable,    */
/*     SPMI command in the wrong window or with no opcode bit, and     */
/*     harness start with zero/bad geometry must not wedge the         */
/*     device; completion (or a defined error) is bounded.             */
/*  S5 DMA alignment: UTRLBA low bits are masked by the field; a       */
/*     misaligned command descriptor / PRDT still completes exactly    */
/*     once (OCS overwritten, doorbell cleared) -- tolerated in warn   */
/*     mode, never a hang or a double completion.                      */
/*  S6 IRQ ack: W1C ack clears only the bits written; acking 0 or      */
/*     reserved bits is a no-op; the status re-raises on the next      */
/*     event after a correct ack.                                      */
/*  S7 Error injection (guest-triggerable today): UFS invalid          */
/*     transaction/query opcode/bad LUN/bad UIC command surface a      */
/*     guest-visible error (OCS != SUCCESS, query response code,       */
/*     UCMDARG2 = FAILURE) with UTRCS/UCCS set, and the slot/device    */
/*     is reusable.  SPMI NAK has an injection knob                   */
/*     (spmi:status-error) but no guest-visible error bit yet (SPMI   */
/*     status bits1..3 are the reserved error field), and GCC CBCR    */
/*     clock-never-ack has no knob (ones=bit30 always acks;           */
/*     gcc:pll-nolock is the wired GCC injection): those cases        */
/*     assert bounded completion + no mutation only, and are marked   */
/*     GAP -- they must additionally assert the error bit / poll       */
/*     timeout surface once it exists.                                 */
/* ------------------------------------------------------------------ */

#define GCC_BASE         0x00100000ULL
#define GCC_CBCR         (GCC_BASE + 0x71004) /* branch CBCR example */
#define GCC_PLL_LOCK     (GCC_BASE + 0x89004) /* bit31 = PLL locked */
#define GCC_UFS_PHY_GDSCR (GCC_BASE + 0x77004) /* stock DTB 0x177004 */
#define SPMI_ARBITER     0x0c440000ULL
#define SPMI_APID        0x0c600000ULL
#define SPMI_EE          0x0e600000ULL
#define SPMI_EE_PIC      0x0e700000ULL
#define TLMM_BASE        0x0f000000ULL
#define GENI_UART_BASE   0x00988000ULL

/* Bounded poll: returns false instead of hanging (S4/S7). */
static bool strict_poll_clear(uint64_t addr, uint32_t mask)
{
    int i;

    for (i = 0; i < 1000; i++) {
        if (!(readl(addr) & mask)) {
            return true;
        }
        clock_step(100);
    }
    return false;
}

/* --- SPMI helpers: channel map + APID write / EE read (S2) --- */
#define SPMI_CH 7
static void spmi_map(unsigned slave, unsigned periph)
{
    writel(SPMI_ARBITER + 0x900 + SPMI_CH * 4,
           (slave << 16) | (periph << 8));
}

static void spmi_write(unsigned addr, uint32_t data, unsigned len)
{
    uint64_t ch = SPMI_APID + SPMI_CH * 0x10000;

    writel(ch + 0x10, data);
    if (len > 4) {
        writel(ch + 0x14, data >> 16); /* test data fits the pattern */
    }
    writel(ch, (1u << 26) | (addr << 4) | (len - 1));
}

static uint32_t spmi_read(unsigned addr, unsigned len)
{
    uint64_t ch = SPMI_EE + SPMI_CH * 0x80;

    writel(ch, (1u << 27) | (addr << 4) | (len - 1));
    return readl(ch + 0x18);
}

/* strict-validation-summary via QOM: S1+ must stay zero (S0
 * unmodelled-access notes are allowed once models are wired). */
static void strict_assert_no_s1plus(const char *mode)
{
    QDict *resp = qtest_qmp(global_qtest,
        "{'execute': 'qom-get', 'arguments': {'path': '/machine',"
        " 'property': 'strict-validation-summary'}}");
    const char *summary;
    g_autofree char *mode_line = g_strdup_printf("mode=%s", mode);

    g_assert(qdict_haskey(resp, "return"));
    summary = qdict_get_str(resp, "return");
    g_assert_true(strstr(summary, mode_line) != NULL);
    g_assert_true(strstr(summary, "S1=0") != NULL);
    g_assert_true(strstr(summary, "S2=0") != NULL);
    g_assert_true(strstr(summary, "S3=0") != NULL);
    qobject_unref(resp);
}

static void test_strict_stock_good_zero_violations(void)
{
    r8q_start(NULL);

    /* Arbiter version must read v5: 0 sent the stock kernel
     * down the v1 channel path and every SPMI txn timed out. */
    g_assert_cmphex(readl(SPMI_ARBITER), ==, 0x50000000);

    /* SPMI stock-good: map, write, read back exact, status done. */
    spmi_map(2, 0x42);
    spmi_write(0x20, 0xa5, 1);
    g_assert_cmphex(spmi_read(0x20, 1) & 0xff, ==, 0xa5);
    g_assert_cmpuint(readl(SPMI_EE + SPMI_CH * 0x80 + 8) & 0xe, ==, 0);
    g_assert_true(readl(SPMI_EE + SPMI_CH * 0x80 + 8) & 1);

    /* Kernel fmt_cmd_v2 forms: EXT_WRITEL(0) write via RW
     * channel, READ(15) via observer channel; a read opcode
     * on the RW channel must not write. */
    writel(SPMI_APID + SPMI_CH * 0x10000 + 0x10, 0x3c);
    writel(SPMI_APID + SPMI_CH * 0x10000, (0x21 << 4) | 0);
    writel(SPMI_EE + SPMI_CH * 0x80, (15u << 27) | (0x21 << 4) | 0);
    g_assert_cmphex(readl(SPMI_EE + SPMI_CH * 0x80 + 0x18) & 0xff,
                    ==, 0x3c);
    writel(SPMI_APID + SPMI_CH * 0x10000 + 0x10, 0x99);
    writel(SPMI_APID + SPMI_CH * 0x10000,
           (15u << 27) | (0x21 << 4) | 0);
    writel(SPMI_EE + SPMI_CH * 0x80, (15u << 27) | (0x21 << 4) | 0);
    g_assert_cmphex(readl(SPMI_EE + SPMI_CH * 0x80 + 0x18) & 0xff,
                    ==, 0x3c);

    /*
     * SPMI EE PIC pending bitmap (EE0 at 0x0e700000, 16 words
     * for 512 APIDs): no interrupt source is modelled, so it
     * must read clear -- in particular APID0, which belongs
     * to another EE and is not mapped into HLOS stage-2.
     * ones=1 here made SPMIDxe service APID0 and stage-2
     * fault on 0x0c600104 (stage 44).  A completed SPMI
     * transaction must not raise a pending bit either.
     */
    {
        int i;

        for (i = 0; i < 16; i++) {
            g_assert_cmpuint(readl(SPMI_EE_PIC + i * 4), ==, 0);
        }
    }

    /* PM8150 RTC: epoch seconds ticking, not the 0x01010101
     * unwritten-regfile value (1970 breaks TZ cert validity). */
    spmi_map(0, 0x60);
    g_assert_cmpuint(spmi_read(0x48, 4), >, 0x60000000);
    g_assert_cmpuint(spmi_read(0x48, 4), <, 0x80000000);

    /* GCC stock-good: CBCR enable, CLK_OFF clears in bounded poll. */
    writel(GCC_CBCR, readl(GCC_CBCR) | 1);
    g_assert_true(strict_poll_clear(GCC_CBCR, 1u << 31));
    g_assert_true(readl(GCC_PLL_LOCK) & (1u << 31)); /* PLL locked */

    /* UART stock-good: PL011 TX empty, GENI UART SE idle. */
    g_assert_true(readl(PL011_BASE + 0x18) & (1u << 7));
    g_assert_cmpuint(readl(GENI_UART_BASE + 0x40), ==, 0);

    /* TLMM stub + harness IDs: no error status anywhere. */
    g_assert_cmpuint(readl(TLMM_BASE), ==, 0);
    g_assert_cmphex(readl(TOUCH_BASE), ==, 0x46545335);
    g_assert_cmpuint(readl(CAMERA_BASE + 0x08) & 2, ==, 0);
    g_assert_cmpuint(readl(MDSS_HARNESS + 0x18), ==, 0);
    strict_assert_no_s1plus("warn"); /* default mode */

    qtest_end();
}

static void test_strict_spmi_conformance(void)
{
    uint64_t apid = SPMI_APID + SPMI_CH * 0x10000;
    uint64_t ee = SPMI_EE + SPMI_CH * 0x80;

    r8q_start(NULL);
    spmi_map(2, 0x42);
    spmi_write(0x20, 0x5a, 1);
    g_assert_cmphex(spmi_read(0x20, 1) & 0xff, ==, 0x5a);

    /*
     * Reserved opcode (17: neither read nor write) in either
     * window, and wrong-window opcode (READ in APID,
     * EXT_WRITEL in EE): no PMIC mutation, bounded done
     * status.  GAP(S7): no NAK error bit is designed yet,
     * so error bits are not asserted here.  Note opcode 0
     * is EXT_WRITEL, a valid kernel write, not "no opcode".
     */
    writel(apid + 0x10, 0xff);
    writel(apid, (17u << 27) | (0x20 << 4)); /* reserved */
    writel(apid, (15u << 27) | (0x20 << 4)); /* read in write window */
    writel(ee, (17u << 27) | (0x20 << 4));   /* reserved */
    writel(ee, 0x20 << 4);                   /* write in read window */
    g_assert_cmphex(spmi_read(0x20, 1) & 0xff, ==, 0x5a);
    g_assert_true(readl(apid + 8) & 1);
    g_assert_true(readl(ee + 8) & 1);

    /* Reserved bit26 beside a READ opcode is ignored (S3). */
    writel(ee, (1u << 26) | (15u << 27) | (0x20 << 4));
    g_assert_cmphex(readl(ee + 0x18) & 0xff, ==, 0x5a);

    /* Status ack: writing reserved/zero bits cannot clear done. */
    writel(ee + 8, 0);
    writel(ee + 8, 0xfffffffeu);
    g_assert_true(readl(ee + 8) & 1);

    /*
     * Length crossing the peripheral address boundary wraps within
     * the peripheral (addr & 0xff) instead of corrupting the next
     * peripheral or crashing; restore the wrapped bytes after.
     */
    spmi_map(2, 0x43);
    spmi_write(0xfc, 0x44332211, 4);
    g_assert_cmphex(spmi_read(0xfc, 4), ==, 0x44332211);
    spmi_write(0xfe, 0x0000bbaa, 4); /* fe,ff,00,01 */
    g_assert_cmphex(spmi_read(0x00, 2) & 0xffff, ==, 0x0000);
    g_assert_cmphex(spmi_read(0xfe, 2) & 0xffff, ==, 0xbbaa);

    /* Recovery / isolation: the first peripheral is untouched. */
    spmi_map(2, 0x42);
    g_assert_cmphex(spmi_read(0x20, 1) & 0xff, ==, 0x5a);
    spmi_write(0x20, 0xa5, 1);
    g_assert_cmphex(spmi_read(0x20, 1) & 0xff, ==, 0xa5);

    qtest_end();
}

/*
 * PMIC identity/max-voltage presets SBL1's PM scan and
 * post-init depend on (error 22000006): 510 SMPS/LDO type +
 * subtype and max-voltage mV at +0x39, PM8150 GPIO type
 * 0x10 at 0xc0.., SDAM type 0x2e at 0xb0...
 */
static void test_pmic_presets(void)
{
    qtest_start("-machine r8q,quirks=pm8150l-gpio-identity/spmi-arbiter-irq "
                "-m 512M -smp 2 -display none");

    spmi_map(1, 0x14); /* PM8150 SMPS1 FTS510 */
    g_assert_cmphex(spmi_read(0x04, 2) & 0xffff, ==, 0x0b1c);
    g_assert_cmphex(spmi_read(0x39, 2) & 0xffff, ==, 2040);
    spmi_map(1, 0x1d); /* PM8150 SMPS4 HFS510 */
    g_assert_cmphex(spmi_read(0x04, 2) & 0xffff, ==, 0x0a03);
    g_assert_cmphex(spmi_read(0x68, 2) & 0xffff, ==, 2040);
    spmi_map(5, 0x49); /* PM8150L LDO10 */
    g_assert_cmphex(spmi_read(0x04, 2) & 0xffff, ==, 0x6b04);
    g_assert_cmphex(spmi_read(0x39, 2) & 0xffff, ==, 3600);
    spmi_map(0, 0xc2); /* PM8150 GPIO3 */
    g_assert_cmphex(spmi_read(0x04, 2) & 0xffff, ==, 0x1010);
    spmi_map(4, 0xc0); /* PM8150L GPIO1: block type gate */
    g_assert_cmphex(spmi_read(0x04, 2) & 0xffff, ==, 0x1010);
    spmi_map(4, 0xcb); /* PM8150L GPIO12 (max77705 IRQ gpio11) */
    g_assert_cmphex(spmi_read(0x04, 1) & 0xff, ==, 0x10);
    /* MV pads: DTBO power-source=<1> pins, subtype 0x11. */
    spmi_map(0, 0xc8); /* PM8150 gpio9 hall/usb2_vbus */
    g_assert_cmphex(spmi_read(0x05, 1) & 0xff, ==, 0x11);
    spmi_map(0, 0xc9); /* PM8150 gpio10 usb2_vbus_det */
    g_assert_cmphex(spmi_read(0x05, 1) & 0xff, ==, 0x11);
    spmi_map(4, 0xc7); /* PM8150L gpio8 sde_fg_err */
    g_assert_cmphex(spmi_read(0x05, 1) & 0xff, ==, 0x11);
    spmi_map(4, 0xca); /* PM8150L gpio11 chg_int */
    g_assert_cmphex(spmi_read(0x05, 1) & 0xff, ==, 0x11);
    /* Status valid + high: MAX77705 IRQ deasserted. */
    g_assert_cmphex(spmi_read(0x08, 1) & 0xff, ==, 0x81);
    spmi_map(2, 0xc4); /* PM8150B identity omitted (run121) */
    g_assert_cmphex(spmi_read(0x04, 1) & 0xff, !=, 0x10);
    spmi_map(0, 0xb0); /* PM8150 SDAM */
    g_assert_cmphex(spmi_read(0x04, 2) & 0xffff, ==, 0x012e);
    /*
     * TCSR HW version + chip ID: SM8250 v2.0 for CPR
     * rail-table lookup, chip ID 0x6008 for DDR DCB naming.
     */
    /*
     * Arbiter IRQ accumulation (v5): QPNPINT regs reset
     * clear, latched+enabled bit appears in IRQ_STATUS
     * only after ACC_ENABLE, owner bitmap names the APID,
     * IRQ_CLEAR + LATCHED_CLR drain it.
     */
    spmi_map(4, 0xca);
    g_assert_cmphex(spmi_read(0x18, 1) & 0xff, ==, 0);
    g_assert_cmphex(spmi_read(0x15, 1) & 0xff, ==, 0);
    spmi_write(0x18, 0x02, 1); /* latched irq1 */
    spmi_write(0x15, 0x02, 1); /* EN_SET irq1 */
    g_assert_cmphex(spmi_read(0x15, 1) & 0xff, ==, 0x02);
    g_assert_cmpuint(readl(SPMI_APID + SPMI_CH * 0x10000 + 0x104),
                     ==, 0x02);
    g_assert_cmpuint(readl(SPMI_EE_PIC), ==, 0);
    writel(SPMI_APID + SPMI_CH * 0x10000 + 0x100, 1);
    g_assert_cmpuint(readl(SPMI_APID + SPMI_CH * 0x10000 + 0x100),
                     ==, 1);
    g_assert_cmpuint(readl(SPMI_EE_PIC), ==, 1u << SPMI_CH);
    spmi_write(0x14, 0x02, 1); /* LATCHED_CLR */
    g_assert_cmphex(spmi_read(0x18, 1) & 0xff, ==, 0);
    g_assert_cmpuint(readl(SPMI_APID + SPMI_CH * 0x10000 + 0x104),
                     ==, 0);
    g_assert_cmpuint(readl(SPMI_EE_PIC), ==, 0);
    spmi_write(0x16, 0x02, 1); /* EN_CLR */
    g_assert_cmphex(spmi_read(0x15, 1) & 0xff, ==, 0);

    g_assert_cmphex(readl(0x01fc8000), ==, 0x60080200);

    qtest_end();
}

static void test_ddr_pll_cal(void)
{
    /*
     * DDR PHY PLL-cal ACK: instance 0x09680000 (channel 0,
     * stride 0x80000), three PLLs at +0x38d00+{0x10,0x30,0x50}
     * done bit0, results at +8 from each poll reading a
     * mid-range cal code SBL1's abort check accepts.
     */
    static const uint32_t poll[3] = { 0x38d10, 0x38d30, 0x38d50 };
    int ch, i;

    r8q_start(NULL);
    for (ch = 0; ch < 2; ch++) {
        uint32_t inst = 0x09680000 + ch * 0x40000;

        for (i = 0; i < 3; i++) {
            g_assert_cmphex(readl(inst + poll[i]) & 1, ==, 1);
            g_assert_cmphex(readl(inst + poll[i] + 8) & 0x3ff,
                            ==, 0x110);
        }
    }
    /*
     * DDRSS mailbox freq switch: DSF shared-struct byte
     * changes once per switch triple, even to the same
     * frequency index.
     */
    writel(0x09050068, 0x09010002);
    writel(0x09050068, 0x09090002);
    writel(0x09050068, 0x09110002);
    g_assert_cmphex(qtest_readb(global_qtest, 0x09060f3d), ==, 1);
    writel(0x09050068, 0x09010002);
    g_assert_cmphex(qtest_readb(global_qtest, 0x09060f3d), ==, 2);
    /* DCC-monitor status low 16 bits read all set. */
    g_assert_cmphex(readl(0x0927641c) & 0xffff, ==, 0xffff);
    qtest_end();
}

static void test_pimem_cmd(void)
{
    /*
     * Pimem init command ACK at 0x00610000: status +0x98
     * bit0 reads clear before the command (XBL_SEC polls it
     * clear as busy), and set after ctrl +0x78 bit1 is
     * written (polled set as done at 0x146a0d18).  Key
     * register writes stick in the regfile.
     */
    r8q_start(NULL);
    g_assert_cmphex(readl(0x00610098) & 1, ==, 0);
    /*
     * Protected-range A end (+0x34) reads PBL-configured
     * 0x82000000 (TZ maps 0x80e00000..0x82000000 from
     * +0x28/+0x2c start and +0x30/+0x34 end); guest
     * writes replace the preset.
     */
    g_assert_cmphex(readl(0x00610034), ==, 0x82000000);
    writel(0x00610034, 0x81000000);
    g_assert_cmphex(readl(0x00610034), ==, 0x81000000);
    writel(0x00610004, 0xdeadbeef);
    g_assert_cmphex(readl(0x00610004), ==, 0xdeadbeef);
    writel(0x00610078, 1); /* ctrl bit0: no completion yet */
    g_assert_cmphex(readl(0x00610098) & 1, ==, 0);
    writel(0x00610078, 3); /* ctrl bit1: command completes */
    g_assert_cmphex(readl(0x00610098) & 1, ==, 1);
    /*
     * Regions 1/2: TZ 0x1c061b40 raises ctrl +0x7c/+0x80
     * bit1 and polls status +0x9c/+0xa0 bit0 set.  Clear
     * before, set after; a non-ctrl write sets nothing.
     */
    g_assert_cmphex(readl(0x0061009c) & 1, ==, 0);
    g_assert_cmphex(readl(0x006100a0) & 1, ==, 0);
    writel(0x00610084, 2);
    g_assert_cmphex(readl(0x006100a0) & 1, ==, 0);
    writel(0x0061007c, 2);
    g_assert_cmphex(readl(0x0061009c) & 1, ==, 1);
    writel(0x00610080, 2);
    g_assert_cmphex(readl(0x006100a0) & 1, ==, 1);
    qtest_end();
}

static void test_xpu_group_bitmap(void)
{
    /*
     * DRAM xPU (id 46) at 0x0922e000: ID registers at
     * +0x3ec.. and the group-enable bitmap at +0x900 must
     * read PBL-configured, or XBL_SEC's range-to-group match
     * (0x146a3ca4) finds no enabled group for the APDP DRAM
     * segment and fatals with 0x37.
     */
    r8q_start(NULL);
    g_assert_cmphex(readl(0x0922e3f8) & 3, ==, 2); /* xPU type 2 */
    g_assert_cmphex(readl(0x0922e900), ==, 1);
    g_assert_cmphex(readl(0x0922e904), ==, 0);
    writel(0x0922e900, 0); /* cannot clear PBL-enabled groups */
    g_assert_cmphex(readl(0x0922e900), ==, 1);
    /*
     * Neighbouring xPU bases at 0x2000 stride (resource
     * table 0x146aa530): QSEE id 0x27 at 0x61c000 sits
     * inside the 64 KiB ACK window of id 0x2a at 0x616000,
     * and id 0x23/0x39/0x22 at 0x1520000/0x1522000/
     * 0x1524000 likewise overlap.  IDR/bitmap must decode
     * per-stride or XBL_SEC fatals 0x37 in QSEE auth.
     */
    g_assert_cmphex(readl(0x006163f8) & 3, ==, 2);
    g_assert_cmphex(readl(0x00616900), ==, 1);
    g_assert_cmphex(readl(0x0061c3f8) & 3, ==, 2);
    g_assert_cmphex(readl(0x0061c900), ==, 1);
    g_assert_cmphex(readl(0x015223f8) & 3, ==, 2);
    g_assert_cmphex(readl(0x01522900), ==, 1);
    qtest_end();
}

static void test_tz_smmu_idr(void)
{
    /*
     * TZ SMMU id 40 at 0x1e30000: IDR0 low byte is the
     * stream mapping group count from TZ's ctx table and
     * bits 9..12 the stream-ID size shift TZ 0x1c1156d4
     * checks stream 1..48 against; reading 0 from the
     * catch-all dead-looped TZ init (0x70007f).  IDR1
     * bits 8..11 must be 5..7.  IDRs are read-only;
     * SMR programming is regfile; the xPU bitmap decode
     * survives at the overlapping 0x1dc0000 base.
     */
    r8q_start(NULL);
    g_assert_cmphex(readl(0x01e30020) & 0xff, ==, 40);
    g_assert_cmphex((readl(0x01e30020) >> 9) & 0xf, ==, 6);
    g_assert_cmphex((readl(0x01e30024) >> 8) & 0xf, ==, 6);
    writel(0x01e30020, 0);
    g_assert_cmphex(readl(0x01e30020) & 0xff, ==, 40);
    writel(0x01e30804, 0x80000001); /* SMR(1) */
    g_assert_cmphex(readl(0x01e30804), ==, 0x80000001);
    g_assert_cmphex(readl(0x01dc0020) & 0xff, ==, 17);
    /* Apps SMMU IDR for HYP: IDR1 NUMCB must be nonzero
     * or HYP VirtBuff VCBAR malloc is zero-size and
     * VMManagerInit panics (dead-loop 0x80045848). */
    g_assert_cmphex(readl(0x15000024), ==, 96 | (6u << 28));
    g_assert_cmphex(readl(0x03da0024), ==, 8 | (2u << 28));
    g_assert_cmphex(readl(0x15000020) & 0xff, ==, 128);
    /* Kernel arm-smmu needs S1TS/S2TS (IDR0 bits 30/29)
     * or it probes -ENODEV and camera CB populate fails,
     * leaving NULL cb names for cam_smmu_get_handle. */
    g_assert_cmphex(readl(0x15000020) >> 27, ==, 0xf);
    /* NUMSIDB bits 9..12 = 14: vidc stream 0x2100 and
     * camera 0x2480 must fit the stream-ID mask. */
    g_assert_cmphex((readl(0x15000020) >> 9) & 0xf, ==, 14);
    g_assert_cmphex(readl(0x03da0020) >> 27, ==, 0xf);
    g_assert_cmphex(readl(0x15000028), ==, 0x1555);
    writel(0x15000024, 0);
    g_assert_cmphex(readl(0x15000024), ==, 96 | (6u << 28));
    g_assert_cmphex(readl(0x03da0024), ==, 8 | (2u << 28));
    /* GPUCC GPU SMMU clock CBCR/CMD: bit31 = !bit0. */
    writel(0x03d92004, 0);
    g_assert_cmphex(readl(0x03d92004) >> 31, ==, 1);
    writel(0x03d92000, 1);
    g_assert_cmphex(readl(0x03d92000) >> 31, ==, 0);
    g_assert_cmphex(readl(0x01dc0900), ==, 1);
    /* TZ xPU id 1 at 0x1dc1000, reached through the
     * overlapping 0x1dc0000 ACK window: IDR/bitmap decode
     * must alias at the 0x1000 stride or TZ caches a
     * type-0 ctx and region programming fails (0x70007e).
     * Type 1: BAM pipe AC assignment rejects a type-2 ctx
     * for this instance once cryptobam caps read nonzero. */
    g_assert_cmphex(readl(0x01dc13f8) & 3, ==, 1);
    g_assert_cmphex(readl(0x01dc13ec) & 0xff, ==, 0x3f);
    g_assert_cmphex(readl(0x01dc1900), ==, 1);
    /* TZ xPU id 55 (0x1db4000, no other window) and id 15
     * (0xf000000, TLMM stub sharing the base). */
    g_assert_cmphex(readl(0x01db43f8) & 3, ==, 2);
    g_assert_cmphex(readl(0x0f0003f8) & 3, ==, 2);
    writel(0x01db4830, 0x12345678); /* region bitmap */
    g_assert_cmphex(readl(0x01db4830), ==, 0x12345678);
    /*
     * TZ xPU id 58 at 0x962e000 (entry 21): group 4 is a
     * mode-3 entry (flags 0x21, full-range 0xffffffff;
     * disable_xpu_ac is 0 on stock, so it is not
     * skipped).  TZ ctx decode takes ctx+0x26 low bits
     * from IDR+0x3f0[1:0] and region programming
     * (0x1c117540) returns error 7 for mode 3 unless
     * that field is >= 2; reading 0 dead-looped TZ at
     * entry 21.  Same for id 34 (0x1524000) and id 18
     * (0x2f0000, type 1, regions to index 199, so a
     * 256 max-region IDR and region regs past +0x3000).
     */
    g_assert_cmphex(readl(0x0962e3f8) & 3, ==, 2);
    g_assert_cmphex((readl(0x0962e3f8) >> 16) + 1, ==, 64);
    g_assert_cmphex(readl(0x0962e3f0) & 3, ==, 2);
    writel(0x0962e1210, 1); /* region 4 permission reg */
    g_assert_cmphex(readl(0x0962e1210), ==, 1);
    g_assert_cmphex(readl(0x015243f0) & 3, ==, 2);
    g_assert_cmphex(readl(0x002f03f8) & 3, ==, 1);
    g_assert_cmphex((readl(0x002f03f8) >> 16) + 1, ==, 256);
    g_assert_cmphex(readl(0x002f03f0) & 3, ==, 2);
    writel(0x002f7370, 1); /* region 199 permission reg */
    g_assert_cmphex(readl(0x002f7370), ==, 1);
    /* TZ xPU id 30 at 0x3fe000. */
    g_assert_cmphex(readl(0x003fe3f8) & 3, ==, 2);
    /*
     * TZ xPU id 8 at 0x900000: QUPV3 AC init
     * (0x1c081c74) checks the QUP range
     * 0x904000..0x905000 against this instance and
     * 0x1c0c551c rejects a type-2 ctx (error 119,
     * dead-loop 0x70007e); it must report type 1.
     */
    g_assert_cmphex(readl(0x009003f8) & 3, ==, 1);
    /* Same QUPV3 check for the 0x804000..0x805000 range. */
    g_assert_cmphex(readl(0x008003f8) & 3, ==, 1);
    /* TLMM 0xf400000: QUPV3 range 0xf518000..0xf519000. */
    g_assert_cmphex(readl(0x0f4003f8) & 3, ==, 1);
    qtest_end();
}

static void test_apcs_pll_lock(void)
{
    /*
     * APCS PLLs at 0x0c2a0000/0x0c2a1000: lock bits 31/30
     * read clear before enable (so SBL1 programs the PLL),
     * set after enable bit2 (the polls at 0x1482e6d8 and
     * 0x1482cf30), while branch CBCRs at +0x2000.. keep
     * bit31 (CLK_OFF) clear after enable (0x1482d1e8).
     */
    r8q_start(NULL);
    g_assert_cmphex(readl(0x0c2a1000) & 0xc0000000U, ==, 0);
    writel(0x0c2a1000, 0x14); /* enable bits 2 and 4 */
    g_assert_cmphex(readl(0x0c2a1000) & 0xc0000000U, ==,
                    0xc0000000U);
    g_assert_cmphex(readl(0x0c2a0000) & 0xc0000000U, ==, 0);
    writel(0x0c2a0000, 4);
    g_assert_cmphex(readl(0x0c2a0000) & 0xc0000000U, ==,
                    0xc0000000U);
    writel(0x0c2a204c, 1); /* RCG CMD update trigger */
    g_assert_cmphex(readl(0x0c2a204c) & 1, ==, 0); /* self-clears */
    g_assert_cmphex(readl(0x0c2a204c) & 0x80000000U, ==, 0);
    qtest_end();
}

static void test_strict_gcc_uart_tlmm_conformance(void)
{
    uint32_t fr;

    r8q_start(NULL);

    /*
     * GCC CBCR ordering (S4; exact semantics stage 70):
     * GCC_CBCR is gcc_gpu_cfg_ahb_clk (gcc-kona.c
     * BRANCH_HALT, halt==enable 0x71004), so at reset
     * enable=0 and CLK_OFF (bit31) reads set; writing
     * enable clears CLK_OFF and bit0 sticks (it is not
     * an RCG update trigger); RMW bits survive.
     */
    g_assert_false(strict_poll_clear(GCC_CBCR, 1u << 31));
    writel(GCC_CBCR, 0x11); /* enable + a preserved RMW bit */
    g_assert_true(strict_poll_clear(GCC_CBCR, 1u << 31));
    g_assert_cmpuint(readl(GCC_CBCR) & 1, ==, 1);    /* enable sticks */
    g_assert_cmpuint(readl(GCC_CBCR) & 0x10, ==, 0x10);
    g_assert_cmpuint(readl(GCC_CBCR) & (1u << 30), ==, 0);

    /*
     * GPLL0 L_VAL at GCC+0x4 (gcc-kona.c gpll0 offset 0,
     * LUCID PLL_OFF_L_VAL 0x04) reads back exactly: a
     * window-wide bit30 ones mask made the kernel compute
     * gpll0 rate 2e16 and ufshcd core_clk enable fail -22
     * (stage 64).  MODE at +0 keeps the SBL1 bit30 poll.
     */
    writel(0x00100004, 30);
    g_assert_cmphex(readl(0x00100004), ==, 30u);
    writel(0x00100000, 0x10003c);
    g_assert_true(readl(0x00100000) & (1u << 30));
    /* SBL1 PLL at GCC+0x76000: MODE lock bit30, L_VAL exact. */
    writel(0x00176004, 41);
    g_assert_cmphex(readl(0x00176004), ==, 41u);
    writel(0x00176000, 0x100004);
    g_assert_true(readl(0x00176000) & (1u << 30));
    g_assert_cmphex(readl(0x00100000) & 0xffffu, ==, 0x3cu);

    /*
     * Bad access: a CBCR write with enable clear reports
     * CLK_OFF set (derived from enable, stage 70, not the
     * stored bit31); a bounded poll reports it (no hang)
     * and a well-formed rewrite recovers (S1/S4).
     */
    writel(GCC_CBCR, 0xfffffffeu);
    g_assert_false(strict_poll_clear(GCC_CBCR, 1u << 31));
    writel(GCC_CBCR, 1);
    g_assert_true(strict_poll_clear(GCC_CBCR, 1u << 31));

    /*
     * GCC GDSCR (stage 59, probe203 ufshcd -110): bit0
     * SW_COLLAPSE sticks (not self-cleared), bit31 PWR_ON
     * is its inverse, ones mask does not pollute status.
     */
    writel(GCC_UFS_PHY_GDSCR, 0);
    g_assert_cmphex(readl(GCC_UFS_PHY_GDSCR), ==, 0x80000000u);
    writel(GCC_UFS_PHY_GDSCR, 1);
    g_assert_cmphex(readl(GCC_UFS_PHY_GDSCR), ==, 1u);
    writel(GCC_UFS_PHY_GDSCR, 0);
    g_assert_cmphex(readl(GCC_UFS_PHY_GDSCR), ==, 0x80000000u);

    /*
     * CFG_GDSCR at GDSCR+4 (mainline drivers/clk/qcom/
     * gdsc.c, POLL_CFG_GDSCR domains): POWER_UP_COMPLETE
     * BIT(16) when on, POWER_DOWN_COMPLETE BIT(15) when
     * collapsed -- the register a mainline guest polls.
     * Negative: collapsed must not read power-up complete.
     */
    g_assert_cmphex(readl(GCC_UFS_PHY_GDSCR + 4), ==, 1u << 16);
    writel(GCC_UFS_PHY_GDSCR, 1);
    g_assert_cmphex(readl(GCC_UFS_PHY_GDSCR + 4), ==, 1u << 15);
    writel(GCC_UFS_PHY_GDSCR, 0);
    g_assert_cmphex(readl(GCC_UFS_PHY_GDSCR + 4), ==, 1u << 16);

    /*
     * UFS PHY PCS_READY (mainline phy-qcom-qmp-ufs.c,
     * v4 PCS_READY_STATUS +0x180 from PCS +0xc00): ready
     * only after START_CTRL asserted; negative first.
     */
    writel(0x01d87000 + 0xc00, 0);
    g_assert_cmphex(readl(0x01d87000 + 0xd80) & 1u, ==, 0u);
    writel(0x01d87000 + 0xc00, 0x3);
    g_assert_cmphex(readl(0x01d87000 + 0xd80) & 1u, ==, 1u);
    writel(0x01d87000 + 0xc00, 0);
    g_assert_cmphex(readl(0x01d87000 + 0xd80) & 1u, ==, 0u);

    /* PL011: FR is RO, ICR reserved ack is a no-op, TX still ready. */
    fr = readl(PL011_BASE + 0x18);
    writel(PL011_BASE + 0x18, 0xffffffffu);
    g_assert_cmphex(readl(PL011_BASE + 0x18), ==, fr);
    writel(PL011_BASE + 0x44, 0xffffffffu); /* ICR: ack everything */
    writel(PL011_BASE + 0x44, 0);           /* ack nothing */
    g_assert_true(readl(PL011_BASE + 0x18) & (1u << 7));
    writel(PL011_BASE + 0x00, 'x');         /* DR: must not wedge */
    g_assert_true(readl(PL011_BASE + 0x18) & (1u << 7));

    /* GENI UART is a model (stage 212): config writes stick,
     * status registers stay read-only.  TLMM stub below. */
    writel(GENI_UART_BASE + 0x100, 0xdeadbeef);
    g_assert_cmphex(readl(GENI_UART_BASE + 0x100), ==, 0xdeadbeef);
    writel(GENI_UART_BASE + 0x800, 0xffffffffu); /* TX_FIFO_ST RO */
    g_assert_cmpuint(readl(GENI_UART_BASE + 0x800), ==, 0);
    /* TLMM base+0x1000 is TZ xPU id 15 region regs, not
     * TLMM: writes stick there (see tz-smmu-idr test). */
    writel(TLMM_BASE + 0x100000, 0xdeadbeef);
    g_assert_cmpuint(readl(TLMM_BASE + 0x100000), ==, 0);
    writel(TLMM_BASE + 0xff0000, 0xffffffffu); /* tail of window */
    g_assert_cmpuint(readl(TLMM_BASE + 0xff0000), ==, 0);

    qtest_end();
}

static void test_strict_harness_bad_access(void)
{
    uint32_t frames;

    r8q_start("-audiodev none,id=aud0");

    /* Display: RO panel ID, reserved format/enable bits masked. */
    writel(MDSS_HARNESS + 0x04, 0xffffffffu);
    g_assert_cmphex(readl(MDSS_HARNESS + 0x04), ==, 0x53364533);
    writel(MDSS_HARNESS + 0x00, 0xffffffffu);
    g_assert_cmpuint(readl(MDSS_HARNESS + 0x00), ==, 3);
    writel(MDSS_HARNESS + 0x00, 0);
    writel(MDSS_HARNESS + 0x1c, 0xffffffffu);
    g_assert_cmpuint(readl(MDSS_HARNESS + 0x1c), ==, 1);
    writel(MDSS_HARNESS + 0x1c, 0);
    writel(MDSS_HARNESS + 0x18, 0xfffffffeu); /* ack reserved only */
    g_assert_cmpuint(readl(MDSS_HARNESS + 0x18), ==, 0);
    g_assert_cmpuint(readl(MDSS_HARNESS + 0x40), ==, 0); /* unknown */
    writel(MDSS_HARNESS + 0x40, 0xffffffffu);
    g_assert_cmpuint(readl(MDSS_HARNESS + 0x40), ==, 0);

    /* Touch: RO status/coords, ack-0 no-op, sub-word ID read. */
    writel(TOUCH_BASE + 0x04, 0xffffffffu);
    writel(TOUCH_BASE + 0x08, 0xffffffffu);
    g_assert_cmpuint(readl(TOUCH_BASE + 0x04), ==, 0);
    g_assert_cmpuint(readl(TOUCH_BASE + 0x08), ==, 0);
    writel(TOUCH_BASE + 0x18, 0);
    g_assert_cmphex(qtest_readb(global_qtest, TOUCH_BASE), ==, 0x35);

    /* Audio: run with no ring, misaligned period, then recover. */
    writel(AUDIO_BASE + 0x0c, 0);
    writel(AUDIO_BASE + 0x14, 0);
    writel(AUDIO_BASE + 0x04, 1);
    clock_step(25 * 1000 * 1000);
    g_assert_cmpuint(readl(AUDIO_BASE + 0x1c), ==, 0); /* POS stuck */
    writel(AUDIO_BASE + 0x04, 0);
    writel(AUDIO_BASE + 0x18, 1026);                    /* misaligned */
    g_assert_cmpuint(readl(AUDIO_BASE + 0x18), ==, 1024);
    writel(AUDIO_BASE + 0x28, 0xfffffffeu);             /* ack reserved */
    writel(AUDIO_BASE + 0x0c, SCRATCH);
    writel(AUDIO_BASE + 0x14, 4096);
    writel(AUDIO_BASE + 0x04, 1);
    clock_step(11 * 1000 * 1000);
    g_assert_true(readl(AUDIO_BASE + 0x08) & 4);        /* re-raised */
    writel(AUDIO_BASE + 0x28, 0);                       /* ack-0: no-op */
    g_assert_true(readl(AUDIO_BASE + 0x08) & 4);
    writel(AUDIO_BASE + 0x28, 1);
    g_assert_cmpuint(readl(AUDIO_BASE + 0x08) & 4, ==, 0);
    writel(AUDIO_BASE + 0x04, 0);

    /* Camera: zero/huge geometry, sensor mask, bad buffer, recover. */
    frames = readl(CAMERA_BASE + 0x20);
    writel(CAMERA_BASE + 0x0c, SCRATCH);
    writel(CAMERA_BASE + 0x14, 0);
    writel(CAMERA_BASE + 0x18, 2);
    writel(CAMERA_BASE + 0x1c, 16);
    writel(CAMERA_BASE + 0x04, 2);
    g_assert_cmpuint(readl(CAMERA_BASE + 0x20), ==, frames);
    writel(CAMERA_BASE + 0x14, 0xffffffffu); /* clamped, stride bad */
    writel(CAMERA_BASE + 0x04, 2);
    g_assert_cmpuint(readl(CAMERA_BASE + 0x20), ==, frames);
    writel(CAMERA_BASE + 0x24, 0xff);
    g_assert_cmpuint(readl(CAMERA_BASE + 0x24), ==, 3);
    writel(CAMERA_BASE + 0x24, 0);
    writel(CAMERA_BASE + 0x14, 4);
    writel(CAMERA_BASE + 0x0c, 0xdead0000u); /* unmapped buffer */
    writel(CAMERA_BASE + 0x04, 2);          /* bounded, no crash */
    writel(CAMERA_BASE + 0x28, 1);
    writel(CAMERA_BASE + 0x0c, SCRATCH);
    frames = readl(CAMERA_BASE + 0x20);
    writel(CAMERA_BASE + 0x04, 2);          /* recovery */
    g_assert_cmpuint(readl(CAMERA_BASE + 0x20), ==, frames + 1);
    g_assert_true(readl(CAMERA_BASE + 0x08) & 2);
    writel(CAMERA_BASE + 0x28, 0);
    g_assert_true(readl(CAMERA_BASE + 0x08) & 2);
    writel(CAMERA_BASE + 0x28, 1);
    g_assert_cmpuint(readl(CAMERA_BASE + 0x08) & 2, ==, 0);

    qtest_end();
}


static void test_strict_assert_mode_and_inject_plumbing(void)
{
    QDict *resp;

    /*
     * Assert mode on a stock-good sequence: no abort, zero S1+.
     * Injection spec is retained by the machine property; the
     * spmi:status-error point is wired into the SPMI ACK model
     * but consumed/logged only, with no guest-visible NAK yet
     * (GAP S7), so no NAK is asserted here.
     */
    qtest_start("-machine r8q,strict-validation=assert,"
                "strict-validation-inject=spmi:status-error:1 "
                "-m 512M -smp 2 -display none");
    resp = qtest_qmp(global_qtest,
        "{'execute': 'qom-get', 'arguments': {'path': '/machine',"
        " 'property': 'strict-validation'}}");
    g_assert_cmpstr(qdict_get_str(resp, "return"), ==, "assert");
    qobject_unref(resp);
    resp = qtest_qmp(global_qtest,
        "{'execute': 'qom-get', 'arguments': {'path': '/machine',"
        " 'property': 'strict-validation-inject'}}");
    g_assert_cmpstr(qdict_get_str(resp, "return"), ==,
                    "spmi:status-error:1");
    qobject_unref(resp);

    spmi_map(2, 0x42);
    spmi_write(0x20, 0xa5, 1);
    g_assert_cmphex(spmi_read(0x20, 1) & 0xff, ==, 0xa5);
    writel(GCC_CBCR, readl(GCC_CBCR) | 1);
    g_assert_true(strict_poll_clear(GCC_CBCR, 1u << 31));
    strict_assert_no_s1plus("assert");
    qtest_end();
}

/* One raw UTP request in @slot; returns OCS, acks IS.UTRCS. */
static uint32_t strict_ufs_send_slot(unsigned slot, uint64_t cmd_desc)
{
    UtpTransferReqDesc utrd = { 0 };
    UtpTransferReqDesc result;

    utrd.header.dword_0 =
        cpu_to_le32(1u << 28 | UFS_UTP_NO_DATA_TRANSFER |
                    UFS_UTP_REQ_DESC_INT_CMD);
    utrd.header.dword_2 = cpu_to_le32(UFS_OCS_INVALID_COMMAND_STATUS);
    utrd.command_desc_base_addr_hi = cpu_to_le32(cmd_desc >> 32);
    utrd.command_desc_base_addr_lo = cpu_to_le32(cmd_desc);
    utrd.response_upiu_offset = cpu_to_le16(UTP_RSP_OFFSET / 4);
    utrd.response_upiu_length = cpu_to_le16(sizeof(UtpUpiuRsp));
    utrd.prd_table_offset = cpu_to_le16(UTP_PRDT_OFFSET / 4);
    memwrite(UFS_UTRL + slot * sizeof(utrd), &utrd, sizeof(utrd));
    ufs_wreg(A_UTRLDBR, 1u << slot);
    ufs_wait_is(FIELD_DP32(0, IS, UTRCS, 1));
    g_assert_cmpuint(ufs_rreg(A_UTRLDBR) & (1u << slot), ==, 0);
    ufs_wreg(A_IS, FIELD_DP32(0, IS, UTRCS, 1));
    memread(UFS_UTRL + slot * sizeof(result), &result, sizeof(result));
    return le32_to_cpu(result.header.dword_2) & 0xf;
}

static uint32_t strict_ufs_nop(void)
{
    UtpUpiuReq req = { 0 };

    req.header.trans_type = UFS_UPIU_TRANSACTION_NOP_OUT;
    memwrite(UFS_CMD_DESC, &req, sizeof(req));
    return strict_ufs_send_slot(0, UFS_CMD_DESC);
}

static void test_strict_ufs_conformance(void)
{
    g_autoptr(GError) err = NULL;
    g_autofree char *dir = g_dir_make_tmp("r8q-ufs-strict-XXXXXX", &err);
    g_autofree char *img = NULL;
    g_autofree char *args = NULL;
    uint32_t cap, ver;
    int fd;

    g_assert_no_error(err);
    img = g_build_filename(dir, "lun0.img", NULL);
    fd = g_open(img, O_CREAT | O_WRONLY | O_BINARY, 0600);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(ftruncate(fd, 16 * 1024 * 1024), ==, 0);
    close(fd);
    args = g_strdup_printf(
        "-drive file=%s,format=raw,if=none,id=ufsimg "
        "-device ufs-lu,bus=ufs0,drive=ufsimg,lun=0", img);
    ufs_sync_completion = false;
    r8q_start(args);

    /* RO/reserved registers ignore writes (S3). */
    cap = ufs_rreg(A_CAP);
    ver = ufs_rreg(A_VER);
    ufs_wreg(A_CAP, 0xffffffffu);
    ufs_wreg(A_VER, 0xffffffffu);
    ufs_wreg(A_HCS, 0xffffffffu);
    ufs_wreg(0x0c, 0xffffffffu); /* reserved between VER and HCPID */
    g_assert_cmphex(ufs_rreg(A_CAP), ==, cap);
    g_assert_cmphex(ufs_rreg(A_VER), ==, ver);
    g_assert_cmpuint(ufs_rreg(0x0c), ==, 0);
    ufs_wreg(A_HCE, 0xfffffffeu); /* reserved bits only: stays off */
    g_assert_cmpuint(ufs_rreg(A_HCE), ==, 0);

    /*
     * Doorbell ordering (S4): ring before HCE and before UTRLBA is
     * programmed.  The zeroed descriptor at address 0 decodes as
     * NOP_OUT without the interrupt bit, so completion is bounded
     * and reported via UTRLCNR with IS.UTRCS clear -- not a wedge,
     * and not a spurious interrupt.  CNR ack-0 is a no-op (S6).
     */
    ufs_wreg(A_UTRLDBR, 1);
    {
        int i;

        for (i = 0; i < 1000 && !(ufs_rreg(A_UTRLCNR) & 1); i++) {
            clock_step(100);
        }
        g_assert_cmpint(i, <, 1000);
    }
    g_assert_cmpuint(ufs_rreg(A_UTRLDBR), ==, 0);
    g_assert_cmpuint(ufs_rreg(A_IS) & FIELD_DP32(0, IS, UTRCS, 1),
                     ==, 0);
    ufs_wreg(A_UTRLCNR, 0);
    g_assert_true(ufs_rreg(A_UTRLCNR) & 1);
    ufs_wreg(A_UTRLCNR, 1);
    g_assert_cmpuint(ufs_rreg(A_UTRLCNR) & 1, ==, 0);

    /* HCE reserved bits masked; bad UIC command errors, not hangs. */
    ufs_wreg(A_HCE, 0xffffffffu);
    g_assert_cmpuint(ufs_rreg(A_HCE), ==, 1);
    ufs_wreg(A_UCMDARG1, 0);
    ufs_wreg(A_UCMDARG2, 0);
    ufs_wreg(A_UCMDARG3, 0);
    ufs_wreg(A_UICCMD, 0x7f);
    ufs_wait_is(FIELD_DP32(0, IS, UCCS, 1));
    g_assert_cmpuint(ufs_rreg(A_UCMDARG2), ==,
                     UFS_UIC_CMD_RESULT_FAILURE);
    ufs_wreg(A_IS, FIELD_DP32(0, IS, UCCS, 1));

    /* Stock-good link startup + list programming (S2/S5). */
    ufs_wreg(A_UICCMD, UFS_UIC_CMD_DME_LINK_STARTUP);
    ufs_wait_is(FIELD_DP32(0, IS, UCCS, 1));
    ufs_wreg(A_IS, FIELD_DP32(0, IS, UCCS, 1));
    g_assert_cmpuint(ufs_rreg(A_UCMDARG2), ==, 0);
    ufs_wreg(A_UTRLBA, UFS_UTRL | 0x3ff); /* alignment bits masked */
    g_assert_cmphex(ufs_rreg(A_UTRLBA), ==, UFS_UTRL);
    ufs_wreg(A_UTRLBAU, 0);
    ufs_wreg(A_UTRLRSR, 1);
    g_assert_cmpuint(strict_ufs_nop(), ==, UFS_OCS_SUCCESS);
    g_assert_cmpuint(ufs_rreg(A_IS) &
                     (FIELD_DP32(0, IS, UE, 1) |
                      FIELD_DP32(0, IS, UTPES, 1) |
                      FIELD_DP32(0, IS, HCFES, 1)), ==, 0);

    /* IRQ ack semantics (S6): ack-0/reserved no-op, W1C clears. */
    {
        UtpUpiuReq req = { 0 };
        UtpTransferReqDesc utrd = { 0 };

        req.header.trans_type = UFS_UPIU_TRANSACTION_NOP_OUT;
        memwrite(UFS_CMD_DESC, &req, sizeof(req));
        utrd.header.dword_0 =
            cpu_to_le32(1u << 28 | UFS_UTP_REQ_DESC_INT_CMD);
        utrd.header.dword_2 =
            cpu_to_le32(UFS_OCS_INVALID_COMMAND_STATUS);
        utrd.command_desc_base_addr_lo = cpu_to_le32(UFS_CMD_DESC);
        utrd.response_upiu_offset = cpu_to_le16(UTP_RSP_OFFSET / 4);
        utrd.response_upiu_length = cpu_to_le16(sizeof(UtpUpiuRsp));
        utrd.prd_table_offset = cpu_to_le16(UTP_PRDT_OFFSET / 4);
        memwrite(UFS_UTRL, &utrd, sizeof(utrd));
        ufs_wreg(A_UTRLDBR, 1);
        ufs_wait_is(FIELD_DP32(0, IS, UTRCS, 1));
        ufs_wreg(A_IS, 0);
        ufs_wreg(A_IS, 1u << 31);
        g_assert_true(ufs_rreg(A_IS) & FIELD_DP32(0, IS, UTRCS, 1));
        ufs_wreg(A_IS, FIELD_DP32(0, IS, UTRCS, 1));
        g_assert_cmpuint(ufs_rreg(A_IS) &
                         FIELD_DP32(0, IS, UTRCS, 1), ==, 0);
    }

    /* Error injection: invalid transaction type (S7). */
    {
        UtpUpiuReq req = { 0 };
        uint32_t ocs;

        req.header.trans_type = 0x7f;
        memwrite(UFS_CMD_DESC, &req, sizeof(req));
        ocs = strict_ufs_send_slot(0, UFS_CMD_DESC);
        g_assert_cmpuint(ocs, !=, UFS_OCS_SUCCESS);
        g_assert_cmpuint(ocs, !=, UFS_OCS_INVALID_COMMAND_STATUS);
        g_assert_cmpuint(strict_ufs_nop(), ==, UFS_OCS_SUCCESS);
    }

    /* Error injection: invalid query opcode surfaces both codes. */
    {
        UtpUpiuReq req = { 0 };
        UtpUpiuRsp rsp;

        req.header.trans_type = UFS_UPIU_TRANSACTION_QUERY_REQ;
        req.header.query_func =
            UFS_UPIU_QUERY_FUNC_STANDARD_READ_REQUEST;
        req.qr.opcode = 0x7f;
        req.qr.length = UFS_QUERY_DESC_MAX_SIZE;
        memwrite(UFS_CMD_DESC, &req, sizeof(req));
        g_assert_cmpuint(strict_ufs_send_slot(0, UFS_CMD_DESC), !=,
                         UFS_OCS_SUCCESS);
        memread(UFS_CMD_DESC + UTP_RSP_OFFSET, &rsp, sizeof(rsp));
        g_assert_cmpuint(rsp.header.response, ==,
                         UFS_QUERY_RESULT_INVALID_OPCODE);
        g_assert_cmpuint(strict_ufs_nop(), ==, UFS_OCS_SUCCESS);
    }

    /* Error injection: SCSI to an unattached LUN. */
    {
        UtpUpiuReq req = { 0 };

        req.header.trans_type = UFS_UPIU_TRANSACTION_COMMAND;
        req.header.lun = 7;
        req.sc.cdb[0] = 0x00; /* TEST UNIT READY */
        memwrite(UFS_CMD_DESC, &req, sizeof(req));
        g_assert_cmpuint(strict_ufs_send_slot(0, UFS_CMD_DESC), !=,
                         UFS_OCS_SUCCESS);
        g_assert_cmpuint(strict_ufs_nop(), ==, UFS_OCS_SUCCESS);
    }

    /* Misaligned command descriptor: completes exactly once (S5). */
    {
        UtpUpiuReq req = { 0 };
        uint32_t ocs;

        req.header.trans_type = UFS_UPIU_TRANSACTION_NOP_OUT;
        memwrite(UFS_CMD_DESC + 2, &req, sizeof(req));
        ocs = strict_ufs_send_slot(0, UFS_CMD_DESC + 2);
        g_assert_cmpuint(ocs, !=, UFS_OCS_INVALID_COMMAND_STATUS);
        g_assert_cmpuint(strict_ufs_nop(), ==, UFS_OCS_SUCCESS);
    }

    /*
     * Multi-slot doorbell in one write: good slot 0 + invalid
     * slot 1 both complete, CNR reports both, partial CNR ack
     * clears only the acked slot (S4/S6).
     */
    {
        UtpUpiuReq req = { 0 };
        UtpTransferReqDesc utrd = { 0 };
        int i;

        req.header.trans_type = UFS_UPIU_TRANSACTION_NOP_OUT;
        memwrite(UFS_CMD_DESC, &req, sizeof(req));
        utrd.header.dword_0 =
            cpu_to_le32(1u << 28 | UFS_UTP_REQ_DESC_INT_CMD);
        utrd.header.dword_2 =
            cpu_to_le32(UFS_OCS_INVALID_COMMAND_STATUS);
        utrd.command_desc_base_addr_lo = cpu_to_le32(UFS_CMD_DESC);
        utrd.response_upiu_offset = cpu_to_le16(UTP_RSP_OFFSET / 4);
        utrd.response_upiu_length = cpu_to_le16(sizeof(UtpUpiuRsp));
        utrd.prd_table_offset = cpu_to_le16(UTP_PRDT_OFFSET / 4);
        memwrite(UFS_UTRL, &utrd, sizeof(utrd));
        /* Slot 1: invalid transaction type at a second descriptor. */
        req.header.trans_type = 0x7f;
        memwrite(UFS_CMD_DESC + 0x10000, &req, sizeof(req));
        utrd.command_desc_base_addr_lo =
            cpu_to_le32(UFS_CMD_DESC + 0x10000);
        memwrite(UFS_UTRL + sizeof(utrd), &utrd, sizeof(utrd));
        ufs_wreg(A_UTRLCNR, 0x3); /* clear stale CNR first */
        ufs_wreg(A_UTRLDBR, 0x3);
        for (i = 0; i < 1000 &&
                    (ufs_rreg(A_UTRLCNR) & 0x3) != 0x3; i++) {
            clock_step(100);
        }
        g_assert_cmpuint(ufs_rreg(A_UTRLCNR) & 0x3, ==, 0x3);
        g_assert_cmpuint(ufs_rreg(A_UTRLDBR) & 0x3, ==, 0);
        ufs_wreg(A_IS, FIELD_DP32(0, IS, UTRCS, 1));
        ufs_wreg(A_UTRLCNR, 0x1);
        g_assert_cmpuint(ufs_rreg(A_UTRLCNR) & 0x3, ==, 0x2);
        ufs_wreg(A_UTRLCNR, 0x2);
        g_assert_cmpuint(strict_ufs_nop(), ==, UFS_OCS_SUCCESS);
    }

    qtest_end();
    g_unlink(img);
    g_rmdir(dir);
}

/* ------------------------------------------------------------------ */
/* Strict validation                                                   */
/* ------------------------------------------------------------------ */

static char *strict_qom_get_str(const char *property)
{
    QDict *resp = qtest_qmp(global_qtest,
        "{ 'execute': 'qom-get', 'arguments': "
        "{ 'path': '/machine', 'property': %s } }", property);
    char *value;

    g_assert(qdict_haskey(resp, "return"));
    value = g_strdup(qdict_get_str(resp, "return"));
    qobject_unref(resp);
    return value;
}

static void test_strict_validation(void)
{
    g_autofree char *mode = NULL;
    g_autofree char *summary = NULL;
    QDict *resp;
    int i;

    /* Default warn; small poll bound so spin detection is testable. */
    qtest_start("-machine r8q,strict-validation-poll-limit=8 "
                "-m 512M -smp 2 -display none");
    mode = strict_qom_get_str("strict-validation");
    g_assert_cmpstr(mode, ==, "warn");

    /* Poll-spin: IS stays 0 across the bound (S0, once). */
    for (i = 0; i < 16; i++) {
        g_assert_cmpuint(ufs_rreg(A_IS), ==, 0);
    }
    /* Reserved bits in IE, reserved IRQ ack, RO CAP write (S1). */
    ufs_wreg(A_IE, 0xffffffff);
    ufs_wreg(A_IS, 0x80000000);
    ufs_wreg(A_CAP, 0xdeadbeef);
    /* List enable with a null DMA base (S2 dma + ordering). */
    ufs_wreg(A_UTRLRSR, 1);
    ufs_wreg(A_UTRLRSR, 0);
    /* Unaligned list base low bits (S1 reserved). */
    ufs_wreg(A_UTRLBA, SCRATCH | 0x1);
    ufs_wreg(A_UTRLBA, SCRATCH);
    ufs_wreg(A_UTRLRSR, 1);
    /* Doorbell before HCE enable (S2 ordering, warn continues). */
    ufs_wreg(A_UTRLDBR, 1);
    /* Unmodelled tail offset (S0 unknown). */
    ufs_wreg(0x2ffc, 1);

    summary = strict_qom_get_str("strict-validation-summary");
    g_assert_true(strstr(summary, "mode=warn"));
    g_assert_true(strstr(summary, "kind poll=1"));
    g_assert_true(strstr(summary, "kind irq-ack=1"));
    g_assert_true(strstr(summary, "kind readonly=1"));
    g_assert_true(strstr(summary, "kind dma=1"));
    g_assert_true(strstr(summary, "kind unknown=1"));
    g_assert_true(strstr(summary, "kind reserved="));
    g_assert_true(strstr(summary, "kind ordering="));
    g_assert_true(strstr(summary, "S2="));

    /* Same summary through HMP. */
    resp = qtest_qmp(global_qtest,
        "{ 'execute': 'human-monitor-command', 'arguments': "
        "{ 'command-line': 'info r8q-strict' } }");
    g_assert_true(strstr(qdict_get_str(resp, "return"),
                         "strict-validation: mode=warn"));
    qobject_unref(resp);

    qtest_end();
}

static void test_strict_validation_off_and_assert_s1(void)
{
    g_autofree char *summary = NULL;

    /* Off: identical bad accesses record nothing. */
    qtest_start("-machine r8q,strict-validation=off -m 512M "
                "-smp 2 -display none");
    ufs_wreg(A_IE, 0xffffffff);
    ufs_wreg(A_CAP, 0xdeadbeef);
    summary = strict_qom_get_str("strict-validation-summary");
    g_assert_true(strstr(summary, "mode=off violations=0"));
    qtest_end();
    g_clear_pointer(&summary, g_free);

    /*
     * Assert stops only on S2+; an S1 reserved write logs and
     * the machine keeps running.
     */
    qtest_start("-machine r8q,strict-validation=assert -m 512M "
                "-smp 2 -display none");
    ufs_wreg(A_IE, 0xffffffff);
    summary = strict_qom_get_str("strict-validation-summary");
    g_assert_true(strstr(summary, "mode=assert violations=1"));
    g_assert_true(strstr(summary, "S1=1"));
    qtest_end();
}

static void test_strict_validation_inject(void)
{
    g_autofree char *summary = NULL;

    qtest_start("-machine r8q,strict-validation-inject=ufs:is-error:1 "
                "-m 512M -smp 2 -display none");
    /* Injected IS.UE exactly once. */
    g_assert_true(ufs_rreg(A_IS) & (1u << 2));
    g_assert_cmpuint(ufs_rreg(A_IS) & (1u << 2), ==, 0);
    summary = strict_qom_get_str("strict-validation-summary");
    g_assert_true(strstr(summary, "injected=1"));
    qtest_end();
}

/* LLCC icbcfg address-map copies TZ /dev/icbcfg/boot reads. */
static void test_llcc_icbcfg(void)
{
    int copy, i;

    static const struct {
        uint64_t size, end;
    } regions[6] = {
        { 0x080000000ULL, 0x080000000ULL },
        { 0x200000000ULL, 0x280000000ULL },
        { 0x080000000ULL, 0x300000000ULL },
        { 0x100000000ULL, 0x400000000ULL },
        { 0x100000000ULL, 0x500000000ULL },
        { 0x100000000ULL, 0x600000000ULL },
    };

    r8q_start(NULL);
    for (copy = 0; copy < 4; copy++) {
        uint64_t base = 0x09248080ULL + copy * 0x80000;

        /*
         * Header bits 4..9: regions 0..1 flag-clear (the
         * group TZ get-info accumulates into the DRAM range
         * {0x80000000, 0x200000000}), regions 2..5 flag-set
         * (close/skip).  All-set left TZ's containment
         * table empty and AC heap init failed error 43.
         */
        g_assert_cmphex(readl(base) & 0x3f0, ==, 0x3c0);
        for (i = 0; i < 6; i++) {
            uint64_t e = base + 4 + i * 16;
            uint64_t size = readl(e) |
                            ((uint64_t)(readl(e + 4) & 0xf) << 32);
            uint64_t end = readl(e + 8) |
                           ((uint64_t)(readl(e + 12) & 0xf) << 32);

            g_assert_cmpuint(size, ==, regions[i].size);
            g_assert_cmpuint(end, ==, regions[i].end);
        }
    }
    qtest_end();
}

static void test_sec_watchdog(void)
{
    const uint64_t base = 0x0c230000ULL;

    r8q_start(NULL);
    /* TZ sequence: CTL disable, bark 6000<<5, poll bit31. */
    writel(base + 4, readl(base + 4) & 0x80000006U);
    writel(base + 0xc, 6000U << 5);
    g_assert_cmphex(readl(base + 0xc), ==, 0x8002ee00U);
    writel(base + 0x10, 22000U << 5);
    g_assert_cmphex(readl(base + 0x10), ==, 0x800abe00U);
    writel(base + 4, 0x80000001U);
    g_assert_cmphex(readl(base + 4), ==, 0x80000001U);
    writel(base, 1);
    g_assert_cmphex(readl(base), ==, 0);
    qtest_end();
}

static void test_soc_reset(void)
{
    r8q_start(NULL);
    /* Reset trigger reads back 0 (stock sites ldr wzr). */
    g_assert_cmphex(readl(0x0c264000ULL), ==, 0);
    /* Write requests a guest system reset; the machine must
     * come back responsive (warm reset, regfiles persist). */
    writel(0x0c264000ULL, 0);
    g_assert_cmphex(readl(0x01fc8000ULL) & 0xffff0000U,
                    ==, 0x60080000U);
    qtest_end();
}

static void test_apcs_reset_status(void)
{
    r8q_start(NULL);
    /* Cold boot: reset-status clear, TZ fresh init. */
    g_assert_cmphex(readl(0x0c2f0000ULL), ==, 0);
    g_assert_cmphex(readl(0x0c2f0004ULL), ==, 0);
    g_assert_cmphex(readl(0x0c2f0024ULL), ==, 0);
    g_assert_cmphex(readl(0x01fd3000ULL) & 0x10, ==, 0);
    /* DSF struct marker + DDRSS control marker. */
    writel(0x09060028ULL, 0x37dd37ddU);
    writel(0x09050010ULL, 0x37dd37ddU);
    /* Guest warm reset: resume terms + scratch bit4. */
    writel(0x0c264000ULL, 0);
    /* DSF shared struct retained, control half reset. */
    g_assert_cmphex(readl(0x09060028ULL), ==, 0x37dd37ddU);
    g_assert_cmphex(readl(0x09050010ULL), ==, 0);
    /* Scratch clear at SBL1 time, before TZ-entry read. */
    g_assert_cmphex(readl(0x01fd3000ULL) & 0x30, ==, 0);
    /* No resume-decode preset: fresh TZ init (stage 40). */
    g_assert_cmphex((readl(0x0c2f0000ULL) >> 4) & 7, ==, 0);
    /* +0x04 bit1: SBL1 warm DDR (ALT_ARES) retained term. */
    g_assert_cmphex(readl(0x0c2f0004ULL) & 0x2, !=, 0);
    g_assert_cmphex(readl(0x0c2f0024ULL) & 0xf, !=, 6);
    /* TZ-entry APCS +0 read above re-presented bit4. */
    g_assert_cmphex(readl(0x01fd3000ULL) & 0x10, !=, 0);
    /* Shared-info s2/s3 flag: warm gate in dload_check. */
    g_assert_cmphex(readl(0x146bf01cULL), ==, 1);
    qtest_end();
}

static void test_rpmh_config(void)
{
    const uint64_t base = 0x18200000ULL;
    uint32_t cfg;

    r8q_start(NULL);
    /* DRV_PRNT_CHLD_CONFIG: drv0 TCS 4, drv2 TCS 8, NCPT 16. */
    cfg = readl(base + 0xc);
    g_assert_cmpuint(cfg & 0x3f, ==, 4);
    g_assert_cmpuint((cfg >> 12) & 0x3f, ==, 8);
    g_assert_cmpuint(cfg >> 27, ==, 16);
    /* Same register at the next DRV base; read-only. */
    g_assert_cmphex(readl(base + 0x1000c), ==, cfg);
    writel(base + 0xc, 0xffffffffU);
    g_assert_cmphex(readl(base + 0xc), ==, cfg);
    /* TCS STATUS idle bit0 for all 4 TCS; IRQ_CLEAR w1c. */
    for (cfg = 0; cfg < 4; cfg++) {
        g_assert_cmpuint(readl(base + 0xd18 + cfg * 0x2a0) & 1,
                         ==, 1);
    }
    /* drv2 (APSS) has 8 TCS, all idle (ABL RpmhDxe). */
    for (cfg = 0; cfg < 8; cfg++) {
        g_assert_cmpuint(readl(base + 0x20000 + 0xd18 +
                               cfg * 0x2a0) & 1, ==, 1);
    }
    writel(base + 0xd04, 0xfU);
    writel(base + 0xd08, 0x5U);
    g_assert_cmphex(readl(base + 0xd04), ==, 0xaU);
    g_assert_cmphex(readl(base + 0xd08), ==, 0);
    /*
     * TCS trigger (CONTROL +0x14 AMC bit24) completes
     * CMD_ENABLE (+0x1c) commands synchronously:
     * CMD_STATUS ISSUED|COMPL and IRQ_STATUS bit.
     * Trigger with nothing enabled, and CMD_ENABLE
     * without trigger, must not complete.
     */
    writel(base + 0xd08, 0xfU);
    g_assert_cmphex(readl(base + 0xd04), ==, 0);
    writel(base + 0xd00 + 2 * 0x2a0 + 0x14, 0x01010000U);
    g_assert_cmphex(readl(base + 0xd04), ==, 0);
    /* cmd0: write mx.lvl 0x30010 = 7; cmd1: read it back. */
    writel(base + 0xd00 + 2 * 0x2a0 + 0x30, 0x10108U);
    writel(base + 0xd00 + 2 * 0x2a0 + 0x34, 0x30010U);
    writel(base + 0xd00 + 2 * 0x2a0 + 0x38, 7U);
    writel(base + 0xd00 + 2 * 0x2a0 + 0x44, 0x108U);
    writel(base + 0xd00 + 2 * 0x2a0 + 0x48, 0x30010U);
    writel(base + 0xd00 + 2 * 0x2a0 + 0x1c, 3U);
    g_assert_cmphex(readl(base + 0xd04), ==, 0);
    g_assert_cmphex(readl(base + 0xd00 + 2 * 0x2a0 + 0x3c), ==, 0);
    writel(base + 0xd00 + 2 * 0x2a0 + 0x14, 0x01010000U);
    g_assert_cmphex(readl(base + 0xd04), ==, 0x4U);
    g_assert_cmphex(readl(base + 0xd00 + 2 * 0x2a0 + 0x3c),
                    ==, (1U << 8) | (1U << 16));
    g_assert_cmphex(readl(base + 0xd00 + 2 * 0x2a0 + 0x50),
                    ==, (1U << 8) | (1U << 16));
    g_assert_cmphex(readl(base + 0xd00 + 2 * 0x2a0 + 0x54), ==, 7U);
    writel(base + 0xd08, 0x4U);
    g_assert_cmphex(readl(base + 0xd04), ==, 0);
    /* drv2 completion raises SPI 5 (kernel rpmh-rsc waits on
     * it); GICD_ISPENDR1 bit 5 = INTID 37.  IRQ_CLEAR drops it. */
    writel(base + 0x20000 + 0xd30, 0x10108U);
    writel(base + 0x20000 + 0xd34, 0x30000U);
    writel(base + 0x20000 + 0xd38, 7U);
    writel(base + 0x20000 + 0xd1c, 1U);
    writel(base + 0x20000 + 0xd14, 0x01010000U);
    g_assert_cmphex(readl(base + 0x20000 + 0xd04), ==, 1U);
    g_assert_cmpuint(readl(0x17a00204ULL) & (1U << 5), !=, 0);
    writel(base + 0x20000 + 0xd08, 1U);
    g_assert_cmphex(readl(base + 0x20000 + 0xd04), ==, 0);
    g_assert_cmpuint(readl(0x17a00204ULL) & (1U << 5), ==, 0);
    /* RSC trigger status mirrors the control index bit. */
    writel(base + 0x94090, 5U);
    g_assert_cmphex(readl(base + 0x94094), ==, 0x4U);
    writel(base + 0x94090, 0U);
    g_assert_cmphex(readl(base + 0x94094), ==, 0);
    /*
     * Display RSC (disp_rsc af20000, drv-id 0): config
     * drv0 TCS 2 (DT sleep 1 + wake 1), NCPT 16, read-only;
     * both TCS STATUS idle.  Reading config 0 failed
     * rpmh_probe_tcs_config -EINVAL and sde_rsc probe.
     */
    cfg = readl(0x0af2000cULL);
    g_assert_cmpuint(cfg & 0x3f, ==, 2);
    g_assert_cmpuint(cfg >> 27, ==, 16);
    writel(0x0af2000cULL, 0xffffffffU);
    g_assert_cmphex(readl(0x0af2000cULL), ==, cfg);
    g_assert_cmpuint(readl(0x0af21c18ULL) & 1, ==, 1);
    g_assert_cmpuint(readl(0x0af21eb8ULL) & 1, ==, 1);
    /*
     * Display RSC wake TCS1 trigger completes enabled
     * commands and raises SPI 129 (INTID 161,
     * GICD_ISPENDR5 bit 1); IRQ_CLEAR drops it.  Without
     * this the bootanim wake vote timed out into
     * rpmh_rsc_debug BUG/panic at guest t~336 (stage 91).
     * Negative: trigger with nothing enabled completes
     * nothing and raises no IRQ.
     */
    writel(0x0af21eb4ULL, 0x01010000U);
    g_assert_cmphex(readl(0x0af21c04ULL), ==, 0);
    writel(0x0af21ed0ULL, 0x10108U);
    writel(0x0af21ed4ULL, 0x50004U);
    writel(0x0af21ed8ULL, 0x6045c000U);
    writel(0x0af21ebcULL, 1U);
    writel(0x0af21eb4ULL, 0x01010000U);
    g_assert_cmphex(readl(0x0af21edcULL), ==, (1U << 8) | (1U << 16));
    g_assert_cmphex(readl(0x0af21c04ULL), ==, 2U);
    g_assert_cmpuint(readl(0x17a00214ULL) & (1U << 1), !=, 0);
    writel(0x0af21c08ULL, 2U);
    g_assert_cmphex(readl(0x0af21c04ULL), ==, 0);
    g_assert_cmpuint(readl(0x17a00214ULL) & (1U << 1), ==, 0);
    /*
     * SDE HW revision at MDSS base: Kona
     * SDE_HW_VER_600 = 0x60000000, read-only; reading
     * 0 failed catalog init -22 (stage 79).  Negative:
     * neighbouring MDSS register is plain regfile.
     */
    g_assert_cmphex(readl(MDSS_BASE), ==, 0x60000000U);
    writel(MDSS_BASE, 0xffffffffU);
    g_assert_cmphex(readl(MDSS_BASE), ==, 0x60000000U);
    writel(MDSS_BASE + 4, 0x12345678U);
    g_assert_cmphex(readl(MDSS_BASE + 4), ==, 0x12345678U);
    qtest_end();
}

static void test_apss_timer(void)
{
    uint32_t a, b;

    r8q_start(NULL);
    /* TZ delay frame at 0x17c25000 counts like 0x17c21000. */
    a = readl(0x17c25000ULL) & 0x3fffffffU;
    g_usleep(2000);
    b = readl(0x17c25000ULL) & 0x3fffffffU;
    g_assert_cmpuint((b - a) & 0x3fffffffU, >, 0);
    /*
     * CNTFRQ at frame+0x10 is 19.2 MHz, not the APSS
     * window ones mask: SBL1 udelay tick math divides by
     * it, and 0xc0000000 made every delay ~168x long
     * (stage 73 cold-boot crawl).
     */
    g_assert_cmphex(readl(0x17c21010ULL), ==, 19200000U);
    g_assert_cmphex(readl(0x17c25010ULL), ==, 19200000U);
    g_assert_cmphex(readl(0x0c221010ULL), ==, 19200000U);
    /*
     * TSENS TM TRDY first-round-complete (BIT(3) at
     * TM+0xe4, bases 0x0c263000/0x0c265000) and sensor
     * status valid+temp (BIT(21)|code at TM+0xa0+n*4,
     * BIT(16)|code at MIN_TEMP TM+0xec): reading 0 put
     * every kernel get_temp() into the dump+SCM-reinit
     * path (stage 74 initcall crawl).
     */
    g_assert_cmphex(readl(0x0c2630e4ULL), ==, 1U << 3);
    g_assert_cmphex(readl(0x0c2650e4ULL), ==, 1U << 3);
    g_assert_cmphex(readl(0x0c2630a0ULL), ==, (1U << 21) | 300U);
    g_assert_cmphex(readl(0x0c2650dcULL), ==, (1U << 21) | 300U);
    g_assert_cmphex(readl(0x0c2630ecULL), ==, (1U << 16) | 300U);
    qtest_end();
}

static void test_aop_qmp(void)
{
    r8q_start(NULL);
    g_assert_cmphex(readl(0x0c300000ULL), ==, 0xa0c00c1eU);
    writel(0x0c300000ULL, 0x4d41494cU);
    g_assert_cmphex(readl(0x0c300000ULL), ==, 0x4d41494cU);
    qtest_end();
}

static void test_aop_dalcfg(void)
{
    const uint64_t mailbox = 0x0c3f000cULL;
    const uint64_t blob = 0x80860000ULL;
    uint32_t i;

    r8q_start(NULL);
    /* No AOP tables in DRAM: nothing is published. */
    g_assert_cmphex(readl(mailbox), ==, 0);
    /*
     * Seed the stock AOP property tables (aop.mbn DRAM
     * segment): "mx.lvl" is entry 2 of the first table,
     * with a sentinel value the blob must carry verbatim.
     */
    for (i = 0; i < 8; i += 4) {
        writel(0x808005e0ULL + 2 * 24 + i,
               i == 0 ? 0x6c2e786dU : 0x00006c76U);
    }
    writel(0x808005e0ULL + 2 * 24 + 8, 0x12345678U);
    /*
     * Type 5 (BCM) aux tail precedes its entries in the
     * stock AOP DRAM segment (tail 0x80800000, entries
     * 0x80800128): seed MC0 aux {max-freq, width} and a
     * distinct entry word so a tail==entries copy fails.
     */
    writel(0x80800000ULL, 0x002932e0U);
    writel(0x80800004ULL, 0x10U);
    writel(0x80800128ULL, 0x0030434dU); /* "MC0" */
    g_assert_cmphex(readl(mailbox), ==, blob);
    g_assert_cmphex(readl(blob), ==, 1);
    g_assert_cmphex(readl(blob + 4), ==, 0x0c0330dbU);
    /* Slot 0: type 3, offset 0, count 0x16. */
    g_assert_cmphex(readl(blob + 8) & 0xffffU, ==, 3);
    g_assert_cmphex(readl(blob + 0xc) >> 16, ==, 0x16);
    /* mx.lvl entry copied to blob + 0x90 + 2 * 24. */
    g_assert_cmphex(readl(blob + 0x90 + 2 * 24), ==, 0x6c2e786dU);
    g_assert_cmphex(readl(blob + 0x90 + 2 * 24 + 8), ==, 0x12345678U);
    /* Slot 2: type 5 BCM, aux copied from 0x80800000. */
    g_assert_cmphex(readl(blob + 2 * 16 + 8) & 0xffffU, ==, 5);
    {
        uint32_t off = (readl(blob + 2 * 16 + 8) >> 16) + 0x90;
        uint64_t aux = blob + off + 0x25 * 24;

        g_assert_cmphex(readl(blob + off), ==, 0x0030434dU);
        g_assert_cmphex(readl(aux), ==, 0x002932e0U);
        g_assert_cmphex(readl(aux + 4), ==, 0x10U);
    }
    /*
     * Slot 3: type 4 VRM table, 77 entries (74 static
     * AOP names + dynamically registered ldoa9 stage
     * 45, smpa4/smpf2 stage 57), ldoa12 at 33.
     */
    g_assert_cmphex(readl(blob + 3 * 16 + 8) & 0xffffU, ==, 4);
    g_assert_cmphex(readl(blob + 3 * 16 + 0xc) >> 16, ==, 77);
    /*
     * Slot versions (+0x10): static type 3/5 tables are
     * 0x1000 in stock AOP, the VRM table is 0x0100;
     * PmicDxe rejects VRM major > 1 (stage 45), so the
     * VRM slot must not carry the static-table value.
     */
    g_assert_cmphex(readl(blob + 0x10) & 0xffffU, ==, 0x1000);
    g_assert_cmphex(readl(blob + 2 * 16 + 0x10) & 0xffffU,
                    ==, 0x1000);
    g_assert_cmphex(readl(blob + 3 * 16 + 0x10) & 0xffffU,
                    ==, 0x0100);
    g_assert_cmphex(readl(blob + 3 * 16 + 0x10) & 0xff00U,
                    !=, 0x1000);
    {
        uint32_t off = (readl(blob + 3 * 16 + 8) >> 16) + 0x90;
        uint64_t e = blob + off + 33 * 24;

        g_assert_cmphex(readl(e), ==, 0x616f646cU); /* ldoa */
        g_assert_cmphex(readl(e + 4) & 0xffffffU, ==, 0x3231U);
        g_assert_cmphex(readl(e + 8), ==, 0x40000U + (33U << 8));
        g_assert_cmphex(readl(e + 16), ==, 0x40000U + (33U << 8));
        e = blob + off + 74 * 24;
        g_assert_cmphex(readl(e), ==, 0x616f646cU); /* ldoa */
        g_assert_cmphex(readl(e + 4) & 0xffU, ==, 0x39U); /* 9 */
        g_assert_cmphex(readl(e + 8), ==, 0x40000U + (74U << 8));
    }
    /* Guest mailbox writes take over. */
    writel(mailbox, 0xdeadbeefU);
    g_assert_cmphex(readl(mailbox), ==, 0xdeadbeefU);
    qtest_end();
}

static void test_gpucc_pll(void)
{
    r8q_start(NULL);
    /* CBCR CLK_OFF (bit31) is the inverse of CLK_ENABLE. */
    g_assert_cmpuint(readl(0x03d9100cULL) >> 31, ==, 1);
    g_assert_cmpuint(readl(0x03d9106cULL) >> 31, ==, 1);
    writel(0x03d9100cULL, 1U);
    g_assert_cmphex(readl(0x03d9100cULL), ==, 1U);
    writel(0x03d9100cULL, 0U);
    g_assert_cmphex(readl(0x03d9100cULL), ==, 0x80000000U);
    writel(0x03d91508ULL, 0x10U);
    g_assert_cmphex(readl(0x03d91508ULL), ==, 0x10U);
    /*
     * Stage 79 GPUCC: gpu_cc_gmu_clk_src RCG CMD
     * 0x1120 UPDATE bit0 self-clears, ROOT_OFF bit31
     * = !ROOT_EN bit1; BRANCH_HALT CBCRs gx_gmu
     * 0x1064 / cx_gmu 0x1098 / cxo 0x109c CLK_OFF =
     * !enable.  Negative: CFG_RCGR 0x1124 plain.
     */
    g_assert_cmphex(readl(0x03d91120ULL), ==, 0x80000000U);
    writel(0x03d91120ULL, 3U);
    g_assert_cmphex(readl(0x03d91120ULL), ==, 2U);
    writel(0x03d91120ULL, 0U);
    g_assert_cmphex(readl(0x03d91120ULL), ==, 0x80000000U);
    writel(0x03d91124ULL, 0x100602U);
    g_assert_cmphex(readl(0x03d91124ULL), ==, 0x100602U);
    g_assert_cmphex(readl(0x03d91098ULL), ==, 0x80000000U);
    writel(0x03d91098ULL, 1U);
    g_assert_cmphex(readl(0x03d91098ULL), ==, 1U);
    writel(0x03d91098ULL, 0U);
    writel(0x03d91064ULL, 1U);
    g_assert_cmphex(readl(0x03d91064ULL), ==, 1U);
    writel(0x03d91064ULL, 0U);
    g_assert_cmphex(readl(0x03d9109cULL), ==, 0x80000000U);
    /* CX GDSC hw-ctrl PWR_ON follows SW_COLLAPSE (stage 76:
     * gdsc-regulator polls bit31 at 0x3d91540, not GDSCR). */
    writel(0x03d9106cULL, 0U);
    g_assert_cmphex(readl(0x03d91540ULL), ==, 0x80000000U);
    writel(0x03d9106cULL, 1U);
    g_assert_cmphex(readl(0x03d91540ULL), ==, 0U);
    writel(0x03d9106cULL, 0U);
    /* DISPCC CBCRs: same CLK_OFF semantics (probe161 poll). */
    g_assert_cmphex(readl(0x0af03000ULL), ==, 0x80000000U);
    writel(0x0af02080ULL, 1U);
    g_assert_cmphex(readl(0x0af02080ULL), ==, 1U);
    writel(0x0af02080ULL, 0U);
    g_assert_cmphex(readl(0x0af02080ULL), ==, 0x80000000U);
    /* Non-CBCR DISPCC register: plain regfile, no CLK_OFF. */
    writel(0x0af03004ULL, 0x10U);
    g_assert_cmphex(readl(0x0af03004ULL), ==, 0x10U);
    /* DISPCC RCG CMD update bit0 self-clears (probe163). */
    writel(0x0af022bcULL, 1U);
    g_assert_cmphex(readl(0x0af022bcULL), ==, 0U);
    writel(0x0af022c0ULL, 3U);
    g_assert_cmphex(readl(0x0af022c0ULL), ==, 2U);
    writel(0x0af020f8ULL, 1U);
    g_assert_cmphex(readl(0x0af020f8ULL), ==, 0U);
    /* DISPCC PLL MODE: lock bit31 follows enable bit2. */
    g_assert_cmphex(readl(0x0af00000ULL), ==, 0U);
    writel(0x0af00000ULL, 4U);
    g_assert_cmphex(readl(0x0af00000ULL), ==, 0x80000004U);
    writel(0x0af00000ULL, 5U);
    g_assert_cmphex(readl(0x0af00000ULL), ==, 0x80000005U);
    writel(0x0af00000ULL, 1U);
    g_assert_cmphex(readl(0x0af00000ULL), ==, 1U);
    writel(0x0af01000ULL, 4U);
    g_assert_cmphex(readl(0x0af01000ULL), ==, 0x80000004U);
    /*
     * Stage 79: DISPCC PLL1 MODE ACK_LATCH bit29
     * follows UPDATE bit22 (clk-alpha-pll.c
     * alpha_pll_lucid_set_rate requires it with
     * UPDATE_BYPASS bit23); negative: guest-written
     * ACK_LATCH alone does not stick, UPDATE clear
     * drops it.
     */
    writel(0x0af01000ULL, (1U << 22) | (1U << 23));
    g_assert_cmphex(readl(0x0af01000ULL), ==,
                    (1U << 22) | (1U << 23) | (1U << 29));
    writel(0x0af01000ULL, 1U << 29);
    g_assert_cmphex(readl(0x0af01000ULL), ==, 0U);
    writel(0x0af01000ULL, 0U);
    /* Negative: PLL +0x38 opmode is plain regfile. */
    writel(0x0af00038ULL, 1U);
    g_assert_cmphex(readl(0x0af00038ULL), ==, 1U);
    /* NPUCC/VIDEOCC/CAMCC CBCRs: LMH disable poll (stage 55). */
    g_assert_cmphex(readl(0x09981004ULL), ==, 0x80000000U);
    writel(0x09981004ULL, 1U);
    g_assert_cmphex(readl(0x09981004ULL), ==, 1U);
    writel(0x09981004ULL, 0U);
    g_assert_cmphex(readl(0x09981004ULL), ==, 0x80000000U);
    g_assert_cmphex(readl(0x0abf0d18ULL), ==, 0x80000000U);
    writel(0x0abf0bf8ULL, 1U);
    g_assert_cmphex(readl(0x0abf0bf8ULL), ==, 1U);
    /* CAMCC PLL1 L_VAL (+0x1004) is plain regfile, not CBCR. */
    writel(0x0ad01004ULL, 0x3eU);
    g_assert_cmphex(readl(0x0ad01004ULL), ==, 0x3eU);
    /* CAMCC PLL0 MODE: ACK_LATCH follows UPDATE (stage 67). */
    g_assert_cmphex(readl(0x0ad00000ULL), ==, 0U);
    writel(0x0ad00000ULL, (1U << 22) | (1U << 23));
    g_assert_cmphex(readl(0x0ad00000ULL), ==,
                    (1U << 22) | (1U << 23) | (1U << 29));
    writel(0x0ad00000ULL, 0U);
    g_assert_cmphex(readl(0x0ad00000ULL), ==, 0U);
    /* LOCK_DET/ACTIVE follow RESET_N; negative: OUTCTRL alone. */
    writel(0x0ad00000ULL, 7U);
    g_assert_cmphex(readl(0x0ad00000ULL), ==, 0xc0000007U);
    writel(0x0ad00000ULL, 1U);
    g_assert_cmphex(readl(0x0ad00000ULL), ==, 1U);
    writel(0x0ad02000ULL, 4U);
    g_assert_cmphex(readl(0x0ad02000ULL), ==, 0xc0000004U);
    /*
     * Stage 70 CAMCC exact classification (camcc-kona.c):
     * cam_cc_slow_ahb_clk_src RCG CMD 0x7058: ROOT_OFF
     * bit31 = !ROOT_EN bit1, CMD_UPDATE bit0 self-clears
     * (clk-rcg2.c); branch cam_cc_cpas_ahb_clk 0xc0f4
     * CLK_OFF = !enable; negative BRANCH_HALT_DELAY
     * cam_cc_core_ahb_clk 0xc150 is plain regfile.
     */
    g_assert_cmphex(readl(0x0ad07058ULL), ==, 0x80000000U);
    writel(0x0ad07058ULL, 3U);
    g_assert_cmphex(readl(0x0ad07058ULL), ==, 2U);
    writel(0x0ad07058ULL, 0U);
    g_assert_cmphex(readl(0x0ad07058ULL), ==, 0x80000000U);
    g_assert_cmphex(readl(0x0ad0c0f4ULL), ==, 0x80000000U);
    writel(0x0ad0c0f4ULL, 1U);
    g_assert_cmphex(readl(0x0ad0c0f4ULL), ==, 1U);
    writel(0x0ad0c150ULL, 0U);
    g_assert_cmphex(readl(0x0ad0c150ULL), ==, 0U);
    /*
     * Stage 75 CAMCC GDSCRs (kona.dtsi): titan_top
     * 0xc144 PWR_ON bit31 = !SW_COLLAPSE bit0; enable
     * clears bit0, disable sets it.  Negative: plain
     * regfile read 0x0 and cam_cpas enable timed out.
     * bps_gdsc 0x7004 and VIDEOCC mvs1c 0xc98 same.
     */
    writel(0x0ad0c144ULL, 1U);
    g_assert_cmphex(readl(0x0ad0c144ULL), ==, 1U);
    writel(0x0ad0c144ULL, 0U);
    g_assert_cmphex(readl(0x0ad0c144ULL), ==, 0x80000000U);
    writel(0x0ad07004ULL, 0U);
    g_assert_cmphex(readl(0x0ad07004ULL), ==, 0x80000000U);
    writel(0x0abf0c98ULL, 1U);
    g_assert_cmphex(readl(0x0abf0c98ULL), ==, 1U);
    writel(0x0abf0c98ULL, 0U);
    g_assert_cmphex(readl(0x0abf0c98ULL), ==, 0x80000000U);
    /*
     * Stage 75 CPAS top version identity: camera 480
     * at +0, CPAS 1.0.0 at +4 (cam_cpas_api.h);
     * negative: writes do not change identity.
     */
    g_assert_cmphex(readl(0x0ac40000ULL), ==, 0x00040800U);
    g_assert_cmphex(readl(0x0ac40004ULL), ==, 0x10000000U);
    writel(0x0ac40000ULL, 0U);
    g_assert_cmphex(readl(0x0ac40000ULL), ==, 0x00040800U);
    /* GCC camera HF/SF AXI CBCR CLK_OFF follows enable. */
    g_assert_cmphex(readl(0x0010b02cULL), ==, 0x80000000U);
    writel(0x0010b02cULL, 1U);
    g_assert_cmphex(readl(0x0010b02cULL), ==, 1U);
    writel(0x0010b02cULL, 0U);
    g_assert_cmphex(readl(0x0010b02cULL), ==, 0x80000000U);
    writel(0x0010b030ULL, 1U);
    g_assert_cmphex(readl(0x0010b030ULL), ==, 1U);
    /* GCC UFS card/phy ICE core CBCRs, same rule (stage 69). */
    g_assert_cmphex(readl(0x00177064ULL), ==, 0x80000000U);
    writel(0x00177064ULL, 1U);
    g_assert_cmphex(readl(0x00177064ULL), ==, 1U);
    writel(0x00177064ULL, 0U);
    g_assert_cmphex(readl(0x00177064ULL), ==, 0x80000000U);
    writel(0x00175064ULL, 1U);
    g_assert_cmphex(readl(0x00175064ULL), ==, 1U);
    /* USB3 AXI + GPU SNOC CBCRs, same rule (stage 69). */
    g_assert_cmphex(readl(0x0010f080ULL), ==, 0x80000000U);
    writel(0x00110080ULL, 1U);
    g_assert_cmphex(readl(0x00110080ULL), ==, 1U);
    writel(0x00171018ULL, 0U);
    g_assert_cmphex(readl(0x00171018ULL), ==, 0x80000000U);
    /*
     * Stage 70: whole BRANCH_HALT class from gcc-kona.c,
     * incl. the stage-69 stuck UFS phy clocks
     * (unipro_core 0x7705c, axi 0x77010, aggre 0x770cc),
     * pcie_wifi_clkref_en 0x8c004, ddrss_pcie_sf_tbu
     * 0x8d058.  CLK_OFF follows enable, enable sticks.
     */
    g_assert_cmphex(readl(0x0017705cULL), ==, 0x80000000U);
    writel(0x0017705cULL, 1U);
    g_assert_cmphex(readl(0x0017705cULL), ==, 1U);
    writel(0x0017705cULL, 0U);
    g_assert_cmphex(readl(0x0017705cULL), ==, 0x80000000U);
    writel(0x00177010ULL, 1U);
    g_assert_cmphex(readl(0x00177010ULL), ==, 1U);
    writel(0x001770ccULL, 0U);
    g_assert_cmphex(readl(0x001770ccULL), ==, 0x80000000U);
    writel(0x0018c004ULL, 1U);
    g_assert_cmphex(readl(0x0018c004ULL), ==, 1U);
    writel(0x0018d058ULL, 0U);
    g_assert_cmphex(readl(0x0018d058ULL), ==, 0x80000000U);
    /*
     * Negative: BRANCH_HALT_DELAY (ufs_phy_rx_symbol_0
     * 0x77020) and BRANCH_HALT_VOTED (pcie_0_mstr_axi
     * halt 0x6b01c) are not CBCR-modelled: no CLK_OFF,
     * bit0 self-clears like other GCC triggers.
     */
    writel(0x00177020ULL, 1U);
    g_assert_cmphex(readl(0x00177020ULL), ==, 0U);
    writel(0x0016b01cULL, 0U);
    g_assert_cmphex(readl(0x0016b01cULL), ==, 0U);
    /*
     * NPUCC RCG CMD (npucc-kona.c npu_cc_lmh_clk_src
     * 0x1060, npu_cc_xo_clk_src 0x1400): UPDATE bit0
     * self-clears, ROOT_OFF bit31 = !ROOT_EN bit1
     * (stage 70 exact classification, as CAMCC).
     */
    writel(0x09981060ULL, 1U);
    g_assert_cmphex(readl(0x09981060ULL), ==, 0x80000000U);
    writel(0x09981400ULL, 3U);
    g_assert_cmphex(readl(0x09981400ULL), ==, 2U);
    /*
     * VIDEOCC RCG video_cc_ahb_clk_src 0xbd4 same rule;
     * branch video_cc_ahb_clk 0xe58 CLK_OFF = !enable;
     * negative CFG_RCGR 0xbd8 plain regfile.
     */
    g_assert_cmphex(readl(0x0abf0bd4ULL), ==, 0x80000000U);
    writel(0x0abf0bd4ULL, 3U);
    g_assert_cmphex(readl(0x0abf0bd4ULL), ==, 2U);
    writel(0x0abf0e58ULL, 1U);
    g_assert_cmphex(readl(0x0abf0e58ULL), ==, 1U);
    writel(0x0abf0bd8ULL, 0U);
    g_assert_cmphex(readl(0x0abf0bd8ULL), ==, 0U);
    /*
     * Stage 81 GMU boot/HFI handshake (adreno_a6xx_gmu.c,
     * a6xx_reg.h dword offsets from GPU base 0x3d00000):
     * guest clears FW_INIT_RESULT, SYSRESET=0 boots ->
     * 0x100; negative: SYSRESET=1 -> 0, guest clear
     * sticks until next boot.  HFI_CTRL_INIT=1 ->
     * HFI_CTRL_STATUS bit0; cooperative-reset intr
     * bit17 -> FW_INIT_RESULT bit11.
     */
    writel(0x03d7e070ULL, 0U);
    g_assert_cmphex(readl(0x03d7e070ULL), ==, 0U);
    writel(0x03d7e000ULL, 0U);
    g_assert_cmphex(readl(0x03d7e070ULL), ==, 0x100U);
    writel(0x03d7e000ULL, 1U);
    g_assert_cmphex(readl(0x03d7e070ULL), ==, 0U);
    writel(0x03d7e000ULL, 0U);
    g_assert_cmphex(readl(0x03d7e600ULL), ==, 0U);
    writel(0x03d7e618ULL, 1U);
    g_assert_cmphex(readl(0x03d7e600ULL), ==, 1U);
    writel(0x03d7e650ULL, 1U << 17);
    g_assert_cmphex(readl(0x03d7e070ULL), ==, 0x900U);
    /* OOB gpu req: set BIT30 -> INFO BIT31; CLR clears. */
    writel(0x03d7e650ULL, 1U << 30);
    g_assert_cmphex(readl(0x03d7e648ULL), ==, 0x80000000U);
    writel(0x03d7e644ULL, 0x80000000U);
    g_assert_cmphex(readl(0x03d7e648ULL), ==, 0U);
    /* GBIF halt ack follows halt request (GX + CX). */
    writel(0x03d0f114ULL, 0x3U);
    g_assert_cmphex(readl(0x03d0f118ULL), ==, 0x3U);
    writel(0x03d00058ULL, 0x1U);
    g_assert_cmphex(readl(0x03d0005cULL), ==, 0x1U);
    writel(0x03d0f114ULL, 0U);
    g_assert_cmphex(readl(0x03d0f118ULL), ==, 0U);
    /*
     * Stage 82 CP ringbuffer/PM4 fence completion
     * (adreno_ringbuffer.c, adreno_pm4types.h): RB in DRAM
     * (identity VA shape), CP_ME_INIT + CP_MEM_WRITE +
     * CP_EVENT_WRITE CACHE_FLUSH_TS + IB (mem write +
     * type4 reg write + NOP) + interrupt-suppressed event.
     * WPTR submit must advance RPTR + shadow RPTR (idle),
     * perform the memory writes, and raise INT_0_STATUS
     * bit20; INT_CLEAR_CMD w1c clears it.  Negatives:
     * resubmit same WPTR is a no-op, overrun packet stops
     * the walk but RPTR still advances (labelled model).
     */
    {
        const uint64_t rb = SCRATCH + 0x300000;
        const uint64_t shadow = SCRATCH + 0x310000;
        const uint64_t mem = SCRATCH + 0x320000;
        const uint64_t ib = SCRATCH + 0x330000;
        /* type7 header: opcode<<16 | payload count. */
#define T7(op, cnt) ((7U << 28) | ((op) << 16) | (cnt))
        uint32_t cmds[30] = { 0 };
        uint32_t ibcmds[7] = {
            T7(0x3d, 3), (uint32_t)(mem + 12), 0, 0x2222,
            (4U << 28) | (0x900U << 8) | 1, 0xabcd,
            T7(0x10, 0),
        };

        cmds[0] = T7(0x48, 11); /* CP_ME_INIT */
        cmds[12] = T7(0x3d, 3); /* CP_MEM_WRITE */
        cmds[13] = (uint32_t)mem;
        cmds[15] = 0x1111;
        cmds[16] = T7(0x46, 4); /* CP_EVENT_WRITE */
        cmds[17] = 4; /* CACHE_FLUSH_TS */
        cmds[18] = (uint32_t)(mem + 4);
        cmds[20] = 7;
        cmds[21] = T7(0x3f, 3); /* CP_INDIRECT_BUFFER_PFE */
        cmds[22] = (uint32_t)ib;
        cmds[24] = 7;
        cmds[25] = T7(0x46, 4);
        cmds[26] = 4U | (1U << 31); /* no interrupt */
        cmds[27] = (uint32_t)(mem + 8);
        cmds[29] = 9;
        memwrite(rb, cmds, sizeof(cmds));
        memwrite(ib, ibcmds, sizeof(ibcmds));
        writel(shadow, 0);
        writel(0x03d02000ULL, (uint32_t)rb); /* CP_RB_BASE */
        writel(0x03d02004ULL, 0);
        writel(0x03d02008ULL, 12); /* CP_RB_CNTL: 8192 dwords */
        writel(0x03d02010ULL, (uint32_t)shadow);
        writel(0x03d02014ULL, 0);
        writel(0x03d000e0ULL, 1U << 20); /* INT_0_MASK */
        writel(0x03d0201cULL, 30); /* CP_RB_WPTR submit */
        g_assert_cmphex(readl(0x03d02018ULL), ==, 30);
        g_assert_cmphex(readl(shadow), ==, 30);
        g_assert_cmphex(readl(mem), ==, 0x1111);
        g_assert_cmphex(readl(mem + 4), ==, 7);
        g_assert_cmphex(readl(mem + 8), ==, 9);
        g_assert_cmphex(readl(mem + 12), ==, 0x2222);
        g_assert_cmphex(readl(0x03d02400ULL), ==, 0xabcd);
        g_assert_cmphex(readl(0x03d00804ULL), ==, 1U << 20);
        writel(0x03d000dcULL, 1U << 20); /* INT_CLEAR_CMD */
        g_assert_cmphex(readl(0x03d00804ULL), ==, 0);
        writel(0x03d0201cULL, 30); /* no-op resubmit */
        g_assert_cmphex(readl(0x03d00804ULL), ==, 0);
        writel(rb + 30 * 4, T7(0x3d, 5000)); /* overrun */
        writel(0x03d0201cULL, 31);
        g_assert_cmphex(readl(shadow), ==, 31);
        /*
         * Preemption switch: restore record for a second RB
         * (cntl/rptr/wptr/rptr_addr/rbase at +16/+20/+24/
         * +32/+40), trigger CP_CONTEXT_SWITCH_CNTL bit0;
         * incoming RB executes, CP_SW (bit8) raised, CNTL
         * bit0 clear (adreno_a6xx_preempt.c).
         */
        {
            const uint64_t rb2 = SCRATCH + 0x340000;
            const uint64_t shadow2 = SCRATCH + 0x348000;
            const uint64_t rec = SCRATCH + 0x350000;
            uint32_t cmds2[4] = {
                T7(0x3d, 3), (uint32_t)(mem + 16), 0, 0x3333,
            };

            memwrite(rb2, cmds2, sizeof(cmds2));
            writel(shadow2, 0);
            writel(rec + 16, 12);
            writel(rec + 20, 0);
            writel(rec + 24, 4);
            writel(rec + 32, (uint32_t)shadow2);
            writel(rec + 36, 0);
            writel(rec + 40, (uint32_t)rb2);
            writel(rec + 44, 0);
            writel(0x03d0228cULL, (uint32_t)rec);
            writel(0x03d02290ULL, 0);
            writel(0x03d000e0ULL, (1U << 20) | (1U << 8));
            writel(0x03d02280ULL, 1); /* trigger switch */
            g_assert_cmphex(readl(mem + 16), ==, 0x3333);
            g_assert_cmphex(readl(shadow2), ==, 4);
            g_assert_cmphex(readl(0x03d00804ULL), ==, 1U << 8);
            g_assert_cmphex(readl(0x03d02280ULL) & 1, ==, 0);
        }
#undef T7
    }
    qtest_end();
}

static void test_cryptobam(void)
{
    const uint64_t bam = 0x01dc4000ULL;
    const uint64_t ce = 0x01dfa000ULL;

    r8q_start(NULL);
    /* BAM revision/caps TZ pipe allocator checks. */
    g_assert_cmphex(readl(bam + 0x1000) & 0xff, ==, 0x20);
    g_assert_cmphex(readl(bam + 0x1008) & 0xff, ==, 8);
    g_assert_cmphex((readl(bam + 0x1008) >> 14) & 3, ==, 1);
    writel(bam + 0x1000, 0);
    g_assert_cmphex(readl(bam + 0x1000) & 0xff, ==, 0x20);
    /* Pipe ctrl regfile at +0x13000 + pipe * 0x1000. */
    writel(bam + 0x13000, 2U);
    g_assert_cmphex(readl(bam + 0x13000), ==, 2U);
    writel(bam + 0x14000, 2U);
    g_assert_cmphex(readl(bam + 0x14000), ==, 2U);
    /* CE version gate and SHA-256 capability bit4. */
    g_assert_cmpuint(readl(ce) >> 17, >=, 0x283);
    g_assert_cmphex(readl(ce + 0x108) & 0x10, ==, 0x10);
    /* Descriptor doorbell: producer data + consumer digest. */
    {
        const uint64_t fifo = DRAM_BASE + 0x200000;
        const uint64_t data = DRAM_BASE + 0x201000;
        const uint64_t out = DRAM_BASE + 0x202000;

        /* Pipe direction: ctrl bit3 set = consumer (TZ: 0x22/0x2a). */
        writel(bam + 0x13000, 0x22U);
        writel(bam + 0x14000, 0x2aU);
        writel(bam + 0x1381c, fifo);
        writel(bam + 0x13820, 0x1000);
        writel(bam + 0x13800, 0);
        /*
         * "abc" producer split as a non-final flags-0x00 chunk
         * plus a final flags-0xd0 chunk (stage 50 keymaster
         * segment 2 shape); direction comes from pipe ctrl,
         * and producer data must not be overwritten.
         */
        writel(data, 0x00636261U);
        /* Config command: single chunk (first+last, 0x34201). */
        writel(fifo + 0x80, 0x00dfa300U);
        writel(fifo + 0x84, 0x00034201U);
        writel(fifo + 0x88, 0xffffffffU);
        writel(fifo + 0x8c, 0);
        writel(fifo, fifo + 0x80);
        writel(fifo + 4, 16U | (0x0cU << 24));
        writel(fifo + 8, data);
        writel(fifo + 12, 2U);
        writel(fifo + 16, data + 2);
        writel(fifo + 20, 1U | (0xd0U << 24));
        writel(bam + 0x13818, 24);
        g_assert_cmphex(readl(bam + 0x13800) & 0xffff, ==, 24);
        g_assert_cmphex(readl(data), ==, 0x00636261U);
        /* Consumer descriptor on pipe 1, flags 0xc0. */
        writel(bam + 0x1481c, fifo + 0x100);
        writel(bam + 0x14820, 0x1000);
        writel(bam + 0x14800, 0);
        writel(fifo + 0x100, out);
        writel(fifo + 0x104, 32U | (0xc0U << 24));
        writel(bam + 0x14818, 8);
        g_assert_cmphex(readl(bam + 0x14800) & 0xffff, ==, 8);
        /* SHA-256("abc") first word, little-endian readback. */
        g_assert_cmphex(readl(out), ==, 0xbf1678baU);
        g_assert_cmphex(readl(ce + 0x100) & (1U << 19),
                        ==, 1U << 19);
        /* TZ 0x1c043718 success decode: (status & 0x302) == 2. */
        g_assert_cmphex(readl(ce + 0x100) & 0x302U, ==, 2U);
        /*
         * Later HWCE objects allocate fresh pipe pairs:
         * producer on pipe 4 (flags 0xd0) must hash, not
         * receive a digest over its input; consumer pipe 5.
         * IV-reset command descriptor first (flags 0x0c).
         */
        writel(fifo + 0x200, 0x00dfa300U);
        writel(fifo + 0x204, 0x00014201U);
        writel(fifo + 0x208, 0xffffffffU);
        writel(fifo + 0x20c, 0);
        writel(fifo + 0x210, 0x00dfa310U);
        writel(fifo + 0x214, 0x67e6096aU);
        writel(fifo + 0x218, 0xffffffffU);
        writel(fifo + 0x21c, 0);
        writel(fifo + 0x220, 0x00dfa314U);
        writel(fifo + 0x224, 0x85ae67bbU);
        writel(fifo + 0x228, 0xffffffffU);
        writel(fifo + 0x22c, 0);
        writel(fifo + 0x230, 0x00dfa318U);
        writel(fifo + 0x234, 0x72f36e3cU);
        writel(fifo + 0x238, 0xffffffffU);
        writel(fifo + 0x23c, 0);
        writel(fifo + 0x240, 0x00dfa31cU);
        writel(fifo + 0x244, 0x3af54fa5U);
        writel(fifo + 0x248, 0xffffffffU);
        writel(fifo + 0x24c, 0);
        writel(fifo + 0x250, 0x00dfa320U);
        writel(fifo + 0x254, 0x7f520e51U);
        writel(fifo + 0x258, 0xffffffffU);
        writel(fifo + 0x25c, 0);
        writel(fifo + 0x260, 0x00dfa324U);
        writel(fifo + 0x264, 0x8c68059bU);
        writel(fifo + 0x268, 0xffffffffU);
        writel(fifo + 0x26c, 0);
        writel(fifo + 0x270, 0x00dfa328U);
        writel(fifo + 0x274, 0xabd9831fU);
        writel(fifo + 0x278, 0xffffffffU);
        writel(fifo + 0x27c, 0);
        writel(fifo + 0x280, 0x00dfa32cU);
        writel(fifo + 0x284, 0x19cde05bU);
        writel(fifo + 0x288, 0xffffffffU);
        writel(fifo + 0x28c, 0);
        writel(bam + 0x17000, 0x22U);
        writel(bam + 0x18000, 0x2aU);
        writel(bam + 0x1781c, fifo + 0x300);
        writel(bam + 0x17820, 0x1000);
        writel(bam + 0x17800, 0);
        writel(fifo + 0x300, fifo + 0x200);
        writel(fifo + 0x304, 144U | (0x0cU << 24));
        writel(fifo + 0x308, data);
        writel(fifo + 0x30c, 3U | (0xd0U << 24));
        writel(bam + 0x17818, 16);
        g_assert_cmphex(readl(data), ==, 0x00636261U);
        writel(bam + 0x1881c, fifo + 0x400);
        writel(bam + 0x18820, 0x1000);
        writel(bam + 0x18800, 0);
        writel(fifo + 0x400, out);
        writel(fifo + 0x404, 32U | (0xc0U << 24));
        writel(bam + 0x18818, 8);
        g_assert_cmphex(readl(out), ==, 0xbf1678baU);
        /*
         * First/middle/last chunking (stage 55 abl FV hash):
         * config bits 17/16 are first/last, so a middle chunk
         * (0x4201) must accumulate, not pad and reset.  Three
         * 64-byte chunks of 'a' hash to SHA-256(192 x 'a').
         */
        {
            static const uint32_t cfgs[3] = {
                0x00024201U, 0x00004201U, 0x00014201U
            };
            int i, j;

            for (j = 0; j < 16; j++) {
                writel(data + 0x100 + j * 4, 0x61616161U);
            }
            for (i = 0; i < 3; i++) {
                /* IV words only on the first chunk. */
                writel(fifo + 0x304,
                       (i ? 16U : 144U) | (0x0cU << 24));
                writel(fifo + 0x204, cfgs[i]);
                writel(fifo + 0x308, data + 0x100);
                writel(fifo + 0x30c, 64U | (0xd0U << 24));
                writel(bam + 0x17800, 0);
                writel(bam + 0x17818, 16);
                writel(bam + 0x18800, 0);
                writel(bam + 0x18818, 8);
            }
            g_assert_cmphex(readl(out), ==, 0x6224ee7cU);
        }
    }
    /* xPU id 1 type 1 for BAM pipe AC assignment. */
    g_assert_cmphex(readl(0x01dc13f8) & 3, ==, 1);
    qtest_end();
}

static void test_apss_pdc(void)
{
    const uint64_t base = 0x0b200000ULL;
    uint32_t cap;

    r8q_start(NULL);
    /* TZ allocator capacity field: (reg >> 14) & 0x3fc. */
    cap = (readl(base + 0x1008) >> 14) & 0x3fcU;
    g_assert_cmpuint(cap, >=, 102);
    writel(base + 0x1008, 0xffffffffU);
    g_assert_cmpuint((readl(base + 0x1008) >> 14) & 0x3fcU,
                     ==, cap);
    /* Sequence window and control regs are a regfile. */
    writel(base + 0x200000, 0xdeadbeefU);
    g_assert_cmphex(readl(base + 0x200000), ==, 0xdeadbeefU);
    writel(base + 0x4500, 1U);
    g_assert_cmphex(readl(base + 0x4500), ==, 1U);
    qtest_end();
}


static char *quirks_qom_get(void)
{
    QDict *resp = qtest_qmp(global_qtest,
        "{'execute': 'qom-get', 'arguments': "
        "{'path': '/machine', 'property': 'quirks'}}");
    const char *ret = qdict_get_str(resp, "return");
    char *out = g_strdup(ret);

    qobject_unref(resp);
    return out;
}

static void test_quirks(void)
{
    g_autofree char *resolved = NULL;

    /* Default preset stock-hyj1 expands exactly. */
    r8q_start(NULL);
    resolved = quirks_qom_get();
    g_assert_cmpstr(resolved, ==,
        "adc-nullify,cp-pm4-executor,ddr-geometry,"
        "devcfg-counts,gmu-hfi-responder,icb-nullify,"
        "pbl-auth-stub");
    qtest_end();

    /* none: clean machine, empty resolved set. */
    qtest_start("-machine r8q,quirks=none -m 512M -smp 2 "
                "-display none");
    g_free(resolved);
    resolved = quirks_qom_get();
    g_assert_cmpstr(resolved, ==, "");
    qtest_end();

    /* Preset composition + override after preset. */
    qtest_start("-machine "
                "r8q,quirks=stock-hyj1/-cp-pm4-executor/+ack-window "
                "-m 512M -smp 2 -display none");
    g_free(resolved);
    resolved = quirks_qom_get();
    g_assert_cmpstr(resolved, ==,
        "ack-window,adc-nullify,ddr-geometry,devcfg-counts,"
        "gmu-hfi-responder,icb-nullify,pbl-auth-stub");
    qtest_end();

    /* slowhost preset = stock-hyj1 + dilation + ack RAM. */
    qtest_start("-machine r8q,quirks=stock-hyj1-slowhost "
                "-m 512M -smp 2 -display none");
    g_free(resolved);
    resolved = quirks_qom_get();
    g_assert_true(strstr(resolved, "pbl-auth-stub") != NULL);
    g_assert_true(strstr(resolved, "virtual-time-dilation") != NULL);
    g_assert_true(strstr(resolved, "ack-ram-cpufreq-hw") != NULL);
    g_assert_true(strstr(resolved, "ack-ram-1c873000") != NULL);
    g_assert_true(strstr(resolved, "ack-ram-catchall") != NULL);
    g_assert_true(strstr(resolved,
                         "apss-timer-ram-batch") != NULL);
    qtest_end();

    /* slowhost8 preset = slowhost with 8x dilation instead. */
    qtest_start("-machine r8q,quirks=stock-hyj1-slowhost8 "
                "-m 512M -smp 2 -display none");
    g_free(resolved);
    resolved = quirks_qom_get();
    g_assert_true(strstr(resolved,
                         "virtual-time-dilation-8x") != NULL);
    g_assert_true(strstr(resolved, "virtual-time-dilation,") == NULL);
    g_assert_true(strstr(resolved,
                         "apss-timer-ram-batch") != NULL);
    qtest_end();

    /* slowhost16 preset = slowhost with 16x dilation. */
    qtest_start("-machine r8q,quirks=stock-hyj1-slowhost16 "
                "-m 512M -smp 2 -display none");
    g_free(resolved);
    resolved = quirks_qom_get();
    g_assert_true(strstr(resolved,
                         "virtual-time-dilation-16x") != NULL);
    g_assert_true(strstr(resolved,
                         "virtual-time-dilation-8x") == NULL);
    g_assert_true(strstr(resolved, "virtual-time-dilation,") == NULL);
    g_assert_true(strstr(resolved,
                         "apss-timer-ram-batch") != NULL);
    qtest_end();

    /* slowhost32 preset = slowhost with 32x dilation. */
    qtest_start("-machine r8q,quirks=stock-hyj1-slowhost32 "
                "-m 512M -smp 2 -display none");
    g_free(resolved);
    resolved = quirks_qom_get();
    g_assert_true(strstr(resolved,
                         "virtual-time-dilation-32x") != NULL);
    g_assert_true(strstr(resolved,
                         "virtual-time-dilation-16x") == NULL);
    qtest_end();

    /* all includes unmigrated registered quirks. */
    qtest_start("-machine r8q,quirks=all -m 512M -smp 2 "
                "-display none");
    g_free(resolved);
    resolved = quirks_qom_get();
    g_assert_true(strstr(resolved, "invented-harness") != NULL);
    g_assert_true(strstr(resolved, "snapshot-compat") != NULL);
    qtest_end();
}

static void test_ack_ram_quirks(void)
{
    /* RAM-backed plain windows: writes stick, unwritten 0,
     * sub-word lanes merge, reset clears. */
    qtest_start("-machine r8q,quirks=stock-hyj1-slowhost "
                "-m 512M -smp 2 -display none");
    g_assert_cmphex(readl(0x185913c8), ==, 0);
    writel(0x185913c8, 0xdeadbeefU);
    g_assert_cmphex(readl(0x185913c8), ==, 0xdeadbeefU);
    writel(0x1c873f7c, 0x12345678U);
    g_assert_cmphex(readl(0x1c873f7c), ==, 0x12345678U);
    writel(0x1caacf80, 0xa5a5a5a5U);
    g_assert_cmphex(readl(0x1caacf80), ==, 0xa5a5a5a5U);
    writeb(0x1caacf81, 0x3c);
    g_assert_cmphex(readl(0x1caacf80), ==, 0xa5a53ca5U);
    /* Negative: modelled catch-all pages are not shadowed
     * by the RAM ranges. */
    g_assert_cmphex(readl(0x0ac40000), ==, 0x00040800U);
    g_assert_cmphex(readl(0x0af2000c), ==, (16U << 27) | 2U);
    g_assert_cmphex(readl(0x0c2630e4) & 8U, ==, 8U);
    writel(0x03d7e000, 0);
    g_assert_cmphex(readl(0x03d7e070), ==, 0x100U);
    /* Named windows still win over the RAM ranges and
     * keep their regfile: TCSR at 0x01fc0000. */
    writel(0x01fc1000, 0x11111111U);
    g_assert_cmphex(readl(0x01fc1000), ==, 0x11111111U);
    qtest_system_reset(global_qtest);
    g_assert_cmphex(readl(0x185913c8), ==, 0);
    g_assert_cmphex(readl(0x1caacf80), ==, 0);
    qtest_end();

    /* Quirks off: same plain semantics via the sparse
     * regfile, specials identical. */
    r8q_start(NULL);
    writel(0x185913c8, 0xdeadbeefU);
    g_assert_cmphex(readl(0x185913c8), ==, 0xdeadbeefU);
    g_assert_cmphex(readl(0x0ac40000), ==, 0x00040800U);
    writel(0x03d7e000, 0);
    g_assert_cmphex(readl(0x03d7e070), ==, 0x100U);
    qtest_end();
}

static void test_timer_ram_batch(void)
{
    uint32_t a, b;

    /* slowhost: timer frames RAM-backed, batch-updated. */
    qtest_start("-machine r8q,quirks=stock-hyj1-slowhost "
                "-m 512M -smp 2 -display none");
    a = readl(0x17c25000ULL);
    g_assert_cmphex(a & 0xc0000000U, ==, 0xc0000000U);
    g_usleep(5000);
    b = readl(0x17c25000ULL);
    g_assert_cmpuint(((b - a) & 0x3fffffffU), >, 0);
    /* CNTFRQ exact, dilation-aware; updater owns it. */
    g_assert_cmphex(readl(0x17c21010ULL), ==, 9600000U);
    writel(0x17c21010ULL, 0xdeadbeefU);
    g_usleep(5000);
    g_assert_cmphex(readl(0x17c21010ULL), ==, 9600000U);
    /* Plain word: prefill ones, guest write sticks (RAM). */
    g_assert_cmphex(readl(0x17c21100ULL), ==, 0xc0000000U);
    writel(0x17c21100ULL, 0x12345678U);
    g_assert_cmphex(readl(0x17c21100ULL), ==, 0x12345678U);
    /* Third frame 0x17c23000: count advances, CNTFRQ exact
     * and updater-owned, plain write sticks. */
    a = readl(0x17c23000ULL);
    g_assert_cmphex(a & 0xc0000000U, ==, 0xc0000000U);
    g_usleep(5000);
    b = readl(0x17c23000ULL);
    g_assert_cmpuint(((b - a) & 0x3fffffffU), >, 0);
    g_assert_cmphex(readl(0x17c23010ULL), ==, 9600000U);
    writel(0x17c23010ULL, 0xdeadbeefU);
    g_usleep(5000);
    g_assert_cmphex(readl(0x17c23010ULL), ==, 9600000U);
    writel(0x17c23100ULL, 0x12345678U);
    g_assert_cmphex(readl(0x17c23100ULL), ==, 0x12345678U);
    /* Negative: neighbouring apss-clk pages stay ack MMIO
     * (ones ORed into readback). */
    writel(0x17c22000ULL, 0x12345678U);
    g_assert_cmphex(readl(0x17c22000ULL), ==, 0xd2345678U);
    writel(0x17c24000ULL, 0x12345678U);
    g_assert_cmphex(readl(0x17c24000ULL), ==, 0xd2345678U);
    qtest_system_reset(global_qtest);
    g_assert_cmphex(readl(0x17c21100ULL), ==, 0xc0000000U);
    g_assert_cmphex(readl(0x17c21010ULL), ==, 9600000U);
    g_assert_cmphex(readl(0x17c23100ULL), ==, 0xc0000000U);
    g_assert_cmphex(readl(0x17c23010ULL), ==, 9600000U);
    qtest_end();

    /* Quirk off: ack MMIO, CNTFRQ 19.2 MHz, ones ORed;
     * third-frame count still advances via ack special. */
    r8q_start(NULL);
    g_assert_cmphex(readl(0x17c21010ULL), ==, 19200000U);
    g_assert_cmphex(readl(0x17c23010ULL), ==, 19200000U);
    a = readl(0x17c23000ULL);
    g_usleep(5000);
    b = readl(0x17c23000ULL);
    g_assert_cmpuint(((b - a) & 0x3fffffffU), >, 0);
    writel(0x17c21100ULL, 0x12345678U);
    g_assert_cmphex(readl(0x17c21100ULL), ==, 0xd2345678U);
    writel(0x17c23100ULL, 0x12345678U);
    g_assert_cmphex(readl(0x17c23100ULL), ==, 0xd2345678U);
    qtest_end();
}

static void test_dwc3_gadget_core(void)
{
    const uint64_t base = 0x0a600000ULL;
    uint32_t v;

    qtest_start("-machine r8q,quirks=dwc3-gadget-core "
                "-m 512M -smp 2 -display none");
    /* Identity the dwc3 core probe validates. */
    g_assert_cmphex(readl(base + 0xc120), ==, 0x5533300aU);
    g_assert_cmpuint(readl(base + 0xc140) & 3, ==, 2); /* DRD */
    g_assert_cmpuint((readl(base + 0xc144) >> 15) & 0x3f, ==, 1);
    v = readl(base + 0xc14c);
    g_assert_cmpuint((v >> 12) & 0x3f, ==, 32); /* num eps */
    g_assert_cmpuint((v >> 18) & 0x1f, ==, 16); /* num IN eps */
    /* Soft resets self-clear; PRTCAP device reads CURMOD 0. */
    writel(base + 0xc110, (2U << 12) | BIT(11));
    g_assert_cmphex(readl(base + 0xc110), ==, 2U << 12);
    g_assert_cmpuint(readl(base + 0xc118) & 3, ==, 0);
    writel(base + 0xc200, BIT(31) | 0x240U);
    g_assert_cmphex(readl(base + 0xc200), ==, 0x240U);
    writel(base + 0xc2c0, BIT(31) | 0x10U);
    g_assert_cmphex(readl(base + 0xc2c0), ==, 0x10U);
    /* Event ring at SCRATCH, unmasked, empty. */
    writel(base + 0xc400, (uint32_t)SCRATCH);
    writel(base + 0xc404, (uint32_t)(SCRATCH >> 32));
    writel(base + 0xc408, 4096);
    g_assert_cmpuint(readl(base + 0xc40c), ==, 0);
    /* EP0 config + resource; conn_gadget ep5in is phys 11. */
    writel(base + 0xc800 + 0xc, 9); /* DEPSTARTCFG ep0out */
    g_assert_cmphex(readl(base + 0xc800 + 0xc), ==, 9);
    writel(base + 0xc800 + 8, 0x1234); /* DEPCMDPAR0 */
    writel(base + 0xc800 + 0xc, 1); /* SETEPCONFIG */
    g_assert_cmphex(readl(base + 0xc800 + 0xc), ==, 1);
    g_assert_cmphex(readl(base + 0xc800 + 8), ==, 0x1234);
    writel(base + 0xc800 + 0xc, 2); /* SETTRANSFRESOURCE */
    g_assert_cmpuint(readl(base + 0xc800 + 0xc) >> 16, ==, 1);
    writel(base + 0xc800 + 11 * 0x10 + 0xc, 2);
    g_assert_cmpuint(readl(base + 0xc800 + 11 * 0x10 + 0xc) >> 16,
                     ==, 12);
    /* Illegal command reports nonzero STATUS, CMDACT clear. */
    writel(base + 0xc800 + 0xc, 0);
    v = readl(base + 0xc800 + 0xc);
    g_assert_cmpuint((v >> 12) & 0xf, !=, 0);
    g_assert_cmpuint(v & BIT(10), ==, 0);
    /* Bind: DALEPENA, DCFG superspeed, DEVTEN, pullup. */
    writel(base + 0xc720, BIT(0) | BIT(1) | BIT(6) | BIT(11));
    g_assert_cmphex(readl(base + 0xc720), ==,
                    BIT(0) | BIT(1) | BIT(6) | BIT(11));
    writel(base + 0xc700, 4);
    writel(base + 0xc708, BIT(10) | BIT(2) | BIT(1) | BIT(0));
    v = readl(base + 0xc70c); /* DSTS halted but ready */
    g_assert_cmpuint(v & BIT(29), ==, BIT(29));
    g_assert_cmpuint(v & BIT(22), ==, BIT(22));
    writel(base + 0xc704, BIT(31)); /* DCTL RUN_STOP */
    v = readl(base + 0xc70c);
    g_assert_cmpuint(v & BIT(29), ==, BIT(29));
    g_assert_cmpuint(v & BIT(22), ==, 0);
    /* No peer: STARTTRANSFER pends; ENDTRANSFER+CMDIOC posts event. */
    writel(base + 0xc800 + 6 * 0x10 + 8, (uint32_t)SCRATCH);
    writel(base + 0xc800 + 6 * 0x10 + 0xc, 6);
    g_assert_cmpuint(readl(base + 0xc40c), ==, 0);
    writel(base + 0xc800 + 6 * 0x10 + 0xc, 8 | BIT(8));
    g_assert_cmpuint(readl(base + 0xc40c), ==, 4);
    v = readl(SCRATCH);
    g_assert_cmpuint(v & 1, ==, 0); /* endpoint event, is_devspec=0 */
    g_assert_cmpuint((v >> 1) & 0x1f, ==, 6);
    g_assert_cmpuint((v >> 6) & 0xf, ==, 7); /* EPCmdCmplt */
    g_assert_cmpuint((v >> 24) & 0xf, ==, 8); /* ENDTRANSFER */
    writel(base + 0xc40c, 4); /* ack */
    g_assert_cmpuint(readl(base + 0xc40c), ==, 0);
    /* DGCMD with CMDIOC posts device CmdCmplt (DEVTEN on). */
    writel(base + 0xc714, 2 | BIT(8));
    g_assert_cmphex(readl(base + 0xc714), ==, 2);
    g_assert_cmpuint(readl(base + 0xc40c), ==, 4);
    g_assert_cmpuint((readl(SCRATCH + 4) >> 8) & 0xf, ==, 10);
    writel(base + 0xc40c, 4);
    /* QSCRATCH glue regfile (dwc3-msm). */
    writel(base + 0xf8808, 0x101U);
    g_assert_cmphex(readl(base + 0xf8808), ==, 0x101U);
    /* CSFTRST self-clears and drops RUN_STOP. */
    writel(base + 0xc704, BIT(31) | BIT(30));
    g_assert_cmphex(readl(base + 0xc704), ==, 0);
    g_assert_cmpuint(readl(base + 0xc70c) & BIT(22), ==, BIT(22));
    /* Reset restores presets, identity persists. */
    qtest_system_reset(global_qtest);
    g_assert_cmphex(readl(base + 0xc120), ==, 0x5533300aU);
    g_assert_cmphex(readl(base + 0xc704), ==, 0);
    g_assert_cmpuint(readl(base + 0xc40c), ==, 0);
    g_assert_cmphex(readl(base + 0xc300), ==, 0x200);
    qtest_end();

    /* Negative: quirk off is today's zero-read stub. */
    r8q_start(NULL);
    g_assert_cmphex(readl(base + 0xc120), ==, 0);
    g_assert_cmphex(readl(base + 0xc14c), ==, 0);
    qtest_end();
}

/* ------------------------------------------------------------------ */
/* DWC3 virtual-host bridge (dwc3-virtual-host quirk)                  */
/* ------------------------------------------------------------------ */

/* Bridge frame: 16-byte LE header + payload (USB-SENSORS-KEYS.md). */
static int vh_sock;
static uint32_t vh_seq;

static void vh_send(uint8_t op, uint8_t ep, uint8_t flags,
                    const uint8_t *payload, uint32_t len)
{
    uint8_t hdr[16];
    uint32_t le;

    le = cpu_to_le32(0x48563852U);
    memcpy(hdr, &le, 4);
    hdr[4] = 1;
    hdr[5] = op;
    hdr[6] = ep;
    hdr[7] = flags;
    le = cpu_to_le32(len);
    memcpy(hdr + 8, &le, 4);
    le = cpu_to_le32(++vh_seq);
    memcpy(hdr + 12, &le, 4);
    g_assert_cmpint(send(vh_sock, hdr, sizeof(hdr), 0), ==,
                    sizeof(hdr));
    if (len) {
        g_assert_cmpint(send(vh_sock, payload, len, 0), ==, len);
    }
}

static void vh_recv_exact(uint8_t *buf, uint32_t len)
{
    uint32_t got = 0;

    while (got < len) {
        ssize_t n = recv(vh_sock, buf + got, len - got, 0);

        g_assert_cmpint(n, >, 0);
        got += n;
    }
}

/* Returns flags/status; payload copied to buf (<= 64 KiB). */
static uint8_t vh_recv(uint8_t *op, uint8_t *buf, uint32_t *len)
{
    uint8_t hdr[16];
    uint32_t le;

    vh_recv_exact(hdr, sizeof(hdr));
    memcpy(&le, hdr, 4);
    g_assert_cmphex(le32_to_cpu(le), ==, 0x48563852U);
    *op = hdr[5];
    memcpy(&le, hdr + 8, 4);
    *len = le32_to_cpu(le);
    g_assert_cmpuint(*len, <=, 65536);
    if (*len) {
        vh_recv_exact(buf, *len);
    }
    return hdr[7];
}

static uint8_t vh_cmd(uint8_t op, uint8_t ep, uint8_t flags,
                      const uint8_t *payload, uint32_t len,
                      uint8_t *buf, uint32_t *out_len)
{
    uint8_t rop;
    uint8_t status;

    vh_send(op, ep, flags, payload, len);
    status = vh_recv(&rop, buf, out_len);
    g_assert_cmpuint(rop, ==, 0x81); /* REPLY */
    return status;
}

#define DWC3_BASE 0x0a600000ULL
static uint32_t vh_ev_pos;

static uint32_t vh_expect_event(void)
{
    uint32_t ev;

    g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), >=, 4);
    ev = readl(SCRATCH + vh_ev_pos);
    vh_ev_pos += 4;
    writel(DWC3_BASE + 0xc40c, 4); /* ack */
    return ev;
}

static void vh_trb_ctrl(uint64_t trb, uint64_t buf, uint32_t size,
                        uint32_t type, uint32_t ctrl)
{
    writel(trb, (uint32_t)buf);
    writel(trb + 4, (uint32_t)(buf >> 32));
    writel(trb + 8, size);
    writel(trb + 12, BIT(0) | (type << 4) | ctrl); /* HWO + type */
}

static void vh_trb(uint64_t trb, uint64_t buf, uint32_t size,
                   uint32_t type)
{
    /* Guest terminal TRB: IOC only.  LST is set solely on
     * the last TRB of a stream transfer (and EP0 TRBs), not
     * on plain bulk/interrupt terminals. */
    vh_trb_ctrl(trb, buf, size, type, BIT(11)); /* IOC */
}

static void vh_start(uint64_t trb, unsigned phys_ep)
{
    uint64_t dep = DWC3_BASE + 0xc800 + phys_ep * 0x10;

    writel(dep + 4, (uint32_t)trb); /* PAR1 = TRB addr low */
    writel(dep + 8, (uint32_t)(trb >> 32)); /* PAR0 = high */
    writel(dep + 0xc, 6); /* START_TRANSFER */
}

static void test_dwc3_virtual_host(void)
{
    g_autoptr(GError) err = NULL;
    g_autofree char *dir = g_dir_make_tmp("r8q-vh-XXXXXX", &err);
    g_autofree char *path = NULL;
    g_autofree char *args = NULL;
    static uint8_t buf[65536];
    uint32_t len, ev, i;
    uint8_t op, status;
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    struct timeval tv = { .tv_sec = 5 };
    /* GET_DESCRIPTOR(device, wLength 64), SET_ADDRESS(5). */
    static const uint8_t setup_desc[8] =
        { 0x80, 0x06, 0x00, 0x01, 0x00, 0x00, 0x40, 0x00 };
    static const uint8_t setup_addr[8] =
        { 0x00, 0x05, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00 };
    const uint64_t trb = SCRATCH + 0x1000;
    const uint64_t xbuf = SCRATCH + 0x2000;

    g_assert_no_error(err);
    path = g_strdup_printf("%s/usb0.sock", dir);
    /* Quirk alone implies the gadget core; chardev is the peer. */
    args = g_strdup_printf(
        "-machine r8q,quirks=dwc3-virtual-host -m 512M -smp 2 "
        "-display none -chardev socket,id=usb0,path=%s,server=on,"
        "wait=off -global sm8250-dwc3.chardev=usb0", path);
    qtest_start(args);
    g_assert_cmphex(readl(DWC3_BASE + 0xc120), ==, 0x5533300aU);

    vh_sock = socket(AF_UNIX, SOCK_STREAM, 0);
    g_assert_cmpint(vh_sock, >=, 0);
    g_assert_cmpuint(strlen(path), <, sizeof(addr.sun_path));
    strcpy(addr.sun_path, path);
    g_assert_cmpint(connect(vh_sock, (struct sockaddr *)&addr,
                            sizeof(addr)), ==, 0);
    setsockopt(vh_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    /* Connect reports pullup state: down. */
    status = vh_recv(&op, buf, &len);
    g_assert_cmpuint(op, ==, 0x82);
    g_assert_cmpuint(status, ==, 2); /* PULLUP_OFF */

    /* Gadget bind: event ring, DEVTEN, DALEPENA, pullup. */
    writel(DWC3_BASE + 0xc400, (uint32_t)SCRATCH);
    writel(DWC3_BASE + 0xc404, (uint32_t)(SCRATCH >> 32));
    writel(DWC3_BASE + 0xc408, 4096);
    writel(DWC3_BASE + 0xc708, BIT(10) | BIT(2) | BIT(1) | BIT(0));
    writel(DWC3_BASE + 0xc720,
           BIT(0) | BIT(1) | BIT(6) | BIT(11)); /* ep0, ep3out, ep5in */
    writel(DWC3_BASE + 0xc700, 1); /* DCFG HS */
    vh_ev_pos = 0;
    writel(DWC3_BASE + 0xc704, BIT(31)); /* RUN_STOP */
    status = vh_recv(&op, buf, &len);
    g_assert_cmpuint(op, ==, 0x82);
    g_assert_cmpuint(status, ==, 1); /* PULLUP_ON */
    /* Rewriting RUN_STOP with the same value sends no
     * duplicate frame (next frame must be the ATTACH reply). */
    writel(DWC3_BASE + 0xc704, BIT(31));
    /* No cable yet: no events, link SS.Disabled. */
    g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
    g_assert_cmpuint((readl(DWC3_BASE + 0xc70c) >> 18) & 0xf, ==, 4);

    /* Attach at HS: USBRESET then CONNDONE, DSTS HS/U0. */
    status = vh_cmd(1, 0, 1, NULL, 0, buf, &len);
    g_assert_cmpuint(status, ==, 0);
    g_assert_cmphex(vh_expect_event(), ==, 1U | (1U << 8));
    g_assert_cmphex(vh_expect_event(), ==, 1U | (2U << 8));
    ev = readl(DWC3_BASE + 0xc70c);
    g_assert_cmpuint(ev & 0x7, ==, 1); /* CONNECTSPD HS */
    g_assert_cmpuint((ev >> 18) & 0xf, ==, 0); /* U0 */

    /* EP0 SETUP into a queued CONTROL_SETUP TRB. */
    vh_trb(trb, xbuf, 8, 2);
    vh_start(trb, 0);
    status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
    g_assert_cmpuint(status, ==, 0);
    ev = vh_expect_event();
    g_assert_cmpuint(ev & 1, ==, 0); /* endpoint event */
    g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
    g_assert_cmpuint((ev >> 6) & 0xf, ==, 1); /* XferComplete */
    for (i = 0; i < 8; i++) {
        g_assert_cmpuint(readb(xbuf + i), ==, setup_desc[i]);
    }
    g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0); /* HWO */
    g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0); /* rem */

    /* EP0 data IN: 18-byte descriptor, host asked 64 (short). */
    for (i = 0; i < 18; i++) {
        writeb(xbuf + i, 0xa0 + i);
    }
    vh_trb(trb, xbuf, 18, 5); /* CONTROL_DATA */
    vh_start(trb, 1);
    {
        uint32_t want = cpu_to_le32(64);

        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4, buf, &len);
    }
    g_assert_cmpuint(status, ==, 0);
    g_assert_cmpuint(len, ==, 18);
    g_assert_cmpuint(buf[0], ==, 0xa0);
    g_assert_cmpuint(buf[17], ==, 0xb1);
    ev = vh_expect_event();
    g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
    g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);

    /* Status OUT stage (zero length) completes ep0 TRB. */
    vh_trb(trb, xbuf, 0, 4);
    vh_start(trb, 0);
    status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
    g_assert_cmpuint(status, ==, 0);
    ev = vh_expect_event();
    g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);

    /* No-data control: SET_ADDRESS + status IN. */
    vh_trb(trb, xbuf, 8, 2);
    vh_start(trb, 0);
    status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
    g_assert_cmpuint(status, ==, 0);
    vh_expect_event();
    vh_trb(trb, xbuf, 0, 3);
    vh_start(trb, 1);
    {
        uint32_t want = 0;

        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4, buf, &len);
    }
    g_assert_cmpuint(status, ==, 0);
    g_assert_cmpuint(len, ==, 0);
    ev = vh_expect_event();
    g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);

    /* Bulk OUT ep3: 100 bytes into a 512 TRB, remaining 412. */
    for (i = 0; i < 100; i++) {
        buf[i] = i ^ 0x5a;
    }
    vh_trb(trb, xbuf, 512, 1);
    vh_start(trb, 6);
    status = vh_cmd(5, 0x03, 0, buf, 100, buf, &len);
    g_assert_cmpuint(status, ==, 0);
    ev = vh_expect_event();
    g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
    g_assert_cmpuint((ev >> 12) & 0xf, ==, BIT(2)); /* IOC */
    g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 412);
    for (i = 0; i < 100; i++) {
        g_assert_cmpuint(readb(xbuf + i), ==, i ^ 0x5a);
    }

    /* Bulk IN ep5: 1000-byte TRB drained 512 + 488. */
    for (i = 0; i < 1000; i++) {
        writeb(xbuf + i, i & 0xff);
    }
    vh_trb(trb, xbuf, 1000, 1);
    vh_start(trb, 11);
    {
        uint32_t want = cpu_to_le32(512);

        status = vh_cmd(6, 0x85, 0, (uint8_t *)&want, 4, buf, &len);
    }
    g_assert_cmpuint(status, ==, 0);
    g_assert_cmpuint(len, ==, 512);
    g_assert_cmpuint(buf[511], ==, 511 & 0xff);
    g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0); /* partial */
    {
        uint32_t want = cpu_to_le32(512);

        status = vh_cmd(6, 0x85, 0, (uint8_t *)&want, 4, buf, &len);
    }
    g_assert_cmpuint(status, ==, 0);
    g_assert_cmpuint(len, ==, 488);
    g_assert_cmpuint(buf[0], ==, 512 & 0xff);
    ev = vh_expect_event();
    g_assert_cmpuint((ev >> 1) & 0x1f, ==, 11);

    /* IN poll with no TRB: NAK.  OUT with no TRB: held, then
     * delivered by the next START_TRANSFER. */
    {
        uint32_t want = cpu_to_le32(512);

        status = vh_cmd(6, 0x85, 0, (uint8_t *)&want, 4, buf, &len);
    }
    g_assert_cmpuint(status, ==, 1); /* NAK */
    memcpy(buf, "odin", 4);
    status = vh_cmd(5, 0x03, 0, buf, 4, buf, &len);
    g_assert_cmpuint(status, ==, 6); /* QUEUED */
    vh_trb(trb, xbuf, 512, 1);
    vh_start(trb, 6);
    ev = vh_expect_event();
    g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
    g_assert_cmpuint(readl(xbuf), ==, 0x6e69646fU); /* "odin" LE */

    /* Stall ep5in: IN poll stalls until CLEARSTALL. */
    writel(DWC3_BASE + 0xc800 + 11 * 0x10 + 0xc, 4); /* SETSTALL */
    vh_trb(trb, xbuf, 16, 1);
    vh_start(trb, 11);
    {
        uint32_t want = cpu_to_le32(16);

        status = vh_cmd(6, 0x85, 0, (uint8_t *)&want, 4, buf, &len);
    }
    g_assert_cmpuint(status, ==, 2); /* STALL */
    writel(DWC3_BASE + 0xc800 + 11 * 0x10 + 0xc, 5); /* CLEARSTALL */
    {
        uint32_t want = cpu_to_le32(16);

        status = vh_cmd(6, 0x85, 0, (uint8_t *)&want, 4, buf, &len);
    }
    g_assert_cmpuint(status, ==, 0);
    g_assert_cmpuint(len, ==, 16);
    vh_expect_event();

    /* SETUP with no TRB queued: held + NRDY(CONTROL_STATUS)
     * on ep1 (mainline dwc3_ep0_xfernotready has no
     * CONTROL_SETUP case; two-stage status is IN and other
     * guest states ignore it), delivered when the guest
     * queues the setup TRB. */
    status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
    g_assert_cmpuint(status, ==, 6); /* QUEUED */
    ev = vh_expect_event();
    g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
    g_assert_cmpuint((ev >> 6) & 0xf, ==, 3); /* XferNotReady */
    g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* CONTROL_STATUS */
    /* DEPSTARTCFG (USBRESET/CONNDONE config restart) must not
     * drop the held SETUP packet (run221 deadlock). */
    writel(DWC3_BASE + 0xc800 + 0xc, 9); /* DEPSTARTCFG ep0 */
    vh_trb(trb, xbuf, 8, 2);
    vh_start(trb, 0);
    ev = vh_expect_event();
    g_assert_cmpuint((ev >> 6) & 0xf, ==, 1); /* XferComplete */
    g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);

    /* Status stage held (no TRB): NRDY(CONTROL_STATUS), and a
     * following SETUP NAKs instead of overwriting it; after the
     * guest queues the status TRB and it drains, SETUP lands. */
    status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
    g_assert_cmpuint(status, ==, 6); /* QUEUED */
    ev = vh_expect_event();
    g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
    g_assert_cmpuint((ev >> 6) & 0xf, ==, 3); /* XferNotReady */
    g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* CONTROL_STATUS */
    status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
    g_assert_cmpuint(status, ==, 1); /* NAK while status held */
    vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS */
    vh_start(trb, 0);
    ev = vh_expect_event();
    g_assert_cmpuint((ev >> 6) & 0xf, ==, 1); /* XferComplete */
    vh_trb(trb, xbuf, 8, 2);
    vh_start(trb, 0);
    status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
    g_assert_cmpuint(status, ==, 0);
    vh_expect_event();
    g_assert_cmpuint(readb(xbuf + 1), ==, 0x05); /* SET_ADDRESS */

    /* Two-stage status IN before its TRB (SET_ADDRESS above):
     * guest queues that TRB only on XferNotReady(CONTROL_STATUS)
     * on ep1, so the poll must NAK *and* signal NRDY, once
     * across NAK retries.  START_TRANSFER must not drain the
     * held token as OUT data; the retry poll collects the ZLP. */
    {
        uint32_t want = 0;

        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, peer retries */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3); /* XferNotReady */
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* CONTROL_STATUS */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* still NAK */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0); /* no dup */
        vh_trb(trb, xbuf, 0, 3); /* CONTROL_STATUS2 */
        vh_start(trb, 1);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0); /* status ZLP */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1); /* XferComplete */
    }

    /* NRDY re-arms on the next two-stage transfer: SET_CONFIG
     * status IN before its TRB signals again, then completes. */
    {
        static const uint8_t setup_cfg[8] =
            { 0x00, 0x09, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00 };
        uint32_t want = 0;

        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_cfg, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x09); /* SET_CONFIG */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3); /* XferNotReady */
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* CONTROL_STATUS */
        vh_trb(trb, xbuf, 0, 3);
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1); /* XferComplete */
    }

    /* Short control-IN above EP0 maxpacket, guest order for a
     * string fetch: wLength 255, data TRB 100 bytes.  The model
     * returns the whole short transfer in one bridge reply and
     * completes the TRB; the peer must then send the status OUT
     * stage (held + NRDY until its TRB is queued), not poll
     * DATA_IN again.  Peer half: test_usb_peer.py. */
    {
        static const uint8_t setup_str[8] =
            { 0x80, 0x06, 0x01, 0x03, 0x09, 0x04, 0xff, 0x00 };
        uint32_t want = cpu_to_le32(255);

        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_str, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        for (i = 0; i < 100; i++) {
            writeb(xbuf + i, i ^ 0xa5);
        }
        vh_trb(trb, xbuf, 100, 5); /* CONTROL_DATA */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 100); /* short, >= maxpacket */
        g_assert_cmpuint(buf[99], ==, 99 ^ 0xa5);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1); /* XferComplete */
        status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* status OUT held */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3); /* XferNotReady */
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* CONTROL_STATUS */
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1); /* XferComplete */
    }

    /* Pipelined bulk requests after SET_CONFIG (MTP/adb):
     * the guest queues req2 in the next ring slot and issues
     * UPDATETRANSFER with PAR0/PAR1 zeroed (resource index
     * rides the command), expecting hardware to walk the
     * ring.  Non-CHN completion must not deactivate, and
     * UPDATE must resume the retained ring position, never
     * adopt the zeroed PAR address. */
    {
        uint64_t dep6 = DWC3_BASE + 0xc800 + 6 * 0x10;
        uint64_t dep11 = DWC3_BASE + 0xc800 + 11 * 0x10;
        uint32_t want;

        /* Bulk OUT ep3: two 4-byte requests, one 8-byte
         * packet spanning both non-CHN TRBs. */
        vh_trb(trb, xbuf, 4, 1);
        vh_trb(trb + 16, xbuf + 0x400, 4, 1);
        vh_start(trb, 6);
        writel(dep6 + 4, 0); /* PAR1 */
        writel(dep6 + 8, 0); /* PAR0 */
        writel(dep6 + 0xc, 7); /* UPDATETRANSFER while active */
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"aaaabbbb",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* not QUEUED remainder */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1); /* XferComplete */
        g_assert_cmpuint(readl(xbuf), ==, 0x61616161U); /* aaaa */
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x62626262U);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(trb + 28) & BIT(0), ==, 0);

        /* OUT with the next slot HWO-clear: held.  Queueing
         * req3 there + UPDATETRANSFER (PAR zeroed) resumes
         * at that slot and drains the held packet. */
        writel(trb + 32 + 12, 0); /* HWO clear */
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"dddd",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED */
        vh_trb(trb + 32, xbuf + 0x800, 4, 1);
        writel(dep6 + 4, 0);
        writel(dep6 + 8, 0);
        writel(dep6 + 0xc, 7); /* UPDATETRANSFER resume */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(xbuf + 0x800), ==, 0x64646464U);

        /* Bulk IN ep5: two 4-byte requests drained by one
         * 8-byte poll across the non-CHN boundary. */
        memcpy(buf, "wxyz", 4);
        for (i = 0; i < 4; i++) {
            writeb(xbuf + i, buf[i]);
            writeb(xbuf + 0x400 + i, 'A' + i);
        }
        vh_trb(trb, xbuf, 4, 1);
        vh_trb(trb + 16, xbuf + 0x400, 4, 1);
        vh_start(trb, 11);
        writel(dep11 + 4, 0);
        writel(dep11 + 8, 0);
        writel(dep11 + 0xc, 7); /* UPDATETRANSFER while active */
        want = cpu_to_le32(8);
        status = vh_cmd(6, 0x85, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 8);
        g_assert_cmpuint(memcmp(buf, "wxyzABCD", 8), ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 11);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
    }

    /* Chained TRBs, short OUT, IOC-only grouping.  Mainline
     * dwc3_prepare_one_trb: CSP on non-stream OUT, IOC only
     * on the terminal TRB.  Retiring a chained TRB must not
     * event (guest cleanup would reclaim a live chain), a
     * short packet continues a CSP chain, and ends a chain
     * without CSP, skipping its remainder so the next host
     * transfer lands in the next request. */
    {
        uint32_t want;

        /* CSP chain ep3out: short packet retires TRB1 only,
         * no event; next packet continues into TRB2. */
        vh_trb_ctrl(trb, xbuf, 8, 1, BIT(2) | BIT(3)); /* CHN|CSP */
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 8, 1,
                    BIT(11) | BIT(1) | BIT(3)); /* IOC|LST|CSP */
        writel(trb + 32 + 12, 0); /* next slot HWO clear */
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"abcd",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 4);
        g_assert_cmpuint(readl(trb + 28) & BIT(0), ==, BIT(0));
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"efghijkl",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(xbuf), ==, 0x64636261U); /* abcd */
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x68676665U);
        g_assert_cmpuint(readl(trb + 24) & 0xffffff, ==, 0);

        /* No-CSP chain: short packet ends the transfer,
         * remainder retired untouched, one event; the next
         * packet lands in the following request, not the
         * skipped chain remainder. */
        vh_trb_ctrl(trb, xbuf, 8, 1, BIT(2)); /* CHN, no CSP/IOC */
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 8, 1,
                    BIT(11) | BIT(1)); /* IOC|LST */
        vh_trb(trb + 32, xbuf + 0x800, 4, 1); /* next request */
        writel(trb + 48 + 12, 0);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"xy",
                        2, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        /* SHORT|IOC|LST: short packet, skipped IOC|LST
         * terminal carries its bits into the event. */
        g_assert_cmpuint((ev >> 12) & 0xf, ==,
                         BIT(1) | BIT(2) | BIT(3));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 6);
        g_assert_cmpuint(readl(trb + 28) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(trb + 24) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(trb + 44) & BIT(0), ==, BIT(0));
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"zzzz",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint(readl(xbuf + 0x800), ==, 0x7a7a7a7aU);
        g_assert_cmpuint(readl(xbuf + 0x400), !=, 0x7a7a7a7aU);

        /* IOC-only: no-IOC (no_interrupt) OUT request retires
         * silently; the following IOC request events once and
         * guest cleanup completes both. */
        vh_trb_ctrl(trb, xbuf, 4, 1, BIT(3)); /* CSP, no IOC */
        vh_trb(trb + 16, xbuf + 0x400, 4, 1);
        writel(trb + 32 + 12, 0);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"aa",
                        2, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 2);
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"bb",
                        2, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);

        /* IN chain ep5: draining the chained TRB events
         * nothing; the IOC terminal TRB events once. */
        for (i = 0; i < 4; i++) {
            writeb(xbuf + i, 'a' + i);
            writeb(xbuf + 0x400 + i, 'e' + i);
        }
        vh_trb_ctrl(trb, xbuf, 4, 1, BIT(2)); /* CHN, no IOC */
        vh_trb(trb + 16, xbuf + 0x400, 4, 1);
        writel(trb + 32 + 12, 0);
        vh_start(trb, 11);
        want = cpu_to_le32(4);
        status = vh_cmd(6, 0x85, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 4);
        g_assert_cmpuint(memcmp(buf, "abcd", 4), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(6, 0x85, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(memcmp(buf, "efgh", 4), ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 11);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
    }

    /* IN exact-multiple ZLP + LST termination.  A zero-flag
     * request whose length is an exact maxpacket multiple
     * gets a chained zero-length extra TRB (data CHN, extra
     * size 0 IOC); the ZLP must terminate the poll, never
     * merge the next queued request into it.  LST (last
     * stream TRB) terminates likewise. */
    {
        uint32_t want;

        for (i = 0; i < 8; i++) {
            writeb(xbuf + i, 'a' + i);
        }
        for (i = 0; i < 4; i++) {
            writeb(xbuf + 0x800 + i, 'W' + i);
        }
        vh_trb_ctrl(trb, xbuf, 8, 1, BIT(2)); /* CHN data */
        vh_trb(trb + 16, xbuf + 0x400, 0, 1); /* ZLP extra */
        vh_trb(trb + 32, xbuf + 0x800, 4, 1); /* next request */
        writel(trb + 48 + 12, 0);
        vh_start(trb, 11);
        want = cpu_to_le32(8); /* poll exactly consumes data */
        status = vh_cmd(6, 0x85, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 8);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(6, 0x85, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0); /* ZLP, not next request */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 11);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 44) & BIT(0), ==, BIT(0));
        status = vh_cmd(6, 0x85, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 4);
        g_assert_cmpuint(memcmp(buf, "WXYZ", 4), ==, 0);
        vh_expect_event();

        /* One wide poll spanning data+ZLP+next stops at the
         * ZLP: data only, one event, next request untouched. */
        vh_trb_ctrl(trb, xbuf, 8, 1, BIT(2));
        vh_trb(trb + 16, xbuf + 0x400, 0, 1);
        vh_trb(trb + 32, xbuf + 0x800, 4, 1);
        writel(trb + 48 + 12, 0);
        vh_start(trb, 11);
        want = cpu_to_le32(64);
        status = vh_cmd(6, 0x85, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 8);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 44) & BIT(0), ==, BIT(0));
        status = vh_cmd(6, 0x85, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(len, ==, 4);
        g_assert_cmpuint(memcmp(buf, "WXYZ", 4), ==, 0);
        vh_expect_event();

        /* LST terminal: wide poll stops at the stream end. */
        vh_trb_ctrl(trb, xbuf, 4, 1, BIT(11) | BIT(1));
        vh_trb(trb + 16, xbuf + 0x800, 4, 1);
        writel(trb + 32 + 12, 0);
        vh_start(trb, 11);
        status = vh_cmd(6, 0x85, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 4);
        g_assert_cmpuint(memcmp(buf, "abcd", 4), ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 12) & 0xf, ==, BIT(2) | BIT(3));
        g_assert_cmpuint(readl(trb + 28) & BIT(0), ==, BIT(0));
        status = vh_cmd(6, 0x85, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(len, ==, 4);
        g_assert_cmpuint(memcmp(buf, "WXYZ", 4), ==, 0);
        vh_expect_event();
    }

    /* ENDTRANSFER mid-chain reclaim (bulk OUT, guest order
     * for dequeue/disable after SET_CONFIG): the chain is
     * left exactly as it stands for the guest cleanup walk
     * (HWO/remaining untouched, no XferComplete), held OUT
     * data never lands in the ended chain, UPDATETRANSFER
     * cannot resume it, and the held packet drains only
     * into the next START_TRANSFER after the guest skips
     * the cancelled TRB. */
    {
        uint64_t dep6 = DWC3_BASE + 0xc800 + 6 * 0x10;

        vh_trb_ctrl(trb, xbuf, 8, 1, BIT(2) | BIT(3)); /* CHN|CSP */
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 8, 1,
                    BIT(11) | BIT(3)); /* IOC|CSP */
        writel(trb + 32 + 12, 0);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"abcd",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        /* ENDTRANSFER with CMDIOC (guest forceRM rides
         * BIT(9); resource index rides the param). */
        writel(dep6 + 0xc, 8 | BIT(8) | BIT(9) | (7U << 16));
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 7); /* EPCmdCmplt */
        g_assert_cmpuint((ev >> 24) & 0xf, ==, 8);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 4);
        g_assert_cmpuint(readl(trb + 28) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 24) & 0xffffff, ==, 8);
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"zzzz",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED, held */
        g_assert_cmpuint(readl(xbuf + 0x400), !=, 0x7a7a7a7aU);
        writel(dep6 + 4, 0);
        writel(dep6 + 8, 0);
        writel(dep6 + 0xc, 7); /* UPDATETRANSFER: no resume */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(xbuf + 0x400), !=, 0x7a7a7a7aU);
        /* Guest skip: clear HWO on the cancelled TRB, queue
         * the next request, START drains the held packet. */
        writel(trb + 28, readl(trb + 28) & ~BIT(0));
        vh_trb(trb + 32, xbuf + 0x800, 4, 1);
        writel(trb + 48 + 12, 0);
        vh_start(trb + 32, 6);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(xbuf + 0x800), ==, 0x7a7a7a7aU);
    }

    /* ENDTRANSFER re-arms status-stage NRDY: a held status
     * token belongs to the ended transfer.  ep1: the next
     * two-stage poll signals NRDY again instead of NAKing
     * silently behind the stale flag.  ep0: the next SETUP
     * is held, not NAKed behind the abandoned status. */
    {
        uint32_t want = 0;

        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3); /* NRDY */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8); /* END ep1 */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3); /* NRDY again */
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        vh_trb(trb, xbuf, 0, 3);
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* status OUT held */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3); /* NRDY */
        writel(DWC3_BASE + 0xc800 + 0xc, 8); /* ENDTRANSFER ep0 */
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* SETUP held, not NAK */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3); /* NRDY */
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* STATUS */
        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1); /* XferComplete */
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
    }

    /* OUT alignment extra TRB + short_not_ok ISP.  An
     * unaligned OUT request (500 bytes at HS maxpacket 512)
     * is data TRB CHN|CSP + bounce terminal 12 IOC|CSP; a
     * host transfer of exactly 500 completes SHORT with the
     * bounce left pending HWO for the guest manual clear,
     * and the next packet lands in the next request, never
     * the bounce buffer. */
    {
        memset(buf, 'u', 500);
        vh_trb_ctrl(trb, xbuf, 500, 1, BIT(2) | BIT(3));
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 12, 1,
                    BIT(11) | BIT(3)); /* bounce IOC|CSP */
        vh_trb(trb + 32, xbuf + 0x800, 4, 1); /* next request */
        writel(trb + 48 + 12, 0);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, buf, 500, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==,
                         BIT(1) | BIT(2)); /* SHORT|IOC */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        /* Bounce untouched: HWO set, size intact. */
        g_assert_cmpuint(readl(trb + 28) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 24) & 0xffffff, ==, 12);
        /* Guest manual clear, then next packet: next request. */
        writel(trb + 28, readl(trb + 28) & ~BIT(0));
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"zzzz",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(xbuf + 0x800), ==, 0x7a7a7a7aU);
        g_assert_cmpuint(readl(xbuf + 0x400), !=, 0x7a7a7a7aU);

        /* SG negative: exact fill of a CHN TRB whose terminal
         * is not the alignment size events nothing and the
         * terminal still receives the next packet. */
        vh_trb_ctrl(trb, xbuf, 8, 1, BIT(2) | BIT(3));
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 8, 1,
                    BIT(11) | BIT(3));
        writel(trb + 32 + 12, 0);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"ijklmnop",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x6c6b6a69U);

        /* short_not_ok: ISP on every TRB; a short packet
         * inside the chained TRB events XferComplete(SHORT)
         * and the CSP chain stays live for the remainder. */
        vh_trb_ctrl(trb, xbuf, 8, 1,
                    BIT(2) | BIT(3) | BIT(10)); /* CHN|CSP|ISP */
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 8, 1,
                    BIT(11) | BIT(3) | BIT(10)); /* IOC|CSP|ISP */
        writel(trb + 32 + 12, 0);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"xy",
                        2, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, BIT(1)); /* SHORT */
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 6);
        g_assert_cmpuint(readl(trb + 28) & BIT(0), ==, BIT(0));
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"12345678",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, BIT(2)); /* IOC */
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x34333231U);
    }

    /* DEPCFG maxpacket capture (stage155): an interrupt-
     * shaped OUT endpoint (maxpacket 64 at HS, where the
     * speed-bulk fallback is 512) gets its alignment extra
     * recognised by the captured field, param0 MPS bits
     * [13:3] in DEPCMDPAR0 (+8).  A differing DEPCFG
     * maxpacket changes recognition (negative), and a zero
     * field restores the speed-bulk fallback unchanged. */
    {
        uint64_t dep6 = DWC3_BASE + 0xc800 + 6 * 0x10;

        /* DEPCFG ep6: type interrupt (3<<1), maxpacket 64. */
        writel(dep6 + 8, (3U << 1) | (64U << 3));
        writel(dep6 + 0xc, 1); /* SETEPCONFIG */
        memset(buf, 'v', 50);
        vh_trb_ctrl(trb, xbuf, 50, 1, BIT(2) | BIT(3));
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 14, 1,
                    BIT(11) | BIT(3)); /* bounce 64-50 */
        vh_trb(trb + 32, xbuf + 0x800, 4, 1);
        writel(trb + 48 + 12, 0);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, buf, 50, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==,
                         BIT(1) | BIT(2)); /* SHORT|IOC */
        g_assert_cmpuint(readl(trb + 28) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 24) & 0xffffff, ==, 14);
        writel(trb + 28, readl(trb + 28) & ~BIT(0));
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"zzzz",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readl(xbuf + 0x800), ==, 0x7a7a7a7aU);
        g_assert_cmpuint(readl(xbuf + 0x400), !=, 0x7a7a7a7aU);

        /* Negative: DEPCFG maxpacket 128, same 50+14 shape
         * is not the alignment extra (128-50=78): no event,
         * the next packet lands in the terminal TRB. */
        writel(dep6 + 8, (3U << 1) | (128U << 3));
        writel(dep6 + 0xc, 1);
        vh_trb_ctrl(trb, xbuf, 50, 1, BIT(2) | BIT(3));
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 14, 1,
                    BIT(11) | BIT(3));
        writel(trb + 32 + 12, 0);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, buf, 50, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        memset(buf, 'w', 14);
        status = vh_cmd(5, 0x03, 0, buf, 14, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, BIT(2)); /* IOC */
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x77777777U);

        /* Uncaptured fallback unchanged: DEPCFG MPS 0
         * clears the capture, HS bulk 500+12 completes. */
        writel(dep6 + 8, 3U << 1);
        writel(dep6 + 0xc, 1);
        memset(buf, 'u', 500);
        vh_trb_ctrl(trb, xbuf, 500, 1, BIT(2) | BIT(3));
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 12, 1,
                    BIT(11) | BIT(3));
        writel(trb + 32 + 12, 0);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, buf, 500, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==,
                         BIT(1) | BIT(2)); /* SHORT|IOC */
        g_assert_cmpuint(readl(trb + 28) & BIT(0), ==, BIT(0));
    }

    /* TRB ISP/IOC encoding (core.h DWC3_TRB_CTRL_*: TRBCTL
     * bits [9:4], ISP BIT(10), IOC BIT(11)).  Negative: an
     * ISP-only OUT TRB filled exactly events nothing --
     * BIT(10) is not IOC.  Positive: the following IOC-only
     * request events XferComplete with DEPEVT_STATUS_IOC. */
    {
        vh_trb_ctrl(trb, xbuf, 4, 1, BIT(10)); /* ISP only */
        vh_trb(trb + 16, xbuf + 0x400, 4, 1); /* IOC only */
        writel(trb + 32 + 12, 0);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"isp!",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"ioc!",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, BIT(2)); /* IOC */
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x21636f69U);
    }

    /* SETUP superseding an active ep0/ep1 data/status TRB
     * (host aborts the control transfer): the old TRB
     * retires untouched with trbsts=SETUP_PENDING and an
     * XferComplete (mainline ep0.c complete_data/status
     * key on trbsts; xfernotready has no CONTROL_SETUP
     * case, so NRDY(SETUP) was ignored and the guest hung
     * BUSY).  After a data retire, NRDY(CONTROL_STATUS) on
     * the status endpoint makes the guest queue a status
     * TRB, which STARTs straight into a SETUP_PENDING
     * complete; complete_status then out_starts the SETUP
     * TRB that drains the held packet.  A superseded
     * status TRB completes with no NRDY.  Negative: a
     * queued CONTROL_SETUP TRB still takes it directly. */
    {
        uint32_t want = cpu_to_le32(64);

        /* ep0 CONTROL_DATA OUT (control-write data stage). */
        for (i = 0; i < 64; i++) {
            writeb(xbuf + i, 0x5a);
        }
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA */
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED, held */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1); /* Complete */
        g_assert_cmpuint((ev >> 12) & 0xf, ==,
                         BIT(1) | BIT(2)); /* SHORT|IOC */
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmphex(readl(trb + 8), ==, (2U << 28) | 64);
        g_assert_cmpuint(readb(xbuf), ==, 0x5a); /* untouched */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3); /* NRDY */
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* STATUS */
        /* Status TRB START retires SETUP_PENDING at once. */
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 */
        vh_start(trb, 1);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmphex(readl(trb + 8), ==, 2U << 28);
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x05);
        g_assert_cmphex(readl(trb + 8), ==, 0); /* trbsts OK */

        /* ep1 CONTROL_DATA IN: no stale descriptor after. */
        vh_trb(trb, xbuf, 18, 5); /* CONTROL_DATA */
        vh_start(trb, 1);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1); /* Complete */
        g_assert_cmphex(readl(trb + 8), ==, (2U << 28) | 18);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3); /* NRDY */
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* STATUS */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, not stale IN */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmphex(readl(trb + 8), ==, 2U << 28);
        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);

        /* ep1 CONTROL_STATUS2 IN, size 0: complete only,
         * no NRDY (complete_status out_starts directly). */
        vh_trb(trb, xbuf, 0, 3);
        vh_start(trb, 1);
        status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1); /* Complete */
        g_assert_cmphex(readl(trb + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x05);

        /* Negative: SETUP TRB queued, packet lands, no NRDY. */
        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1); /* Complete */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
    }


    /* Data-stage token before its TRB: no XferNotReady(DATA)
     * (mainline dwc3_ep0_xfernotready ignores it in the
     * expected direction and stall-and-restarts on the wrong
     * one; the data TRB starts when the gadget queues its
     * request).  OUT bytes are held in order with no events
     * and drain into the CONTROL_DATA TRB; IN polls NAK with
     * no events until the TRB is queued.  Held data from an
     * abandoned stage must never drain into a STATUS or
     * SETUP buffer. */
    {
        uint32_t want = cpu_to_le32(64);

        /* OUT data before TRB, two packets held, no NRDY. */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"data",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"more",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 8, 5); /* CONTROL_DATA */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(xbuf), ==, 0x61746164U);
        g_assert_cmpuint(readl(xbuf + 4), ==, 0x65726f6dU);

        /* IN data poll before TRB: NAK twice, no NRDY DATA. */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        memcpy(buf, "in!!", 4);
        for (i = 0; i < 4; i++) {
            writeb(xbuf + i, buf[i]);
        }
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 4);
        g_assert_cmpuint(buf[0], ==, 'i');
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);

        /* Held data abandoned by the status stage: status
         * completes clean, next SETUP is not stale data. */
        for (i = 0; i < 8; i++) {
            writeb(xbuf + i, 0x5a);
        }
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"stale!",
                        6, buf, &len);
        g_assert_cmpuint(status, ==, 6);
        status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* status held */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3); /* NRDY */
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* STATUS */
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf), ==, 0x5a); /* untouched */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);

        /* Held data + ENDTRANSFER (stall-and-restart): the
         * fresh SETUP TRB must not drain it. */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"gone",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6);
        writel(DWC3_BASE + 0xc800 + 0xc, 8); /* ENDTRANSFER */
        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x05);

        /* Held status + DEPSTARTCFG: next SETUP must not
         * NAK behind the abandoned stage. */
        status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* STATUS */
        writel(DWC3_BASE + 0xc800 + 0xc, 9); /* DEPSTARTCFG */
        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);

        /* Data packet against a queued SETUP TRB: NAK,
         * buffer untouched, SETUP still lands after. */
        for (i = 0; i < 8; i++) {
            writeb(xbuf + i, 0x5a);
        }
        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"junk",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK */
        g_assert_cmpuint(readb(xbuf), ==, 0x5a);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x05);

        /* Held SETUP is not drained into a DATA TRB: a data
         * TRB STARTed while it is pending (gadget queued
         * late) retires SETUP_PENDING with XferComplete +
         * NRDY(STATUS), buffer untouched; the status TRB
         * then retires the same way, and the held SETUP
         * survives ENDTRANSFER and drains into SETUP. */
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* STATUS */
        for (i = 0; i < 8; i++) {
            writeb(xbuf + i, 0x5a);
        }
        vh_trb(trb, xbuf, 8, 5); /* CONTROL_DATA, late queue */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1); /* Complete */
        g_assert_cmphex(readl(trb + 8), ==, (2U << 28) | 8);
        g_assert_cmpuint(readb(xbuf), ==, 0x5a);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* STATUS */
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 */
        vh_start(trb, 1);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmphex(readl(trb + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 8); /* ENDTRANSFER */
        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
    }

    /* Wrong-direction tokens (no ep0_expect_in tracking, no
     * XferNotReady(DATA): mainline ignores DATA in the
     * expected direction and stall-and-restarts on the wrong
     * one, so the model NAKs/holds silently and cleans up
     * at the status stage or the next SETUP) and SETUP
     * while held data/status sits on ep0/ep1.  A SETUP
     * landing directly in a queued CONTROL_SETUP TRB must
     * drop held ep0 data as the held-SETUP path does by
     * overwriting it, or the stale bytes drain into the
     * new transfer's first CONTROL_DATA TRB. */
    {
        uint32_t want = cpu_to_le32(64);
        uint32_t zero = 0;

        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"stale!",
                        6, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED */
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        for (i = 0; i < 8; i++) {
            writeb(xbuf + i, 0x5a);
        }
        vh_trb(trb, xbuf, 8, 5); /* CONTROL_DATA */
        vh_start(trb, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 0x5a); /* no stale */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"real",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readl(xbuf), ==, 0x6c616572U);

        /* IN poll against a queued OUT data TRB: NAK, no
         * NRDY(DATA); the OUT stage then completes. */
        vh_trb(trb, xbuf, 4, 5);
        vh_start(trb, 0);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"out!",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);

        /* OUT packet against a queued IN data TRB: held
         * silently, IN data served, status OUT drops it. */
        memcpy(buf, "in!!", 4);
        for (i = 0; i < 4; i++) {
            writeb(xbuf + i, buf[i]);
        }
        vh_trb(trb, xbuf, 4, 5);
        vh_start(trb, 1);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"junk",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        want = cpu_to_le32(4);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 4);
        g_assert_cmpuint(buf[0], ==, 'i');
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* status held */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* STATUS */
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf), ==, 'i'); /* untouched */

        /* Held status IN token on ep1, then SETUP: the held
         * token is superseded and NRDY(STATUS) re-arms for
         * the new transfer instead of staying suppressed. */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* STATUS */
        status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* SETUP held */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* STATUS */
        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x05);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* STATUS */
        vh_trb(trb, xbuf, 0, 3); /* CONTROL_STATUS2 */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
    }

    /* Early status token against an active opposite-
     * direction CONTROL_DATA TRB: the data TRB must retire
     * with XferComplete(SHORT|IOC, remaining kept) before
     * XferNotReady(CONTROL_STATUS), or mainline ep0.c
     * ignores NRDY(STATUS) (ep0_next_event is COMPLETE
     * until complete_data), the stale data stays live and
     * a held ep0 status NAKs the next SETUP forever.  A
     * following SETUP against held SETUP/status on ep0
     * still NAKs and retries (candidate audit: correct). */
    {
        uint32_t want = cpu_to_le32(18);
        uint32_t zero = 0;

        /* Control IN: 18 of 64 read, then status OUT. */
        for (i = 0; i < 64; i++) {
            writeb(xbuf + i, 0xa0 + i);
        }
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 18);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* status held */
        ev = vh_expect_event(); /* data XferComplete first */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, BIT(1) | BIT(2));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 46);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* then NRDY(STATUS) ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        /* Stale IN data no longer served; SETUP NAKs behind
         * the held status, then lands after it drains. */
        want = cpu_to_le32(64);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK */
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, peer retries */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);

        /* Control OUT: held data, status IN before its TRB.
         * The peer was told QUEUED for the data, so it has
         * legitimately moved to the status stage (usb-peer
         * control_out); the status token must NAK with no
         * NRDY and no drop until the guest queues its DATA
         * TRB and the held bytes drain into it, or the
         * request completes empty and the data is lost. */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"held",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* still NAK */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0); /* held bytes drain short */
        ev = vh_expect_event(); /* data XferComplete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(xbuf), ==, 0x646c6568U);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 now */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);

        /* Mirror retry: status OUT held, IN data TRB
         * queued after it, status OUT retry retires it. */
        status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* status held */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* STATUS */
        vh_trb(trb, xbuf, 32, 5); /* CONTROL_DATA IN */
        vh_start(trb, 1);
        status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, held status */
        ev = vh_expect_event(); /* XferComplete ep1 only */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 32);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 OUT */
        vh_start(trb, 0);
        ev = vh_expect_event(); /* held status drains */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
    }

    /* Status IN held first, then data OUT behind it; and a
     * held ep0 remainder beyond a completed DATA TRB against
     * status IN.  Data behind a held status IN token must
     * NAK, as it does behind a held status OUT stage: held
     * QUEUED it was dropped by the status retry, or leaked
     * into the next transfer's DATA TRB when the status TRB
     * was queued first.  A remainder beyond a completed
     * DATA TRB is excess past the guest request, not data
     * awaiting its TRB: it must not block NRDY(STATUS)
     * (the guest queues no second DATA TRB, complete_data
     * awaits NRDY_STATUS) and must not leak past status,
     * a superseding SETUP, or ENDTRANSFER. */
    {
        uint32_t zero = 0;

        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, status held */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"late",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, not QUEUED */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* status retry */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        /* Negative: the same data after status completes is
         * held and drains in order, not stuck behind it. */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"late",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED */
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x6574616cU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* Remainder beyond a completed DATA TRB: status IN
         * must still raise NRDY(STATUS) once. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        ev = vh_expect_event(); /* data XferComplete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(xbuf), ==, 0x64636261U);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), >=, 4);
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* retry, no dup */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        /* Excess remainder does not leak into the next DATA
         * TRB; fresh data lands at its head. */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* direct */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);

        /* A superseding SETUP clears the remainder and is
         * held, never NAKed behind it. */
        vh_trb(trb, xbuf, 2, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"wxyz",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* SETUP held */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x05);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 3); /* CONTROL_STATUS2 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* ENDTRANSFER drops the remainder with its transfer:
         * the next SETUP TRB drains nothing stale. */
        vh_trb(trb, xbuf, 2, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"wxyz",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 8); /* END ep0 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* direct */
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
    }

    /* Excess remainder (pend_setup=5) across SETSTALL/
     * CLEARSTALL and DEPSTARTCFG, and a data packet behind
     * it retrying after status.  SETSTALL keeps the excess
     * (data behind STALLs), CLEARSTALL neither drains nor
     * drops it (no active TRB: the DATA TRB completed), so
     * the packet behind still NAKs until status drops the
     * excess; its retry before status completes NAKs
     * behind the held status token, and after status it
     * holds and drains fresh, excess nowhere ahead of it.
     * Same retry after the status-TRB-serve drop (no NRDY
     * first).  DEPSTARTCFG drops excess with its mark, so
     * fresh data holds instead of NAKing behind the mark. */
    {
        uint32_t zero = 0;

        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* excess kept: NAK */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* behind held status */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* retry holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* Status TRB queued first: the serve drops the
         * excess, the packet behind it then retries clean. */
        vh_trb(trb, xbuf, 2, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"wxyz",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"tail",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0); /* serve drops excess */
        vh_expect_event();
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"tail",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* retry holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x6c696174U);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* DEPSTARTCFG (issued on ep1: config restart is
         * global) drops the excess with its mark. */
        vh_trb(trb, xbuf, 2, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"wxyz",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 9);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"tail",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x6c696174U);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
    }

    /* Excess remainder (pend_setup=5) draining via a DATA
     * TRB STARTed while stalled then CLEARSTALL, and
     * against UPDATETRANSFER on the completed DATA TRB.
     * A further DATA START before status drains the excess
     * in order (stage176); stall only defers that drain:
     * the stalled START and a CLEARSTALL on ep1 leave it
     * held, CLEARSTALL on ep0 drains it into the started
     * TRB, and a TRB smaller than the excess re-holds the
     * rest still marked excess.  UPDATETRANSFER is the
     * bulk-ring resume (mainline ep0 always STARTs each
     * stage): on the completed ep0 DATA TRB it must
     * neither drain the excess into that TRB nor drop it,
     * across SETSTALL/CLEARSTALL either; status still
     * raises NRDY and drops it. */
    {
        uint32_t zero = 0;

        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0); /* STARTed while stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: wrong endpoint, no drain. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drained ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x68676665U);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* Stalled DATA TRB smaller than the excess: the
         * CLEARSTALL drain fills it and re-holds the rest
         * still marked excess, so data behind NAKs and
         * status drops the rest instead of deadlocking. */
        vh_trb(trb, xbuf, 2, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"wxyz",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        vh_trb(trb, xbuf, 1, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0); /* STARTed while stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* partial drain ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'y');
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"tail",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"tail",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* retry holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x6c696174U);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* UPDATETRANSFER on the completed DATA TRB: excess
         * neither drains into it nor drops. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(xbuf), ==, 0x64636261U);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* excess kept: NAK */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(xbuf), ==, 0x64636261U);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* excess kept: NAK */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* retry holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
    }

    /* Excess remainder (pend_setup=5) against a superseding
     * SETUP while its drain DATA TRB is STARTed stalled, and
     * UPDATETRANSFER on ep1 plus CLEARSTALL after
     * ENDTRANSFER of that TRB.  The SETUP must retire the
     * stalled drain TRB SETUP_PENDING untouched, drop the
     * excess, and hold for the status/SETUP START sequence;
     * a CLEARSTALL in between drains nothing into the
     * retired TRB.  UPDATETRANSFER is the bulk-ring resume
     * (mainline ep0 STARTs every stage, one shared ep0_trb
     * slot): on ep1 it must not reactivate ep1 against the
     * slot now holding ep0's drain DATA TRB, or the status
     * IN token NAKs against that DATA TRB with no
     * NRDY(STATUS) and the excess never drops.  After
     * ENDTRANSFER of the drain TRB, CLEARSTALL likewise
     * drains nothing into the ended TRB (HWO/remaining left
     * for guest cleanup) and status still raises NRDY. */
    {
        uint32_t zero = 0;

        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0); /* STARTed while stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* SETUP held */
        ev = vh_expect_event(); /* drain retired ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8), ==,
                         64 | (2U << 28)); /* SETUP_PENDING */
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 0, 3); /* CONTROL_STATUS2 IN */
        vh_start(trb, 1); /* retires SETUP_PENDING */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint(readl(trb + 8), ==, 2U << 28);
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* held SETUP drains, excess gone */
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x05);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 3); /* CONTROL_STATUS2 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* UPDATETRANSFER on ep1: ep1's retained TRB address
         * is the shared slot above, now ep0's stalled drain
         * DATA TRB.  It must stay idle: status still raises
         * NRDY(STATUS) once, drops the excess, and retires
         * the drain TRB via early_status. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0); /* STARTed while stalled */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1: no event, drain TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), >=, 4);
        ev = vh_expect_event(); /* drain retired ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* retry, no dup */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        /* The ep0 halt survives status; CLEARSTALL (drain
         * TRB already retired, excess dropped) drains
         * nothing, then fresh data holds clean. */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* UPDATE ep1, then ENDTRANSFER of the stalled drain
         * TRB and CLEARSTALL ep0: excess dies with the ended
         * transfer, CLEARSTALL drains nothing into the ended
         * TRB, and the status token still raises NRDY. */
        vh_trb(trb, xbuf, 2, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"wxyz",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0); /* STARTed while stalled */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 */
        writel(DWC3_BASE + 0xc800 + 0xc, 8); /* END ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), >=, 4);
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"tail",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x6c696174U);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
    }

    /* UPDATETRANSFER on ep0/ep1 against a held SETUP and
     * held status tokens, and excess remainder against a
     * SETUP landing directly in a queued SETUP TRB while
     * an ep1 status TRB is active.  UPDATE is the bulk-ring
     * resume and mainline ep0 STARTs every stage, so on
     * ep0/ep1 it must neither drain nor drop held control
     * state (stage179): the held SETUP still owns EP0 and
     * drains on its START, and each held status token
     * still retires a DATA TRB queued after it on retry,
     * with no repeated NRDY.  The direct SETUP landing
     * must retire the ep1 status TRB SETUP_PENDING ahead
     * of its own completion and drop the excess with its
     * mark, or fresh data NAKs behind a dead stage.
     * Distinct SETUP/status TRB addresses are defensive:
     * mainline reuses one ep0_trb slot for every stage. */
    {
        uint32_t zero = 0;

        /* Held SETUP: UPDATE ep0/ep1 is idle, data behind
         * it still NAKs, the SETUP START drains it. */
        status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* SETUP held */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* held SETUP owns */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x05);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 3); /* CONTROL_STATUS2 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* Held status OUT, DATA TRB queued on ep1 after
         * it: UPDATE ep0/ep1 leaves both, the status retry
         * retires the DATA TRB, the status START drains. */
        status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* status OUT held */
        ev = vh_expect_event(); /* NRDY(STATUS) ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA IN */
        vh_start(trb, 1);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* retry NAKs */
        ev = vh_expect_event(); /* DATA retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 0, 3); /* CONTROL_STATUS2 OUT */
        vh_start(trb, 0); /* held status drains */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);

        /* Held status IN, DATA TRB queued on ep0 after it:
         * mirror of the above. */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* behind status */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* retry NAKs */
        ev = vh_expect_event(); /* DATA retired ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Excess remainder, SETUP TRB queued on ep0 and a
         * status TRB active on ep1: the SETUP lands
         * directly, retiring the status TRB first. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* excess kept */
        vh_trb(trb + 16, xbuf + 0x400, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* status retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
    }

    /* Excess remainder against a SETUP landing directly
     * while an ep1 CONTROL_DATA TRB is active, and
     * UPDATETRANSFER on ep0/ep1 while stalled against a
     * held SETUP/status token.  The direct SETUP must
     * retire the DATA TRB SETUP_PENDING with its unconsumed
     * remainder ahead of its own completion and drop the
     * excess with its mark (stage180 pinned the status-TRB
     * shape).  UPDATE is the bulk-ring resume and mainline
     * ep0 STARTs every stage (stage179), so while stalled
     * it must neither drain nor drop held control state:
     * tokens STALL until the SETUP drain clears the halt
     * or CLEARSTALL lets the held status proceed, with no
     * repeated NRDY.  Distinct TRB addresses are
     * defensive: mainline reuses one ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess, SETUP TRB queued on ep0, partially
         * consumed DATA TRB active on ep1. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(xbuf + 0x400, 0x64636261U); /* "abcd" */
        vh_trb(trb + 16, xbuf + 0x400, 64, 5);
        /* CONTROL_DATA IN */
        vh_start(trb + 16, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 4);
        g_assert_cmpmem(buf, 4, "abcd", 4);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* DATA retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==,
                         (2U << 28) | 60);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x64636261U);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* Held SETUP, both endpoints stalled: UPDATE
         * ep0/ep1 is idle, tokens STALL, the SETUP START
         * drains it and clears the halt. */
        status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* SETUP held */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* drain clears the halt */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x05);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, not STALL */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 3); /* CONTROL_STATUS2 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* Held status OUT, ep0 stalled, status TRB STARTed
         * stalled: UPDATE neither drains nor drops it,
         * the retry STALLs, CLEARSTALL drains it. */
        status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* status OUT held */
        ev = vh_expect_event(); /* NRDY(STATUS) ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        vh_trb(trb, xbuf, 0, 3); /* CONTROL_STATUS2 OUT */
        vh_start(trb, 0); /* stalled: held, not drained */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* held status drains */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);

        /* Held status IN, DATA TRB queued on ep0, ep1
         * stalled: UPDATE leaves both, the retry STALLs
         * without retiring the DATA TRB or repeating NRDY,
         * CLEARSTALL lets the retry retire it. */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* behind status */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: no active TRB, token kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* retry NAKs */
        ev = vh_expect_event(); /* DATA retired ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
    }

    /* Excess remainder against a SETUP landing directly
     * while an ep1 CONTROL_DATA chain extra is pending,
     * and UPDATETRANSFER on ep0/ep1 while stalled against
     * an excess remainder with its drain DATA TRB STARTed
     * stalled.  The direct SETUP must retire whichever
     * chain TRB is current SETUP_PENDING ahead of its own
     * completion and drop the excess with its mark; a
     * chain extra still behind the first TRB is not walked
     * into (complete_data clears its HWO itself, as in
     * early_status).  UPDATE is the bulk-ring resume and
     * mainline ep0 STARTs every stage (stage179), so while
     * stalled it must neither drain nor drop the excess:
     * tokens STALL, CLEARSTALL on ep1 serves nothing, and
     * CLEARSTALL on ep0 drains into the started TRB,
     * re-holding the rest still marked excess.  Distinct
     * TRB addresses are defensive: mainline reuses one
     * ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess, SETUP TRB queued on ep0, ep1 chain extra
         * current: the first TRB was consumed exactly by
         * the IN poll, the extra is pending active. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(xbuf + 0x400, 0x64636261U); /* "abcd" */
        writel(xbuf + 0x800, 0x2e2e2e2eU);
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 4, 5,
                    BIT(2) | BIT(10)); /* CHN|ISP */
        vh_trb_ctrl(trb + 32, xbuf + 0x800, 60, 5,
                    BIT(11) | BIT(1) | BIT(10));
        /* extra: IOC|LST|ISP */
        vh_start(trb + 16, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 4);
        g_assert_cmpmem(buf, 4, "abcd", 4);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(trb + 32 + 12) & BIT(0), ==,
                         BIT(0)); /* extra pending */
        g_assert_cmpuint(readl(trb + 32 + 8) & 0xffffff, ==, 60);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* extra retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==,
                         BIT(1) | BIT(2) | BIT(3));
        g_assert_cmpuint(readl(trb + 32 + 8), ==,
                         (2U << 28) | 60);
        g_assert_cmpuint(readl(trb + 32 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(xbuf + 0x800), ==, 0x2e2e2e2eU);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* Same, but the ep1 chain is unconsumed: the first
         * TRB retires SETUP_PENDING, the extra behind it
         * stays HWO untouched for complete_data's manual
         * clear, with no second completion. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(xbuf + 0x400, 0x64636261U); /* "abcd" */
        writel(xbuf + 0x800, 0x2e2e2e2eU);
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 4, 5,
                    BIT(2) | BIT(10)); /* CHN|ISP */
        vh_trb_ctrl(trb + 32, xbuf + 0x800, 60, 5,
                    BIT(11) | BIT(1) | BIT(10));
        /* extra: IOC|LST|ISP */
        vh_start(trb + 16, 1);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* first TRB retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, BIT(1));
        g_assert_cmpuint(readl(trb + 16 + 8), ==,
                         (2U << 28) | 4);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(trb + 32 + 12) & BIT(0), ==,
                         BIT(0)); /* extra not walked into */
        g_assert_cmpuint(readl(trb + 32 + 8), ==, 60);
        g_assert_cmpuint(readl(xbuf + 0x800), ==, 0x2e2e2e2eU);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        /* complete_data clears the extra HWO itself. */
        writel(trb + 32 + 12, readl(trb + 32 + 12) & ~BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* Excess with its drain DATA TRB STARTed stalled,
         * both endpoints stalled: UPDATE ep0/ep1 neither
         * drains nor drops it, tokens STALL, CLEARSTALL
         * on ep1 serves nothing, CLEARSTALL on ep0 drains
         * into the smaller TRB and re-holds the rest still
         * marked excess. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL, kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: no active TRB, nothing served */
        want = 2;
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, no TRB */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep0 still stalled */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* behind excess */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        /* Data behind the held status token NAKs (stage176);
         * serve status first, then fresh data holds alone. */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* behind status */
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
    }

    /* Excess remainder against a held (not direct) SETUP
     * while an ep1 CONTROL_DATA chain extra is pending,
     * and UPDATETRANSFER on ep0/ep1 while stalled against
     * an excess remainder whose drain DATA TRB was
     * ENDTRANSFERed while stalled.  No SETUP TRB is queued,
     * so the SETUP is held: it must retire whichever chain
     * TRB is current SETUP_PENDING, raise NRDY(STATUS) on
     * ep0 (complete_data awaits it, then the status TRB
     * retires SETUP_PENDING and out_start drains the held
     * packet), and overwrite the excess with its mark; a
     * chain extra still behind the first TRB is not walked
     * into (complete_data clears its HWO itself).  UPDATE
     * is the bulk-ring resume and mainline ep0 STARTs every
     * stage (stage179), so while stalled it must neither
     * resurrect the ended drain TRB nor revive the excess
     * ENDTRANSFER dropped with its ended transfer: tokens
     * STALL, CLEARSTALL drains nothing into the ended TRB,
     * and fresh data then holds and drains alone.
     * Distinct TRB addresses are defensive: mainline reuses
     * one ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess, no SETUP TRB queued, ep1 chain extra
         * current: the first TRB was consumed exactly by
         * the IN poll, the extra is pending active. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(xbuf + 0x400, 0x64636261U); /* "abcd" */
        writel(xbuf + 0x800, 0x2e2e2e2eU);
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 4, 5,
                    BIT(2) | BIT(10)); /* CHN|ISP */
        vh_trb_ctrl(trb + 32, xbuf + 0x800, 60, 5,
                    BIT(11) | BIT(1) | BIT(10));
        /* extra: IOC|LST|ISP */
        vh_start(trb + 16, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 4);
        g_assert_cmpmem(buf, 4, "abcd", 4);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(trb + 32 + 12) & BIT(0), ==,
                         BIT(0)); /* extra pending */
        g_assert_cmpuint(readl(trb + 32 + 8) & 0xffffff, ==, 60);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* SETUP held */
        ev = vh_expect_event(); /* extra retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==,
                         BIT(1) | BIT(2) | BIT(3));
        g_assert_cmpuint(readl(trb + 32 + 8), ==,
                         (2U << 28) | 60);
        g_assert_cmpuint(readl(trb + 32 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(xbuf + 0x800), ==, 0x2e2e2e2eU);
        ev = vh_expect_event(); /* NRDY(STATUS) ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* held SETUP owns */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, no stale IN */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 OUT */
        vh_start(trb, 0); /* retires SETUP_PENDING at once */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8), ==, 2U << 28);
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* held SETUP drains, excess gone */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* Same, but the ep1 chain is unconsumed: the first
         * TRB retires SETUP_PENDING, the extra behind it
         * stays HWO untouched through the status retire
         * and the held-SETUP drain, for complete_data's
         * manual clear, with no second completion. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(xbuf + 0x400, 0x64636261U); /* "abcd" */
        writel(xbuf + 0x800, 0x2e2e2e2eU);
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 4, 5,
                    BIT(2) | BIT(10)); /* CHN|ISP */
        vh_trb_ctrl(trb + 32, xbuf + 0x800, 60, 5,
                    BIT(11) | BIT(1) | BIT(10));
        /* extra: IOC|LST|ISP */
        vh_start(trb + 16, 1);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* SETUP held */
        ev = vh_expect_event(); /* first TRB retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, BIT(1));
        g_assert_cmpuint(readl(trb + 16 + 8), ==,
                         (2U << 28) | 4);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(trb + 32 + 12) & BIT(0), ==,
                         BIT(0)); /* extra not walked into */
        g_assert_cmpuint(readl(trb + 32 + 8), ==, 60);
        g_assert_cmpuint(readl(xbuf + 0x800), ==, 0x2e2e2e2eU);
        ev = vh_expect_event(); /* NRDY(STATUS) ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* held SETUP owns */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 OUT */
        vh_start(trb, 0); /* retires SETUP_PENDING at once */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 32 + 12) & BIT(0), ==,
                         BIT(0)); /* extra still not walked */
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* held SETUP drains, excess gone */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8), ==, 0);
        g_assert_cmpuint(readl(trb + 32 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        /* complete_data clears the extra HWO itself. */
        writel(trb + 32 + 12, readl(trb + 32 + 12) & ~BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* Excess with its drain DATA TRB STARTed stalled
         * then ENDTRANSFERed while both endpoints stalled:
         * UPDATE ep0/ep1 while stalled neither resurrects
         * the ended TRB nor revives the dropped excess,
         * tokens STALL, CLEARSTALL drains nothing into
         * the ended TRB, fresh data then holds alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0 while stalled: excess dropped
         * with its ended transfer, TRB left for guest
         * cleanup (HWO/remaining untouched). */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 2);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 2);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL, kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: no active TRB, nothing served */
        want = 2;
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, no TRB */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep0 still stalled */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* No drain into the ended TRB, no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 2);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still no resurrection */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
    }

    /* Excess remainder against a held SETUP while an ep0
     * CONTROL_DATA chain extra is pending, and
     * UPDATETRANSFER on ep0/ep1 while stalled against an
     * excess remainder whose drain DATA TRB was
     * ENDTRANSFERed via ep1.  On ep0 the chain and the
     * excess share one endpoint: STARTing the chain
     * stalled keeps the excess, and the held SETUP then
     * retires the unconsumed first TRB SETUP_PENDING,
     * raises NRDY(STATUS) on ep1 (data_ep ^ 1), and
     * overwrites the excess with its mark; the extra
     * behind it is not walked into (complete_data clears
     * its HWO itself).  An extra already pending HWO
     * inactive after an exact-fill recognition likewise
     * stays untouched through the held SETUP, the status
     * retire and the SETUP drain, with no second
     * completion: any drain that made it current would
     * have consumed the excess first.  ENDTRANSFER is
     * per physical endpoint, so ending ep1 while both
     * are stalled must neither drop the ep0 excess (the
     * stage183 ep0 ENDTRANSFER did) nor end its drain
     * TRB: UPDATE while stalled neither drains nor
     * drops it, tokens STALL, CLEARSTALL on ep1 serves
     * nothing, and CLEARSTALL on ep0 drains into the
     * smaller started TRB, re-holding the rest still
     * marked excess.  Distinct TRB addresses are
     * defensive: mainline reuses one ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess, ep0 chain STARTed stalled unconsumed,
         * no SETUP TRB queued: the SETUP is held. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        writel(xbuf + 0x800, 0x2e2e2e2eU);
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 4, 5,
                    BIT(2) | BIT(10)); /* CHN|ISP */
        vh_trb_ctrl(trb + 32, xbuf + 0x800, 60, 5,
                    BIT(11) | BIT(1) | BIT(10));
        /* extra: IOC|LST|ISP */
        vh_start(trb + 16, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(trb + 32 + 12) & BIT(0), ==,
                         BIT(0)); /* extra pending */
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL, kept */
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* SETUP held */
        ev = vh_expect_event(); /* first TRB retired ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, BIT(1));
        g_assert_cmpuint(readl(trb + 16 + 8), ==,
                         (2U << 28) | 4);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 32 + 12) & BIT(0), ==,
                         BIT(0)); /* extra not walked into */
        g_assert_cmpuint(readl(trb + 32 + 8), ==, 60);
        g_assert_cmpuint(readl(xbuf + 0x800), ==, 0x2e2e2e2eU);
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* held SETUP owns */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, no stale IN */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1); /* retires SETUP_PENDING at once */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 32 + 12) & BIT(0), ==,
                         BIT(0)); /* extra still not walked */
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* held SETUP drains, excess gone */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8), ==, 0);
        g_assert_cmpuint(readl(trb + 32 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        /* complete_data clears the extra HWO itself. */
        writel(trb + 32 + 12, readl(trb + 32 + 12) & ~BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* Same, but the ep0 extra is already pending HWO
         * inactive (exact-fill recognition left it for
         * complete_data's manual clear) when a later DATA
         * TRB creates the excess: the held SETUP raises
         * NRDY(STATUS) on ep1 with no retire event ahead
         * of it, and the extra stays untouched through
         * the status retire and the held-SETUP drain. */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        writel(xbuf + 0x800, 0x2e2e2e2eU);
        vh_trb_ctrl(trb, xbuf + 0x400, 4, 5,
                    BIT(2) | BIT(10)); /* CHN|ISP */
        vh_trb_ctrl(trb + 16, xbuf + 0x800, 60, 5,
                    BIT(11) | BIT(1) | BIT(10));
        /* extra: IOC|LST|ISP */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcd",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* exact fill */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==,
                         BIT(1) | BIT(2) | BIT(3));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0)); /* extra pending inactive */
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 60);
        vh_trb(trb + 32, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb + 32, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* SETUP held */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 first */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0)); /* extra not retired */
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 60);
        g_assert_cmpuint(readl(xbuf + 0x800), ==, 0x2e2e2e2eU);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* held SETUP owns */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, no stale IN */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1); /* retires SETUP_PENDING at once */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* held SETUP drains, excess gone */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        /* complete_data clears the extra HWO itself. */
        writel(trb + 16 + 12, readl(trb + 16 + 12) & ~BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* Excess with its smaller drain DATA TRB STARTed
         * stalled on ep0, then ENDTRANSFER via ep1 while
         * both endpoints stalled: the ep0 excess and its
         * drain TRB survive, UPDATE ep0/ep1 while stalled
         * neither drains nor drops them, tokens STALL,
         * CLEARSTALL on ep1 serves nothing, CLEARSTALL
         * on ep0 drains partial and re-holds the rest
         * still marked excess. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * the ep0 excess/drain TRB are untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 2);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 2);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL, kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: no active TRB, nothing served */
        want = 2;
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, no TRB */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep0 still stalled */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: re-held excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* behind excess */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        /* Data behind the held status token NAKs; serve
         * status first, then fresh data holds alone. */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* behind status */
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
    }

    /* Excess remainder against a SETUP landing directly
     * while an ep0 CONTROL_DATA chain extra is pending,
     * and UPDATETRANSFER on ep0/ep1 while stalled against
     * a re-held excess remainder ENDTRANSFERed via ep1
     * after a CLEARSTALL partial drain.  Chain and SETUP
     * share ep0, so a direct landing means the guest
     * STARTed the SETUP TRB over the chain (stall-and-
     * restart out_start) or the extra is already pending
     * HWO inactive: either way the SETUP completes with
     * no retire event ahead of it, the excess and its
     * mark drop, and the chain TRBs stay HWO untouched
     * for the guest's own reclaim (complete_data clears
     * the extra HWO itself).  ENDTRANSFER is per physical
     * endpoint, so ending ep1 after the partial drain
     * must not drop the re-held ep0 excess; UPDATE is
     * the bulk-ring resume and mainline ep0 STARTs every
     * stage (stage179), so while stalled it neither
     * drains nor drops it, and CLEARSTALL on ep0 finds
     * no live drain TRB and keeps it for the status
     * NRDY drop.  Distinct TRB addresses are defensive:
     * mainline reuses one ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess, ep0 chain STARTed stalled unconsumed,
         * then the SETUP TRB STARTed over it on ep0:
         * the SETUP lands directly, no retire ahead. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        writel(xbuf + 0x800, 0x2e2e2e2eU);
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 4, 5,
                    BIT(2) | BIT(10)); /* CHN|ISP */
        vh_trb_ctrl(trb + 32, xbuf + 0x800, 60, 5,
                    BIT(11) | BIT(1) | BIT(10));
        /* extra: IOC|LST|ISP */
        vh_start(trb + 16, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL, kept */
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* over chain: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(trb + 32 + 12) & BIT(0), ==,
                         BIT(0)); /* extra pending */
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0)); /* chain not retired */
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 4);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 32 + 12) & BIT(0), ==,
                         BIT(0)); /* extra not walked into */
        g_assert_cmpuint(readl(trb + 32 + 8), ==, 60);
        g_assert_cmpuint(readl(xbuf + 0x800), ==, 0x2e2e2e2eU);
        /* Guest reclaims the chain HWO itself. */
        writel(trb + 16 + 12, readl(trb + 16 + 12) & ~BIT(0));
        writel(trb + 32 + 12, readl(trb + 32 + 12) & ~BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds, no STALL */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* Same, but the ep0 extra is already pending HWO
         * inactive (exact-fill recognition) when a later
         * DATA TRB creates the excess and the SETUP TRB
         * is queued: direct landing, extra untouched. */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        writel(xbuf + 0x800, 0x2e2e2e2eU);
        vh_trb_ctrl(trb, xbuf + 0x400, 4, 5,
                    BIT(2) | BIT(10)); /* CHN|ISP */
        vh_trb_ctrl(trb + 16, xbuf + 0x800, 60, 5,
                    BIT(11) | BIT(1) | BIT(10));
        /* extra: IOC|LST|ISP */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcd",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* exact fill */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 12) & 0xf, ==,
                         BIT(1) | BIT(2) | BIT(3));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0)); /* extra pending inactive */
        vh_trb(trb + 32, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb + 32, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0)); /* extra not retired */
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 60);
        g_assert_cmpuint(readl(xbuf + 0x800), ==, 0x2e2e2e2eU);
        /* complete_data clears the extra HWO itself. */
        writel(trb + 16 + 12, readl(trb + 16 + 12) & ~BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest then stalled again
         * and ENDTRANSFERed via ep1: UPDATE ep0/ep1
         * while stalled neither drains nor drops it,
         * tokens STALL, CLEARSTALL ep1 serves nothing,
         * CLEARSTALL ep0 finds no live drain TRB and
         * keeps it until the status NRDY drop. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * the re-held ep0 excess is untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL, kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: no active TRB, nothing served */
        want = 2;
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, no TRB */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep0 still stalled */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* No live drain TRB: re-held excess kept, no event */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* behind excess */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* behind status */
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
    }

    /* Re-held excess remainder after a CLEARSTALL partial
     * drain against a held SETUP, and UPDATETRANSFER on
     * ep0/ep1 while stalled against a re-held excess
     * remainder ENDTRANSFERed via ep0 after a CLEARSTALL
     * partial drain.  The partial drain completed its
     * smaller TRB, so no TRB is live when the SETUP
     * arrives: it is held with no retire event ahead of
     * NRDY(STATUS) on ep1, overwriting the re-held excess
     * and its mark (vh_pend setup branch), and a DATA TRB
     * STARTed while it is held retires SETUP_PENDING
     * untouched instead of draining the excess into it.
     * ENDTRANSFER is per physical endpoint and the excess
     * belongs to ep0's ended transfer, so ending ep0
     * (unlike stage185's ep1) drops the re-held excess
     * without reviving the completed drain TRB; UPDATE
     * is the bulk-ring resume and mainline ep0 STARTs
     * every stage (stage179), so while stalled it
     * neither drains nor resurrects anything. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, both endpoints stalled again, then
         * a SETUP with no SETUP TRB queued: held, no
         * retire ahead, re-held excess overwritten. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL, kept */
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* SETUP held */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 first */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* held SETUP owns */
        want = 2;
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, no stale IN */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1); /* retires SETUP_PENDING at once */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8), ==, 2U << 28);
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* held SETUP drains, excess gone */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* Same re-held excess and held SETUP, but the
         * guest STARTs a DATA TRB while the SETUP is
         * held: it retires SETUP_PENDING untouched (the
         * re-held excess must not drain into it), NRDY
         * re-raises on ep1, then status/SETUP drain. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* SETUP held */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 first */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0); /* retires SETUP_PENDING at once */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8), ==, 64 | (2U << 28));
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 again */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* held SETUP owns */
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1); /* retires SETUP_PENDING at once */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint(readl(trb + 8), ==, 2U << 28);
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* held SETUP drains, excess gone */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest then stalled again
         * and ENDTRANSFERed via ep0: UPDATE ep0/ep1
         * while stalled neither resurrects the completed
         * drain TRB nor revives the dropped excess,
         * tokens STALL, CLEARSTALL drains nothing, and
         * fresh data then holds alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0 while stalled: re-held excess
         * dropped with its ended transfer, completed
         * drain TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: no active TRB, nothing served */
        want = 2;
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, no TRB */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep0 still stalled */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* Excess dropped: no drain, no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still nothing */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
    }

    /* Re-held excess remainder after a CLEARSTALL partial
     * drain against a SETUP landing directly, and
     * UPDATETRANSFER on ep0/ep1 while stalled against a
     * re-held excess remainder ENDTRANSFERed via ep1 then
     * ep0 after a CLEARSTALL partial drain.  The partial
     * drain completed its smaller TRB, so the guest
     * STARTing a CONTROL_SETUP TRB over the re-held
     * excess keeps it (vh_start stage-type mismatch: the
     * excess drains only into CONTROL_DATA), and the
     * SETUP then lands directly with no retire event
     * ahead of it, dropping the excess and its mark and
     * clearing both stalls; CLEARSTALL on ep0 with that
     * SETUP TRB active likewise drains nothing into it.
     * ENDTRANSFER is per physical endpoint, so ending
     * ep1 first keeps the re-held ep0 excess and ending
     * ep0 after it drops it, in that order; UPDATE is
     * the bulk-ring resume and mainline ep0 STARTs every
     * stage (stage179), so while stalled it neither
     * drains, drops nor resurrects anything at either
     * step. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, both endpoints stalled again, then
         * a SETUP TRB queued: excess kept across its
         * START, SETUP lands directly, no retire ahead. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL, kept */
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL, kept */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL ep1 */
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds, no STALL */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Same re-held excess and queued SETUP TRB, but
         * CLEARSTALL on ep0 first: it re-enters vh_start
         * on the active SETUP TRB and must drain nothing
         * into it and raise no event; data behind the
         * excess then NAKs, and the SETUP still lands
         * directly, clearing the ep1 stall too. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* Active SETUP TRB: no drain, no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still stalled */
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds, no STALL */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest then stalled again
         * and ENDTRANSFERed via ep1 then ep0: UPDATE
         * ep0/ep1 while stalled neither drains nor drops
         * it after ep1, nor resurrects it after ep0,
         * tokens STALL throughout, CLEARSTALL drains
         * nothing, and fresh data then holds alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * the re-held ep0 excess is untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL, kept */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL, kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0 while stalled: re-held excess
         * dropped with its ended transfer, completed
         * drain TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: no active TRB, nothing served */
        want = 2;
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, no TRB */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep0 still stalled */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* Excess dropped: no drain, no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still nothing */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
    }

    /* Re-held excess remainder after a CLEARSTALL partial
     * drain against a SETUP landing directly with a status
     * TRB queued on ep1, and UPDATETRANSFER on ep0/ep1
     * while stalled against a re-held excess remainder
     * ENDTRANSFERed via ep0 then ep1 after a CLEARSTALL
     * partial drain.  The partial drain completed its
     * smaller TRB, so with both endpoints stalled again
     * the guest STARTing a CONTROL_SETUP TRB on ep0 and a
     * CONTROL_STATUS2 TRB on ep1 keeps the re-held excess
     * (vh_start stage-type mismatch) and serves neither
     * TRB; the SETUP then lands directly, but supersede
     * still retires the queued status TRB SETUP_PENDING
     * ahead of its own completion (stage180 pinned the
     * unstalled, non-re-held shape), dropping the excess
     * and its mark and clearing both stalls.  ENDTRANSFER
     * is per physical endpoint, so ending ep0 first drops
     * the re-held excess with its ended transfer and
     * ending ep1 after it changes nothing; UPDATE is the
     * bulk-ring resume and mainline ep0 STARTs every
     * stage (stage179), so while stalled it neither
     * drains nor resurrects anything at either step.
     * Distinct TRB addresses are defensive: mainline
     * reuses one ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, both endpoints stalled again, then
         * SETUP TRB on ep0 and status TRB on ep1 queued:
         * excess kept across both STARTs, tokens STALL,
         * SETUP lands directly retiring status first. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL, kept */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL ep1 */
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* status retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds, no STALL */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Same re-held excess, but status TRB queued on
         * ep1 before the SETUP TRB on ep0, and CLEARSTALL
         * on ep0 first: it re-enters vh_start on the
         * active SETUP TRB and must drain nothing into it
         * and raise no event, the status TRB stays queued
         * unserved behind the ep1 stall, data behind the
         * excess NAKs, and the SETUP still lands directly
         * retiring the status TRB first. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* Active SETUP TRB: no drain, no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still stalled */
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* status retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds, no STALL */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest then stalled again
         * and ENDTRANSFERed via ep0 then ep1: UPDATE
         * ep0/ep1 while stalled neither drains nor
         * resurrects it after ep0, nor after ep1, tokens
         * STALL throughout, CLEARSTALL drains nothing,
         * and fresh data then holds alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0 while stalled: re-held excess
         * dropped with its ended transfer, completed
         * drain TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * nothing resurrects and the drain TRB stays
         * completed. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: no active TRB, nothing served */
        want = 2;
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, no TRB */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep0 still stalled */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* Excess dropped: no drain, no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still nothing */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
    }

    /* Re-held excess remainder after a CLEARSTALL partial
     * drain against a SETUP landing directly with a status
     * TRB queued on ep1 and CLEARSTALL on ep1 before the
     * SETUP, and UPDATETRANSFER on ep0/ep1 while stalled
     * against a re-held excess remainder ENDTRANSFERed via
     * ep0 then ep1 with a status TRB queued on ep1 after a
     * CLEARSTALL partial drain.  CLEARSTALL is per physical
     * endpoint and the excess is held on ep0, so clearing
     * ep1 must neither drain nor drop it and must not
     * serve the queued status TRB on its own: a data IN
     * poll still NAKs against it, and only the status
     * token serves it (dropping the excess at status, as
     * deliver_in does for pend_setup=5) or a superseding
     * SETUP retires it SETUP_PENDING.  ENDTRANSFER is
     * likewise per physical endpoint and leaves TRBs
     * exactly as they stand for the guest's reclaim walk,
     * so ending ep0 drops the re-held excess while the
     * queued ep1 status TRB stays HWO untouched through
     * ENDTRANSFER ep1, UPDATE while stalled (the bulk-ring
     * resume; mainline ep0 STARTs every stage, stage179)
     * and CLEARSTALL on either endpoint.  Distinct TRB
     * addresses are defensive: mainline reuses one
     * ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, both endpoints stalled again, SETUP
         * TRB on ep0 and status TRB on ep1 queued, then
         * CLEARSTALL on ep1: excess kept, status TRB
         * unserved, data tokens STALL/NAK, SETUP lands
         * directly retiring the status TRB first. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ep1 holds no pend, so no drain,
         * no event, status TRB still queued unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep0 still stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* data poll vs status */
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* status retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds, no STALL */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Same re-held excess and queued SETUP/status TRBs,
         * but after CLEARSTALL on ep1 the host sends the
         * status token before the SETUP: it serves the
         * status TRB normally (no SETUP_PENDING) and drops
         * the re-held excess at status, so a DATA TRB
         * STARTed after CLEARSTALL on ep0 drains nothing,
         * and the SETUP then lands with no retire event
         * ahead of its own completion. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: nothing served on its own. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0); /* status token serves */
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event(); /* status complete ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep0 still stalled */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* Active SETUP TRB: no drain, no event either way. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA probe */
        vh_start(trb, 0);
        /* Excess dropped at status: nothing drains. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds, no STALL */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest stalled again with a
         * status TRB queued on ep1, then ENDTRANSFERed via
         * ep0 then ep1: UPDATE ep0/ep1 while stalled
         * neither drains nor resurrects it after ep0, nor
         * after ep1, the queued status TRB stays HWO
         * untouched for the guest's reclaim through both
         * ENDTRANSFERs, both UPDATEs and both CLEARSTALLs,
         * tokens STALL throughout, and fresh data then
         * holds alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0 while stalled: re-held excess
         * dropped with its ended transfer, completed drain
         * TRB and queued ep1 status TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 8) & 0xffffff, ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * nothing resurrects and the status TRB stays HWO
         * for the guest's own reclaim. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ended transfer, nothing served */
        want = 2;
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, no live TRB */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep0 still stalled */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* Excess dropped: no drain, no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still nothing */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
    }

    /* Re-held excess remainder after a CLEARSTALL partial
     * drain against a SETUP landing directly with a status
     * TRB queued on ep1 and CLEARSTALL on ep1 then ep0
     * before the SETUP, and UPDATETRANSFER on ep0/ep1 while
     * stalled against a re-held excess remainder
     * ENDTRANSFERed via ep1 then ep0 with a status TRB
     * queued on ep1 after a CLEARSTALL partial drain.
     * CLEARSTALL is per physical endpoint: clearing ep1
     * serves nothing (ep1 holds no pend), and clearing ep0
     * re-enters vh_start against the active CONTROL_SETUP
     * TRB, where the excess (pend_setup=5) drains only
     * into CONTROL_DATA, so it stays re-held with both
     * stalls now cleared -- data behind it NAKs rather
     * than STALLs, a data IN poll NAKs against the queued
     * status TRB, and only the status token (dropping the
     * excess at status) or a superseding SETUP (retiring
     * the status TRB SETUP_PENDING) resolves it.
     * ENDTRANSFER is likewise per physical endpoint and
     * leaves TRBs exactly as they stand for the guest's
     * reclaim walk, so ending ep1 first neither drops the
     * re-held ep0 excess nor touches the queued status
     * TRB, ending ep0 then drops the excess, and UPDATE
     * while stalled (the bulk-ring resume; mainline ep0
     * STARTs every stage, stage179) neither drains nor
     * resurrects anything after either step.  Distinct
     * TRB addresses are defensive: mainline reuses one
     * ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, both endpoints stalled again, SETUP
         * TRB on ep0 and status TRB on ep1 queued, then
         * CLEARSTALL on ep1 then ep0: excess kept, status
         * TRB unserved, data tokens NAK (stalls cleared),
         * SETUP lands directly retiring the status TRB
         * first. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ep1 holds no pend, so no drain,
         * no event, status TRB still queued unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 re-enters vh_start against the
         * active SETUP TRB: excess drains only into
         * CONTROL_DATA, so no drain and no event either. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* data poll vs status */
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* status retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds, no STALL */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Same re-held excess and queued SETUP/status TRBs,
         * CLEARSTALL on ep1 then ep0, but the host sends
         * the status token before the SETUP: it serves the
         * status TRB normally (no SETUP_PENDING) and drops
         * the re-held excess at status, so data behind it
         * NAKs against the active SETUP TRB rather than
         * STALLing, a DATA TRB STARTed as probe drains
         * nothing, and the SETUP then lands with no retire
         * event ahead of its own completion. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: nothing served on its own. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0: active SETUP TRB, no drain. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0); /* status token serves */
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event(); /* status complete ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK vs SETUP TRB */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA probe */
        vh_start(trb, 0);
        /* Excess dropped at status: nothing drains. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds, no STALL */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest stalled again with a
         * status TRB queued on ep1, then ENDTRANSFERed via
         * ep1 then ep0: UPDATE ep0/ep1 while stalled
         * neither drains nor drops it after ep1, nor
         * drains nor resurrects it after ep0, the queued
         * status TRB stays HWO untouched for the guest's
         * reclaim through both ENDTRANSFERs, both UPDATEs
         * and both CLEARSTALLs, tokens STALL throughout,
         * and fresh data then holds alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * the re-held ep0 excess is not dropped, the
         * completed drain TRB is not revived and the queued
         * status TRB stays HWO for the guest's reclaim. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 8) & 0xffffff, ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0 while stalled: re-held excess
         * dropped with its ended transfer, completed drain
         * TRB and queued ep1 status TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ended transfer, nothing served */
        want = 2;
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, no live TRB */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep0 still stalled */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* Excess dropped: no drain, no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still nothing */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
    }


    /* Re-held excess remainder after a CLEARSTALL partial
     * drain against a SETUP landing directly with a status
     * TRB queued on ep1 and CLEARSTALL on ep0 then ep1
     * before the SETUP, and UPDATETRANSFER on ep0/ep1 while
     * stalled against a re-held excess remainder
     * ENDTRANSFERed via ep1 then ep0 with a status TRB
     * queued on ep1 and CLEARSTALL on ep1 between the
     * ENDTRANSFERs after a CLEARSTALL partial drain.
     * CLEARSTALL is per physical endpoint: clearing ep0
     * first re-enters vh_start against the active
     * CONTROL_SETUP TRB, where the excess (pend_setup=5)
     * drains only into CONTROL_DATA, so it stays re-held
     * while ep1 is still stalled, and clearing ep1 then
     * serves nothing (ep1 holds no pend) -- with both
     * stalls now cleared data behind it NAKs rather than
     * STALLs, a data IN poll NAKs against the queued
     * status TRB, and only the status token (dropping the
     * excess at status) or a superseding SETUP (retiring
     * the status TRB SETUP_PENDING) resolves it.
     * ENDTRANSFER is likewise per physical endpoint and
     * leaves TRBs exactly as they stand for the guest's
     * reclaim walk, so ending ep1 first neither drops the
     * re-held ep0 excess nor touches the queued status
     * TRB, CLEARSTALL on ep1 between the ENDTRANSFERs
     * serves nothing and does not revive the ended status
     * TRB, ending ep0 then drops the excess, and UPDATE
     * while stalled (the bulk-ring resume; mainline ep0
     * STARTs every stage, stage179) neither drains nor
     * resurrects anything after either step.  Distinct
     * TRB addresses are defensive: mainline reuses one
     * ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, both endpoints stalled again, SETUP
         * TRB on ep0 and status TRB on ep1 queued, then
         * CLEARSTALL on ep0 then ep1: excess kept, status
         * TRB unserved, data tokens NAK (stalls cleared),
         * SETUP lands directly retiring the status TRB
         * first. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first re-enters vh_start against
         * the active SETUP TRB: excess drains only into
         * CONTROL_DATA, so no drain and no event, and ep1
         * is still stalled with its status TRB unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ep1 holds no pend, so no drain,
         * no event, status TRB still queued unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* data poll vs status */
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* status retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds, no STALL */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Same re-held excess and queued SETUP/status TRBs,
         * CLEARSTALL on ep0 then ep1, but the host sends
         * the status token before the SETUP: it serves the
         * status TRB normally (no SETUP_PENDING) and drops
         * the re-held excess at status, so data behind it
         * NAKs against the active SETUP TRB rather than
         * STALLing, a DATA TRB STARTed as probe drains
         * nothing, and the SETUP then lands with no retire
         * event ahead of its own completion. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: nothing served on its own. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0); /* status token serves */
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event(); /* status complete ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK vs SETUP TRB */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA probe */
        vh_start(trb, 0);
        /* Excess dropped at status: nothing drains. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds, no STALL */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest stalled again with a
         * status TRB queued on ep1, then ENDTRANSFERed via
         * ep1, CLEARSTALL on ep1, then ENDTRANSFERed via
         * ep0: UPDATE ep0/ep1 while stalled neither drains
         * nor drops it after ep1, CLEARSTALL on ep1 serves
         * nothing and does not revive the ended status TRB
         * (IN NAKs, OUT still STALLs on ep0), UPDATE again
         * resurrects nothing, ENDTRANSFER on ep0 drops the
         * excess and UPDATE neither drains nor resurrects
         * it, the queued status TRB stays HWO untouched for
         * the guest's reclaim through both ENDTRANSFERs,
         * all UPDATEs and both CLEARSTALLs, and fresh data
         * then holds alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * the re-held ep0 excess is not dropped, the
         * completed drain TRB is not revived and the queued
         * status TRB stays HWO for the guest's reclaim. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 8) & 0xffffff, ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1 between the ENDTRANSFERs: ended
         * transfer, so nothing served, status TRB not
         * revived, re-held ep0 excess not dropped. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        want = 2;
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, no live TRB */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep0 still STALLs */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after its CLEARSTALL, ep0 stalled:
         * neither drains the excess nor revives status. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0 while stalled: re-held excess
         * dropped with its ended transfer, completed drain
         * TRB and queued ep1 status TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, ep0 stalled and ep1 cleared */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        want = 2;
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK: ep1 cleared */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1 again: ended transfer, nothing
         * served, status TRB still HWO untouched. */
        want = 2;
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, no live TRB */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep0 still stalled */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* Excess dropped: no drain, no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still nothing */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
    }

    /* Re-held excess remainder after a CLEARSTALL partial
     * drain against a SETUP landing directly with a status
     * TRB queued on ep1 and CLEARSTALL on ep0, SETSTALL
     * on ep0 again, then CLEARSTALL on ep1 before the
     * SETUP, and UPDATETRANSFER on ep0/ep1 while stalled
     * against a re-held excess remainder ENDTRANSFERed
     * via ep1 then ep0 with a status TRB queued on ep1
     * and CLEARSTALL on ep0 between the ENDTRANSFERs
     * after a CLEARSTALL partial drain.  CLEARSTALL and
     * SETSTALL are per physical endpoint: clearing ep0
     * re-enters vh_start against the active CONTROL_SETUP
     * TRB, where the excess (pend_setup=5) drains only
     * into CONTROL_DATA, so it stays re-held, re-stalling
     * ep0 then keeps data behind it STALLing, and
     * clearing ep1 serves nothing (ep1 holds no pend) --
     * a data IN poll NAKs against the queued status TRB,
     * and only the status token (dropping the excess at
     * status) or a superseding SETUP (bypassing the ep0
     * stall, retiring the status TRB SETUP_PENDING and
     * clearing both stalls) resolves it.  ENDTRANSFER is
     * likewise per physical endpoint and leaves TRBs
     * exactly as they stand for the guest's reclaim walk,
     * so ending ep1 first neither drops the re-held ep0
     * excess nor touches the queued status TRB,
     * CLEARSTALL on ep0 between the ENDTRANSFERs
     * re-enters vh_start against the completed drain TRB
     * (HWO clear) and drains nothing, so data behind the
     * excess NAKs with ep0 cleared while IN still STALLs
     * on ep1, ending ep0 then drops the excess, and
     * UPDATE while stalled (the bulk-ring resume;
     * mainline ep0 STARTs every stage, stage179) neither
     * drains nor resurrects anything after either step.
     * Distinct TRB addresses are defensive: mainline
     * reuses one ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, both endpoints stalled again, SETUP
         * TRB on ep0 and status TRB on ep1 queued, then
         * CLEARSTALL on ep0, SETSTALL on ep0 again and
         * CLEARSTALL on ep1: excess kept, status TRB
         * unserved, data OUT STALLs behind the re-stalled
         * ep0, data IN NAKs against the status TRB, SETUP
         * lands directly retiring the status TRB first
         * and clearing both stalls. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first re-enters vh_start against
         * the active SETUP TRB: excess drains only into
         * CONTROL_DATA, so no drain and no event, and ep1
         * is still stalled with its status TRB unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 after its CLEARSTALL: excess
         * still re-held, nothing drained or dropped. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ep1 holds no pend, so no drain,
         * no event, status TRB still queued unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* data poll vs status */
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* status retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds, stalls cleared */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Same re-held excess and queued SETUP/status TRBs,
         * CLEARSTALL on ep0, SETSTALL on ep0 again and
         * CLEARSTALL on ep1, but the host sends the status
         * token before the SETUP: it serves the status TRB
         * normally (no SETUP_PENDING) and drops the
         * re-held excess at status, so data behind it
         * STALLs on the re-stalled ep0, a DATA TRB STARTed
         * as probe drains nothing, and the SETUP then
         * lands with no retire event ahead of its own
         * completion, clearing both stalls. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0: excess still re-held. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: nothing served on its own. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0); /* status token serves */
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event(); /* status complete ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA probe */
        vh_start(trb, 0);
        /* Excess dropped at status: nothing drains. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds, stalls cleared */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest stalled again with a
         * status TRB queued on ep1, then ENDTRANSFERed via
         * ep1, CLEARSTALL on ep0, then ENDTRANSFERed via
         * ep0: UPDATE ep0/ep1 while stalled neither drains
         * nor drops it after ep1, CLEARSTALL on ep0
         * re-enters vh_start against the completed drain
         * TRB and drains nothing (OUT NAKs behind the
         * excess with ep0 cleared, IN still STALLs on
         * ep1), UPDATE again resurrects nothing,
         * ENDTRANSFER on ep0 drops the excess and UPDATE
         * neither drains nor resurrects it, the queued
         * status TRB stays HWO untouched for the guest's
         * reclaim through both ENDTRANSFERs, all UPDATEs
         * and both CLEARSTALLs, and fresh data then holds
         * alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * the re-held ep0 excess is not dropped, the
         * completed drain TRB is not revived and the queued
         * status TRB stays HWO for the guest's reclaim. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 8) & 0xffffff, ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), so the excess drains nowhere
         * and is not dropped; ep1 stays stalled with its
         * ended status TRB unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 CLEARSTALL, ep1 stalled:
         * neither drains the excess nor revives status. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0, stall already cleared: re-held
         * excess dropped with its ended transfer, completed
         * drain TRB and queued ep1 status TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, ep0 cleared and ep1 stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: ended transfer, excess
         * already dropped, no drain and no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still nothing */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ended status TRB at trb+16
         * still HWO untouched, nothing served. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
    }
    /* Re-held excess remainder after a CLEARSTALL partial
     * drain against a SETUP landing directly with a status
     * TRB queued on ep1 and CLEARSTALL on ep0, SETSTALL
     * on ep0 again, CLEARSTALL on ep0 again, then
     * CLEARSTALL on ep1 before the SETUP, and
     * UPDATETRANSFER on ep0/ep1 while stalled against a
     * re-held excess remainder ENDTRANSFERed via ep1
     * then ep0 with a status TRB queued on ep1 and
     * CLEARSTALL on ep0, then SETSTALL on ep0 again,
     * between the ENDTRANSFERs
     * after a CLEARSTALL partial drain.  CLEARSTALL and
     * SETSTALL are per physical endpoint: clearing ep0
     * re-enters vh_start against the active CONTROL_SETUP
     * TRB, where the excess (pend_setup=5) drains only
     * into CONTROL_DATA, so it stays re-held, re-stalling
     * and re-clearing ep0 neither drains nor drops it
     * (data behind it NAKs with ep0 cleared again), and
     * clearing ep1 serves nothing (ep1 holds no pend) --
     * a data IN poll NAKs against the queued status TRB,
     * and only the status token (dropping the excess at
     * status) or a superseding SETUP (retiring the
     * status TRB SETUP_PENDING) resolves it.  ENDTRANSFER is
     * likewise per physical endpoint and leaves TRBs
     * exactly as they stand for the guest's reclaim walk,
     * so ending ep1 first neither drops the re-held ep0
     * excess nor touches the queued status TRB,
     * CLEARSTALL on ep0 between the ENDTRANSFERs
     * re-enters vh_start against the completed drain TRB
     * (HWO clear) and drains nothing, so data behind the
     * excess NAKs with ep0 cleared while IN still STALLs
     * on ep1, re-stalling ep0 then keeps both tokens
     * STALLing without dropping it, ending ep0 while
     * re-stalled then drops the excess, and
     * UPDATE while stalled (the bulk-ring resume;
     * mainline ep0 STARTs every stage, stage179) neither
     * drains nor resurrects anything after either step.
     * Distinct TRB addresses are defensive: mainline
     * reuses one ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, both endpoints stalled again, SETUP
         * TRB on ep0 and status TRB on ep1 queued, then
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again and CLEARSTALL on ep1:
         * excess kept, status TRB unserved, data OUT NAKs
         * behind the excess with ep0 cleared again, data
         * IN NAKs against the status TRB, SETUP lands
         * directly retiring the status TRB first. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first re-enters vh_start against
         * the active SETUP TRB: excess drains only into
         * CONTROL_DATA, so no drain and no event, and ep1
         * is still stalled with its status TRB unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 after its CLEARSTALL: excess
         * still re-held, nothing drained or dropped. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ep1 holds no pend, so no drain,
         * no event, status TRB still queued unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess, ep0 cleared */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* data poll vs status */
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* status retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Same re-held excess and queued SETUP/status TRBs,
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again and CLEARSTALL on ep1,
         * but the host sends the status token before the
         * SETUP: it serves the status TRB normally (no
         * SETUP_PENDING) and drops the re-held excess at
         * status, so data NAKs against the active SETUP
         * TRB with ep0 cleared again, a DATA TRB STARTed
         * as probe drains nothing, and the SETUP then
         * lands with no retire event ahead of its own
         * completion. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0: excess still re-held. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: nothing served on its own. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0); /* status token serves */
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event(); /* status complete ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK vs active SETUP TRB */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA probe */
        vh_start(trb, 0);
        /* Excess dropped at status: nothing drains. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest stalled again with a
         * status TRB queued on ep1, then ENDTRANSFERed via
         * ep1, CLEARSTALL on ep0, SETSTALL on ep0 again,
         * then ENDTRANSFERed via ep0: UPDATE ep0/ep1 while
         * stalled neither drains nor drops it after ep1,
         * CLEARSTALL on ep0 re-enters vh_start against the
         * completed drain TRB and drains nothing (OUT NAKs
         * behind the excess with ep0 cleared, IN still
         * STALLs on ep1), UPDATE again resurrects nothing,
         * re-stalling ep0 keeps both tokens STALLing
         * without dropping it, ENDTRANSFER on ep0 while
         * re-stalled drops the excess and UPDATE neither
         * drains nor resurrects it, the queued
         * status TRB stays HWO untouched for the guest's
         * reclaim through both ENDTRANSFERs, all UPDATEs
         * and both CLEARSTALLs, and fresh data then holds
         * alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * the re-held ep0 excess is not dropped, the
         * completed drain TRB is not revived and the queued
         * status TRB stays HWO for the guest's reclaim. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 8) & 0xffffff, ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), so the excess drains nowhere
         * and is not dropped; ep1 stays stalled with its
         * ended status TRB unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 CLEARSTALL, ep1 stalled:
         * neither drains the excess nor revives status. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 between the ENDTRANSFERs: excess
         * neither drained nor dropped, both tokens STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0 while re-stalled: re-held excess
         * dropped with its ended transfer, completed drain
         * TRB and queued ep1 status TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled after ep0 ENDTRANSFER */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0: ended transfer, excess already
         * dropped, no drain and no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still nothing */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ended status TRB at trb+16
         * still HWO untouched, nothing served. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
    }
    /* Re-held excess remainder after a CLEARSTALL partial
     * drain against a SETUP landing directly with a status
     * TRB queued on ep1 and CLEARSTALL on ep0, SETSTALL
     * on ep0 again, CLEARSTALL on ep0 again, SETSTALL
     * on ep0 a third time, then CLEARSTALL on ep1
     * before the SETUP, and
     * UPDATETRANSFER on ep0/ep1 while stalled against a
     * re-held excess remainder ENDTRANSFERed via ep1
     * then ep0 with a status TRB queued on ep1 and
     * CLEARSTALL on ep0, SETSTALL on ep0 again, then
     * CLEARSTALL on ep0 again, between the ENDTRANSFERs
     * after a CLEARSTALL partial drain.  CLEARSTALL and
     * SETSTALL are per physical endpoint: clearing ep0
     * re-enters vh_start against the active CONTROL_SETUP
     * TRB, where the excess (pend_setup=5) drains only
     * into CONTROL_DATA, so it stays re-held, re-stalling,
     * re-clearing and re-stalling ep0 a third time
     * neither drains nor drops it (data behind it
     * STALLs on the re-stalled ep0), and
     * clearing ep1 serves nothing (ep1 holds no pend) --
     * a data IN poll NAKs against the queued status TRB,
     * and only the status token (dropping the excess at
     * status) or a superseding SETUP (retiring the
     * status TRB SETUP_PENDING) resolves it.  ENDTRANSFER is
     * likewise per physical endpoint and leaves TRBs
     * exactly as they stand for the guest's reclaim walk,
     * so ending ep1 first neither drops the re-held ep0
     * excess nor touches the queued status TRB,
     * CLEARSTALL on ep0 between the ENDTRANSFERs
     * re-enters vh_start against the completed drain TRB
     * (HWO clear) and drains nothing, so data behind the
     * excess NAKs with ep0 cleared while IN still STALLs
     * on ep1, re-stalling ep0 then keeps both tokens
     * STALLing without dropping it, clearing ep0 again
     * re-enters vh_start against the completed drain
     * TRB and still drains nothing (OUT NAKs behind
     * the excess, IN STALLs), ending ep0 while cleared
     * again then drops the excess, and
     * UPDATE while stalled (the bulk-ring resume;
     * mainline ep0 STARTs every stage, stage179) neither
     * drains nor resurrects anything after either step.
     * Distinct TRB addresses are defensive: mainline
     * reuses one ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, both endpoints stalled again, SETUP
         * TRB on ep0 and status TRB on ep1 queued, then
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time and CLEARSTALL on ep1: excess kept, status
         * TRB unserved, data OUT STALLs behind the excess
         * on the re-stalled ep0, data
         * IN NAKs against the status TRB, SETUP lands
         * directly retiring the status TRB first. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first re-enters vh_start against
         * the active SETUP TRB: excess drains only into
         * CONTROL_DATA, so no drain and no event, and ep1
         * is still stalled with its status TRB unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 after its CLEARSTALL: excess
         * still re-held, nothing drained or dropped. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ep1 holds no pend, so no drain,
         * no event, status TRB still queued unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled thrice */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* data poll vs status */
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* status retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Same re-held excess and queued SETUP/status TRBs,
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time and CLEARSTALL on ep1, but the host sends the status token before the
         * SETUP: it serves the status TRB normally (no
         * SETUP_PENDING) and drops the re-held excess at
         * status, so data STALLs on the re-stalled ep0
         * against the active SETUP TRB, a DATA TRB STARTed
         * as probe drains nothing, and the SETUP then
         * lands with no retire event ahead of its own
         * completion. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0: excess still re-held. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: nothing served on its own. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0); /* status token serves */
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event(); /* status complete ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 still re-stalled */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA probe */
        vh_start(trb, 0);
        /* Excess dropped at status: nothing drains. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest stalled again with a
         * status TRB queued on ep1, then ENDTRANSFERed via
         * ep1, CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, then ENDTRANSFERed
         * via ep0: UPDATE ep0/ep1 while
         * stalled neither drains nor drops it after ep1,
         * CLEARSTALL on ep0 re-enters vh_start against the
         * completed drain TRB and drains nothing (OUT NAKs
         * behind the excess with ep0 cleared, IN still
         * STALLs on ep1), UPDATE again resurrects nothing,
         * re-stalling ep0 keeps both tokens STALLing
         * without dropping it, clearing ep0 again still
         * drains nothing (OUT NAKs behind the excess, IN
         * STALLs) and UPDATE resurrects nothing,
         * ENDTRANSFER on ep0 while cleared again drops
         * the excess and UPDATE neither
         * drains nor resurrects it, the queued
         * status TRB stays HWO untouched for the guest's
         * reclaim through both ENDTRANSFERs, all UPDATEs
         * and both CLEARSTALLs, and fresh data then holds
         * alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * the re-held ep0 excess is not dropped, the
         * completed drain TRB is not revived and the queued
         * status TRB stays HWO for the guest's reclaim. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 8) & 0xffffff, ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), so the excess drains nowhere
         * and is not dropped; ep1 stays stalled with its
         * ended status TRB unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 CLEARSTALL, ep1 stalled:
         * neither drains the excess nor revives status. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 between the ENDTRANSFERs: excess
         * neither drained nor dropped, both tokens STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0 while cleared again: re-held excess
         * dropped with its ended transfer, completed drain
         * TRB and queued ep1 status TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled after ep0 ENDTRANSFER */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0: ended transfer, excess already
         * dropped, no drain and no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still nothing */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ended status TRB at trb+16
         * still HWO untouched, nothing served. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
    }
    /* Re-held excess remainder after a CLEARSTALL partial
     * drain against a SETUP landing directly with a status
     * TRB queued on ep1 and CLEARSTALL on ep0, SETSTALL
     * on ep0 again, CLEARSTALL on ep0 again, SETSTALL
     * on ep0 a third time, CLEARSTALL on ep0 again,
     * then CLEARSTALL on ep1 before the SETUP, and
     * UPDATETRANSFER on ep0/ep1 while stalled against a
     * re-held excess remainder ENDTRANSFERed via ep1
     * then ep0 with a status TRB queued on ep1 and
     * CLEARSTALL on ep0, SETSTALL on ep0 again, then
     * CLEARSTALL on ep0 again, between the ENDTRANSFERs
     * after a CLEARSTALL partial drain.  CLEARSTALL and
     * SETSTALL are per physical endpoint: clearing ep0
     * re-enters vh_start against the active CONTROL_SETUP
     * TRB, where the excess (pend_setup=5) drains only
     * into CONTROL_DATA, so it stays re-held, re-stalling,
     * re-clearing, re-stalling ep0 a third time and
     * re-clearing ep0 again neither drains nor drops it
     * (data behind it NAKs with ep0 cleared again), and
     * clearing ep1 serves nothing (ep1 holds no pend) --
     * a data IN poll NAKs against the queued status TRB,
     * and only the status token (dropping the excess at
     * status) or a superseding SETUP (retiring the
     * status TRB SETUP_PENDING) resolves it.  ENDTRANSFER is
     * likewise per physical endpoint and leaves TRBs
     * exactly as they stand for the guest's reclaim walk,
     * so ending ep1 first neither drops the re-held ep0
     * excess nor touches the queued status TRB,
     * CLEARSTALL on ep0 between the ENDTRANSFERs
     * re-enters vh_start against the completed drain TRB
     * (HWO clear) and drains nothing, so data behind the
     * excess NAKs with ep0 cleared while IN still STALLs
     * on ep1, re-stalling ep0 then keeps both tokens
     * STALLing without dropping it, clearing ep0 again
     * re-enters vh_start against the completed drain
     * TRB and still drains nothing (OUT NAKs behind
     * the excess, IN STALLs), re-stalling ep0 again
     * keeps both tokens STALLing without dropping it,
     * ending ep0 while re-stalled again then drops
     * the excess, and
     * UPDATE while stalled (the bulk-ring resume;
     * mainline ep0 STARTs every stage, stage179) neither
     * drains nor resurrects anything after either step.
     * Distinct TRB addresses are defensive: mainline
     * reuses one ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, both endpoints stalled again, SETUP
         * TRB on ep0 and status TRB on ep1 queued, then
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time, CLEARSTALL on ep0 again and CLEARSTALL
         * on ep1: excess kept, status
         * TRB unserved, data OUT NAKs behind the excess
         * with ep0 cleared again, data
         * IN NAKs against the status TRB, SETUP lands
         * directly retiring the status TRB first. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first re-enters vh_start against
         * the active SETUP TRB: excess drains only into
         * CONTROL_DATA, so no drain and no event, and ep1
         * is still stalled with its status TRB unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 after its CLEARSTALL: excess
         * still re-held, nothing drained or dropped. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ep1 holds no pend, so no drain,
         * no event, status TRB still queued unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess, ep0 cleared */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* data poll vs status */
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* status retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Same re-held excess and queued SETUP/status TRBs,
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time, CLEARSTALL on ep0 again and CLEARSTALL
         * on ep1, but the host sends the status token
         * before the SETUP: it serves the status TRB
         * normally (no SETUP_PENDING) and drops the
         * re-held excess at status, so data NAKs against
         * the active SETUP TRB with ep0 cleared again,
         * a DATA TRB STARTed
         * as probe drains nothing, and the SETUP then
         * lands with no retire event ahead of its own
         * completion. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0: excess still re-held. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: nothing served on its own. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0); /* status token serves */
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event(); /* status complete ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK vs active SETUP TRB */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA probe */
        vh_start(trb, 0);
        /* Excess dropped at status: nothing drains. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest stalled again with a
         * status TRB queued on ep1, then ENDTRANSFERed via
         * ep1, CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * then ENDTRANSFERed via ep0: UPDATE ep0/ep1 while
         * stalled neither drains nor drops it after ep1,
         * CLEARSTALL on ep0 re-enters vh_start against the
         * completed drain TRB and drains nothing (OUT NAKs
         * behind the excess with ep0 cleared, IN still
         * STALLs on ep1), UPDATE again resurrects nothing,
         * re-stalling ep0 keeps both tokens STALLing
         * without dropping it, clearing ep0 again still
         * drains nothing (OUT NAKs behind the excess, IN
         * STALLs) and UPDATE resurrects nothing,
         * ENDTRANSFER on ep0 while cleared again drops
         * the excess and UPDATE neither
         * drains nor resurrects it, the queued
         * status TRB stays HWO untouched for the guest's
         * reclaim through both ENDTRANSFERs, all UPDATEs
         * and both CLEARSTALLs, and fresh data then holds
         * alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * the re-held ep0 excess is not dropped, the
         * completed drain TRB is not revived and the queued
         * status TRB stays HWO for the guest's reclaim. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 8) & 0xffffff, ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), so the excess drains nowhere
         * and is not dropped; ep1 stays stalled with its
         * ended status TRB unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 CLEARSTALL, ep1 stalled:
         * neither drains the excess nor revives status. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 between the ENDTRANSFERs: excess
         * neither drained nor dropped, both tokens STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0 while re-stalled again: re-held excess
         * dropped with its ended transfer, completed drain
         * TRB and queued ep1 status TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled after ep0 ENDTRANSFER */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0: ended transfer, excess already
         * dropped, no drain and no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still nothing */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ended status TRB at trb+16
         * still HWO untouched, nothing served. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
    }
    /* Re-held excess remainder after a CLEARSTALL partial
     * drain against a SETUP landing directly with a status
     * TRB queued on ep1 and CLEARSTALL on ep0, SETSTALL
     * on ep0 again, CLEARSTALL on ep0 again, SETSTALL
     * on ep0 a third time, CLEARSTALL on ep0 again,
     * SETSTALL on ep0 a fourth time, then CLEARSTALL
     * on ep1 before the SETUP, and
     * UPDATETRANSFER on ep0/ep1 while stalled against a
     * re-held excess remainder ENDTRANSFERed via ep1
     * then ep0 with a status TRB queued on ep1 and
     * CLEARSTALL on ep0, SETSTALL on ep0 again,
     * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
     * then CLEARSTALL on ep0 again, between the
     * ENDTRANSFERs
     * after a CLEARSTALL partial drain.  CLEARSTALL and
     * SETSTALL are per physical endpoint: clearing ep0
     * re-enters vh_start against the active CONTROL_SETUP
     * TRB, where the excess (pend_setup=5) drains only
     * into CONTROL_DATA, so it stays re-held, re-stalling,
     * re-clearing, re-stalling ep0 a third time,
     * re-clearing ep0 again and re-stalling ep0 a
     * fourth time neither drains nor drops it
     * (data behind it STALLs on the re-stalled ep0), and
     * clearing ep1 serves nothing (ep1 holds no pend) --
     * a data IN poll NAKs against the queued status TRB,
     * and only the status token (dropping the excess at
     * status) or a superseding SETUP (retiring the
     * status TRB SETUP_PENDING) resolves it.  ENDTRANSFER is
     * likewise per physical endpoint and leaves TRBs
     * exactly as they stand for the guest's reclaim walk,
     * so ending ep1 first neither drops the re-held ep0
     * excess nor touches the queued status TRB,
     * CLEARSTALL on ep0 between the ENDTRANSFERs
     * re-enters vh_start against the completed drain TRB
     * (HWO clear) and drains nothing, so data behind the
     * excess NAKs with ep0 cleared while IN still STALLs
     * on ep1, re-stalling ep0 then keeps both tokens
     * STALLing without dropping it, clearing ep0 again
     * re-enters vh_start against the completed drain
     * TRB and still drains nothing (OUT NAKs behind
     * the excess, IN STALLs), re-stalling ep0 again
     * keeps both tokens STALLing without dropping it,
     * clearing ep0 again still drains nothing (OUT
     * NAKs behind the excess, IN STALLs), ending ep0
     * while cleared again then drops
     * the excess, and
     * UPDATE while stalled (the bulk-ring resume;
     * mainline ep0 STARTs every stage, stage179) neither
     * drains nor resurrects anything after either step.
     * Distinct TRB addresses are defensive: mainline
     * reuses one ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, both endpoints stalled again, SETUP
         * TRB on ep0 and status TRB on ep1 queued, then
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time, CLEARSTALL on ep0 again, SETSTALL on
         * ep0 a fourth time and CLEARSTALL
         * on ep1: excess kept, status
         * TRB unserved, data OUT STALLs behind the excess
         * on the thrice-re-stalled ep0, data
         * IN NAKs against the status TRB, SETUP lands
         * directly retiring the status TRB first. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first re-enters vh_start against
         * the active SETUP TRB: excess drains only into
         * CONTROL_DATA, so no drain and no event, and ep1
         * is still stalled with its status TRB unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 after its CLEARSTALL: excess
         * still re-held, nothing drained or dropped. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fourth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ep1 holds no pend, so no drain,
         * no event, status TRB still queued unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL behind excess, ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* data poll vs status */
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* status retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Same re-held excess and queued SETUP/status TRBs,
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time, CLEARSTALL on ep0 again, SETSTALL on
         * ep0 a fourth time and CLEARSTALL
         * on ep1, but the host sends the status token
         * before the SETUP: it serves the status TRB
         * normally (no SETUP_PENDING) and drops the
         * re-held excess at status, so data STALLs on
         * the re-stalled ep0 against the active SETUP TRB,
         * a DATA TRB STARTed
         * as probe drains nothing, and the SETUP then
         * lands with no retire event ahead of its own
         * completion. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0: excess still re-held. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fourth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: nothing served on its own. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0); /* status token serves */
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event(); /* status complete ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL on re-stalled ep0 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA probe */
        vh_start(trb, 0);
        /* Excess dropped at status: nothing drains. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest stalled again with a
         * status TRB queued on ep1, then ENDTRANSFERed via
         * ep1, CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, then ENDTRANSFERed
         * via ep0: UPDATE ep0/ep1 while
         * stalled neither drains nor drops it after ep1,
         * CLEARSTALL on ep0 re-enters vh_start against the
         * completed drain TRB and drains nothing (OUT NAKs
         * behind the excess with ep0 cleared, IN still
         * STALLs on ep1), UPDATE again resurrects nothing,
         * re-stalling ep0 keeps both tokens STALLing
         * without dropping it, clearing ep0 again still
         * drains nothing (OUT NAKs behind the excess, IN
         * STALLs) and UPDATE resurrects nothing,
         * re-stalling ep0 again keeps both tokens
         * STALLing, clearing ep0 again still drains
         * nothing (OUT NAKs, IN STALLs) and UPDATE
         * resurrects nothing,
         * ENDTRANSFER on ep0 while cleared again drops
         * the excess and UPDATE neither
         * drains nor resurrects it, the queued
         * status TRB stays HWO untouched for the guest's
         * reclaim through both ENDTRANSFERs, all UPDATEs
         * and both CLEARSTALLs, and fresh data then holds
         * alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * the re-held ep0 excess is not dropped, the
         * completed drain TRB is not revived and the queued
         * status TRB stays HWO for the guest's reclaim. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 8) & 0xffffff, ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), so the excess drains nowhere
         * and is not dropped; ep1 stays stalled with its
         * ended status TRB unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 CLEARSTALL, ep1 stalled:
         * neither drains the excess nor revives status. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 between the ENDTRANSFERs: excess
         * neither drained nor dropped, both tokens STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0 while cleared again: re-held excess
         * dropped with its ended transfer, completed drain
         * TRB and queued ep1 status TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, ep1 stalled after ep0 ENDTRANSFER */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0: ended transfer, excess already
         * dropped, no drain and no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still nothing */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ended status TRB at trb+16
         * still HWO untouched, nothing served. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
    }
    /* Re-held excess remainder after a CLEARSTALL partial
     * drain against a SETUP landing directly with a status
     * TRB queued on ep1 and CLEARSTALL on ep0, SETSTALL
     * on ep0 again, CLEARSTALL on ep0 again, SETSTALL
     * on ep0 a third time, CLEARSTALL on ep0 again,
     * SETSTALL on ep0 a fourth time, CLEARSTALL
     * on ep0 again, then CLEARSTALL
     * on ep1 before the SETUP, and
     * UPDATETRANSFER on ep0/ep1 while stalled against a
     * re-held excess remainder ENDTRANSFERed via ep1
     * then ep0 with a status TRB queued on ep1 and
     * CLEARSTALL on ep0, SETSTALL on ep0 again,
     * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
     * CLEARSTALL on ep0 again, then SETSTALL on ep0
     * again, between the ENDTRANSFERs
     * after a CLEARSTALL partial drain.  CLEARSTALL and
     * SETSTALL are per physical endpoint: clearing ep0
     * re-enters vh_start against the active CONTROL_SETUP
     * TRB, where the excess (pend_setup=5) drains only
     * into CONTROL_DATA, so it stays re-held, re-stalling,
     * re-clearing, re-stalling ep0 a third time,
     * re-clearing ep0 again, re-stalling ep0 a
     * fourth time and re-clearing ep0 again neither
     * drains nor drops it (data behind it NAKs with
     * ep0 cleared), and
     * clearing ep1 serves nothing (ep1 holds no pend) --
     * a data IN poll NAKs against the queued status TRB,
     * and only the status token (dropping the excess at
     * status) or a superseding SETUP (retiring the
     * status TRB SETUP_PENDING) resolves it.  ENDTRANSFER is
     * likewise per physical endpoint and leaves TRBs
     * exactly as they stand for the guest's reclaim walk,
     * so ending ep1 first neither drops the re-held ep0
     * excess nor touches the queued status TRB,
     * CLEARSTALL on ep0 between the ENDTRANSFERs
     * re-enters vh_start against the completed drain TRB
     * (HWO clear) and drains nothing, so data behind the
     * excess NAKs with ep0 cleared while IN still STALLs
     * on ep1, re-stalling ep0 then keeps both tokens
     * STALLing without dropping it, clearing ep0 again
     * re-enters vh_start against the completed drain
     * TRB and still drains nothing (OUT NAKs behind
     * the excess, IN STALLs), re-stalling ep0 again
     * keeps both tokens STALLing without dropping it,
     * clearing ep0 again still drains nothing (OUT
     * NAKs behind the excess, IN STALLs), re-stalling ep0
     * again then ending ep0 while re-stalled again
     * drops the excess, and
     * UPDATE while stalled (the bulk-ring resume;
     * mainline ep0 STARTs every stage, stage179) neither
     * drains nor resurrects anything after either step.
     * Distinct TRB addresses are defensive: mainline
     * reuses one ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, both endpoints stalled again, SETUP
         * TRB on ep0 and status TRB on ep1 queued, then
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time, CLEARSTALL on ep0 again, SETSTALL on
         * ep0 a fourth time, CLEARSTALL on ep0 again
         * and CLEARSTALL on ep1: excess kept, status
         * TRB unserved, data OUT NAKs behind the excess
         * with ep0 cleared again, data
         * IN NAKs against the status TRB, SETUP lands
         * directly retiring the status TRB first. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first re-enters vh_start against
         * the active SETUP TRB: excess drains only into
         * CONTROL_DATA, so no drain and no event, and ep1
         * is still stalled with its status TRB unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 after its CLEARSTALL: excess
         * still re-held, nothing drained or dropped. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fourth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ep1 holds no pend, so no drain,
         * no event, status TRB still queued unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess, ep0 cleared */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* data poll vs status */
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* status retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Same re-held excess and queued SETUP/status TRBs,
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time, CLEARSTALL on ep0 again, SETSTALL on
         * ep0 a fourth time, CLEARSTALL on ep0 again
         * and CLEARSTALL on ep1, but the host sends the status token
         * before the SETUP: it serves the status TRB
         * normally (no SETUP_PENDING) and drops the
         * re-held excess at status, so data NAKs on
         * the cleared ep0 against the active SETUP TRB,
         * a DATA TRB STARTed
         * as probe drains nothing, and the SETUP then
         * lands with no retire event ahead of its own
         * completion. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0: excess still re-held. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fourth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: nothing served on its own. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0); /* status token serves */
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event(); /* status complete ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK vs SETUP TRB, ep0 cleared */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA probe */
        vh_start(trb, 0);
        /* Excess dropped at status: nothing drains. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest stalled again with a
         * status TRB queued on ep1, then ENDTRANSFERed via
         * ep1, CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * then ENDTRANSFERed
         * via ep0: UPDATE ep0/ep1 while
         * stalled neither drains nor drops it after ep1,
         * CLEARSTALL on ep0 re-enters vh_start against the
         * completed drain TRB and drains nothing (OUT NAKs
         * behind the excess with ep0 cleared, IN still
         * STALLs on ep1), UPDATE again resurrects nothing,
         * re-stalling ep0 keeps both tokens STALLing
         * without dropping it, clearing ep0 again still
         * drains nothing (OUT NAKs behind the excess, IN
         * STALLs) and UPDATE resurrects nothing,
         * re-stalling ep0 again keeps both tokens
         * STALLing, clearing ep0 again still drains
         * nothing (OUT NAKs, IN STALLs) and UPDATE
         * resurrects nothing, re-stalling ep0 again
         * keeps both tokens STALLing and UPDATE still
         * resurrects nothing,
         * ENDTRANSFER on ep0 while re-stalled again drops
         * the excess and UPDATE neither
         * drains nor resurrects it, the queued
         * status TRB stays HWO untouched for the guest's
         * reclaim through both ENDTRANSFERs, all UPDATEs
         * and all CLEARSTALLs, and fresh data then holds
         * alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * the re-held ep0 excess is not dropped, the
         * completed drain TRB is not revived and the queued
         * status TRB stays HWO for the guest's reclaim. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 8) & 0xffffff, ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), so the excess drains nowhere
         * and is not dropped; ep1 stays stalled with its
         * ended status TRB unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 CLEARSTALL, ep1 stalled:
         * neither drains the excess nor revives status. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 between the ENDTRANSFERs: excess
         * neither drained nor dropped, both tokens STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0 while re-stalled again: re-held excess
         * dropped with its ended transfer, completed drain
         * TRB and queued ep1 status TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, ep1 stalled after ep0 ENDTRANSFER */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0: ended transfer, excess already
         * dropped, no drain and no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still nothing */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ended status TRB at trb+16
         * still HWO untouched, nothing served. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
    }
    /* Re-held excess remainder after a CLEARSTALL partial
     * drain against a SETUP landing directly with a status
     * TRB queued on ep1 and CLEARSTALL on ep0, SETSTALL
     * on ep0 again, CLEARSTALL on ep0 again, SETSTALL
     * on ep0 a third time, CLEARSTALL on ep0 again,
     * SETSTALL on ep0 a fourth time, CLEARSTALL
     * on ep0 again, SETSTALL on ep0 a fifth time,
     * then CLEARSTALL on ep1 before the SETUP, and
     * UPDATETRANSFER on ep0/ep1 while stalled against a
     * re-held excess remainder ENDTRANSFERed via ep1
     * then ep0 with a status TRB queued on ep1 and
     * CLEARSTALL on ep0, SETSTALL on ep0 again,
     * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
     * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
     * then CLEARSTALL on ep0 again, between the
     * ENDTRANSFERs
     * after a CLEARSTALL partial drain.  CLEARSTALL and
     * SETSTALL are per physical endpoint: clearing ep0
     * re-enters vh_start against the active CONTROL_SETUP
     * TRB, where the excess (pend_setup=5) drains only
     * into CONTROL_DATA, so it stays re-held, re-stalling,
     * re-clearing, re-stalling ep0 a third time,
     * re-clearing ep0 again, re-stalling ep0 a
     * fourth time, re-clearing ep0 again and
     * re-stalling ep0 a fifth time neither drains
     * nor drops it (data behind it STALLs with ep0
     * re-stalled), and
     * clearing ep1 serves nothing (ep1 holds no pend) --
     * a data IN poll NAKs against the queued status TRB,
     * and only the status token (dropping the excess at
     * status) or a superseding SETUP (retiring the
     * status TRB SETUP_PENDING) resolves it.  ENDTRANSFER is
     * likewise per physical endpoint and leaves TRBs
     * exactly as they stand for the guest's reclaim walk,
     * so ending ep1 first neither drops the re-held ep0
     * excess nor touches the queued status TRB,
     * CLEARSTALL on ep0 between the ENDTRANSFERs
     * re-enters vh_start against the completed drain TRB
     * (HWO clear) and drains nothing, so data behind the
     * excess NAKs with ep0 cleared while IN still STALLs
     * on ep1, re-stalling ep0 then keeps both tokens
     * STALLing without dropping it, clearing ep0 again
     * re-enters vh_start against the completed drain
     * TRB and still drains nothing (OUT NAKs behind
     * the excess, IN STALLs), re-stalling ep0 again
     * keeps both tokens STALLing without dropping it,
     * clearing ep0 again still drains nothing (OUT
     * NAKs behind the excess, IN STALLs), re-stalling ep0
     * again keeps both tokens STALLing, clearing ep0
     * again still drains nothing (OUT NAKs, IN STALLs),
     * then ending ep0 while cleared again drops the
     * excess, and
     * UPDATE while stalled (the bulk-ring resume;
     * mainline ep0 STARTs every stage, stage179) neither
     * drains nor resurrects anything after either step.
     * Distinct TRB addresses are defensive: mainline
     * reuses one ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, both endpoints stalled again, SETUP
         * TRB on ep0 and status TRB on ep1 queued, then
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time, CLEARSTALL on ep0 again, SETSTALL on
         * ep0 a fourth time, CLEARSTALL on ep0 again,
         * SETSTALL on ep0 a fifth time and CLEARSTALL
         * on ep1: excess kept, status TRB unserved,
         * data OUT STALLs behind the excess with ep0
         * re-stalled a fifth time, data
         * IN NAKs against the status TRB, SETUP lands
         * directly retiring the status TRB first. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first re-enters vh_start against
         * the active SETUP TRB: excess drains only into
         * CONTROL_DATA, so no drain and no event, and ep1
         * is still stalled with its status TRB unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 after its CLEARSTALL: excess
         * still re-held, nothing drained or dropped. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fourth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fifth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ep1 holds no pend, so no drain,
         * no event, status TRB still queued unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL behind excess, ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* data poll vs status */
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* status retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Same re-held excess and queued SETUP/status TRBs,
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time, CLEARSTALL on ep0 again, SETSTALL on
         * ep0 a fourth time, CLEARSTALL on ep0 again,
         * SETSTALL on ep0 a fifth time and CLEARSTALL
         * on ep1, but the host sends the status token
         * before the SETUP: it serves the status TRB
         * normally (no SETUP_PENDING) and drops the
         * re-held excess at status, so data STALLs on
         * the re-stalled ep0 against the active SETUP TRB,
         * a DATA TRB STARTed
         * as probe drains nothing, and the SETUP then
         * lands with no retire event ahead of its own
         * completion. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0: excess still re-held. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fourth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fifth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: nothing served on its own. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0); /* status token serves */
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event(); /* status complete ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL vs SETUP TRB, ep0 re-stalled */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA probe */
        vh_start(trb, 0);
        /* Excess dropped at status: nothing drains. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest stalled again with a
         * status TRB queued on ep1, then ENDTRANSFERed via
         * ep1, CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, then ENDTRANSFERed
         * via ep0: UPDATE ep0/ep1 while
         * stalled neither drains nor drops it after ep1,
         * CLEARSTALL on ep0 re-enters vh_start against the
         * completed drain TRB and drains nothing (OUT NAKs
         * behind the excess with ep0 cleared, IN still
         * STALLs on ep1), UPDATE again resurrects nothing,
         * re-stalling ep0 keeps both tokens STALLing
         * without dropping it, clearing ep0 again still
         * drains nothing (OUT NAKs behind the excess, IN
         * STALLs) and UPDATE resurrects nothing,
         * re-stalling ep0 again keeps both tokens
         * STALLing, clearing ep0 again still drains
         * nothing (OUT NAKs, IN STALLs) and UPDATE
         * resurrects nothing, re-stalling ep0 again
         * keeps both tokens STALLing and UPDATE still
         * resurrects nothing, clearing ep0 again still
         * drains nothing (OUT NAKs behind the excess, IN
         * STALLs) and UPDATE resurrects nothing,
         * ENDTRANSFER on ep0 while cleared again drops
         * the excess and UPDATE neither
         * drains nor resurrects it, the queued
         * status TRB stays HWO untouched for the guest's
         * reclaim through both ENDTRANSFERs, all UPDATEs
         * and all CLEARSTALLs, and fresh data then holds
         * alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * the re-held ep0 excess is not dropped, the
         * completed drain TRB is not revived and the queued
         * status TRB stays HWO for the guest's reclaim. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 8) & 0xffffff, ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), so the excess drains nowhere
         * and is not dropped; ep1 stays stalled with its
         * ended status TRB unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 CLEARSTALL, ep1 stalled:
         * neither drains the excess nor revives status. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 between the ENDTRANSFERs: excess
         * neither drained nor dropped, both tokens STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0 while cleared again: re-held excess
         * dropped with its ended transfer, completed drain
         * TRB and queued ep1 status TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, ep1 stalled after ep0 ENDTRANSFER */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0: ended transfer, excess already
         * dropped, no drain and no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still nothing */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ended status TRB at trb+16
         * still HWO untouched, nothing served. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
    }
    /* Re-held excess remainder after a CLEARSTALL partial
     * drain against a SETUP landing directly with a status
     * TRB queued on ep1 and CLEARSTALL on ep0, SETSTALL
     * on ep0 again, CLEARSTALL on ep0 again, SETSTALL
     * on ep0 a third time, CLEARSTALL on ep0 again,
     * SETSTALL on ep0 a fourth time, CLEARSTALL
     * on ep0 again, SETSTALL on ep0 a fifth time,
     * CLEARSTALL on ep0 again, then CLEARSTALL on ep1
     * before the SETUP, and
     * UPDATETRANSFER on ep0/ep1 while stalled against a
     * re-held excess remainder ENDTRANSFERed via ep1
     * then ep0 with a status TRB queued on ep1 and
     * CLEARSTALL on ep0, SETSTALL on ep0 again,
     * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
     * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
     * CLEARSTALL on ep0 again, then SETSTALL on ep0
     * again, between the ENDTRANSFERs after a
     * CLEARSTALL partial drain.  CLEARSTALL and
     * SETSTALL are per physical endpoint: clearing ep0
     * re-enters vh_start against the active CONTROL_SETUP
     * TRB, where the excess (pend_setup=5) drains only
     * into CONTROL_DATA, so it stays re-held, re-stalling,
     * re-clearing, re-stalling ep0 a third time,
     * re-clearing ep0 again, re-stalling ep0 a
     * fourth time, re-clearing ep0 again,
     * re-stalling ep0 a fifth time and re-clearing ep0
     * again neither drains nor drops it (data behind
     * it NAKs with ep0 cleared again), and
     * clearing ep1 serves nothing (ep1 holds no pend) --
     * a data IN poll NAKs against the queued status TRB,
     * and only the status token (dropping the excess at
     * status) or a superseding SETUP (retiring the
     * status TRB SETUP_PENDING) resolves it.  ENDTRANSFER is
     * likewise per physical endpoint and leaves TRBs
     * exactly as they stand for the guest's reclaim walk,
     * so ending ep1 first neither drops the re-held ep0
     * excess nor touches the queued status TRB,
     * CLEARSTALL on ep0 between the ENDTRANSFERs
     * re-enters vh_start against the completed drain TRB
     * (HWO clear) and drains nothing, so data behind the
     * excess NAKs with ep0 cleared while IN still STALLs
     * on ep1, re-stalling ep0 then keeps both tokens
     * STALLing without dropping it, clearing ep0 again
     * re-enters vh_start against the completed drain
     * TRB and still drains nothing (OUT NAKs behind
     * the excess, IN STALLs), re-stalling ep0 again
     * keeps both tokens STALLing without dropping it,
     * clearing ep0 again still drains nothing (OUT
     * NAKs behind the excess, IN STALLs), re-stalling ep0
     * again keeps both tokens STALLing, clearing ep0
     * again still drains nothing (OUT NAKs, IN STALLs),
     * re-stalling ep0 again keeps both tokens STALLing,
     * then ending ep0 while re-stalled again drops the
     * excess, and
     * UPDATE while stalled (the bulk-ring resume;
     * mainline ep0 STARTs every stage, stage179) neither
     * drains nor resurrects anything after either step.
     * Distinct TRB addresses are defensive: mainline
     * reuses one ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, both endpoints stalled again, SETUP
         * TRB on ep0 and status TRB on ep1 queued, then
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time, CLEARSTALL on ep0 again, SETSTALL on
         * ep0 a fourth time, CLEARSTALL on ep0 again,
         * SETSTALL on ep0 a fifth time, CLEARSTALL on
         * ep0 again and CLEARSTALL on ep1: excess kept,
         * status TRB unserved, data OUT NAKs behind the
         * excess with ep0 cleared again, data
         * IN NAKs against the status TRB, SETUP lands
         * directly retiring the status TRB first. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first re-enters vh_start against
         * the active SETUP TRB: excess drains only into
         * CONTROL_DATA, so no drain and no event, and ep1
         * is still stalled with its status TRB unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 after its CLEARSTALL: excess
         * still re-held, nothing drained or dropped. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fourth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fifth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again after the fifth SETSTALL
         * re-enters vh_start against the active SETUP TRB:
         * excess still re-held, no event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ep1 holds no pend, so no drain,
         * no event, status TRB still queued unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess, ep0 cleared again */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* data poll vs status */
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* status retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Same re-held excess and queued SETUP/status TRBs,
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time, CLEARSTALL on ep0 again, SETSTALL on
         * ep0 a fourth time, CLEARSTALL on ep0 again,
         * SETSTALL on ep0 a fifth time, CLEARSTALL on
         * ep0 again and CLEARSTALL on ep1, but the host
         * sends the status token before the SETUP: it
         * serves the status TRB normally (no
         * SETUP_PENDING) and drops the re-held excess at
         * status, so data NAKs on the cleared ep0 against
         * the active SETUP TRB,
         * a DATA TRB STARTed
         * as probe drains nothing, and the SETUP then
         * lands with no retire event ahead of its own
         * completion. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0: excess still re-held. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fourth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fifth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again after the fifth SETSTALL:
         * active SETUP TRB, no drain, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: nothing served on its own. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0); /* status token serves */
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event(); /* status complete ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK vs SETUP TRB, ep0 cleared again */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA probe */
        vh_start(trb, 0);
        /* Excess dropped at status: nothing drains. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest stalled again with a
         * status TRB queued on ep1, then ENDTRANSFERed via
         * ep1, CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * then ENDTRANSFERed via ep0: UPDATE ep0/ep1 while
         * stalled neither drains nor drops it after ep1,
         * CLEARSTALL on ep0 re-enters vh_start against the
         * completed drain TRB and drains nothing (OUT NAKs
         * behind the excess with ep0 cleared, IN still
         * STALLs on ep1), UPDATE again resurrects nothing,
         * re-stalling ep0 keeps both tokens STALLing
         * without dropping it, clearing ep0 again still
         * drains nothing (OUT NAKs behind the excess, IN
         * STALLs) and UPDATE resurrects nothing,
         * re-stalling ep0 again keeps both tokens
         * STALLing, clearing ep0 again still drains
         * nothing (OUT NAKs, IN STALLs) and UPDATE
         * resurrects nothing, re-stalling ep0 again
         * keeps both tokens STALLing and UPDATE still
         * resurrects nothing, clearing ep0 again still
         * drains nothing (OUT NAKs behind the excess, IN
         * STALLs) and UPDATE resurrects nothing,
         * re-stalling ep0 again keeps both tokens
         * STALLing and UPDATE still resurrects nothing,
         * ENDTRANSFER on ep0 while re-stalled again drops
         * the excess and UPDATE neither
         * drains nor resurrects it, the queued
         * status TRB stays HWO untouched for the guest's
         * reclaim through both ENDTRANSFERs, all UPDATEs
         * and all CLEARSTALLs, and fresh data then holds
         * alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * the re-held ep0 excess is not dropped, the
         * completed drain TRB is not revived and the queued
         * status TRB stays HWO for the guest's reclaim. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 8) & 0xffffff, ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), so the excess drains nowhere
         * and is not dropped; ep1 stays stalled with its
         * ended status TRB unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 CLEARSTALL, ep1 stalled:
         * neither drains the excess nor revives status. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 between the ENDTRANSFERs: excess
         * neither drained nor dropped, both tokens STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0 while re-stalled again: re-held excess
         * dropped with its ended transfer, completed drain
         * TRB and queued ep1 status TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, ep1 stalled after ep0 ENDTRANSFER */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0: clears the re-stall on the ended
         * transfer, excess already dropped, no drain and
         * no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still nothing */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ended status TRB at trb+16
         * still HWO untouched, nothing served. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
    }
    /* Re-held excess remainder after a CLEARSTALL partial
     * drain against a SETUP landing directly with a status
     * TRB queued on ep1 and CLEARSTALL on ep0, SETSTALL
     * on ep0 again, CLEARSTALL on ep0 again, SETSTALL
     * on ep0 a third time, CLEARSTALL on ep0 again,
     * SETSTALL on ep0 a fourth time, CLEARSTALL
     * on ep0 again, SETSTALL on ep0 a fifth time,
     * CLEARSTALL on ep0 again, SETSTALL on ep0 a sixth
     * time, then CLEARSTALL on ep1 before the SETUP, and
     * UPDATETRANSFER on ep0/ep1 while stalled against a
     * re-held excess remainder ENDTRANSFERed via ep1
     * then ep0 with a status TRB queued on ep1 and
     * CLEARSTALL on ep0, SETSTALL on ep0 again,
     * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
     * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
     * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
     * then CLEARSTALL on ep0 again, between the
     * ENDTRANSFERs after a
     * CLEARSTALL partial drain.  CLEARSTALL and
     * SETSTALL are per physical endpoint: clearing ep0
     * re-enters vh_start against the active CONTROL_SETUP
     * TRB, where the excess (pend_setup=5) drains only
     * into CONTROL_DATA, so it stays re-held, re-stalling,
     * re-clearing, re-stalling ep0 a third time,
     * re-clearing ep0 again, re-stalling ep0 a
     * fourth time, re-clearing ep0 again,
     * re-stalling ep0 a fifth time, re-clearing ep0
     * again and re-stalling ep0 a sixth time neither
     * drains nor drops it (data behind it STALLs on
     * the six-times re-stalled ep0), and
     * clearing ep1 serves nothing (ep1 holds no pend) --
     * a data IN poll NAKs against the queued status TRB,
     * and only the status token (dropping the excess at
     * status) or a superseding SETUP (retiring the
     * status TRB SETUP_PENDING) resolves it.  ENDTRANSFER is
     * likewise per physical endpoint and leaves TRBs
     * exactly as they stand for the guest's reclaim walk,
     * so ending ep1 first neither drops the re-held ep0
     * excess nor touches the queued status TRB,
     * CLEARSTALL on ep0 between the ENDTRANSFERs
     * re-enters vh_start against the completed drain TRB
     * (HWO clear) and drains nothing, so data behind the
     * excess NAKs with ep0 cleared while IN still STALLs
     * on ep1, re-stalling ep0 then keeps both tokens
     * STALLing without dropping it, clearing ep0 again
     * re-enters vh_start against the completed drain
     * TRB and still drains nothing (OUT NAKs behind
     * the excess, IN STALLs), re-stalling ep0 again
     * keeps both tokens STALLing without dropping it,
     * clearing ep0 again still drains nothing (OUT
     * NAKs behind the excess, IN STALLs), re-stalling ep0
     * again keeps both tokens STALLing, clearing ep0
     * again still drains nothing (OUT NAKs, IN STALLs),
     * re-stalling ep0 again keeps both tokens STALLing,
     * clearing ep0 again still drains nothing (OUT
     * NAKs behind the excess, IN STALLs),
     * then ending ep0 while cleared again drops the
     * excess, and
     * UPDATE while stalled (the bulk-ring resume;
     * mainline ep0 STARTs every stage, stage179) neither
     * drains nor resurrects anything after either step.
     * Distinct TRB addresses are defensive: mainline
     * reuses one ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, both endpoints stalled again, SETUP
         * TRB on ep0 and status TRB on ep1 queued, then
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time, CLEARSTALL on ep0 again, SETSTALL on
         * ep0 a fourth time, CLEARSTALL on ep0 again,
         * SETSTALL on ep0 a fifth time, CLEARSTALL on
         * ep0 again, SETSTALL on ep0 a sixth time and
         * CLEARSTALL on ep1: excess kept,
         * status TRB unserved, data OUT STALLs behind the
         * excess on the six-times re-stalled ep0, data
         * IN NAKs against the status TRB, SETUP lands
         * directly retiring the status TRB first. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first re-enters vh_start against
         * the active SETUP TRB: excess drains only into
         * CONTROL_DATA, so no drain and no event, and ep1
         * is still stalled with its status TRB unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 after its CLEARSTALL: excess
         * still re-held, nothing drained or dropped. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fourth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fifth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again after the fifth SETSTALL
         * re-enters vh_start against the active SETUP TRB:
         * excess still re-held, no event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a sixth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ep1 holds no pend, so no drain,
         * no event, status TRB still queued unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL behind excess, ep0 six-times re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* data poll vs status */
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands, bypassing stall */
        ev = vh_expect_event(); /* status retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Same re-held excess and queued SETUP/status TRBs,
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time, CLEARSTALL on ep0 again, SETSTALL on
         * ep0 a fourth time, CLEARSTALL on ep0 again,
         * SETSTALL on ep0 a fifth time, CLEARSTALL on
         * ep0 again, SETSTALL on ep0 a sixth time and
         * CLEARSTALL on ep1, but the host
         * sends the status token before the SETUP: it
         * serves the status TRB normally (no
         * SETUP_PENDING) and drops the re-held excess at
         * status, so data STALLs on the six-times
         * re-stalled ep0 against the active SETUP TRB,
         * a DATA TRB STARTed
         * as probe drains nothing, and the SETUP then
         * lands with no retire event ahead of its own
         * completion. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0: excess still re-held. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fourth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fifth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again after the fifth SETSTALL:
         * active SETUP TRB, no drain, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a sixth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: nothing served on its own. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0); /* status token serves */
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event(); /* status complete ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL vs SETUP TRB, ep0 six-times re-stalled */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA probe */
        vh_start(trb, 0);
        /* Excess dropped at status: nothing drains. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest stalled again with a
         * status TRB queued on ep1, then ENDTRANSFERed via
         * ep1, CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, then ENDTRANSFERed via
         * ep0: UPDATE ep0/ep1 while
         * stalled neither drains nor drops it after ep1,
         * CLEARSTALL on ep0 re-enters vh_start against the
         * completed drain TRB and drains nothing (OUT NAKs
         * behind the excess with ep0 cleared, IN still
         * STALLs on ep1), UPDATE again resurrects nothing,
         * re-stalling ep0 keeps both tokens STALLing
         * without dropping it, clearing ep0 again still
         * drains nothing (OUT NAKs behind the excess, IN
         * STALLs) and UPDATE resurrects nothing,
         * re-stalling ep0 again keeps both tokens
         * STALLing, clearing ep0 again still drains
         * nothing (OUT NAKs, IN STALLs) and UPDATE
         * resurrects nothing, re-stalling ep0 again
         * keeps both tokens STALLing and UPDATE still
         * resurrects nothing, clearing ep0 again still
         * drains nothing (OUT NAKs behind the excess, IN
         * STALLs) and UPDATE resurrects nothing,
         * re-stalling ep0 again keeps both tokens
         * STALLing and UPDATE still resurrects nothing,
         * clearing ep0 again still drains nothing (OUT
         * NAKs behind the excess, IN STALLs) and UPDATE
         * resurrects nothing,
         * ENDTRANSFER on ep0 while cleared again drops
         * the excess and UPDATE neither
         * drains nor resurrects it, the queued
         * status TRB stays HWO untouched for the guest's
         * reclaim through both ENDTRANSFERs, all UPDATEs
         * and all CLEARSTALLs, and fresh data then holds
         * alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * the re-held ep0 excess is not dropped, the
         * completed drain TRB is not revived and the queued
         * status TRB stays HWO for the guest's reclaim. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 8) & 0xffffff, ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), so the excess drains nowhere
         * and is not dropped; ep1 stays stalled with its
         * ended status TRB unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 CLEARSTALL, ep1 stalled:
         * neither drains the excess nor revives status. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 between the ENDTRANSFERs: excess
         * neither drained nor dropped, both tokens STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0 while cleared again: re-held excess
         * dropped with its ended transfer, completed drain
         * TRB and queued ep1 status TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, ep1 stalled after ep0 ENDTRANSFER */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0: already cleared on the ended
         * transfer, excess already dropped, no drain and
         * no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still nothing */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ended status TRB at trb+16
         * still HWO untouched, nothing served. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
    }
    /* Stage201: as stage200, plus CLEARSTALL on ep0 again
     * after the sixth SETSTALL before CLEARSTALL on ep1
     * (direct-SETUP and status-token paths: data then NAKs
     * behind the excess / against the SETUP TRB on the
     * cleared ep0 instead of STALLing), and SETSTALL on
     * ep0 again between the ENDTRANSFERs so ep0 is ended
     * while stalled (UPDATEs while stalled revive nothing;
     * CLEARSTALL after the ENDTRANSFER clears the stall
     * left on the ended transfer). */
    /* Re-held excess remainder after a CLEARSTALL partial
     * drain against a SETUP landing directly with a status
     * TRB queued on ep1 and CLEARSTALL on ep0, SETSTALL
     * on ep0 again, CLEARSTALL on ep0 again, SETSTALL
     * on ep0 a third time, CLEARSTALL on ep0 again,
     * SETSTALL on ep0 a fourth time, CLEARSTALL
     * on ep0 again, SETSTALL on ep0 a fifth time,
     * CLEARSTALL on ep0 again, SETSTALL on ep0 a sixth
     * time, then CLEARSTALL on ep1 before the SETUP, and
     * UPDATETRANSFER on ep0/ep1 while stalled against a
     * re-held excess remainder ENDTRANSFERed via ep1
     * then ep0 with a status TRB queued on ep1 and
     * CLEARSTALL on ep0, SETSTALL on ep0 again,
     * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
     * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
     * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
     * then CLEARSTALL on ep0 again, between the
     * ENDTRANSFERs after a
     * CLEARSTALL partial drain.  CLEARSTALL and
     * SETSTALL are per physical endpoint: clearing ep0
     * re-enters vh_start against the active CONTROL_SETUP
     * TRB, where the excess (pend_setup=5) drains only
     * into CONTROL_DATA, so it stays re-held, re-stalling,
     * re-clearing, re-stalling ep0 a third time,
     * re-clearing ep0 again, re-stalling ep0 a
     * fourth time, re-clearing ep0 again,
     * re-stalling ep0 a fifth time, re-clearing ep0
     * again and re-stalling ep0 a sixth time neither
     * drains nor drops it (data behind it NAKs on
     * the cleared ep0), and
     * clearing ep1 serves nothing (ep1 holds no pend) --
     * a data IN poll NAKs against the queued status TRB,
     * and only the status token (dropping the excess at
     * status) or a superseding SETUP (retiring the
     * status TRB SETUP_PENDING) resolves it.  ENDTRANSFER is
     * likewise per physical endpoint and leaves TRBs
     * exactly as they stand for the guest's reclaim walk,
     * so ending ep1 first neither drops the re-held ep0
     * excess nor touches the queued status TRB,
     * CLEARSTALL on ep0 between the ENDTRANSFERs
     * re-enters vh_start against the completed drain TRB
     * (HWO clear) and drains nothing, so data behind the
     * excess NAKs with ep0 cleared while IN still STALLs
     * on ep1, re-stalling ep0 then keeps both tokens
     * STALLing without dropping it, clearing ep0 again
     * re-enters vh_start against the completed drain
     * TRB and still drains nothing (OUT NAKs behind
     * the excess, IN STALLs), re-stalling ep0 again
     * keeps both tokens STALLing without dropping it,
     * clearing ep0 again still drains nothing (OUT
     * NAKs behind the excess, IN STALLs), re-stalling ep0
     * again keeps both tokens STALLing, clearing ep0
     * again still drains nothing (OUT NAKs, IN STALLs),
     * re-stalling ep0 again keeps both tokens STALLing,
     * clearing ep0 again still drains nothing (OUT
     * NAKs behind the excess, IN STALLs),
     * then ending ep0 while cleared again drops the
     * excess, and
     * UPDATE while stalled (the bulk-ring resume;
     * mainline ep0 STARTs every stage, stage179) neither
     * drains nor resurrects anything after either step.
     * Distinct TRB addresses are defensive: mainline
     * reuses one ep0_trb slot. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, both endpoints stalled again, SETUP
         * TRB on ep0 and status TRB on ep1 queued, then
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time, CLEARSTALL on ep0 again, SETSTALL on
         * ep0 a fourth time, CLEARSTALL on ep0 again,
         * SETSTALL on ep0 a fifth time, CLEARSTALL on
         * ep0 again, SETSTALL on ep0 a sixth time and
         * CLEARSTALL on ep1: excess kept,
         * status TRB unserved, data OUT NAKs behind the
         * excess on the six-times re-stalled ep0, data
         * IN NAKs against the status TRB, SETUP lands
         * directly retiring the status TRB first. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first re-enters vh_start against
         * the active SETUP TRB: excess drains only into
         * CONTROL_DATA, so no drain and no event, and ep1
         * is still stalled with its status TRB unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 after its CLEARSTALL: excess
         * still re-held, nothing drained or dropped. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fourth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fifth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again after the fifth SETSTALL
         * re-enters vh_start against the active SETUP TRB:
         * excess still re-held, no event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a sixth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again after the sixth SETSTALL
         * re-enters vh_start against the active SETUP TRB:
         * excess still re-held, no event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ep1 holds no pend, so no drain,
         * no event, status TRB still queued unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess, ep0 cleared again */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* data poll vs status */
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* status retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Same re-held excess and queued SETUP/status TRBs,
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time, CLEARSTALL on ep0 again, SETSTALL on
         * ep0 a fourth time, CLEARSTALL on ep0 again,
         * SETSTALL on ep0 a fifth time, CLEARSTALL on
         * ep0 again, SETSTALL on ep0 a sixth time and
         * CLEARSTALL on ep1, but the host
         * sends the status token before the SETUP: it
         * serves the status TRB normally (no
         * SETUP_PENDING) and drops the re-held excess at
         * status, so data NAKs on the cleared
         * ep0 against the active SETUP TRB,
         * a DATA TRB STARTed
         * as probe drains nothing, and the SETUP then
         * lands with no retire event ahead of its own
         * completion. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0: excess still re-held. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fourth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fifth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again after the fifth SETSTALL:
         * active SETUP TRB, no drain, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a sixth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again after the sixth SETSTALL
         * re-enters vh_start against the active SETUP TRB:
         * excess still re-held, no event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: nothing served on its own. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0); /* status token serves */
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event(); /* status complete ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK vs SETUP TRB, ep0 cleared again */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA probe */
        vh_start(trb, 0);
        /* Excess dropped at status: nothing drains. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest stalled again with a
         * status TRB queued on ep1, then ENDTRANSFERed via
         * ep1, CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, then ENDTRANSFERed via
         * ep0: UPDATE ep0/ep1 while
         * stalled neither drains nor drops it after ep1,
         * CLEARSTALL on ep0 re-enters vh_start against the
         * completed drain TRB and drains nothing (OUT NAKs
         * behind the excess with ep0 cleared, IN still
         * STALLs on ep1), UPDATE again resurrects nothing,
         * re-stalling ep0 keeps both tokens STALLing
         * without dropping it, clearing ep0 again still
         * drains nothing (OUT NAKs behind the excess, IN
         * STALLs) and UPDATE resurrects nothing,
         * re-stalling ep0 again keeps both tokens
         * STALLing, clearing ep0 again still drains
         * nothing (OUT NAKs, IN STALLs) and UPDATE
         * resurrects nothing, re-stalling ep0 again
         * keeps both tokens STALLing and UPDATE still
         * resurrects nothing, clearing ep0 again still
         * drains nothing (OUT NAKs behind the excess, IN
         * STALLs) and UPDATE resurrects nothing,
         * re-stalling ep0 again keeps both tokens
         * STALLing and UPDATE still resurrects nothing,
         * clearing ep0 again still drains nothing (OUT
         * NAKs behind the excess, IN STALLs) and UPDATE
         * resurrects nothing,
         * ENDTRANSFER on ep0 while cleared again drops
         * the excess and UPDATE neither
         * drains nor resurrects it, the queued
         * status TRB stays HWO untouched for the guest's
         * reclaim through both ENDTRANSFERs, all UPDATEs
         * and all CLEARSTALLs, and fresh data then holds
         * alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * the re-held ep0 excess is not dropped, the
         * completed drain TRB is not revived and the queued
         * status TRB stays HWO for the guest's reclaim. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 8) & 0xffffff, ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), so the excess drains nowhere
         * and is not dropped; ep1 stays stalled with its
         * ended status TRB unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 CLEARSTALL, ep1 stalled:
         * neither drains the excess nor revives status. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 between the ENDTRANSFERs: excess
         * neither drained nor dropped, both tokens STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL, status TRB unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0 while stalled again: re-held excess
         * dropped with its ended transfer, completed drain
         * TRB and queued ep1 status TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, ep1 stalled after ep0 ENDTRANSFER */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0: clears the stall left on the
         * ended transfer, excess already dropped, no drain
         * and no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still nothing */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ended status TRB at trb+16
         * still HWO untouched, nothing served. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
    }
    /* Stage202: as stage201, plus SETSTALL on ep0 a
     * seventh time after the CLEARSTALL following the
     * sixth SETSTALL, then CLEARSTALL on ep1 before the
     * SETUP (direct-SETUP and status-token paths: ep0 is
     * stalled again, so data OUT STALLs behind the excess
     * / against the SETUP TRB instead of NAKing, while
     * ep1 cleared serves/NAKs per its queued status TRB;
     * the accepted SETUP bypasses and clears both stalls),
     * and CLEARSTALL on ep0 again after the final SETSTALL
     * between the ENDTRANSFERs, so ep0 is ended while
     * cleared again (UPDATEs while stalled/cleared revive
     * nothing; ENDTRANSFER drops the excess either way).
     * CLEARSTALL/SETSTALL are per physical endpoint
     * booleans and UPDATETRANSFER on ep0/ep1 is a no-op
     * (mainline ep0 STARTs every stage), so no toggle
     * count changes the re-held excess (pend_setup=5):
     * it drains only into CONTROL_DATA, and dies at
     * status, a superseding SETUP, or ep0 ENDTRANSFER. */
    {
        uint32_t zero = 0;
        uint32_t want = 4;

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, both endpoints stalled again, SETUP
         * TRB on ep0 and status TRB on ep1 queued, then
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time, CLEARSTALL on ep0 again, SETSTALL on
         * ep0 a fourth time, CLEARSTALL on ep0 again,
         * SETSTALL on ep0 a fifth time, CLEARSTALL on
         * ep0 again, SETSTALL on ep0 a sixth time,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a
         * seventh time and CLEARSTALL on ep1: excess kept,
         * status TRB unserved, data OUT STALLs behind the
         * excess on the seven-times re-stalled ep0, data
         * IN NAKs against the status TRB, SETUP lands
         * directly retiring the status TRB first. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first re-enters vh_start against
         * the active SETUP TRB: excess drains only into
         * CONTROL_DATA, so no drain and no event, and ep1
         * is still stalled with its status TRB unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 after its CLEARSTALL: excess
         * still re-held, nothing drained or dropped. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fourth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again re-enters vh_start against
         * the active SETUP TRB: excess still re-held, no
         * event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fifth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again after the fifth SETSTALL
         * re-enters vh_start against the active SETUP TRB:
         * excess still re-held, no event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a sixth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again after the sixth SETSTALL
         * re-enters vh_start against the active SETUP TRB:
         * excess still re-held, no event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a seventh time: excess still
         * re-held, nothing drained or dropped, both
         * stalled until ep1 is cleared below. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ep1 holds no pend, so no drain,
         * no event, status TRB still queued unserved. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL behind excess, ep0 seventh-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* data poll vs status */
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* status retired ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 2U << 28);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        ev = vh_expect_event(); /* SETUP complete ep0 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e'); /* drain kept */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Same re-held excess and queued SETUP/status TRBs,
         * CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a third
         * time, CLEARSTALL on ep0 again, SETSTALL on
         * ep0 a fourth time, CLEARSTALL on ep0 again,
         * SETSTALL on ep0 a fifth time, CLEARSTALL on
         * ep0 again, SETSTALL on ep0 a sixth time,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 a
         * seventh time and CLEARSTALL on ep1, but the host
         * sends the status token before the SETUP: it
         * serves the status TRB normally (no
         * SETUP_PENDING) and drops the re-held excess at
         * status, so data STALLs on the seventh-stalled
         * ep0 against the active SETUP TRB,
         * a DATA TRB STARTed
         * as probe drains nothing, and the SETUP then
         * lands with no retire event ahead of its own
         * completion. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        writel(xbuf + 0x400, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0); /* excess kept: no drain */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 first: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0: excess still re-held. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a third time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fourth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again: active SETUP TRB, no drain,
         * ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a fifth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again after the fifth SETSTALL:
         * active SETUP TRB, no drain, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a sixth time: excess still re-held,
         * nothing drained or dropped, both stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again after the sixth SETSTALL
         * re-enters vh_start against the active SETUP TRB:
         * excess still re-held, no event, ep1 still stalled. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* SETSTALL ep0 a seventh time: excess still
         * re-held, nothing drained or dropped, both
         * stalled until ep1 is cleared below. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x2e2e2e2eU);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: nothing served on its own. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0); /* status token serves */
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event(); /* status complete ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 16 + 8), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL vs SETUP TRB, ep0 seventh-stalled */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA probe */
        vh_start(trb, 0);
        /* Excess dropped at status: nothing drains. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        g_assert_cmpuint(readl(xbuf), ==, 0x2e2e2e2eU);
        vh_trb(trb, xbuf + 0x400, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands directly */
        ev = vh_expect_event(); /* SETUP complete, no retire */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 0x400 + 1), ==, 0x06);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh holds alone */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Excess partially drained by CLEARSTALL into a
         * smaller TRB, re-held rest stalled again with a
         * status TRB queued on ep1, then ENDTRANSFERed via
         * ep1, CLEARSTALL on ep0, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, SETSTALL on ep0 again,
         * CLEARSTALL on ep0 again, then ENDTRANSFERed via
         * ep0: UPDATE ep0/ep1 while
         * stalled neither drains nor drops it after ep1,
         * CLEARSTALL on ep0 re-enters vh_start against the
         * completed drain TRB and drains nothing (OUT NAKs
         * behind the excess with ep0 cleared, IN still
         * STALLs on ep1), UPDATE again resurrects nothing,
         * re-stalling ep0 keeps both tokens STALLing
         * without dropping it, clearing ep0 again still
         * drains nothing (OUT NAKs behind the excess, IN
         * STALLs) and UPDATE resurrects nothing,
         * re-stalling ep0 again keeps both tokens
         * STALLing, clearing ep0 again still drains
         * nothing (OUT NAKs, IN STALLs) and UPDATE
         * resurrects nothing, re-stalling ep0 again
         * keeps both tokens STALLing and UPDATE still
         * resurrects nothing, clearing ep0 again still
         * drains nothing (OUT NAKs behind the excess, IN
         * STALLs) and UPDATE resurrects nothing,
         * re-stalling ep0 again keeps both tokens
         * STALLing and UPDATE still resurrects nothing,
         * clearing ep0 again still drains nothing (OUT
         * NAKs behind the excess, IN STALLs) and UPDATE
         * resurrects nothing,
         * ENDTRANSFER on ep0 while cleared again drops
         * the excess and UPDATE neither
         * drains nor resurrects it, the queued
         * status TRB stays HWO untouched for the guest's
         * reclaim through both ENDTRANSFERs, all UPDATEs
         * and all CLEARSTALLs, and fresh data then holds
         * alone. */
        vh_trb(trb, xbuf, 4, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* remainder held */
        vh_expect_event(); /* data XferComplete ep0 */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4);
        /* SETSTALL ep1 */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 2, 5); /* drain DATA, smaller */
        vh_start(trb, 0); /* stalled: excess kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event(); /* excess drains, partial */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readb(xbuf + 1), ==, 'f');
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* ep1 still stalled: both stalled, re-held rest */
        vh_trb(trb + 16, xbuf + 0x800, 0, 3);
        /* CONTROL_STATUS2 IN */
        vh_start(trb + 16, 1); /* stalled: not served */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 8);
        /* ENDTRANSFER ep1 while stalled: per-endpoint, so
         * the re-held ep0 excess is not dropped, the
         * completed drain TRB is not revived and the queued
         * status TRB stays HWO for the guest's reclaim. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        g_assert_cmpuint(readl(trb + 16 + 8) & 0xffffff, ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both still stalled */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), so the excess drains nowhere
         * and is not dropped; ep1 stays stalled with its
         * ended status TRB unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 CLEARSTALL, ep1 stalled:
         * neither drains the excess nor revives status. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 between the ENDTRANSFERs: excess
         * neither drained nor dropped, both tokens STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again between the ENDTRANSFERs:
         * re-enters vh_start against the completed drain
         * TRB (HWO clear), excess neither drained nor
         * dropped; ep1 stays stalled, status unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after ep0 re-CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        /* Re-stalling ep0 again between the ENDTRANSFERs:
         * excess neither drained nor dropped, both tokens
         * STALL, status TRB unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL: ep0 re-stalled */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, both stalled again: nothing revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again after the final SETSTALL
         * between the ENDTRANSFERs: re-enters vh_start
         * against the completed drain TRB (HWO clear),
         * excess neither drained nor dropped; OUT NAKs
         * behind it with ep0 cleared, IN still STALLs
         * on ep1, status TRB unrevived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind excess */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* ep1 still STALLs */
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after final CLEARSTALL: nothing
         * drained, dropped or revived. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 8);
        /* ENDTRANSFER ep0 while cleared again: re-held excess
         * dropped with its ended transfer, completed drain
         * TRB and queued ep1 status TRB untouched. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1, ep1 stalled after ep0 ENDTRANSFER */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        /* CLEARSTALL ep0 again after the ENDTRANSFER:
         * already cleared, excess already dropped, no
         * drain and no event. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 'e');
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        writel(DWC3_BASE + 0xc800 + 0xc, 7); /* UPDATE ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 7);
        /* UPDATE ep1 after CLEARSTALL: still nothing */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"next",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* fresh data holds */
        writel(xbuf, 0x2e2e2e2eU);
        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 60);
        g_assert_cmpuint(readl(xbuf), ==, 0x7478656eU);
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 5);
        /* CLEARSTALL ep1: ended status TRB at trb+16
         * still HWO untouched, nothing served. */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event(); /* NRDY(STATUS) ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readl(trb + 16 + 12) & BIT(0), ==,
                         BIT(0));
    }
    /* EP0 chained extra TRB, exact-fill data stage (mainline
     * ep0.c __dwc3_ep0_do_control_data): unaligned OUT is
     * data CHN|ISP + bounce extra maxpacket-rem IOC|LST|ISP;
     * aligned zero-flag OUT is data CHN|ISP + maxpacket
     * extra.  Exactly the request length must XferComplete
     * SHORT|IOC|LST with the extra left HWO for
     * complete_data's manual clear, or the guest never
     * leaves the data phase.  A chained terminal that is
     * not that shape events nothing (negative). */
    {
        uint32_t zero = 0;

        memset(buf, 'c', 50);
        vh_trb_ctrl(trb, xbuf, 50, 5, BIT(2) | BIT(10));
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 14, 5,
                    BIT(11) | BIT(1) | BIT(10)); /* IOC|LST|ISP */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, buf, 50, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==,
                         BIT(1) | BIT(2) | BIT(3));
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readb(xbuf + 49), ==, 'c');
        /* Extra untouched pending the guest manual clear. */
        g_assert_cmpuint(readl(trb + 28) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 24) & 0xffffff, ==, 14);
        writel(trb + 28, readl(trb + 28) & ~BIT(0));
        /* Status IN then a fresh SETUP: no stale extra
         * completion ahead of either. */
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);

        /* Aligned zero-flag OUT: 64 + 64 extra. */
        memset(buf, 'd', 64);
        vh_trb_ctrl(trb, xbuf, 64, 5, BIT(2) | BIT(10));
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 64, 5,
                    BIT(11) | BIT(1) | BIT(10));
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, buf, 64, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 12) & 0xf, ==,
                         BIT(1) | BIT(2) | BIT(3));
        g_assert_cmpuint(readl(trb + 28) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 24) & 0xffffff, ==, 64);
        writel(trb + 28, readl(trb + 28) & ~BIT(0));

        /* Negative: terminal still CHN is not the extra;
         * exact fill events nothing, next packet lands in
         * the terminal TRB. */
        vh_trb_ctrl(trb, xbuf, 8, 5, BIT(2) | BIT(10));
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 8, 5,
                    BIT(2) | BIT(11) | BIT(10));
        writel(trb + 32 + 12, 0);
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"abcdefgh",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"ijklmnop",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x6c6b6a69U);
    }

    /* Delayed status supersede + ep0 stall recovery
     * (mainline ep0.c): inspect_setup returning
     * USB_GADGET_DELAYED_STATUS leaves delayed_status set,
     * so NRDY(CONTROL_STATUS) returns without queueing a
     * status TRB until the gadget queues its ep0 request;
     * stall_and_restart clears delayed_status, SETSTALLs
     * ep0 and out_starts a CONTROL_SETUP TRB.  A SETUP
     * superseding the delayed status must re-raise
     * NRDY(STATUS) and drain once that status TRB STARTs
     * and retires SETUP_PENDING.  A held status OUT token
     * must not NAK the SETUP forever once the guest has
     * stall-and-restarted into a SETUP TRB: the token was
     * NAKed on the wire and owns nothing once the status
     * stage is abandoned.  Negative: without that SETUP
     * TRB the held status still NAKs SETUP (above), and a
     * DATA TRB START does not clear it. */
    {
        uint32_t zero = 0;

        /* Delayed status IN: token held, NRDY, no TRB. */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, retry */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        /* Host abandons with SETUP: held, NRDY(STATUS)
         * re-raised for the delayed-status queue. */
        status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 3);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        /* Gadget queues delayed status: status TRB START
         * retires SETUP_PENDING, then out_start drains. */
        vh_trb(trb, xbuf, 0, 3); /* CONTROL_STATUS2 IN */
        vh_start(trb, 1);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) >> 28, ==, 2);
        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x05);

        /* Stall recovery: SETSTALL ep0+ep1 stalls data and
         * status tokens; SETUP into the queued SETUP TRB
         * clears both stalls. */
        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4); /* ep1 */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"x", 1,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        /* Status IN no longer stalls: NAK + NRDY, then the
         * queued status TRB serves the retry ZLP. */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        vh_trb(trb, xbuf, 0, 3);
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();

        /* Held status OUT, then stall-and-restart: SETUP
         * NAKs behind it until the guest STARTs its SETUP
         * TRB, then lands; no stale status completion. */
        status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* status held */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, held status */
        /* Negative: a DATA TRB START keeps the held status;
         * the status retry retires it, SETUP still NAKs. */
        vh_trb(trb, xbuf, 32, 5); /* CONTROL_DATA IN */
        vh_start(trb, 1);
        status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 1);
        ev = vh_expect_event(); /* data XferComplete ep1 */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* still held */
        /* stall_and_restart order: SETSTALL ep0, out_start. */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands, stall clear */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 0);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x05);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
    }

    /* NAKed SETUP has no dispatch side effects: a SETUP
     * that NAKs behind a held SETUP/status on ep0 was not
     * accepted, so it must not clear the ep0/ep1 stalls
     * (only an accepted SETUP clears the control-pipe
     * halt) nor drop the held status IN token whose
     * XferNotReady(CONTROL_STATUS) dedupe it carries.
     * Clearing either first let a following status IN
     * poll re-raise NRDY(STATUS) for the old transfer and
     * turned tokens the guest had SETSTALLed from STALL
     * into NAK/NRDY.  Delayed status OUT queue order is
     * unchanged: held status OUT still NAKs SETUP until
     * its status TRB START drains it (above). */
    {
        uint32_t zero = 0;

        /* Delayed status IN held, SETUP supersedes and is
         * held, old status IN poll re-arms the dedupe. */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, held */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* SETUP held */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, re-held */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        /* SETUP retry NAKs behind the held SETUP: the held
         * status IN dedupe survives, no second NRDY. */
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, held SETUP */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        /* Guest stalls both control endpoints, SETUP retry
         * still NAKs and must not clear either stall. */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4); /* ep1 */
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, held SETUP */
        status = vh_cmd(5, 0x00, 0, (const uint8_t *)"x", 1,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL kept */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL kept */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        /* Recovery: status TRB retires SETUP_PENDING,
         * out_start drains the held SETUP, and the next
         * accepted SETUP clears both stalls. */
        vh_trb(trb, xbuf, 0, 3); /* CONTROL_STATUS2 IN */
        vh_start(trb, 1);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8) >> 28, ==, 2);
        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x05);
        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0);
        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* lands, stalls clear */
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK + NRDY */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        vh_trb(trb, xbuf, 0, 3);
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
    }

    /* Held SETUP drain clears stalls set after acceptance:
     * the SETUP is accepted and held (no SETUP TRB queued),
     * the guest then stall-and-restarts (SETSTALL ep0/ep1,
     * out_start) before the drain.  Only an accepted SETUP
     * clears the control-pipe halt, and this one was
     * accepted on the wire, so its drain into the restarted
     * SETUP TRB must clear both stalls and supersede the
     * held status IN dedupe; otherwise the new transfer's
     * status stage STALLs and its NRDY is suppressed. */
    {
        uint32_t zero = 0;

        status = vh_cmd(4, 0, 0, setup_desc, 8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* SETUP held */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* NRDY */
        /* Old status IN poll re-holds its dedupe token. */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, held */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        writel(DWC3_BASE + 0xc800 + 0x10 + 0xc, 4); /* ep1 */
        vh_trb(trb, xbuf, 8, 2);
        vh_start(trb, 0); /* drains the held SETUP */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x06);
        /* ep1 stall and held-status dedupe both cleared:
         * status IN NAKs with a fresh NRDY, never STALL. */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK + NRDY */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        /* ep0 stall cleared too: status OUT holds + NRDY. */
        status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* held status */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2);
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS OUT */
        vh_start(trb, 0);
        vh_expect_event();
        vh_trb(trb, xbuf, 0, 3); /* CONTROL_STATUS2 IN */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
    }

    /* Held OUT drain while stalled: a packet accepted and
     * held before its TRB (peer told QUEUED) must not be
     * silently dropped when the guest SETSTALLs and then
     * START_TRANSFERs the TRB; vh_start cleared pend before
     * deliver_out returned STALL, so the bytes vanished, no
     * event fired, and the TRB stayed HWO awaiting data the
     * host believed delivered.  The held packet stays held
     * across the stalled START and drains on CLEARSTALL
     * into the already-started TRB, for control data, the
     * status OUT token, and bulk OUT alike.  A packet that
     * arrives on the wire while stalled still STALLs and
     * is never held. */
    {
        static const uint8_t data4[4] = { 0xa1, 0xa2, 0xa3, 0xa4 };

        status = vh_cmd(5, 0x00, 0, data4, 4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* held, no TRB */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        vh_trb(trb, xbuf, 8, 5); /* CONTROL_DATA OUT */
        vh_start(trb, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf), ==, 0xa1);
        g_assert_cmpuint(readb(xbuf + 3), ==, 0xa4);
        g_assert_cmpuint(readl(trb + 8), ==, 4); /* remaining */

        status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* held status OUT */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 12) & 0xf, ==, 2); /* NRDY */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS OUT */
        vh_start(trb, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);

        status = vh_cmd(5, 0x03, 0, data4, 4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* held bulk OUT */
        writel(DWC3_BASE + 0xc800 + 6 * 0x10 + 0xc, 4);
        vh_trb(trb, xbuf, 8, 1); /* NORMAL, ep3out phys6 */
        vh_start(trb, 6);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 6 * 0x10 + 0xc, 5);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf), ==, 0xa1);
        g_assert_cmpuint(readl(trb + 8), ==, 4);

        /* Wire packet while stalled: STALL, never held, so
         * CLEARSTALL drains nothing stale. */
        writel(DWC3_BASE + 0xc800 + 0xc, 4); /* SETSTALL ep0 */
        status = vh_cmd(5, 0x00, 0, data4, 4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL */
        writel(DWC3_BASE + 0xc800 + 0xc, 5); /* CLEARSTALL */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
    }

    /* Held zero-length bulk OUT: a ZLP arriving before its
     * TRB was accepted (QUEUED) but held nowhere --
     * pend_len stays 0 with pend_setup clear, so START
     * drained nothing, no completion fired, and the TRB
     * stayed HWO awaiting a packet the host believed
     * delivered.  The ZLP is a real short packet: it must
     * complete the next TRB on START, packets behind it
     * NAK until it drains (order), and ENDTRANSFER keeps
     * it like held bulk bytes. */
    {
        static const uint8_t data4[4] = { 0xb1, 0xb2, 0xb3, 0xb4 };

        status = vh_cmd(5, 0x03, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* held ZLP, no TRB */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        status = vh_cmd(5, 0x03, 0, data4, 4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind ZLP */
        vh_trb(trb, xbuf, 8, 1); /* NORMAL, ep3out phys6 */
        vh_start(trb, 6); /* drains the held ZLP */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8), ==, 8); /* remaining */
        /* Retry lands in the next request, not the ZLP's. */
        vh_trb(trb, xbuf, 8, 1);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, data4, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readb(xbuf), ==, 0xb1);

        /* ENDTRANSFER keeps the held ZLP for the next START,
         * as it keeps held bulk bytes. */
        status = vh_cmd(5, 0x03, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* held ZLP again */
        writel(DWC3_BASE + 0xc800 + 6 * 0x10 + 0xc, 8);
        vh_trb(trb, xbuf, 8, 1);
        vh_start(trb, 6);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint(readl(trb + 8), ==, 8);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
    }

    /* Stage-type mismatch tokens: a zero-length OUT packet
     * (status/data ZLP) against a queued CONTROL_SETUP TRB
     * must NAK like a data packet does, not complete the
     * SETUP TRB with remaining 8 -- mainline ep0.c
     * dwc3_ep0_xfer_complete dispatches EP0_SETUP_PHASE to
     * inspect_setup, which re-reads the stale setup buffer
     * and re-executes the previous request.  Mirror: a
     * data IN poll (wanted > 0) against a queued
     * CONTROL_STATUS TRB on ep1 must NAK, not complete
     * the status stage as a zero-length data packet. */
    {
        uint32_t want = cpu_to_le32(64);
        uint32_t zero = 0;

        for (i = 0; i < 8; i++) {
            writeb(xbuf + i, 0x5a);
        }
        vh_trb(trb, xbuf, 8, 2); /* CONTROL_SETUP */
        vh_start(trb, 0);
        status = vh_cmd(5, 0x00, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, not complete */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readb(xbuf), ==, 0x5a);
        /* The SETUP TRB still takes the next SETUP packet. */
        status = vh_cmd(4, 0, 0, setup_addr, 8, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 1), ==, 0x05);

        vh_trb(trb, xbuf, 0, 4); /* CONTROL_STATUS3, ep1 */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, not ZLP data */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        /* The status stage still completes on its token. */
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
    }

    /* Status token (wanted=0) against a data TRB: wanted=0
     * encodes the control status stage, so against a bulk
     * NORMAL TRB or an ep1 CONTROL_DATA TRB with bytes
     * unsent it must NAK like the stage168 mismatches, not
     * complete the TRB with full remaining and an IOC
     * event -- the guest would give the request back as
     * zero bytes sent and the data would be silently lost.
     * A zero-size DATA TRB still completes as a ZLP. */
    {
        uint32_t want16 = cpu_to_le32(16);
        uint32_t want64 = cpu_to_le32(64);
        uint32_t zero = 0;

        for (i = 0; i < 64; i++) {
            writeb(xbuf + i, 0xc0 + i);
        }
        vh_trb(trb, xbuf, 16, 1); /* NORMAL, ep5in phys11 */
        vh_start(trb, 11);
        status = vh_cmd(6, 0x85, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, not complete */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 16);
        /* The data still serves on a real poll. */
        status = vh_cmd(6, 0x85, 0, (uint8_t *)&want16, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 16);
        g_assert_cmpuint(buf[0], ==, 0xc0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 11);

        vh_trb(trb, xbuf, 64, 5); /* CONTROL_DATA, ep1 */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK, not complete */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 64);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&want64, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 64);
        g_assert_cmpuint(buf[63], ==, 0xc0 + 63);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);

        /* Zero-size DATA TRB: ZLP completes on wanted=0. */
        vh_trb(trb, xbuf, 0, 5); /* CONTROL_DATA size 0 */
        vh_start(trb, 1);
        status = vh_cmd(6, 0x80, 0, (uint8_t *)&zero, 4,
                        buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(len, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 1);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
    }

    /* Held bulk OUT/ZLP + DEPSTARTCFG: DEPSTARTCFG resets
     * endpoint resources on controller init and
     * SET_CONFIGURATION (gadget.c start_config), so bulk
     * bytes held before it belong to the previous
     * configuration -- the host cannot send bulk for the
     * new configuration before SET_CONFIGURATION completes.
     * They must not drain into the re-enumerated config's
     * first bulk TRB (stale data, or a spurious short ZLP
     * completion), unlike a held SETUP, which is the new
     * session's first packet and survives.  Fresh bulk
     * traffic after the restart still lands. */
    {
        for (i = 0; i < 8; i++) {
            writeb(xbuf + i, 0x5a);
        }
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"stale!",
                        6, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED, held */
        writel(DWC3_BASE + 0xc800 + 0xc, 9); /* DEPSTARTCFG */
        vh_trb(trb, xbuf, 8, 1); /* NORMAL, ep3out phys6 */
        vh_start(trb, 6);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readb(xbuf), ==, 0x5a); /* untouched */
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"fresh!",
                        6, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint(readb(xbuf), ==, 'f');

        /* Held bulk ZLP likewise: no spurious completion. */
        status = vh_cmd(5, 0x03, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED, held */
        writel(DWC3_BASE + 0xc800 + 0xc, 9); /* DEPSTARTCFG */
        vh_trb(trb, xbuf, 8, 1);
        vh_start(trb, 6);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 12) & BIT(0), ==, BIT(0));
        status = vh_cmd(5, 0x03, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* fresh ZLP lands */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
    }

    /* DEPCFG maxpacket capture + DEPSTARTCFG: the capture is
     * endpoint-resource state from the previous configuration.
     * DEPSTARTCFG resets endpoint resources (gadget.c
     * start_config: DEPSTARTCFG, then DEPCFG per endpoint),
     * so an endpoint STARTed after the restart without a
     * fresh DEPCFG is unconfigured and alignment-extra
     * recognition must use the labelled speed-bulk fallback,
     * not the previous configuration's maxpacket.  A stale
     * 64 capture recognised the 50+14 shape below as an
     * alignment extra and completed it SHORT|IOC, retiring
     * a request whose terminal TRB was still live. */
    {
        uint64_t dep6 = DWC3_BASE + 0xc800 + 6 * 0x10;

        /* DEPCFG ep6: type interrupt (3<<1), maxpacket 64. */
        writel(dep6 + 8, (3U << 1) | (64U << 3));
        writel(dep6 + 0xc, 1); /* SETEPCONFIG */
        writel(DWC3_BASE + 0xc800 + 0xc, 9); /* DEPSTARTCFG */
        memset(buf, 'v', 50);
        vh_trb_ctrl(trb, xbuf, 50, 1, BIT(2) | BIT(3));
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 14, 1,
                    BIT(11) | BIT(3)); /* 64-50 if stale */
        writel(trb + 32 + 12, 0);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, buf, 50, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 28) & BIT(0), ==, BIT(0));
        /* Terminal still live: next packet lands in it. */
        memset(buf, 'w', 14);
        status = vh_cmd(5, 0x03, 0, buf, 14, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==, BIT(2)); /* IOC */
        g_assert_cmpuint(readl(xbuf + 0x400), ==, 0x77777777U);

        /* Fallback unchanged: HS bulk 500+12 completes. */
        memset(buf, 'u', 500);
        vh_trb_ctrl(trb, xbuf, 500, 1, BIT(2) | BIT(3));
        vh_trb_ctrl(trb + 16, xbuf + 0x400, 12, 1,
                    BIT(11) | BIT(3));
        writel(trb + 32 + 12, 0);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, buf, 500, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 6) & 0xf, ==, 1);
        g_assert_cmpuint((ev >> 12) & 0xf, ==,
                         BIT(1) | BIT(2)); /* SHORT|IOC */
        g_assert_cmpuint(readl(trb + 28) & BIT(0), ==, BIT(0));
    }

    /* Held bulk ZLP behind held bytes: stage167 held a ZLP
     * arriving before its TRB, but a ZLP behind held bytes
     * got no mark on the claim the bytes drain short.  When
     * the held bytes exactly fill the TRB the drain is not
     * short and the ZLP -- a separate zero-length transfer
     * the peer was told QUEUED -- was silently dropped,
     * leaving the next request HWO forever; a packet behind
     * it also coalesced into pend, erasing the boundary.
     * The ZLP must complete the next TRB, in order. */
    {
        static const uint8_t data4[4] = { 0xd1, 0xd2, 0xd3, 0xd4 };

        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"12345678",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED, held */
        status = vh_cmd(5, 0x03, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED, held ZLP */
        status = vh_cmd(5, 0x03, 0, data4, 4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind ZLP */
        vh_trb(trb, xbuf, 8, 1); /* NORMAL, ep3out phys6 */
        writel(trb + 16 + 12, 0); /* no next ring request */
        vh_start(trb, 6); /* drains bytes exactly, ZLP held */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        g_assert_cmpuint(readl(xbuf), ==, 0x34333231U);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        /* The ZLP completes the next request empty. */
        vh_trb(trb, xbuf + 0x400, 8, 1);
        vh_start(trb, 6);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        /* Retry behind the ZLP lands after it, in order. */
        vh_trb(trb, xbuf, 8, 1);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, data4, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint(readb(xbuf), ==, 0xd1);

        /* Remainder: held bytes outrun the first TRB, the
         * ZLP stays behind the re-held remainder and still
         * completes the request after it. */
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"abcdefghijkl",
                        12, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED, held */
        status = vh_cmd(5, 0x03, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED, held ZLP */
        vh_trb(trb, xbuf, 8, 1);
        writel(trb + 16 + 12, 0); /* no next ring request */
        vh_start(trb, 6); /* 8 drain, 4 + ZLP re-held */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        vh_trb(trb, xbuf, 8, 1);
        writel(trb + 16 + 12, 0); /* no next ring request */
        vh_start(trb, 6); /* remainder drains short, ZLP held */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 4);
        g_assert_cmpuint(readl(xbuf), ==, 0x6c6b6a69U);
        vh_trb(trb, xbuf, 8, 1);
        vh_start(trb, 6); /* ZLP completes empty */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
    }

    /* Held bytes+ZLP across SETSTALL/CLEARSTALL: the
     * stalled START keeps both held, CLEARSTALL drains
     * the bytes first and the ZLP completes the next
     * queued request, in order (stage172 drain order
     * holds on the CLEARSTALL entry too). */
    {
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"12345678",
                        8, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED, held */
        status = vh_cmd(5, 0x03, 0, NULL, 0, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED, held ZLP */
        writel(DWC3_BASE + 0xc800 + 6 * 0x10 + 0xc, 4);
        vh_trb(trb, xbuf, 8, 1);
        vh_trb(trb + 16, xbuf + 0x400, 8, 1);
        writel(trb + 32 + 12, 0); /* no third ring request */
        vh_start(trb, 6); /* stalled: nothing drains */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        writel(DWC3_BASE + 0xc800 + 6 * 0x10 + 0xc, 5);
        ev = vh_expect_event(); /* bytes, exact fill */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        ev = vh_expect_event(); /* ZLP, next request empty */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint(readl(trb + 16 + 8) & 0xffffff, ==, 8);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
    }

    /* Held short bulk packet boundary: a held packet
     * ending short of maxpacket ends its transfer, so a
     * following packet must not coalesce into pend and
     * merge two transfers into one request (held 4 + 4
     * exactly filling an 8-byte TRB completed as one
     * 8-byte request).  It NAKs until the held transfer
     * drains, then lands in the next request; a re-held
     * remainder keeps the boundary behind it. */
    {
        static const uint8_t data4[4] = { 0xe1, 0xe2, 0xe3, 0xe4 };

        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"abcd",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED, held short */
        status = vh_cmd(5, 0x03, 0, data4, 4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind short */
        vh_trb(trb, xbuf, 8, 1);
        writel(trb + 16 + 12, 0); /* no next ring request */
        vh_start(trb, 6); /* drains the short transfer */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 4);
        g_assert_cmpuint(readl(xbuf), ==, 0x64636261U);
        /* Retry lands in the next request, not merged. */
        vh_trb(trb, xbuf + 0x400, 8, 1);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, data4, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 4);
        g_assert_cmpuint(readb(xbuf + 0x400), ==, 0xe1);

        /* Remainder: held short-ending packet outruns the
         * first TRB; the boundary stays behind the
         * re-held remainder. */
        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"abcdefghijkl",
                        12, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED, held */
        vh_trb(trb, xbuf, 8, 1);
        writel(trb + 16 + 12, 0);
        vh_start(trb, 6); /* 8 drain, 4 re-held */
        ev = vh_expect_event();
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 0);
        status = vh_cmd(5, 0x03, 0, data4, 4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK behind remainder */
        vh_trb(trb, xbuf, 8, 1);
        writel(trb + 16 + 12, 0);
        vh_start(trb, 6); /* remainder drains short */
        ev = vh_expect_event();
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 4);
        g_assert_cmpuint(readl(xbuf), ==, 0x6c6b6a69U);
        vh_trb(trb, xbuf + 0x400, 8, 1);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, data4, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 0x400), ==, 0xe1);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
    }

    /* Held short boundary across endpoint commands: the
     * mark-4 boundary is held-transfer state, so SETSTALL
     * keeps it (a packet behind stalls, the stalled START
     * drains nothing, CLEARSTALL drains the short transfer
     * and the retry lands in the next request) and
     * ENDTRANSFER within the configuration keeps it (a
     * packet behind still NAKs instead of coalescing, the
     * next START drains short), while DEPSTARTCFG drops it
     * with the rest of the previous configuration's held
     * bulk.  Audit pin: no defect, boundary survives
     * exactly the commands held bulk bytes survive. */
    {
        static const uint8_t data4[4] = { 0xf1, 0xf2, 0xf3, 0xf4 };

        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"wxyz",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED, held short */
        writel(DWC3_BASE + 0xc800 + 6 * 0x10 + 0xc, 4);
        status = vh_cmd(5, 0x03, 0, data4, 4, buf, &len);
        g_assert_cmpuint(status, ==, 2); /* STALL behind halt */
        vh_trb(trb, xbuf, 8, 1);
        writel(trb + 16 + 12, 0); /* no next ring request */
        vh_start(trb, 6); /* stalled: nothing drains */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        writel(DWC3_BASE + 0xc800 + 6 * 0x10 + 0xc, 5);
        ev = vh_expect_event(); /* CLEARSTALL drains short */
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 4);
        g_assert_cmpuint(readl(xbuf), ==, 0x7a797877U);
        vh_trb(trb, xbuf + 0x400, 8, 1);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, data4, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* retry, next request */
        ev = vh_expect_event();
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 4);
        g_assert_cmpuint(readb(xbuf + 0x400), ==, 0xf1);

        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"pqrs",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED, held short */
        writel(DWC3_BASE + 0xc800 + 6 * 0x10 + 0xc, 8);
        status = vh_cmd(5, 0x03, 0, data4, 4, buf, &len);
        g_assert_cmpuint(status, ==, 1); /* NAK: boundary kept */
        vh_trb(trb, xbuf, 8, 1);
        writel(trb + 16 + 12, 0);
        vh_start(trb, 6); /* drains the short transfer */
        ev = vh_expect_event();
        g_assert_cmpuint((ev >> 1) & 0x1f, ==, 6);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 4);
        g_assert_cmpuint(readl(xbuf), ==, 0x73727170U);
        vh_trb(trb, xbuf + 0x400, 8, 1);
        vh_start(trb, 6);
        status = vh_cmd(5, 0x03, 0, data4, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0);
        ev = vh_expect_event();
        g_assert_cmpuint(readb(xbuf + 0x400), ==, 0xf1);

        status = vh_cmd(5, 0x03, 0, (const uint8_t *)"mnop",
                        4, buf, &len);
        g_assert_cmpuint(status, ==, 6); /* QUEUED, held short */
        writel(DWC3_BASE + 0xc800 + 0xc, 9); /* DEPSTARTCFG */
        vh_trb(trb, xbuf, 8, 1);
        writel(trb + 16 + 12, 0);
        vh_start(trb, 6); /* stale held short dropped */
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 8);
        status = vh_cmd(5, 0x03, 0, data4, 4, buf, &len);
        g_assert_cmpuint(status, ==, 0); /* fresh packet lands */
        ev = vh_expect_event();
        g_assert_cmpuint(readl(trb + 8) & 0xffffff, ==, 4);
        g_assert_cmpuint(readb(xbuf), ==, 0xf1);
        g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
    }

    /* Detach: DISCONNECT event, link back to SS.Disabled. */
    status = vh_cmd(2, 0, 0, NULL, 0, buf, &len);
    g_assert_cmpuint(status, ==, 0);
    g_assert_cmphex(vh_expect_event(), ==, 1U); /* DISCONNECT */
    g_assert_cmpuint((readl(DWC3_BASE + 0xc70c) >> 18) & 0xf, ==, 4);
    close(vh_sock);
    qtest_end();

    /* Negative: quirk without a chardev peer is the no-cable
     * core: pullup succeeds, no events are generated. */
    qtest_start("-machine r8q,quirks=dwc3-virtual-host "
                "-m 512M -smp 2 -display none");
    writel(DWC3_BASE + 0xc400, (uint32_t)SCRATCH);
    writel(DWC3_BASE + 0xc408, 4096);
    writel(DWC3_BASE + 0xc708, BIT(2) | BIT(1) | BIT(0));
    writel(DWC3_BASE + 0xc704, BIT(31));
    g_assert_cmpuint(readl(DWC3_BASE + 0xc40c), ==, 0);
    g_assert_cmpuint((readl(DWC3_BASE + 0xc70c) >> 18) & 0xf, ==, 4);
    qtest_end();
}

/* PCIe2 SDX55/MHI + CCI/TLMM (W1.5, opt-in quirks) */
static void test_pcie2_sdx55_mhi(void)
{
    qtest_start("-machine r8q,quirks=pcie2-sdx55-mhi "
                "-m 512M -smp 2 -display none");
    /* Link down: config all-ones, no L0. */
    g_assert_cmphex(readl(0x64100000), ==, 0xffffffff);
    g_assert_cmpuint(readl(0x01c10000 + 0x1b0) & 0xff, !=, 0x11);
    /* RP Link Status DLLLA (DBI+0x80 bit29) clear link-down:
     * stock msm_pcie_confirm_linkup gates on it (run145). */
    g_assert_cmpuint(readl(0x64000080) & BIT(29), ==, 0);
    /* RP PCIe cap flags: type 4 root port (run148 NULL root). */
    g_assert_cmpuint((readl(0x64000070) >> 20) & 0xf, ==, 4);
    writel(0x01c10000 + 0x1b0, BIT(8)); /* LTSSM_EN */
    g_assert_cmpuint(readl(0x64000080) & BIT(29), ==, BIT(29));
    g_assert_cmpuint(readl(0x01c10000 + 0x1b0) & 0xff, ==, 0x11);
    g_assert_cmphex(readl(0x64100000), ==, 0x030617cb);
    g_assert_cmphex(readl(0x64108000), ==, 0xffffffff); /* fn1 */
    /* BAR0 sizing + assign in MEM window + enable. */
    writel(0x64100010, 0xffffffff);
    g_assert_cmphex(readl(0x64100010), ==, 0xffffe004); /* 8K BAR */
    writel(0x64100010, 0x64300000);
    g_assert_cmphex(readl(0x64300000), ==, 0xffffffff);
    writel(0x64100004, 0x6); /* MEM + bus master */
    g_assert_cmphex(readl(0x64300000), ==, 0xf00); /* MHIREGLEN */
    g_assert_cmphex(readl(0x64300018), ==, 0x400);  /* CHDBOFF */
    /* M0 before context bases: refused + SYSERR (bit2). */
    writel(0x64300038, 2 << 8);
    g_assert_cmpuint(readl(0x64300048) & 4, ==, 4);
    g_assert_cmpuint((readl(0x64300048) >> 8) & 0xff, !=, 2);
    qtest_end();
}

/* Modem chardev bridge: MHI rings <-> framed socket peer. */
static void mhi_ctxt(uint64_t base, unsigned idx, uint32_t w1,
                     uint64_t ring)
{
    uint64_t c = base + idx * 44;

    writel(c + 4, w1);          /* chtype: 1 out, 2 in */
    writel(c + 12, (uint32_t)ring);
    writel(c + 16, (uint32_t)(ring >> 32));
    writel(c + 20, 0x1000);     /* rlen */
    writel(c + 28, (uint32_t)ring);      /* rp */
    writel(c + 32, (uint32_t)(ring >> 32));
    writel(c + 36, (uint32_t)ring);      /* wp */
    writel(c + 40, (uint32_t)(ring >> 32));
}

static void mhi_tre(uint64_t tre, uint64_t buf, uint32_t len,
                    uint32_t dword1)
{
    writel(tre, (uint32_t)buf);
    writel(tre + 4, (uint32_t)(buf >> 32));
    writel(tre + 8, len);
    writel(tre + 12, dword1);
}

static void test_mhi_modem_chardev(void)
{
    g_autoptr(GError) err = NULL;
    g_autofree char *dir = g_dir_make_tmp("r8q-mhi-XXXXXX", &err);
    g_autofree char *path = NULL;
    g_autofree char *args = NULL;
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    struct timeval tv = { .tv_sec = 5 };
    uint8_t frame[64];
    int sock, i;
    const uint64_t bar = 0x64300000;
    const uint64_t ccabap = SCRATCH, ecabap = SCRATCH + 0x4000;
    const uint64_t crcbap = SCRATCH + 0x8000;
    const uint64_t ering = SCRATCH + 0x10000;
    const uint64_t cring = SCRATCH + 0x11000;
    const uint64_t oring = SCRATCH + 0x12000;
    const uint64_t iring = SCRATCH + 0x13000;
    const uint64_t obuf = SCRATCH + 0x14000;
    const uint64_t ibuf = SCRATCH + 0x15000;
    const uint64_t ering1 = SCRATCH + 0x18000;
    const uint64_t rring = SCRATCH + 0x19000;

    g_assert_no_error(err);
    path = g_strdup_printf("%s/modem.sock", dir);
    args = g_strdup_printf(
        "-machine r8q,quirks=pcie2-sdx55-mhi -m 512M -smp 2 "
        "-display none -chardev socket,id=modem,path=%s,server=on,"
        "wait=off -global sm8250-pcie2-sdx55-mhi.modem-chardev=modem",
        path);
    qtest_start(args);
    sock = socket(AF_UNIX, SOCK_STREAM, 0);
    g_assert_cmpint(sock, >=, 0);
    g_assert_cmpuint(strlen(path), <, sizeof(addr.sun_path));
    strcpy(addr.sun_path, path);
    g_assert_cmpint(connect(sock, (struct sockaddr *)&addr,
                            sizeof(addr)), ==, 0);
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    writel(0x01c10000 + 0x1b0, BIT(8)); /* LTSSM_EN */
    writel(0x64100010, (uint32_t)bar);
    writel(0x64100004, 0x6);
    g_assert_cmphex(readl(bar), ==, 0xf00); /* MHIREGLEN */

    mhi_ctxt(ecabap, 0, 0, ering);
    /* Event ring: host ctxt_wp = last slot (recycle ptr);
     * device writes at ctxt_rp and advances rp only. */
    writel(ecabap + 36, (uint32_t)(ering + 0xff0));
    writel(ecabap + 40, (uint32_t)((ering + 0xff0) >> 32));
    mhi_ctxt(crcbap, 0, 0, cring);
    mhi_ctxt(ecabap, 1, 0, ering1); /* chan data ER */
    writel(ecabap + 44 + 36, (uint32_t)(ering1 + 0xff0));
    writel(ecabap + 44 + 40, (uint32_t)((ering1 + 0xff0) >> 32));
    writel(ecabap + 44 + 8, 4); /* ER1 msivec */
    mhi_ctxt(ccabap, 12, 1, oring); /* outbound */
    mhi_ctxt(ccabap, 13, 2, iring); /* inbound */
    mhi_ctxt(ccabap, 14, 3, rring); /* inbound-coalesced (RSC) */
    writel(ccabap + 12 * 44 + 8, 1); /* erindex 1 */
    writel(ccabap + 13 * 44 + 8, 1);
    writel(ccabap + 14 * 44 + 8, 1);
    /* Posted RSC buffer: START must not drain/complete it. */
    mhi_tre(rring, ibuf, 64, (2u << 16) | BIT(9));
    writel(ccabap + 14 * 44 + 36, (uint32_t)(rring + 16));
    writel(ccabap + 14 * 44 + 40, (uint32_t)((rring + 16) >> 32));
    writel(bar + 0x58, (uint32_t)ccabap);
    writel(bar + 0x5c, (uint32_t)(ccabap >> 32));
    writel(bar + 0x60, (uint32_t)ecabap);
    writel(bar + 0x64, (uint32_t)(ecabap >> 32));
    writel(bar + 0x68, (uint32_t)crcbap);
    writel(bar + 0x6c, (uint32_t)(crcbap >> 32));
    /* MSI cap: ER0 msivec=3, addr in RAM, data 0x360,
     * ctrl enable+MME=5 (run169 guest: 0xdb/0x20000040/0x360). */
    writel(ecabap + 8, 3); /* w2 = msivec */
    writel(0x64100044, (uint32_t)(SCRATCH + 0x16000));
    writel(0x64100048, (uint32_t)((SCRATCH + 0x16000) >> 32));
    writel(0x6410004c, 0x360);
    writel(0x64100040, 0xdb6005);
    writel(bar + 0x38, 2 << 8); /* MHICTRL -> M0 */
    g_assert_cmphex(readl(SCRATCH + 0x16000), ==, 0x363);
    g_assert_cmpuint((readl(bar + 0x48) >> 8) & 0xff, ==, 2);
    /* ER0[0]: STATE_CHANGE (0x20), code = M0 state (2).
     * Mainline common.h mhi_pkt_type; EE is 0x40, TX 0x22,
     * CMD_COMPLETION 0x21 (run163-166 gate was 0x22 EE). */
    g_assert_cmphex((readl(ering + 12) >> 16) & 0xff, ==, 0x20);
    g_assert_cmphex(readl(ering + 8) >> 24, ==, 2);
    /* EE replay on M0 (ee defaults AMSS): ER0[1] EE 0x40. */
    g_assert_cmphex((readl(ering + 16 + 12) >> 16) & 0xff, ==, 0x40);
    g_assert_cmphex(readl(ering + 16 + 8) >> 24, ==, 2);
    g_assert_cmphex(readl(ecabap + 28), ==, (uint32_t)(ering + 32));
    g_assert_cmphex(readl(ecabap + 36), ==, (uint32_t)(ering + 0xff0));

    /* SFR buffer registration (cmd 73, chan 0, 255 B zeroed,
     * run205 mhi_init_sfr) then START chan 12 + 13 + 14. */
    mhi_tre(cring, ibuf + 0x300, 255, 73u << 16);
    mhi_tre(cring + 16, 0, 0, (12u << 24) | (18u << 16));
    mhi_tre(cring + 32, 0, 0, (13u << 24) | (18u << 16));
    mhi_tre(cring + 48, 0, 0, (14u << 24) | (18u << 16));
    writeq(bar + 0x70, cring + 64); /* CRDB */

    /* Outbound payload reaches the peer framed with its chan. */
    memcpy(frame, "qmux-out", 8);
    for (i = 0; i < 8; i++) {
        writeb(obuf + i, frame[i]);
    }
    mhi_tre(oring, obuf, 8, (2u << 16) | BIT(9));
    writeq(bar + 0x400 + 12 * 8, oring + 16); /* CHDB12 */
    g_assert_cmpint(recv(sock, frame, 13, MSG_WAITALL), ==, 13);
    g_assert_cmpuint(frame[3], ==, 9); /* u32be len incl. chan */
    g_assert_cmpuint(frame[4], ==, 12);
    g_assert_cmpmem(frame + 5, 8, "qmux-out", 8);

    /* Inbound frame from the peer lands in the posted TRE. */
    mhi_tre(iring, ibuf, 64, (2u << 16) | BIT(9));
    writeq(bar + 0x400 + 13 * 8, iring + 16); /* CHDB13 */
    frame[0] = frame[1] = frame[2] = 0;
    frame[3] = 9;
    frame[4] = 13;
    memcpy(frame + 5, "qmux-in!", 8);
    g_assert_cmpint(send(sock, frame, 13, 0), ==, 13);
    for (i = 0; i < 200 && readl(ibuf) != 0x78756d71U; i++) {
        g_usleep(10000); /* "qmux" LE */
    }
    g_assert_cmphex(readl(ibuf), ==, 0x78756d71U);
    g_assert_cmpuint(readb(ibuf + 7), ==, '!');
    /* ER0: [2] SFR CC success chan 0, [3,4,5] START CC
     * 0x21 chan 12/13/14 (never chan data ER1, run198);
     * ER1: [0,1] TX_EVENT 0x22 chan 12/13; RSC chan 14
     * ring untouched (rp still at posted TRE). */
    g_assert_cmphex((readl(ering + 32 + 12) >> 16) & 0xff, ==, 0x21);
    g_assert_cmphex(readl(ering + 32 + 12) >> 24, ==, 0);
    g_assert_cmphex(readl(ering + 32 + 8) >> 24, ==, 1);
    g_assert_cmphex((readl(ering + 48 + 12) >> 16) & 0xff, ==, 0x21);
    g_assert_cmphex(readl(ering + 48 + 12) >> 24, ==, 12);
    g_assert_cmphex((readl(ering + 64 + 12) >> 16) & 0xff, ==, 0x21);
    g_assert_cmphex(readl(ering + 64 + 12) >> 24, ==, 13);
    g_assert_cmphex((readl(ering + 80 + 12) >> 16) & 0xff, ==, 0x21);
    g_assert_cmphex(readl(ering + 80 + 12) >> 24, ==, 14);
    g_assert_cmphex((readl(ering1 + 12) >> 16) & 0xff, ==, 0x22);
    g_assert_cmphex(readl(ering1 + 12) >> 24, ==, 12);
    g_assert_cmphex((readl(ering1 + 16 + 12) >> 16) & 0xff, ==, 0x22);
    g_assert_cmphex(readl(ering1 + 16 + 12) >> 24, ==, 13);
    /* Event ptr is the TRE address, not the buffer (guest
     * ring validation drops buffer-address events, run208). */
    g_assert_cmphex(readq(ering1), ==, oring);
    g_assert_cmphex(readq(ering1 + 16), ==, iring);
    g_assert_cmphex(readl(ccabap + 14 * 44 + 28), ==, (uint32_t)rring);
    /* Packet-true inbound: two queued frames fill two TREs,
     * never coalesce into one (QRTR parser length). */
    mhi_tre(iring + 16, ibuf + 0x100, 64, (2u << 16) | BIT(9));
    mhi_tre(iring + 32, ibuf + 0x200, 64, (2u << 16) | BIT(9));
    writeq(bar + 0x400 + 13 * 8, iring + 48); /* CHDB13 */
    frame[3] = 5; /* len incl. chan, 4 B payload */
    frame[4] = 13;
    memcpy(frame + 5, "pkt1", 4);
    memcpy(frame + 9, frame, 5);
    memcpy(frame + 14, "pkt2", 4);
    g_assert_cmpint(send(sock, frame, 18, 0), ==, 18);
    for (i = 0; i < 200 && readl(ibuf + 0x200) != 0x32746b70U; i++) {
        g_usleep(10000); /* "pkt2" LE in second TRE buffer */
    }
    g_assert_cmphex(readl(ibuf + 0x100), ==, 0x31746b70U);
    g_assert_cmphex(readl(ibuf + 0x200), ==, 0x32746b70U);
    /* ER1[2],[3]: TX chan 13, len 4 each. */
    g_assert_cmphex(readl(ering1 + 32 + 12) >> 24, ==, 13);
    g_assert_cmphex(readl(ering1 + 32 + 8) & 0xffff, ==, 4);
    g_assert_cmphex(readl(ering1 + 48 + 8) & 0xffff, ==, 4);
    close(sock);
    qtest_end();
}

/*
 * Apps-SMMU IOVA DMA (run171): ECABAP/ring addresses are
 * IOVAs in the 0x20000000 aperture; the walk must use the
 * guest-programmed CB page tables.  CB5 (arbitrary index:
 * discovery is content-driven), T0SZ=32, one L2 block
 * descriptor mapping IOVA 0x20000000/2M -> SCRATCH.
 */
static void test_mhi_apps_smmu_dma(void)
{
    const uint64_t bar = 0x64300000;
    const uint64_t cb = 0x15080000 + 5 * 0x1000;
    const uint64_t table = SCRATCH + 0x20000;
    const uint64_t ecabap_pa = SCRATCH + 0x4000;
    const uint64_t ering_pa = SCRATCH + 0x10000;
    const uint64_t ecabap_iova = 0x20004000;
    const uint64_t ering_iova = 0x20010000;

    qtest_start("-machine r8q,quirks=pcie2-sdx55-mhi/apps-smmu-mhi-dma "
                "-m 512M -smp 2 -display none");
    writel(0x01c10000 + 0x1b0, BIT(8)); /* LTSSM_EN */
    writel(0x64100010, (uint32_t)bar);
    writel(0x64100004, 0x6);
    g_assert_cmphex(readl(bar), ==, 0xf00);

    /* Page table + CB regs; SCTLR.M still clear.
     * T0SZ=32 is 3 levels (run194): L1[0] -> L2 table,
     * L2[0x100] 2M block IOVA 0x20000000 -> SCRATCH. */
    writeq(table, (SCRATCH + 0x23000) | 3);
    writeq(SCRATCH + 0x23000 + 0x100 * 8, SCRATCH | 1);
    writel(cb + 0x20, (uint32_t)table);     /* TTBR0 */
    writel(cb + 0x24, (uint32_t)(table >> 32));
    writel(cb + 0x30, 32);                  /* TCR T0SZ=32, 4K */

    mhi_ctxt(ecabap_pa, 0, 0, ering_iova);
    writel(ecabap_pa + 36, (uint32_t)(ering_iova + 0xff0));
    writel(ecabap_pa + 40, 0);
    writel(bar + 0x58, 0x20000000); /* CCABAP IOVA (unused here) */
    writel(bar + 0x5c, 0);
    writel(bar + 0x60, (uint32_t)ecabap_iova);
    writel(bar + 0x64, 0);
    writel(bar + 0x68, 0x20008000); /* CRCBAP IOVA */
    writel(bar + 0x6c, 0);

    /* Negative: no enabled CB maps the IOVA, no event. */
    writel(bar + 0x38, 2 << 8); /* M0 */
    g_assert_cmphex(readl(ering_pa + 12), ==, 0);
    g_assert_cmphex(readl(ecabap_pa + 28), ==,
                    (uint32_t)ering_iova);

    /* Enable CB5: M0 state + EE events land at the PA ring,
     * ctxt_rp advances in IOVA space, wp untouched. */
    writel(cb + 0x00, 1); /* SCTLR.M */
    writel(bar + 0x38, 2 << 8);
    g_assert_cmphex((readl(ering_pa + 12) >> 16) & 0xff, ==, 0x20);
    g_assert_cmphex(readl(ering_pa + 8) >> 24, ==, 2);
    g_assert_cmphex((readl(ering_pa + 16 + 12) >> 16) & 0xff,
                    ==, 0x40);
    g_assert_cmphex(readl(ecabap_pa + 28), ==,
                    (uint32_t)(ering_iova + 32));
    g_assert_cmphex(readl(ecabap_pa + 36), ==,
                    (uint32_t)(ering_iova + 0xff0));

    /*
     * MSI doorbell IOVA 0x20000040 maps (same block) to
     * SCRATCH+0x40: the M0 event MSI (msivec 0) writes
     * data 0x360 there.  Program MSI cap then re-enter M0.
     */
    writel(ecabap_pa + 8, 0); /* msivec */
    writel(0x64100044, 0x20000040);
    writel(0x64100048, 0);
    writel(0x6410004c, 0x360);
    writel(0x64100040, 0xdb6005);
    writel(bar + 0x38, 2 << 8);
    g_assert_cmphex(readl(SCRATCH + 0x40), ==, 0x360);

    /*
     * Stream-CB selection (run176/194): SMR71 stream
     * 0x1d01 -> CB6, CB5 disabled; CB6 table maps the
     * same block, MSI write must still land.  Clear SMR
     * and re-enable CB5 for SETSPI below.
     */
    writel(cb + 0x00, 0); /* CB5 SCTLR.M clear */
    writeq(SCRATCH + 0x22000, (SCRATCH + 0x24000) | 3);
    writeq(SCRATCH + 0x24000 + 0x100 * 8, SCRATCH | 1);
    writel(cb + 0x1000 + 0x20, (uint32_t)(SCRATCH + 0x22000));
    writel(cb + 0x1000 + 0x24, 0);
    writel(cb + 0x1000 + 0x30, 32);
    writel(cb + 0x1000 + 0x00, 1);
    writel(0x15000800 + 71 * 4, 0x80001d01); /* SMR71 */
    writel(0x15000c00 + 71 * 4, 0x306);      /* S2CR CB6 */
    writel(SCRATCH + 0x40, 0);
    writel(bar + 0x38, 2 << 8);
    g_assert_cmphex(readl(SCRATCH + 0x40), ==, 0x360);
    writel(0x15000800 + 71 * 4, 0);
    writel(cb + 0x1000 + 0x00, 0);
    writel(cb + 0x00, 1); /* CB5 back for SETSPI below */

    /*
     * SETSPI doorbell: IOVA 0x20200040 -> GICD+0x40 via
     * L2 table + L3 page; data 864 pends INTID 864
     * (edge-configured, enabled).  GICD_ISPENDR27 bit0.
     */
    writeq(SCRATCH + 0x23000 + 0x101 * 8,
           (SCRATCH + 0x21000) | 3);
    writeq(SCRATCH + 0x21000, 0x17a00000 | 0x403);
    writel(0x17a00000, 0x12);        /* GICD_CTLR ARE+Grp1NS */
    writel(0x17a00cd8, 2);           /* ICFGR54: INTID864 edge */
    writel(0x17a0016c, 1);           /* ISENABLER27 bit0 */
    writel(0x64100044, 0x20200040);
    writel(bar + 0x38, 2 << 8);
    g_assert_cmpuint(readl(0x17a0026c) & 1, ==, 1);
    qtest_end();
}

/* GENI I2C SE 0x980000 + MAX77705 VBUS/extcon surface. */
#define GENI_BASE        0x00980000ULL
#define GENI_STATUS      0x040
#define GENI_FW_REV      0x068
#define GENI_TX_LEN      0x26c
#define GENI_RX_LEN      0x270
#define GENI_M_CMD0      0x600
#define GENI_M_CTRL      0x604
#define GENI_M_IRQ_ST    0x610
#define GENI_M_IRQ_EN    0x614
#define GENI_M_IRQ_CLR   0x618
#define GENI_M_IRQ_EN_SET 0x61c
#define GENI_M_IRQ_EN_CLR 0x620
#define GENI_TX_FIFO     0x700
#define GENI_RX_FIFO     0x780
#define GENI_RX_FIFO_ST  0x804
#define GENI_TX_WM       0x80c
#define GENI_RX_WM       0x810
#define GENI_GP_LENGTH   0x910
#define GENI_SE_IRQ_EN   0xe1c
#define GENI_HW_PARAM0   0xe24
#define GENI_IRQ_DONE    BIT(0)
#define GENI_IRQ_ILLEGAL BIT(2)
#define GENI_IRQ_FAILURE BIT(3)
#define GENI_IRQ_CANCEL  BIT(4)
#define GENI_IRQ_GP1     BIT(10)
#define GENI_IRQ_RX_WM   BIT(26)
#define GENI_IRQ_RX_LAST BIT(27)
#define GENI_IRQ_TX_WM   BIT(30)
#define GENI_CMD(op, addr) (((uint32_t)(op) << 27) | \
                            ((uint32_t)(addr) << 9))

static void geni_write_bytes(uint8_t addr, const uint8_t *buf,
                             uint32_t len)
{
    uint32_t i;

    writel(GENI_BASE + GENI_TX_LEN, len);
    writel(GENI_BASE + GENI_RX_LEN, 0);
    writel(GENI_BASE + GENI_M_CMD0, GENI_CMD(1, addr));
    writel(GENI_BASE + GENI_TX_WM, 1);
    g_assert_cmpuint(readl(GENI_BASE + GENI_STATUS) & 1, ==, 1);
    g_assert_cmpuint(readl(GENI_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_TX_WM, ==, GENI_IRQ_TX_WM);
    for (i = 0; i < len; i += 4) {
        uint32_t word = 0, j;

        for (j = 0; j < 4 && i + j < len; j++) {
            word |= (uint32_t)buf[i + j] << (8 * j);
        }
        writel(GENI_BASE + GENI_TX_FIFO, word);
    }
    g_assert_cmpuint(readl(GENI_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_DONE, ==, GENI_IRQ_DONE);
    g_assert_cmpuint(readl(GENI_BASE + GENI_STATUS) & 1, ==, 0);
    g_assert_cmpuint(readl(GENI_BASE + GENI_GP_LENGTH), ==, len);
    writel(GENI_BASE + GENI_TX_WM, 0);
    writel(GENI_BASE + GENI_M_IRQ_CLR,
           GENI_IRQ_DONE | GENI_IRQ_TX_WM);
}

/* WRITE_READ one register-pointer byte, read len <= 4 bytes. */
static uint32_t geni_read_reg(uint8_t addr, uint8_t reg, uint32_t len)
{
    uint32_t word, i;

    writel(GENI_BASE + GENI_TX_LEN, 1);
    writel(GENI_BASE + GENI_RX_LEN, len);
    writel(GENI_BASE + GENI_M_CMD0, GENI_CMD(3, addr));
    writel(GENI_BASE + GENI_TX_WM, 1);
    writel(GENI_BASE + GENI_TX_FIFO, reg);
    writel(GENI_BASE + GENI_TX_WM, 0);
    /* Run123: watermark 15, RX <= 4 bytes: RX_LAST only,
     * RX_WATERMARK must not latch (IRQ storm otherwise). */
    writel(GENI_BASE + GENI_RX_WM, 15);
    g_assert_cmpuint(readl(GENI_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_RX_WM, ==, 0);
    g_assert_cmpuint(readl(GENI_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_RX_LAST, ==, GENI_IRQ_RX_LAST);
    /* Run125: CMD_DONE latches with RX ready, before drain;
     * stock driver drains only on CMD_DONE. */
    g_assert_cmpuint(readl(GENI_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_DONE, ==, GENI_IRQ_DONE);
    /* Run126: RX_LAST edge-latched; clear stays clear
     * while FIFO undrained (no IRQ storm). */
    writel(GENI_BASE + GENI_M_IRQ_CLR, GENI_IRQ_RX_LAST);
    g_assert_cmpuint(readl(GENI_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_RX_LAST, ==, 0);
    writel(GENI_BASE + GENI_RX_WM, 0);
    g_assert_cmpuint(readl(GENI_BASE + GENI_RX_FIFO_ST) &
                     0x1ffffff, ==, (len + 3) / 4);
    word = readl(GENI_BASE + GENI_RX_FIFO);
    for (i = 4; i < len; i += 4) {
        word |= readl(GENI_BASE + GENI_RX_FIFO) << (8 * i);
    }
    g_assert_cmpuint(readl(GENI_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_DONE, ==, GENI_IRQ_DONE);
    g_assert_cmpuint(readl(GENI_BASE + GENI_GP_LENGTH), ==, 1 + len);
    writel(GENI_BASE + GENI_M_IRQ_CLR,
           GENI_IRQ_DONE | GENI_IRQ_RX_WM | GENI_IRQ_RX_LAST);
    return word;
}

/* Stage 109: QUPV3 wrappers are ACK register files with
 * first-touch trace (were LOG_UNIMP-only stubs); GCC trace
 * shares the path.  Wrapper writes must stick, untouched
 * offsets read 0. */
static void test_qupv3_wrapper_trace(void)
{
    qtest_start("-machine r8q");
    g_assert_cmphex(readl(0x009c0000), ==, 0);
    writel(0x009c0000, 0x5a5a1234);
    g_assert_cmphex(readl(0x009c0000), ==, 0x5a5a1234);
    writel(0x008c0010, 0x1);
    g_assert_cmphex(readl(0x008c0010), ==, 0x1);
    writel(0x00ac0010, 0x2);
    g_assert_cmphex(readl(0x00ac0010), ==, 0x2);
    /* GCC window still answers through the trace wrapper. */
    g_assert_cmphex(readl(0x00100000 + 0x89004) & 0x80000000U,
                    ==, 0x80000000U);
    qtest_end();
}

static void test_max77705_vbus_extcon(void)
{
    uint32_t irq_mask = GENI_IRQ_DONE | GENI_IRQ_ILLEGAL |
                        GENI_IRQ_FAILURE | GENI_IRQ_CANCEL |
                        GENI_IRQ_GP1 | GENI_IRQ_RX_WM |
                        GENI_IRQ_RX_LAST | GENI_IRQ_TX_WM;
    uint32_t v;

    /* Quirk off: no GENI identity at 0x980000. */
    qtest_start("-machine r8q,quirks=none "
                "-m 512M -smp 2 -display none");
    g_assert_cmphex(readl(GENI_BASE + GENI_FW_REV), ==, 0);
    g_assert_cmphex(readl(GENI_BASE + GENI_HW_PARAM0), ==, 0);
    qtest_end();

    qtest_start("-machine r8q,quirks=max77705-vbus-extcon/max77705-muic-charger/pm8150l-gpio-identity/spmi-arbiter-irq "
                "-m 512M -smp 2 -display none");
    /* GENI identity: I2C protocol, FIFO width/depth. */
    g_assert_cmpuint((readl(GENI_BASE + GENI_FW_REV) >> 8) &
                     0xff, ==, 3);
    g_assert_cmphex(readl(GENI_BASE + GENI_HW_PARAM0), ==,
                    (4u << 24) | (16u << 16));
    g_assert_cmpuint(readl(GENI_BASE + GENI_SE_IRQ_EN) & BIT(2),
                     ==, BIT(2));
    /* IRQ enable set/clear registers. */
    writel(GENI_BASE + GENI_M_IRQ_EN_SET, irq_mask);
    g_assert_cmphex(readl(GENI_BASE + GENI_M_IRQ_EN), ==,
                    irq_mask);
    writel(GENI_BASE + GENI_M_IRQ_EN_CLR, GENI_IRQ_GP1);
    g_assert_cmpuint(readl(GENI_BASE + GENI_M_IRQ_EN) &
                     GENI_IRQ_GP1, ==, 0);
    writel(GENI_BASE + GENI_M_IRQ_EN_SET, GENI_IRQ_GP1);

    /*
     * Charger status block: INT_OK/DETAILS_00..DTLS_03 read
     * as VBUS valid + full (observed Samsung dump values).
     */
    writel(GENI_BASE + GENI_TX_LEN, 1);
    writel(GENI_BASE + GENI_RX_LEN, 5);
    writel(GENI_BASE + GENI_M_CMD0, GENI_CMD(3, 0x66));
    writel(GENI_BASE + GENI_TX_WM, 1);
    g_assert_cmpuint(readl(GENI_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_TX_WM, ==, GENI_IRQ_TX_WM);
    writel(GENI_BASE + GENI_TX_FIFO, 0xb2);
    writel(GENI_BASE + GENI_TX_WM, 0);
    v = readl(GENI_BASE + GENI_RX_FIFO_ST);
    g_assert_cmpuint(v & 0x1ffffff, ==, 2);
    g_assert_cmpuint(v & BIT(31), ==, 0); /* not last word */
    g_assert_cmphex(readl(GENI_BASE + GENI_RX_FIFO), ==,
                    0x0038e0df);
    v = readl(GENI_BASE + GENI_RX_FIFO_ST);
    g_assert_cmpuint(v & 0x1ffffff, ==, 1);
    g_assert_cmpuint(v & BIT(31), ==, BIT(31)); /* RX_LAST */
    g_assert_cmphex(readl(GENI_BASE + GENI_RX_FIFO), ==, 0xff);
    g_assert_cmpuint(readl(GENI_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_DONE, ==, GENI_IRQ_DONE);
    g_assert_cmpuint(readl(GENI_BASE + GENI_GP_LENGTH), ==, 6);
    /* SPI 0x259 (INTID 633) pending at the GIC distributor. */
    g_assert_cmpuint(readl(GIC_DIST_BASE + 0x24c) & BIT(25),
                     ==, BIT(25));
    writel(GENI_BASE + GENI_M_IRQ_CLR,
           GENI_IRQ_DONE | GENI_IRQ_RX_WM | GENI_IRQ_RX_LAST);
    g_assert_cmpuint(readl(GIC_DIST_BASE + 0x24c) & BIT(25),
                     ==, 0);

    /* PMICID1 0x05 + PMICREV PASS3 (stock probe pair);
     * INTSRC latched CHG|USBC, W1C clears. */
    /*
     * Kernel form (run145): WRITE pointer byte with
     * STOP_STRETCH params bit2 and stale RX_LEN=2, then a
     * separate READ opcode.  Bit2 is not a combined-read
     * trigger: consuming RX on the WRITE ate PMICID1/REV
     * and the READ returned MAINCTRL1=0, so stock probe
     * read pmic_id:0 pmic_rev:0 and exited before cells.
     */
    writel(GENI_BASE + GENI_TX_LEN, 1);
    writel(GENI_BASE + GENI_RX_LEN, 2);
    writel(GENI_BASE + GENI_M_CMD0,
           GENI_CMD(1, 0x66) | BIT(2));
    writel(GENI_BASE + GENI_TX_FIFO, 0x00);
    g_assert_cmpuint(readl(GENI_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_DONE, ==, GENI_IRQ_DONE);
    writel(GENI_BASE + GENI_M_IRQ_CLR, GENI_IRQ_DONE);
    writel(GENI_BASE + GENI_RX_LEN, 1);
    writel(GENI_BASE + GENI_M_CMD0, GENI_CMD(2, 0x66));
    g_assert_cmphex(readl(GENI_BASE + GENI_RX_FIFO) & 0xff,
                    ==, 5);
    writel(GENI_BASE + GENI_M_IRQ_CLR,
           GENI_IRQ_DONE | GENI_IRQ_RX_LAST);
    g_assert_cmphex(geni_read_reg(0x66, 0x00, 1) & 0xff, ==, 5);
    g_assert_cmphex(geni_read_reg(0x66, 0x01, 1) & 0xff, ==, 3);
    /* MUIC FW rev/minor match PASS3 embedded header so
     * Samsung fw_update exits without flashing. */
    g_assert_cmphex(geni_read_reg(0x25, 0x01, 1) & 0xff, ==, 0x29);
    g_assert_cmphex(geni_read_reg(0x25, 0x09, 1) & 0xff, ==, 0x00);
    g_assert_cmphex(geni_read_reg(0x66, 0x22, 1) & 0xff, ==,
                    0x09);
    /* MAX77705 INT -> PM8150L gpio11 -> SPMI arbiter:
     * masked at seed (gpio high), unmasking INTSRC pulls
     * gpio11 low and latches QPNPINT bit0; EN_SET +
     * ACC_ENABLE surface it in IRQ_STATUS/owner bitmap. */
    spmi_map(4, 0xca);
    g_assert_cmphex(spmi_read(0x08, 1) & 0xff, ==, 0x81);
    geni_write_bytes(0x66, (const uint8_t[]){ 0x23, 0xf6 }, 2);
    g_assert_cmphex(spmi_read(0x08, 1) & 0xff, ==, 0x80);
    g_assert_cmphex(spmi_read(0x18, 1) & 0x01, ==, 0x01);
    spmi_write(0x15, 0x01, 1); /* EN_SET irq0 */
    writel(SPMI_APID + SPMI_CH * 0x10000 + 0x100, 1);
    g_assert_cmpuint(readl(SPMI_APID + SPMI_CH * 0x10000 + 0x104),
                     ==, 0x01);
    g_assert_cmpuint(readl(SPMI_EE_PIC), ==, 1u << SPMI_CH);
    geni_write_bytes(0x66, (const uint8_t[]){ 0x22, 0x09 }, 2);
    g_assert_cmphex(geni_read_reg(0x66, 0x22, 1) & 0xff, ==, 0);
    g_assert_cmphex(spmi_read(0x08, 1) & 0xff, ==, 0x81);
    spmi_write(0x14, 0x01, 1); /* LATCHED_CLR */
    g_assert_cmpuint(readl(SPMI_APID + SPMI_CH * 0x10000 + 0x104),
                     ==, 0);
    g_assert_cmpuint(readl(SPMI_EE_PIC), ==, 0);

    /* Config registers store; status registers are read-only. */
    geni_write_bytes(0x66, (const uint8_t[]){ 0xb7, 0x15 }, 2);
    g_assert_cmphex(geni_read_reg(0x66, 0xb7, 1) & 0xff, ==,
                    0x15);
    geni_write_bytes(0x66, (const uint8_t[]){ 0xb7, 0x14 }, 2);
    geni_write_bytes(0x66, (const uint8_t[]){ 0xb2, 0x00 }, 2);
    g_assert_cmphex(geni_read_reg(0x66, 0xb2, 1) & 0xff, ==,
                    0xdf);

    /* Plain READ from the latched pointer. */
    geni_write_bytes(0x66, (const uint8_t[]){ 0xb2 }, 1);
    writel(GENI_BASE + GENI_RX_LEN, 4);
    writel(GENI_BASE + GENI_M_CMD0, GENI_CMD(2, 0x66));
    g_assert_cmphex(readl(GENI_BASE + GENI_RX_FIFO), ==,
                    0x0038e0df);
    g_assert_cmpuint(readl(GENI_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_DONE, ==, GENI_IRQ_DONE);
    writel(GENI_BASE + GENI_M_IRQ_CLR,
           GENI_IRQ_DONE | GENI_IRQ_RX_WM | GENI_IRQ_RX_LAST);

    /* Fuel gauge SOCREP 100.00% at inferred 0x36. */
    g_assert_cmphex(geni_read_reg(0x36, 0x06, 2) & 0xffff, ==,
                    0x0064);

    /* MUIC status seed: FW PASS3, VBUS 5V, SDP, UIADC open. */
    g_assert_cmphex(geni_read_reg(0x25, 0x01, 1) & 0xff, ==,
                    0x29);
    g_assert_cmphex(geni_read_reg(0x25, 0x06, 1) & 0xff, ==,
                    0x27);
    g_assert_cmphex(geni_read_reg(0x25, 0x08, 1) & 0xff, ==,
                    0x81);
    g_assert_cmphex(geni_read_reg(0x25, 0x0a, 1) & 0xff, ==,
                    0x51); /* CC1|CCI_500mA|cc_SINK */
    /* MUIC 0x25 + charger 0x69 stored regfiles (run115). */
    geni_write_bytes(0x25, (const uint8_t[]){ 0x10, 0xa5 }, 2);
    g_assert_cmphex(geni_read_reg(0x25, 0x10, 1) & 0xff, ==,
                    0xa5);
    geni_write_bytes(0x69, (const uint8_t[]){ 0xb7, 0x14 }, 2);
    /* Opcode 0x56: AP_DATAOUT write + END completes with
     * echo at AP_DATAIN0 and APCmdResI latched (read-clear). */
    geni_write_bytes(0x25, (const uint8_t[]){ 0x21, 0x56, 0x07 }, 3);
    geni_write_bytes(0x25, (const uint8_t[]){ 0x41, 0x00 }, 2);
    g_assert_cmphex(geni_read_reg(0x25, 0x51, 1) & 0xff, ==, 0x56);
    g_assert_cmphex(geni_read_reg(0x25, 0x02, 1) & 0xff, ==, 0xa2);
    g_assert_cmphex(geni_read_reg(0x25, 0x02, 1) & 0xff, ==, 0x00);
    g_assert_cmphex(geni_read_reg(0x69, 0xb7, 1) & 0xff, ==,
                    0x14);

    /* ADDR_ONLY ACKs 0x66, NACKs unclaimed 0x10. */
    writel(GENI_BASE + GENI_M_CMD0, GENI_CMD(4, 0x66));
    g_assert_cmpuint(readl(GENI_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_DONE, ==, GENI_IRQ_DONE);
    writel(GENI_BASE + GENI_M_IRQ_CLR, GENI_IRQ_DONE);
    writel(GENI_BASE + GENI_TX_LEN, 1);
    writel(GENI_BASE + GENI_M_CMD0, GENI_CMD(1, 0x10));
    v = readl(GENI_BASE + GENI_M_IRQ_ST);
    g_assert_cmpuint(v & GENI_IRQ_GP1, ==, GENI_IRQ_GP1);
    g_assert_cmpuint(v & GENI_IRQ_FAILURE, ==, GENI_IRQ_FAILURE);
    g_assert_cmpuint(v & GENI_IRQ_DONE, ==, 0);
    g_assert_cmpuint(readl(GENI_BASE + GENI_GP_LENGTH), ==, 0);
    g_assert_cmpuint(readl(GENI_BASE + GENI_STATUS) & 1, ==, 0);
    writel(GENI_BASE + GENI_M_IRQ_CLR,
           GENI_IRQ_GP1 | GENI_IRQ_FAILURE);

    /* Illegal opcode and cancel are truthful. */
    writel(GENI_BASE + GENI_M_CMD0, GENI_CMD(5, 0x66));
    v = readl(GENI_BASE + GENI_M_IRQ_ST);
    g_assert_cmpuint(v & GENI_IRQ_ILLEGAL, ==, GENI_IRQ_ILLEGAL);
    writel(GENI_BASE + GENI_M_IRQ_CLR,
           GENI_IRQ_ILLEGAL | GENI_IRQ_FAILURE);
    writel(GENI_BASE + GENI_TX_LEN, 4);
    writel(GENI_BASE + GENI_M_CMD0, GENI_CMD(1, 0x66));
    writel(GENI_BASE + GENI_TX_WM, 1);
    writel(GENI_BASE + GENI_M_CTRL, BIT(2)); /* cancel */
    v = readl(GENI_BASE + GENI_M_IRQ_ST);
    g_assert_cmpuint(v & GENI_IRQ_CANCEL, ==, GENI_IRQ_CANCEL);
    g_assert_cmpuint(readl(GENI_BASE + GENI_STATUS) & 1, ==, 0);
    writel(GENI_BASE + GENI_TX_WM, 0);
    writel(GENI_BASE + GENI_M_IRQ_CLR,
           GENI_IRQ_CANCEL | GENI_IRQ_TX_WM);

    /* SoC reset: GENI clears, MAX77705 VBUS state retained. */
    qtest_system_reset(global_qtest);
    g_assert_cmphex(readl(GENI_BASE + GENI_M_IRQ_EN), ==, 0);
    writel(GENI_BASE + GENI_M_IRQ_EN_SET, irq_mask);
    g_assert_cmphex(geni_read_reg(0x66, 0xb2, 1) & 0xff, ==,
                    0xdf);
    qtest_end();
}

/* Touch SE5 (stage 217): slave-set dispatch, NACK/ACK-id. */
#define GENI_SE5_BASE 0x00994000ULL

static uint32_t se5_cmd(uint32_t op, uint8_t addr)
{
    writel(GENI_SE5_BASE + GENI_M_CMD0, GENI_CMD(op, addr));
    return readl(GENI_SE5_BASE + GENI_M_IRQ_ST);
}

static void se5_write_read(uint8_t addr, const uint8_t *tx,
                           uint32_t txlen, uint8_t *rx,
                           uint32_t rxlen)
{
    uint32_t i;

    writel(GENI_SE5_BASE + GENI_TX_LEN, txlen);
    writel(GENI_SE5_BASE + GENI_RX_LEN, rxlen);
    /* Guest RX watermark (run283): 15 words.  The stock
     * handler drains RX only on WATERMARK|LAST, so LAST
     * must latch even when the read is several words
     * (16-byte FTS event) below the watermark. */
    writel(GENI_SE5_BASE + GENI_RX_WM, 15);
    writel(GENI_SE5_BASE + GENI_M_CMD0, GENI_CMD(3, addr));
    for (i = 0; i < txlen; i += 4) {
        uint32_t word = 0, j;

        for (j = 0; j < 4 && i + j < txlen; j++) {
            word |= (uint32_t)tx[i + j] << (8 * j);
        }
        writel(GENI_SE5_BASE + GENI_TX_FIFO, word);
    }
    g_assert_cmpuint(readl(GENI_SE5_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_DONE, ==, GENI_IRQ_DONE);
    if (rxlen) {
        g_assert_cmpuint(readl(GENI_SE5_BASE + GENI_M_IRQ_ST) &
                         GENI_IRQ_RX_LAST, ==, GENI_IRQ_RX_LAST);
        if ((rxlen + 3) / 4 < 15) {
            g_assert_cmpuint(readl(GENI_SE5_BASE +
                                   GENI_M_IRQ_ST) &
                             GENI_IRQ_RX_WM, ==, 0);
        }
    }
    for (i = 0; i < rxlen; i += 4) {
        uint32_t word = readl(GENI_SE5_BASE + GENI_RX_FIFO);
        uint32_t j;

        for (j = 0; j < 4 && i + j < rxlen; j++) {
            rx[i + j] = word >> (8 * j);
        }
    }
    writel(GENI_SE5_BASE + GENI_M_IRQ_CLR,
           GENI_IRQ_DONE | GENI_IRQ_RX_LAST | GENI_IRQ_RX_WM);
}

static void test_tsp_se5_i2c(void)
{
    uint8_t rx[8];

    /* Quirk off: no GENI identity at SE5. */
    qtest_start("-machine r8q,quirks=none "
                "-m 512M -smp 2 -display none");
    g_assert_cmphex(readl(GENI_SE5_BASE + GENI_FW_REV), ==, 0);
    qtest_end();

    /* NACK set: both dual-source addresses absent, TLMM
     * implied (gpio92 drive/readback, gpio15 idle low). */
    qtest_start("-machine r8q,quirks=tsp-se5-i2c "
                "-m 512M -smp 2 -display none");
    g_assert_cmpuint((readl(GENI_SE5_BASE + GENI_FW_REV) >> 8) &
                     0xff, ==, 3);
    g_assert_cmpuint(se5_cmd(4, 0x20) & GENI_IRQ_GP1, ==,
                     GENI_IRQ_GP1);
    writel(GENI_SE5_BASE + GENI_M_IRQ_CLR,
           GENI_IRQ_GP1 | GENI_IRQ_FAILURE);
    g_assert_cmpuint(se5_cmd(4, 0x49) & GENI_IRQ_GP1, ==,
                     GENI_IRQ_GP1);
    writel(GENI_SE5_BASE + GENI_M_IRQ_CLR,
           GENI_IRQ_GP1 | GENI_IRQ_FAILURE);
    writel(0x0f000000 + 92 * 0x1000, BIT(9));
    writel(0x0f000000 + 92 * 0x1000 + 4, BIT(1));
    g_assert_cmpuint(readl(0x0f000000 + 92 * 0x1000 + 4) & 2,
                     ==, 2);
    g_assert_cmpuint(readl(0x0f000000 + 15 * 0x1000 + 4) & 1,
                     ==, 0);
    qtest_end();

    /* STM ACK-id: FTS_ID0/ID1 at device-id + hw-id reads,
     * Zinitix still NACK. */
    qtest_start("-machine r8q,quirks=tsp-se5-stm "
                "-m 512M -smp 2 -display none");
    se5_write_read(0x49, (const uint8_t[]){ 0x22 }, 1, rx, 5);
    g_assert_cmphex(rx[2], ==, 0x48);
    g_assert_cmphex(rx[3], ==, 0x36);
    se5_write_read(0x49,
                   (const uint8_t[]){ 0xfa, 0x20, 0, 0, 0 },
                   5, rx, 8);
    g_assert_cmphex(rx[0], ==, 0x36);
    g_assert_cmphex(rx[1], ==, 0x48);
    g_assert_cmpuint(se5_cmd(4, 0x20) & GENI_IRQ_GP1, ==,
                     GENI_IRQ_GP1);
    qtest_end();

    /* Zinitix ACK-id: vendor-id reg 0x001c LE read succeeds
     * (zero/unverified), STM still NACK. */
    qtest_start("-machine r8q,quirks=tsp-se5-zinitix "
                "-m 512M -smp 2 -display none");
    se5_write_read(0x20, (const uint8_t[]){ 0x1c, 0x00 },
                   2, rx, 2);
    g_assert_cmphex(rx[0], ==, 0);
    g_assert_cmphex(rx[1], ==, 0);
    g_assert_cmpuint(se5_cmd(4, 0x49) & GENI_IRQ_GP1, ==,
                     GENI_IRQ_GP1);
    qtest_end();
}

/* Touch protocol slices + DSI panel-ID surface. */
static void se5_write(uint8_t addr, const uint8_t *tx,
                      uint32_t txlen)
{
    uint32_t i;

    writel(GENI_SE5_BASE + GENI_TX_LEN, txlen);
    writel(GENI_SE5_BASE + GENI_RX_LEN, 0);
    writel(GENI_SE5_BASE + GENI_M_CMD0, GENI_CMD(1, addr));
    for (i = 0; i < txlen; i += 4) {
        uint32_t word = 0, j;

        for (j = 0; j < 4 && i + j < txlen; j++) {
            word |= (uint32_t)tx[i + j] << (8 * j);
        }
        writel(GENI_SE5_BASE + GENI_TX_FIFO, word);
    }
    g_assert_cmpuint(readl(GENI_SE5_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_DONE, ==, GENI_IRQ_DONE);
    writel(GENI_SE5_BASE + GENI_M_IRQ_CLR, GENI_IRQ_DONE);
}

static void se5_read(uint8_t addr, uint8_t *rx, uint32_t rxlen)
{
    uint32_t i;

    writel(GENI_SE5_BASE + GENI_TX_LEN, 0);
    writel(GENI_SE5_BASE + GENI_RX_LEN, rxlen);
    writel(GENI_SE5_BASE + GENI_RX_WM, 15);
    writel(GENI_SE5_BASE + GENI_M_CMD0, GENI_CMD(2, addr));
    g_assert_cmpuint(readl(GENI_SE5_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_DONE, ==, GENI_IRQ_DONE);
    if (rxlen) {
        g_assert_cmpuint(readl(GENI_SE5_BASE + GENI_M_IRQ_ST) &
                         GENI_IRQ_RX_LAST, ==, GENI_IRQ_RX_LAST);
    }
    for (i = 0; i < rxlen; i += 4) {
        uint32_t word = readl(GENI_SE5_BASE + GENI_RX_FIFO);
        uint32_t j;

        for (j = 0; j < 4 && i + j < rxlen; j++) {
            rx[i + j] = word >> (8 * j);
        }
    }
    writel(GENI_SE5_BASE + GENI_M_IRQ_CLR,
           GENI_IRQ_DONE | GENI_IRQ_RX_LAST | GENI_IRQ_RX_WM);
}

static int tsp_inject_connect(const char *path)
{
    struct sockaddr_un un = { .sun_family = AF_UNIX };
    int fd, i;

    g_strlcpy(un.sun_path, path, sizeof(un.sun_path));
    for (i = 0; i < 100; i++) {
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        g_assert_cmpint(fd, >=, 0);
        if (connect(fd, (struct sockaddr *)&un,
                    sizeof(un)) == 0) {
            return fd;
        }
        close(fd);
        usleep(10000);
    }
    g_assert_not_reached();
}

static void tsp_inject_send(int fd, const char *line)
{
    g_assert_cmpint(write(fd, line, strlen(line)), ==,
                    (int)strlen(line));
    /* Let the chardev handler run: poll TLMM gpio15 low. */
    {
        int i;

        for (i = 0; i < 200; i++) {
            if (!(readl(0x0f000000 + 15 * 0x1000 + 4) & 1)) {
                return;
            }
            usleep(5000);
        }
    }
    g_assert_not_reached();
}

static void test_tsp_stm_protocol(void)
{
    uint8_t rx[32];
    int fd;

    unlink("/tmp/r8q-tsp-stm.sock");
    qtest_start("-machine r8q,quirks=max77705-vbus-extcon/tsp-se5-stm "
                "-chardev socket,id=tsp,path=/tmp/r8q-tsp-stm.sock,"
                "server=on,wait=off "
                "-global sm8250-geni-i2c.tsp-chardev=tsp "
                "-m 512M -smp 2 -display none");
    /* Power-on READY queued: gpio15 asserted low. */
    g_assert_cmpuint(readl(0x0f000000 + 15 * 0x1000 + 4) & 1,
                     ==, 0);
    /* fts_init flush read pops READY (eid1/stype2/id0). */
    se5_write_read(0x49, (const uint8_t[]){ 0x00 }, 1, rx, 16);
    g_assert_cmphex(rx[0], ==, 0x09);
    g_assert_cmphex(rx[1], ==, 0);
    g_assert_cmpuint(readl(0x0f000000 + 15 * 0x1000 + 4) & 1,
                     ==, 1);
    /* Corruption check: reset write, CRC status 0, READY. */
    se5_write(0x49, (const uint8_t[]){
              0xfa, 0x20, 0, 0, 0x24, 0x81 }, 6);
    se5_write_read(0x49, (const uint8_t[]){
                   0xfa, 0x20, 0, 0, 0x78 }, 5, rx, 1);
    g_assert_cmphex(rx[0], ==, 0);
    se5_write_read(0x49, (const uint8_t[]){ 0x60 }, 1, rx, 16);
    g_assert_cmphex(rx[0], ==, 0x09);
    /* Version: maximal fw/config/main, ic_name 0xff. */
    se5_write_read(0x49, (const uint8_t[]){ 0x24 }, 1, rx, 9);
    g_assert_cmphex(rx[0], ==, 0xff);
    g_assert_cmphex(rx[7], ==, 0xff);
    /* Echo events: calibration, scanmode, clear-all. */
    se5_write(0x49, (const uint8_t[]){ 0x13 }, 1);
    se5_write_read(0x49, (const uint8_t[]){ 0x60 }, 1, rx, 16);
    g_assert_cmphex(rx[0], ==, 0x43);
    g_assert_cmphex(rx[1], ==, 0x01);
    g_assert_cmphex(rx[2], ==, 0x13);
    se5_write(0x49, (const uint8_t[]){ 0xa0, 0x00, 0x01 }, 3);
    se5_write_read(0x49, (const uint8_t[]){ 0x60 }, 1, rx, 16);
    g_assert_cmphex(rx[2], ==, 0xa0);
    g_assert_cmphex(rx[4], ==, 0x01);
    /* Sysinfo request echoes; A6 window reads back NVM. */
    se5_write(0x49, (const uint8_t[]){ 0xa4, 0x06, 0x01 }, 3);
    se5_write_read(0x49, (const uint8_t[]){ 0x60 }, 1, rx, 16);
    g_assert_cmphex(rx[2], ==, 0xa4);
    se5_write(0x49, (const uint8_t[]){
              0xc7, 0x01, 0x05, 0xaa, 0xbb }, 5);
    se5_write_read(0x49, (const uint8_t[]){
                   0xa6, 0x00, 0x05 }, 3, rx, 2);
    g_assert_cmphex(rx[0], ==, 0xaa);
    g_assert_cmphex(rx[1], ==, 0xbb);
    /* Sponge window store/readback. */
    se5_write(0x49, (const uint8_t[]){
              0xaa, 0x00, 0x10, 0x5a }, 4);
    se5_write_read(0x49, (const uint8_t[]){
                   0xaa, 0x00, 0x10 }, 3, rx, 1);
    g_assert_cmphex(rx[0], ==, 0x5a);
    /* Clear-all echoes, queue then empty, gpio15 high. */
    se5_write(0x49, (const uint8_t[]){ 0x62 }, 1);
    se5_write_read(0x49, (const uint8_t[]){ 0x60 }, 1, rx, 16);
    g_assert_cmphex(rx[2], ==, 0x62);
    se5_write_read(0x49, (const uint8_t[]){ 0x60 }, 1, rx, 16);
    g_assert_cmphex(rx[0], ==, 0);
    g_assert_cmpuint(readl(0x0f000000 + 15 * 0x1000 + 4) & 1,
                     ==, 1);
    /* Injection: tap queues press+release coordinate
     * records in 0xfff space, left_event counts down. */
    fd = tsp_inject_connect("/tmp/r8q-tsp-stm.sock");
    tsp_inject_send(fd, "tap 540 1200\n");
    se5_write_read(0x49, (const uint8_t[]){ 0x61 }, 1, rx, 32);
    g_assert_cmphex(rx[0] >> 6, ==, 1); /* press */
    g_assert_cmphex(rx[7] & 0x1f, ==, 1); /* one left */
    g_assert_cmpuint((rx[1] << 4) | (rx[3] >> 4), ==,
                     540 * 0xfff / 1079);
    g_assert_cmpuint((rx[2] << 4) | (rx[3] & 0xf), ==,
                     1200 * 0xfff / 2399);
    g_assert_cmphex(rx[16] >> 6, ==, 3); /* release */
    g_assert_cmphex(rx[16 + 7] & 0x1f, ==, 0);
    g_assert_cmpuint(readl(0x0f000000 + 15 * 0x1000 + 4) & 1,
                     ==, 1);
    close(fd);
    qtest_end();
    unlink("/tmp/r8q-tsp-stm.sock");
}

static void test_tsp_zinitix_protocol(void)
{
    uint8_t rx[16];
    int fd;

    unlink("/tmp/r8q-tsp-zt.sock");
    qtest_start("-machine r8q,quirks=tsp-se5-zinitix "
                "-chardev socket,id=tsp,path=/tmp/r8q-tsp-zt.sock,"
                "server=on,wait=off "
                "-global sm8250-geni-i2c.tsp-chardev=tsp "
                "-m 512M -smp 2 -display none");
    /* Idle high, no report pending. */
    g_assert_cmpuint(readl(0x0f000000 + 15 * 0x1000 + 4) & 1,
                     ==, 1);
    /* Power sequence: checksum CORRECT_CHECK_SUM. */
    se5_write_read(0x20, (const uint8_t[]){ 0x2c, 0x01 },
                   2, rx, 2);
    g_assert_cmphex(rx[0], ==, 0xaa);
    g_assert_cmphex(rx[1], ==, 0x55);
    /* ic_version_check: vendor, minor, chip-revision. */
    se5_write_read(0x20, (const uint8_t[]){ 0x1c, 0x00 },
                   2, rx, 2);
    g_assert_cmphex(rx[0], ==, 0);
    se5_write_read(0x20, (const uint8_t[]){ 0x21, 0x01 },
                   2, rx, 2);
    g_assert_cmphex(rx[0], ==, 0xff);
    g_assert_cmphex(rx[1], ==, 0xff);
    se5_write_read(0x20, (const uint8_t[]){ 0x11, 0x00 },
                   2, rx, 8);
    g_assert_cmphex(rx[2], ==, 0xff); /* fw_version 0x00ff */
    g_assert_cmphex(rx[3], ==, 0x00);
    g_assert_cmphex(rx[4], ==, 0xff); /* reg_data_version */
    /* EEPROM info zero: no hw-calibration bit. */
    se5_write_read(0x20, (const uint8_t[]){ 0x18, 0x00 },
                   2, rx, 2);
    g_assert_cmphex(rx[0], ==, 0);
    /* Node counts y=16 x=34 (init_touch read). */
    se5_write_read(0x20, (const uint8_t[]){ 0x60, 0x00 },
                   2, rx, 4);
    g_assert_cmphex(rx[0], ==, 16);
    g_assert_cmphex(rx[2], ==, 34);
    /* mini_init: swreset, touch mode, clear-int x1. */
    se5_write(0x20, (const uint8_t[]){ 0x00, 0x00 }, 2);
    se5_write(0x20, (const uint8_t[]){
              0x10, 0x00, 0x00, 0x00 }, 4);
    se5_write(0x20, (const uint8_t[]){ 0x03, 0x00 }, 2);
    /* Sponge write/sync/read round-trip. */
    se5_write(0x20, (const uint8_t[]){
              0x03, 0xa4, 0x00, 0x00, 0x02, 0x00,
              0x34, 0x12 }, 8);
    se5_write(0x20, (const uint8_t[]){ 0x04, 0xa4 }, 2);
    se5_write(0x20, (const uint8_t[]){
              0x02, 0xa4, 0x00, 0x00, 0x02, 0x00 }, 6);
    se5_write(0x20, (const uint8_t[]){ 0x02, 0xa4 }, 2);
    se5_read(0x20, rx, 2);
    g_assert_cmphex(rx[0], ==, 0x34);
    g_assert_cmphex(rx[1], ==, 0x12);
    /* Injection: tap queues press then release frames;
     * clear-int pops each, gpio15 re-asserts between. */
    fd = tsp_inject_connect("/tmp/r8q-tsp-zt.sock");
    tsp_inject_send(fd, "tap 540 1200\n");
    se5_write_read(0x20, (const uint8_t[]){ 0x00, 0x02 },
                   2, rx, 16);
    g_assert_cmphex(rx[0] >> 6, ==, 1); /* press */
    g_assert_cmpuint((rx[1] << 4) | (rx[3] >> 4), ==, 540);
    g_assert_cmpuint((rx[2] << 4) | (rx[3] & 0xf), ==, 1200);
    se5_write(0x20, (const uint8_t[]){ 0x03, 0x00 }, 2);
    g_assert_cmpuint(readl(0x0f000000 + 15 * 0x1000 + 4) & 1,
                     ==, 0); /* release still pending */
    se5_write_read(0x20, (const uint8_t[]){ 0x00, 0x02 },
                   2, rx, 16);
    g_assert_cmphex(rx[0] >> 6, ==, 3); /* release */
    se5_write(0x20, (const uint8_t[]){ 0x03, 0x00 }, 2);
    g_assert_cmpuint(readl(0x0f000000 + 15 * 0x1000 + 4) & 1,
                     ==, 1);
    close(fd);
    qtest_end();
    unlink("/tmp/r8q-tsp-zt.sock");
}

#define DSI0_BASE 0x0ae94000ULL

static uint32_t dsi_read_cmd(uint8_t cmd)
{
    /*
     * Embedded packets, header [data0, data1, type, flags]
     * (stage 221 XBL trace): set-max-return 1 as its own
     * DMA, then DCS read with last|BTA flags, ctrl
     * embedded|LPM exactly as XBL read_ddi_id sends.
     */
    uint8_t maxret[4] = { 0x01, 0x00, 0x37, 0x80 };
    uint8_t readcmd[4] = { cmd, 0x01, 0x06, 0xa0 };
    int i;

    for (i = 0; i < 4; i++) {
        memwrite(SCRATCH + i, &maxret[i], 1);
        memwrite(SCRATCH + 4 + i, &readcmd[i], 1);
    }
    writel(DSI0_BASE + 0x110, 0x1110101); /* status clear */
    writel(DSI0_BASE + 0x03c, 0x14000000);
    writel(DSI0_BASE + 0x048, SCRATCH);
    writel(DSI0_BASE + 0x04c, 4);
    writel(DSI0_BASE + 0x090, 1); /* DMA trigger */
    g_assert_cmpuint(readl(DSI0_BASE + 0x110) & 1, ==, 1);
    g_assert_cmpuint(readl(DSI0_BASE + 0x110) & (1u << 20),
                     ==, 0); /* no BTA on write packet */
    writel(DSI0_BASE + 0x110, 1); /* XBL-style clear */
    writel(DSI0_BASE + 0x048, SCRATCH + 4);
    writel(DSI0_BASE + 0x04c, 4);
    writel(DSI0_BASE + 0x090, 1);
    /* DMA_DONE BIT(0) + BTA_DONE BIT(20) in INT_CTRL. */
    g_assert_cmpuint(readl(DSI0_BASE + 0x110) &
                     (1u | (1u << 20)), ==, 1u | (1u << 20));
    g_assert_cmpuint(readl(DSI0_BASE + 0x1d4) >> 16, ==, 4);
    /* RDBK_DATA0 bswap: [0x21, byte, 0, 0] response. */
    return bswap32(readl(DSI0_BASE + 0x06c));
}

static void test_dsi_panel_id(void)
{
    uint32_t id;

    /* Quirk off: plain regfile, no DMA completion. */
    qtest_start("-machine r8q,quirks=none "
                "-m 512M -smp 2 -display none");
    writel(DSI0_BASE + 0x048, 0xdeadbeef);
    g_assert_cmphex(readl(DSI0_BASE + 0x048), ==, 0xdeadbeef);
    writel(DSI0_BASE + 0x090, 1);
    g_assert_cmpuint(readl(DSI0_BASE + 0x110) & 1, ==, 0);
    qtest_end();

    /* STM variant: DA/DB/DC assemble 0x805080. */
    qtest_start("-machine r8q,quirks=dsi-panel-id-stm "
                "-m 512M -smp 2 -display none");
    id = (dsi_read_cmd(0xda) >> 8) << 16;
    id |= ((dsi_read_cmd(0xdb) >> 8) & 0xff) << 8;
    id |= (dsi_read_cmd(0xdc) >> 8) & 0xff;
    g_assert_cmphex(id, ==, 0x805080);
    g_assert_cmphex(dsi_read_cmd(0xda) & 0xff, ==, 0x21);
    /* Header ECC byte: XBL HAL validates it in software
     * (stage 221 run278); [21 80 00] ECC is 0x3e. */
    g_assert_cmphex(dsi_read_cmd(0xda) >> 24, ==, 0x3e);
    /* Long read: max-return 11, module-info cmd 0xa1. */
    {
        uint8_t buf[8] = { 0x0b, 0x00, 0x37, 0x00,
                           0xa1, 0x01, 0x06, 0xa0 };
        int i;

        for (i = 0; i < 8; i += 4) {
            writel(SCRATCH + i, buf[i] | (buf[i + 1] << 8) |
                   (buf[i + 2] << 16) |
                   ((uint32_t)buf[i + 3] << 24));
        }
        writel(DSI0_BASE + 0x03c, 1u << 28);
        writel(DSI0_BASE + 0x048, SCRATCH);
        writel(DSI0_BASE + 0x04c, 8);
        writel(DSI0_BASE + 0x090, 1);
        g_assert_cmpuint(readl(DSI0_BASE + 0x1d4) >> 16,
                         ==, 16);
        /* buff[0] via DATA3 bswap = long-read type. */
        g_assert_cmphex(bswap32(readl(DSI0_BASE + 0x078)) &
                        0xff, ==, 0x1c);
    }
    /* Non-embedded: datatype in DMA_CTRL, raw payload.
     * Reset max-return to 1 first (embedded packet). */
    (void)dsi_read_cmd(0xda);
    writel(SCRATCH, 0xda);
    writel(DSI0_BASE + 0x03c, (0x06u << 16) | (1u << 24) |
           (1u << 29));
    writel(DSI0_BASE + 0x048, SCRATCH);
    writel(DSI0_BASE + 0x04c, 1);
    writel(DSI0_BASE + 0x090, 1);
    g_assert_cmphex((bswap32(readl(DSI0_BASE + 0x06c)) >> 8) &
                    0xff, ==, 0x80);
    /* XBL display-on DCS long write (run261 trace):
     * header wc=2 type 0x29 flags last|payload. */
    {
        uint8_t buf[8] = { 0x02, 0x00, 0x29, 0xc0,
                           0x29, 0x00, 0x00, 0x00 };

        memwrite(SCRATCH, buf, sizeof(buf));
        writel(DSI0_BASE + 0x110, 0x1110101);
        writel(DSI0_BASE + 0x03c, 0x14000000);
        writel(DSI0_BASE + 0x048, SCRATCH);
        writel(DSI0_BASE + 0x04c, 8);
        writel(DSI0_BASE + 0x090, 1);
        g_assert_cmpuint(readl(DSI0_BASE + 0x110) & 1, ==, 1);
        g_assert_cmpuint(readl(DSI0_BASE + 0x110) &
                         (1u << 20), ==, 0);
        g_assert_cmpuint(readl(DSI0_BASE + 0x008), ==, 0);
    }
    qtest_end();

    /* Zinitix variant: DA/DB/DC assemble 0x800000. */
    qtest_start("-machine r8q,quirks=dsi-panel-id-zinitix "
                "-m 512M -smp 2 -display none");
    id = (dsi_read_cmd(0xda) >> 8) << 16;
    id |= ((dsi_read_cmd(0xdb) >> 8) & 0xff) << 8;
    id |= (dsi_read_cmd(0xdc) >> 8) & 0xff;
    g_assert_cmphex(id, ==, 0x800000);
    qtest_end();
}

/*
 * Panel/touch configuration matrix (TOUCH-SURFACE.md):
 * every evidenced pairing presents its lcd_id over DSI
 * DA/DB/DC and serves exactly its touch controller on
 * SE5 (other address NACK).  Invalid pairs are refused
 * at machine init with a named reason (CLI-verified).
 */
static void test_panel_config(void)
{
    static const struct {
        const char *machine;
        uint32_t lcd_id;
        int slave; /* 0 none, 1 nack, 2 stm, 3 zinitix */
    } configs[] = {
        { "panel=ams646yd01,touch=stm-fts5cu56a",
          0x805080, 2 },
        { "panel=ams646yd01,touch=stm-fts5cu56a,"
          "lcd-id=0x805081", 0x805081, 2 },
        { "panel=ams646yd01,touch=zinitix-zt7650",
          0x80000a, 3 },
        { "panel=ams646yd01,touch=zinitix-zt7650m",
          0x804000, 3 },
        { "panel=ams646yb01,touch=zinitix-zt7650",
          0x800040, 3 },
        { "panel=ams646yb01,touch=zinitix-zt7650,"
          "lcd-id=0x800042", 0x800042, 3 },
        { "panel=ams646yd01,touch=none", 0x805080, 0 },
        { "panel=pba,touch=nack", 0xffffff, 1 },
    };
    int i;

    for (i = 0; i < ARRAY_SIZE(configs); i++) {
        g_autofree char *args = g_strdup_printf(
            "-machine r8q,quirks=none,%s "
            "-m 512M -smp 2 -display none",
            configs[i].machine);
        uint32_t id;
        uint8_t rx[8];

        qtest_start(args);
        id = ((dsi_read_cmd(0xda) >> 8) & 0xff) << 16;
        id |= ((dsi_read_cmd(0xdb) >> 8) & 0xff) << 8;
        id |= (dsi_read_cmd(0xdc) >> 8) & 0xff;
        g_assert_cmphex(id, ==, configs[i].lcd_id);
        if (configs[i].slave == 0) {
            g_assert_cmphex(readl(GENI_SE5_BASE + GENI_FW_REV),
                            ==, 0);
        } else {
            g_assert_cmpuint(
                (readl(GENI_SE5_BASE + GENI_FW_REV) >> 8) &
                0xff, ==, 3);
        }
        if (configs[i].slave == 2) {
            se5_write_read(0x49, (const uint8_t[]){ 0x22 },
                           1, rx, 5);
            g_assert_cmphex(rx[2], ==, 0x48);
            g_assert_cmpuint(se5_cmd(4, 0x20) & GENI_IRQ_GP1,
                             ==, GENI_IRQ_GP1);
        } else if (configs[i].slave == 3) {
            se5_write_read(0x20,
                           (const uint8_t[]){ 0x2c, 0x01 },
                           2, rx, 2);
            g_assert_cmphex(rx[0], ==, 0xaa);
            g_assert_cmpuint(se5_cmd(4, 0x49) & GENI_IRQ_GP1,
                             ==, GENI_IRQ_GP1);
        } else if (configs[i].slave == 1) {
            g_assert_cmpuint(se5_cmd(4, 0x20) & GENI_IRQ_GP1,
                             ==, GENI_IRQ_GP1);
            writel(GENI_SE5_BASE + GENI_M_IRQ_CLR,
                   GENI_IRQ_GP1 | GENI_IRQ_FAILURE);
            g_assert_cmpuint(se5_cmd(4, 0x49) & GENI_IRQ_GP1,
                             ==, GENI_IRQ_GP1);
        }
        qtest_end();
    }

    /* Default panel=none: no DSI surface, no SE5. */
    qtest_start("-machine r8q,quirks=none,panel=none,"
                "touch=none -m 512M -smp 2 -display none");
    writel(DSI0_BASE + 0x090, 1);
    g_assert_cmpuint(readl(DSI0_BASE + 0x110) & 1, ==, 0);
    g_assert_cmphex(readl(GENI_SE5_BASE + GENI_FW_REV), ==, 0);
    qtest_end();
}

static void test_cam_cci_tlmm(void)
{
    qtest_start("-machine r8q,quirks=cam-cci-tlmm "
                "-global sm8250-cci.slaves=0x10 "
                "-m 512M -smp 2 -display none");
    g_assert_cmphex(readl(0x0ac4f000), ==, 0x10040000);
    /* Chip-id read Q0: SET_PARAM 0x10, WRITE len2 reg 0x0000,
     * REPORT|IRQ_EN; then Q1 READ len2. */
    writel(0x0ac4f300 + 0x10, (0x10 << 4) | 1);
    writel(0x0ac4f300 + 0x10, (2 << 4) | 9);
    writel(0x0ac4f300 + 0x10, 0x0000);
    writel(0x0ac4f300 + 0x10, BIT(8) | 8);
    writel(0x0ac4f300, 4); /* EXEC_CNT */
    writel(0x0ac4f008, BIT(0)); /* QUEUE_START m0q0 */
    writel(0x0ac4f400 + 0x10, (0x10 << 4) | 1);
    writel(0x0ac4f400 + 0x10, (2 << 4) | 10);
    writel(0x0ac4f400, 2);
    writel(0x0ac4f008, BIT(1)); /* m0q1 */
    g_assert_cmpuint(readl(0x0ac4f11c), >=, 1);
    {
        uint32_t d = readl(0x0ac4f118);
        g_assert_cmpuint(d & 0xff, ==, 0x21); /* id echo */
        g_assert_cmpuint((d >> 8) & 0xffff, ==, 0x5082); /* chip id BE */
    }
    /* NACK unknown slave 0x20. */
    writel(0x0ac4f300 + 0x10, (0x20 << 4) | 1);
    writel(0x0ac4f300 + 0x10, (1 << 4) | 9);
    writel(0x0ac4f300 + 0x10, 0x00);
    writel(0x0ac4f300, 3);
    writel(0x0ac4f008, BIT(0));
    g_assert_cmpuint(readl(0x0ac4fc0c), !=, 0); /* status latched */
    /* TLMM pin 5 output high readback. */
    writel(0x0f000000 + 5 * 0x1000, BIT(9)); /* OE */
    writel(0x0f000000 + 5 * 0x1000 + 4, BIT(1));
    g_assert_cmpuint(readl(0x0f000000 + 5 * 0x1000 + 4) & 2, ==, 2);
    /* Tile decode (run112): guest pin regs live in tiles at
     * +0x100000/+0x500000/+0x900000, pin*0x1000 within tile.
     * Pin 6 via tile 1 must drive the same pin. */
    writel(0x0f000000 + 0x500000 + 6 * 0x1000, BIT(9));
    writel(0x0f000000 + 0x500000 + 6 * 0x1000 + 4, BIT(1));
    g_assert_cmpuint(readl(0x0f000000 + 6 * 0x1000 + 4) & 2, ==, 2);
    writel(0x0f000000 + 0x900000 + 6 * 0x1000 + 0x10, 0x801);
    g_assert_cmphex(readl(0x0f000000 + 6 * 0x1000 + 0x10), ==, 0x801);
    /* Intr status ack: level-low cfg latches (pad low), ack
     * write 0 clears, level source re-latches; ack write 1
     * also clears (intr_ack_high SoCs).  Run143 WAKE# ack
     * looped under W1C-only. */
    writel(0x0f000000 + 87 * 0x1000 + 8, BIT(0)); /* en, level low */
    g_assert_cmpuint(readl(0x0f000000 + 87 * 0x1000 + 0xc) & 1, ==, 1);
    writel(0x0f000000 + 87 * 0x1000 + 8, 0);     /* disable */
    writel(0x0f000000 + 87 * 0x1000 + 0xc, 0);   /* ack write 0 */
    g_assert_cmpuint(readl(0x0f000000 + 87 * 0x1000 + 0xc) & 1, ==, 0);
    writel(0x0f000000 + 87 * 0x1000 + 8, BIT(0));
    g_assert_cmpuint(readl(0x0f000000 + 87 * 0x1000 + 0xc) & 1, ==, 1);
    writel(0x0f000000 + 87 * 0x1000 + 8, 0);
    writel(0x0f000000 + 87 * 0x1000 + 0xc, 1);   /* ack write 1 */
    g_assert_cmpuint(readl(0x0f000000 + 87 * 0x1000 + 0xc) & 1, ==, 0);
    qtest_end();
}

/* eSoC handshake: TLMM pins <-> SDX55 power/PERST, no cam. */
static uint32_t tlmm_io(unsigned pin)
{
    return readl(0x0f000000 + pin * 0x1000 + 4);
}

static void tlmm_drive(unsigned pin, bool level)
{
    writel(0x0f000000 + pin * 0x1000, BIT(9)); /* OE */
    writel(0x0f000000 + pin * 0x1000 + 4, level ? BIT(1) : 0);
}

static void test_esoc_sdx55_handshake(void)
{
    /* Quirk alone implies MHI + TLMM (CCI not required). */
    qtest_start("-machine r8q,quirks=esoc-sdx55-handshake "
                "-m 512M -smp 2 -display none");
    /* Modem off: mdm2ap-status gpio3 low, errfatal gpio1
     * low, PCIe2 config all-ones even with LTSSM_EN. */
    g_assert_cmpuint(tlmm_io(3) & 1, ==, 0);
    g_assert_cmpuint(tlmm_io(1) & 1, ==, 0);
    g_assert_cmpuint(tlmm_io(87) & 1, ==, 1); /* WAKE# idle */
    writel(0x01c10000 + 0x1b0, BIT(8)); /* LTSSM_EN */
    g_assert_cmphex(readl(0x64100000), ==, 0xffffffff);
    /* PERST# deassert (gpio85 high) alone: still unpowered. */
    tlmm_drive(85, true);
    g_assert_cmphex(readl(0x64100000), ==, 0xffffffff);
    /* ap2mdm-status gpio56 high: mdm2ap-status rises after
     * the power-up delay, errfatal stays low, link up. */
    tlmm_drive(56, true);
    g_assert_cmpuint(tlmm_io(3) & 1, ==, 0);
    clock_step(20 * 1000000); /* 20 ms > 10 ms model delay */
    g_assert_cmpuint(tlmm_io(3) & 1, ==, 1);
    g_assert_cmpuint(tlmm_io(1) & 1, ==, 0);
    g_assert_cmpuint(tlmm_io(87) & 1, ==, 0); /* WAKE# asserted */
    g_assert_cmpuint(readl(0x01c10000 + 0x1b0) & 0xff, ==, 0x11);
    g_assert_cmphex(readl(0x64100000), ==, 0x030617cb);
    /* Guest probe path: BAR0 + MEM enable reaches MHI regs. */
    writel(0x64100010, 0x64300000);
    writel(0x64100004, 0x6);
    g_assert_cmphex(readl(0x64300000), ==, 0xf00); /* MHIREGLEN */
    /* PERST# assert drops the link, deassert restores it;
     * modem stays powered throughout. */
    tlmm_drive(85, false);
    g_assert_cmphex(readl(0x64100000), ==, 0xffffffff);
    g_assert_cmpuint(tlmm_io(3) & 1, ==, 1);
    tlmm_drive(85, true);
    g_assert_cmphex(readl(0x64100000), ==, 0x030617cb);
    /* ap2mdm-errfatal gpio57 high shuts the modem down;
     * clearing it re-powers (status still asserted). */
    tlmm_drive(57, true);
    g_assert_cmpuint(tlmm_io(3) & 1, ==, 0);
    g_assert_cmphex(readl(0x64100000), ==, 0xffffffff);
    tlmm_drive(57, false);
    clock_step(20 * 1000000);
    g_assert_cmpuint(tlmm_io(3) & 1, ==, 1);
    g_assert_cmphex(readl(0x64100000), ==, 0x030617cb);
    /* Dropping ap2mdm-status powers off immediately. */
    tlmm_drive(56, false);
    g_assert_cmpuint(tlmm_io(87) & 1, ==, 1);
    g_assert_cmpuint(tlmm_io(3) & 1, ==, 0);
    g_assert_cmpuint(tlmm_io(1) & 1, ==, 0);
    g_assert_cmphex(readl(0x64100000), ==, 0xffffffff);
    qtest_end();
}


/* External SDX55 process: peer state is the only readiness. */
static void modem_peer_send_state(int sock, const char *json)
{
    uint8_t frame[512];
    size_t len = strlen(json);

    g_assert_cmpuint(len + 5, <=, sizeof(frame));
    frame[0] = (len + 1) >> 24;
    frame[1] = (len + 1) >> 16;
    frame[2] = (len + 1) >> 8;
    frame[3] = len + 1;
    frame[4] = 255;
    memcpy(frame + 5, json, len);
    g_assert_cmpint(send(sock, frame, len + 5, 0), ==, len + 5);
}

static void test_sdx55_external_sim(void)
{
    g_autoptr(GError) err = NULL;
    g_autofree char *dir = g_dir_make_tmp("r8q-sdx55-XXXXXX", &err);
    g_autofree char *path = NULL;
    g_autofree char *args = NULL;
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    int sock, i;

    g_assert_no_error(err);
    path = g_strdup_printf("%s/modem.sock", dir);
    args = g_strdup_printf(
        "-machine r8q,quirks=sdx55-external-sim -m 512M -smp 2 "
        "-display none -chardev socket,id=modem,path=%s,server=on,"
        "wait=off -global sm8250-pcie2-sdx55-mhi.modem-chardev=modem",
        path);
    qtest_start(args);
    /* No peer yet: absent modem even with LTSSM + PERST# off
     * + ap2mdm asserted (no internal power shortcut). */
    writel(0x01c10000 + 0x1b0, BIT(8));
    tlmm_drive(85, true);
    tlmm_drive(56, true);
    clock_step(100 * 1000000);
    g_assert_cmpuint(tlmm_io(3) & 1, ==, 0);
    g_assert_cmpuint(tlmm_io(87) & 1, ==, 1);
    g_assert_cmphex(readl(0x64100000), ==, 0xffffffff);

    sock = socket(AF_UNIX, SOCK_STREAM, 0);
    g_assert_cmpint(sock, >=, 0);
    strcpy(addr.sun_path, path);
    g_assert_cmpint(connect(sock, (struct sockaddr *)&addr,
                            sizeof(addr)), ==, 0);
    /* Peer in sbl: WAKE# asserted, status low, link down. */
    modem_peer_send_state(sock,
        "{\"type\":\"state\",\"power\":\"on\",\"boot\":\"sbl\","
        "\"mdm2ap_status\":false,\"mdm2ap_errfatal\":false,"
        "\"wake_n\":0,\"link_ready\":false,\"ee\":1,"
        "\"bhi_ack\":null}");
    for (i = 0; i < 200 && (tlmm_io(87) & 1); i++) {
        g_usleep(10000);
    }
    g_assert_cmpuint(tlmm_io(87) & 1, ==, 0);
    g_assert_cmpuint(tlmm_io(3) & 1, ==, 0);
    g_assert_cmphex(readl(0x64100000), ==, 0xffffffff);
    /* Peer sbl + link_ready: endpoint present, status still
     * low, EXECENV is peer-owned SBL (not local AMSS). */
    modem_peer_send_state(sock,
        "{\"type\":\"state\",\"power\":\"on\",\"boot\":\"sbl\","
        "\"mdm2ap_status\":false,\"mdm2ap_errfatal\":false,"
        "\"wake_n\":0,\"link_ready\":true,\"ee\":1,"
        "\"bhi_ack\":null}");
    for (i = 0; i < 200 && readl(0x64100000) == 0xffffffff; i++) {
        g_usleep(10000);
    }
    g_assert_cmphex(readl(0x64100000), ==, 0x030617cb);
    /* MSI cap MMC=5: stock probe allocs 18 vectors
     * (run155 -ENOSPC at MMC=4/16). */
    g_assert_cmphex(readl(0x64100040), ==, 0x008a6005);
    g_assert_cmpuint(tlmm_io(3) & 1, ==, 0);
    /* BHI descriptor: pending until peer acks, never instant. */
    writel(0x64100010, 0x64300000);
    writel(0x64100004, 0x6);
    g_assert_cmphex(readl(0x64300000 + 0x900 + 0x28), ==, 1);
    writel(0x64300000 + 0x900 + 0x10, 0x1234); /* IMGSIZE */
    writel(0x64300000 + 0x900 + 0x18, 7);      /* IMGTXDB seq */
    g_assert_cmphex(readl(0x64300000 + 0x900 + 0x2c), ==, 7);
    g_assert_cmphex(readl(0x64300000 + 0x900 + 0x28), ==, 1);
    modem_peer_send_state(sock,
        "{\"type\":\"state\",\"power\":\"on\",\"boot\":\"amss\","
        "\"mdm2ap_status\":true,\"mdm2ap_errfatal\":false,"
        "\"wake_n\":0,\"link_ready\":true,\"ee\":2,"
        "\"bhi_ack\":7}");
    for (i = 0; i < 200 &&
         readl(0x64300000 + 0x900 + 0x2c) == 7; i++) {
        g_usleep(10000);
    }
    g_assert_cmphex(readl(0x64300000 + 0x900 + 0x2c),
                    ==, (2u << 30) | 7);
    g_assert_cmphex(readl(0x64300000 + 0x900 + 0x28), ==, 2);
    g_assert_cmpuint(tlmm_io(3) & 1, ==, 1);
    /* Peer death: absent modem, no stale link/config. */
    close(sock);
    for (i = 0; i < 200 && readl(0x64100000) != 0xffffffff; i++) {
        g_usleep(10000);
    }
    g_assert_cmphex(readl(0x64100000), ==, 0xffffffff);
    g_assert_cmpuint(tlmm_io(3) & 1, ==, 0);
    g_assert_cmpuint(tlmm_io(87) & 1, ==, 1);
    qtest_end();
}

/* GENI UART SE 0x988000 (serial0, SPI 603), chardev-backed.
 * Present under quirks=none; second -serial is its backend. */
#define GUART_BASE   0x00988000ULL
#define GUART_S_CMD0 0x630
#define GUART_S_CTRL 0x634
#define GUART_S_IRQ_ST 0x640
#define GUART_S_IRQ_EN 0x644
#define GUART_S_IRQ_CLR 0x648
#define GUART_TX_FIFO_ST 0x800

static void test_geni_uart(void)
{
    g_autoptr(GError) err = NULL;
    g_autofree char *dir = g_dir_make_tmp("r8q-guart-XXXXXX", &err);
    g_autofree char *path = NULL;
    g_autofree char *args = NULL;
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    char buf[16] = { 0 };
    int sock, i, n;

    g_assert_no_error(err);
    path = g_strdup_printf("%s/uart.sock", dir);
    args = g_strdup_printf(
        "-machine r8q,quirks=none -m 512M -smp 2 -display none "
        "-serial null -chardev socket,id=guart,path=%s,server=on,"
        "wait=off -serial chardev:guart", path);
    qtest_start(args);
    /* Identity: UART protocol, FIFO width/depth, summary IRQ. */
    g_assert_cmpuint((readl(GUART_BASE + GENI_FW_REV) >> 8) & 0xff,
                     ==, 2);
    g_assert_cmphex(readl(GUART_BASE + GENI_HW_PARAM0), ==,
                    (4u << 24) | (16u << 16));
    g_assert_cmpuint(readl(GUART_BASE + GENI_SE_IRQ_EN) & BIT(2),
                     ==, BIT(2));
    g_assert_cmpuint(readl(GUART_BASE + GENI_SE_IRQ_EN) & BIT(3),
                     ==, BIT(3));
    g_assert_cmphex(readl(GUART_BASE + GUART_TX_FIFO_ST), ==, 0);
    g_assert_cmphex(readl(GUART_BASE + GENI_RX_FIFO_ST), ==, 0);

    sock = socket(AF_UNIX, SOCK_STREAM, 0);
    g_assert_cmpint(sock, >=, 0);
    strcpy(addr.sun_path, path);
    g_assert_cmpint(connect(sock, (struct sockaddr *)&addr,
                            sizeof(addr)), ==, 0);

    /* START_TX 6 bytes: watermark IRQ, CMD_DONE, GP_LENGTH,
     * final word truncated (no padding bytes on the wire). */
    writel(GUART_BASE + GENI_M_IRQ_EN_SET,
           GENI_IRQ_DONE | GENI_IRQ_TX_WM);
    writel(GUART_BASE + GENI_TX_LEN, 6);
    writel(GUART_BASE + GENI_M_CMD0, 1u << 27);
    writel(GUART_BASE + GENI_TX_WM, 1);
    g_assert_cmpuint(readl(GUART_BASE + GENI_STATUS) & 1, ==, 1);
    g_assert_cmpuint(readl(GUART_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_TX_WM, ==, GENI_IRQ_TX_WM);
    writel(GUART_BASE + GENI_TX_FIFO, 0x44434241); /* ABCD */
    g_assert_cmpuint(readl(GUART_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_DONE, ==, 0);
    writel(GUART_BASE + GENI_TX_FIFO, 0x4645);     /* EF */
    g_assert_cmpuint(readl(GUART_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_DONE, ==, GENI_IRQ_DONE);
    g_assert_cmpuint(readl(GUART_BASE + GENI_STATUS) & 1, ==, 0);
    g_assert_cmpuint(readl(GUART_BASE + GENI_GP_LENGTH), ==, 6);
    /* SPI 603 (INTID 635) pending: ISPENDR19 bit27. */
    g_assert_cmpuint(readl(GIC_DIST_BASE + 0x24c) & BIT(27),
                     ==, BIT(27));
    writel(GUART_BASE + GENI_TX_WM, 0);
    writel(GUART_BASE + GENI_M_IRQ_CLR,
           GENI_IRQ_DONE | GENI_IRQ_TX_WM);
    g_assert_cmpuint(readl(GIC_DIST_BASE + 0x24c) & BIT(27),
                     ==, 0);
    n = 0;
    for (i = 0; i < 200 && n < 6; i++) {
        int r = recv(sock, buf + n, sizeof(buf) - n, MSG_DONTWAIT);

        if (r > 0) {
            n += r;
        } else {
            g_usleep(10000);
        }
    }
    g_assert_cmpint(n, ==, 6);
    g_assert_cmpmem(buf, 6, "ABCDEF", 6);

    /* Direct FIFO write with no START_TX (SBL1 style). */
    writel(GUART_BASE + GENI_TX_FIFO, 0x0a21); /* "!\n" + pad */
    memset(buf, 0, sizeof(buf));
    n = 0;
    for (i = 0; i < 200 && n < 4; i++) {
        int r = recv(sock, buf + n, sizeof(buf) - n, MSG_DONTWAIT);

        if (r > 0) {
            n += r;
        } else {
            g_usleep(10000);
        }
    }
    g_assert_cmpint(n, ==, 4);
    g_assert_cmpmem(buf, 2, "!\n", 2);

    /* RX: START_READ, peer bytes -> S watermark/last/stale,
     * RX_FIFO_STATUS last+valid, drain, STOP_READ CMD_DONE. */
    writel(GUART_BASE + GUART_S_IRQ_EN,
           GENI_IRQ_DONE | GENI_IRQ_RX_WM | GENI_IRQ_RX_LAST |
           BIT(9));
    writel(GUART_BASE + GENI_RX_WM, 1);
    writel(GUART_BASE + GUART_S_CMD0, 1u << 27);
    g_assert_cmpuint(readl(GUART_BASE + GENI_STATUS) & BIT(12),
                     ==, BIT(12));
    g_assert_cmpint(send(sock, "xyz", 3, 0), ==, 3);
    for (i = 0; i < 200 &&
         !(readl(GUART_BASE + GUART_S_IRQ_ST) & GENI_IRQ_RX_LAST);
         i++) {
        g_usleep(10000);
    }
    g_assert_cmpuint(readl(GUART_BASE + GUART_S_IRQ_ST) &
                     (GENI_IRQ_RX_WM | GENI_IRQ_RX_LAST | BIT(9)),
                     ==, GENI_IRQ_RX_WM | GENI_IRQ_RX_LAST | BIT(9));
    g_assert_cmpuint(readl(GIC_DIST_BASE + 0x24c) & BIT(27),
                     ==, BIT(27));
    g_assert_cmphex(readl(GUART_BASE + GENI_RX_FIFO_ST), ==,
                    BIT(31) | (2u << 28) | 1);
    g_assert_cmphex(readl(GUART_BASE + GENI_RX_FIFO) & 0xffffff,
                    ==, 0x7a7978);
    g_assert_cmphex(readl(GUART_BASE + GENI_RX_FIFO_ST), ==, 0);
    g_assert_cmpuint(readl(GUART_BASE + GUART_S_IRQ_ST) &
                     (GENI_IRQ_RX_WM | GENI_IRQ_RX_LAST | BIT(9)),
                     ==, 0);
    writel(GUART_BASE + GUART_S_CMD0, 3u << 27); /* STOP_READ */
    g_assert_cmpuint(readl(GUART_BASE + GUART_S_IRQ_ST) &
                     GENI_IRQ_DONE, ==, GENI_IRQ_DONE);
    g_assert_cmpuint(readl(GUART_BASE + GENI_STATUS) & BIT(12),
                     ==, 0);
    writel(GUART_BASE + GUART_S_IRQ_CLR, GENI_IRQ_DONE);

    /* Illegal opcodes are truthful on both sequencers. */
    writel(GUART_BASE + GENI_M_CMD0, 9u << 27);
    g_assert_cmpuint(readl(GUART_BASE + GENI_M_IRQ_ST) &
                     (GENI_IRQ_ILLEGAL | GENI_IRQ_FAILURE),
                     ==, GENI_IRQ_ILLEGAL | GENI_IRQ_FAILURE);
    writel(GUART_BASE + GENI_M_IRQ_CLR,
           GENI_IRQ_ILLEGAL | GENI_IRQ_FAILURE);
    writel(GUART_BASE + GUART_S_CMD0, 9u << 27);
    g_assert_cmpuint(readl(GUART_BASE + GUART_S_IRQ_ST) &
                     (GENI_IRQ_ILLEGAL | GENI_IRQ_FAILURE),
                     ==, GENI_IRQ_ILLEGAL | GENI_IRQ_FAILURE);
    writel(GUART_BASE + GUART_S_IRQ_CLR,
           GENI_IRQ_ILLEGAL | GENI_IRQ_FAILURE);

    /* Cancel an active TX via M_CMD_CTRL. */
    writel(GUART_BASE + GENI_TX_LEN, 8);
    writel(GUART_BASE + GENI_M_CMD0, 1u << 27);
    writel(GUART_BASE + GENI_M_CTRL, BIT(2));
    g_assert_cmpuint(readl(GUART_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_CANCEL, ==, GENI_IRQ_CANCEL);
    g_assert_cmpuint(readl(GUART_BASE + GENI_STATUS) & 1, ==, 0);
    close(sock);
    qtest_end();

    /* No chardev: TX dropped, status ready, CMD_DONE latches
     * (stock poll loops must not hang). */
    qtest_start("-machine r8q,quirks=none -m 512M -smp 2 "
                "-display none -serial null");
    writel(GUART_BASE + GENI_TX_LEN, 4);
    writel(GUART_BASE + GENI_M_CMD0, 1u << 27);
    writel(GUART_BASE + GENI_TX_FIFO, 0x44434241);
    g_assert_cmpuint(readl(GUART_BASE + GENI_M_IRQ_ST) &
                     GENI_IRQ_DONE, ==, GENI_IRQ_DONE);
    g_assert_cmphex(readl(GUART_BASE + GUART_TX_FIFO_ST), ==, 0);
    qtest_end();
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/r8q/machine-topology", test_machine_topology);
    qtest_add_func("/r8q/display-harness", test_display_harness);
    qtest_add_func("/r8q/touch-harness", test_touch_harness);
    qtest_add_func("/r8q/audio-harness", test_audio_harness);
    qtest_add_func("/r8q/camera-harness", test_camera_harness);
    qtest_add_func("/r8q/stubs", test_stubs);
    qtest_add_func("/r8q/sysbus-ufs", test_sysbus_ufs);
    qtest_add_func("/r8q/sysbus-ufs-sync-completion",
                   test_sysbus_ufs_sync_completion);
    qtest_add_func("/r8q/strict-validation", test_strict_validation);
    qtest_add_func("/r8q/strict-validation-off-assert",
                   test_strict_validation_off_and_assert_s1);
    qtest_add_func("/r8q/strict-validation-inject",
                   test_strict_validation_inject);
    qtest_add_func("/r8q/strict-stock-good-zero-violations",
                   test_strict_stock_good_zero_violations);
    qtest_add_func("/r8q/strict-spmi-conformance",
                   test_strict_spmi_conformance);
    qtest_add_func("/r8q/pmic-presets", test_pmic_presets);
    qtest_add_func("/r8q/ddr-pll-cal", test_ddr_pll_cal);
    qtest_add_func("/r8q/pimem-cmd", test_pimem_cmd);
    qtest_add_func("/r8q/xpu-group-bitmap", test_xpu_group_bitmap);
    qtest_add_func("/r8q/tz-smmu-idr", test_tz_smmu_idr);
    qtest_add_func("/r8q/apcs-pll-lock", test_apcs_pll_lock);
    qtest_add_func("/r8q/llcc-icbcfg", test_llcc_icbcfg);
    qtest_add_func("/r8q/sec-watchdog", test_sec_watchdog);
    qtest_add_func("/r8q/soc-reset", test_soc_reset);
    qtest_add_func("/r8q/apcs-reset-status",
                   test_apcs_reset_status);
    qtest_add_func("/r8q/rpmh-config", test_rpmh_config);
    qtest_add_func("/r8q/apss-timer", test_apss_timer);
    qtest_add_func("/r8q/aop-qmp", test_aop_qmp);
    qtest_add_func("/r8q/aop-dalcfg", test_aop_dalcfg);
    qtest_add_func("/r8q/gpucc-pll", test_gpucc_pll);
    qtest_add_func("/r8q/apss-pdc", test_apss_pdc);
    qtest_add_func("/r8q/cryptobam", test_cryptobam);
    qtest_add_func("/r8q/strict-gcc-uart-tlmm-conformance",
                   test_strict_gcc_uart_tlmm_conformance);
    qtest_add_func("/r8q/strict-harness-bad-access",
                   test_strict_harness_bad_access);
    qtest_add_func("/r8q/strict-ufs-conformance",
                   test_strict_ufs_conformance);
    qtest_add_func("/r8q/strict-assert-mode-and-inject-plumbing",
                   test_strict_assert_mode_and_inject_plumbing);
    qtest_add_func("/r8q/quirks", test_quirks);
    qtest_add_func("/r8q/ack-ram-quirks", test_ack_ram_quirks);
    qtest_add_func("/r8q/timer-ram-batch",
                   test_timer_ram_batch);
    qtest_add_func("/r8q/dwc3-gadget-core",
                   test_dwc3_gadget_core);
    qtest_add_func("/r8q/dwc3-virtual-host",
                   test_dwc3_virtual_host);
    qtest_add_func("/r8q/pcie2-sdx55-mhi", test_pcie2_sdx55_mhi);
    qtest_add_func("/r8q/mhi-modem-chardev", test_mhi_modem_chardev);
    qtest_add_func("/r8q/mhi-apps-smmu-dma", test_mhi_apps_smmu_dma);
    qtest_add_func("/r8q/cam-cci-tlmm", test_cam_cci_tlmm);
    qtest_add_func("/r8q/esoc-sdx55-handshake",
                   test_esoc_sdx55_handshake);
    qtest_add_func("/r8q/sdx55-external-sim",
                   test_sdx55_external_sim);
    qtest_add_func("/r8q/max77705-vbus-extcon",
                   test_max77705_vbus_extcon);
    qtest_add_func("/r8q/qupv3-wrapper-trace",
                   test_qupv3_wrapper_trace);
    qtest_add_func("/r8q/geni-uart", test_geni_uart);
    qtest_add_func("/r8q/tsp-se5-i2c", test_tsp_se5_i2c);
    qtest_add_func("/r8q/tsp-stm-protocol",
                   test_tsp_stm_protocol);
    qtest_add_func("/r8q/tsp-zinitix-protocol",
                   test_tsp_zinitix_protocol);
    qtest_add_func("/r8q/dsi-panel-id", test_dsi_panel_id);
    qtest_add_func("/r8q/panel-config", test_panel_config);
    return g_test_run();
}
