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
    g_assert_cmphex(ufs_rreg(A_VER), ==, 0x410);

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
    return g_test_run();
}
