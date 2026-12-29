/*
 * r8q panel/touch device configuration: see
 * include/hw/arm/r8q-panel.h and the configuration matrix
 * in contrib/r8q/TOUCH-SURFACE.md.
 *
 * Evidence for the table:
 *  - XBL DisplayDxe panel list (stage 221 seclog):
 *    [0] EA8079B_AMS646YB01 expect lcd_id
 *    800040/800041/800042, [1] S6E3FC3_AMS646YD01 expect
 *    805080/805081/80000a, plus EA8076A_AMS646UJ10 init
 *    (expect list unreached, lcd_id unknown) and
 *    PBA_BOOTING_FHD (lcd_id ffffff).
 *  - Touch driver lcdtype gates (Samsung kernel):
 *    STM FTS5CU56A accepts 805080/805081 only; Zinitix
 *    ZT7650 accepts (lcdtype>>8)=8000, ZT7650M 8040
 *    (low byte unverified, presented 804000 labelled).
 *  - dtbo fragment 176: SE5 Zinitix 0x20 + STM 0x49,
 *    Melfas mms_ts@48 disabled; fragment 57 SE13 st,fts
 *    is a second variant, unmodelled.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/arm/r8q-panel.h"
#include "migration/vmstate.h"
#include "qemu/error-report.h"

struct R8qPanelPair {
    const char *panel;
    const char *touch;
    int slave;
    /* Accepted lcd_id values, first is the default. */
    uint32_t lcd_ids[4];
};

static const struct R8qPanelPair r8q_panel_pairs[] = {
    { "none", "none", R8Q_TOUCH_SLAVE_NONE, { 0 } },
    { "none", "nack", R8Q_TOUCH_SLAVE_NACK, { 0 } },
    { "ams646yd01", "none", R8Q_TOUCH_SLAVE_NONE,
      { 0x805080, 0x805081, 0x80000a } },
    { "ams646yd01", "nack", R8Q_TOUCH_SLAVE_NACK,
      { 0x805080, 0x805081, 0x80000a } },
    { "ams646yd01", "stm-fts5cu56a", R8Q_TOUCH_SLAVE_STM,
      { 0x805080, 0x805081 } },
    { "ams646yd01", "zinitix-zt7650", R8Q_TOUCH_SLAVE_ZINITIX,
      { 0x80000a } },
    { "ams646yd01", "zinitix-zt7650m", R8Q_TOUCH_SLAVE_ZINITIX,
      { 0x804000 } }, /* low byte unverified */
    { "ams646yb01", "none", R8Q_TOUCH_SLAVE_NONE,
      { 0x800040, 0x800041, 0x800042 } },
    { "ams646yb01", "nack", R8Q_TOUCH_SLAVE_NACK,
      { 0x800040, 0x800041, 0x800042 } },
    { "ams646yb01", "zinitix-zt7650", R8Q_TOUCH_SLAVE_ZINITIX,
      { 0x800040, 0x800041, 0x800042 } },
    { "pba", "none", R8Q_TOUCH_SLAVE_NONE, { 0xffffff } },
    { "pba", "nack", R8Q_TOUCH_SLAVE_NACK, { 0xffffff } },
};

static const char *const r8q_panels[] = {
    "none", "ams646yd01", "ams646yb01", "ams646uj10", "pba",
    NULL,
};
static const char *const r8q_touches[] = {
    "none", "nack", "stm-fts5cu56a", "zinitix-zt7650",
    "zinitix-zt7650m", "melfas", "st-fts-se13", NULL,
};

static bool panel_configured;
static char panel_name[32];
static char touch_name[32];
static uint32_t panel_lcd_id;
static int panel_slave = R8Q_TOUCH_SLAVE_UNSET;

static bool name_known(const char *const *names, const char *name)
{
    int i;

    for (i = 0; names[i]; i++) {
        if (!strcmp(names[i], name)) {
            return true;
        }
    }
    return false;
}

bool r8q_panel_configure(const char *panel, const char *touch,
                         uint32_t lcd_id, Error **errp)
{
    const struct R8qPanelPair *pair = NULL;
    int i;

    if (!panel && !touch && !lcd_id) {
        return true; /* historical default, quirks decide */
    }
    panel = panel ? panel : "none";
    touch = touch ? touch : "none";
    if (!name_known(r8q_panels, panel)) {
        error_setg(errp, "r8q panel: unknown panel '%s' "
                   "(none|ams646yd01|ams646yb01|ams646uj10|pba)",
                   panel);
        return false;
    }
    if (!name_known(r8q_touches, touch)) {
        error_setg(errp, "r8q panel: unknown touch '%s' "
                   "(none|nack|stm-fts5cu56a|zinitix-zt7650|"
                   "zinitix-zt7650m|melfas|st-fts-se13)", touch);
        return false;
    }
    if (!strcmp(panel, "ams646uj10")) {
        error_setg(errp, "r8q panel: ams646uj10 (EA8076A) "
                   "lcd_id unknown: XBL panel-list entry "
                   "unreached in evidence, refusing to guess");
        return false;
    }
    if (!strcmp(touch, "melfas")) {
        error_setg(errp, "r8q panel: melfas touch is "
                   "dtbo-disabled (mms_ts@48 status disabled, "
                   "fragment 176) and unmodelled");
        return false;
    }
    if (!strcmp(touch, "st-fts-se13")) {
        error_setg(errp, "r8q panel: st-fts-se13 touch "
                   "(dtbo fragment 57, SE13) is unmodelled");
        return false;
    }
    for (i = 0; i < ARRAY_SIZE(r8q_panel_pairs); i++) {
        if (!strcmp(r8q_panel_pairs[i].panel, panel) &&
            !strcmp(r8q_panel_pairs[i].touch, touch)) {
            pair = &r8q_panel_pairs[i];
            break;
        }
    }
    if (!pair) {
        error_setg(errp, "r8q panel: panel=%s touch=%s is "
                   "not an evidenced r8q configuration "
                   "(touch driver lcdtype gate / XBL expect "
                   "list; see TOUCH-SURFACE.md matrix)",
                   panel, touch);
        return false;
    }
    if (lcd_id) {
        bool ok = false;

        for (i = 0; i < ARRAY_SIZE(pair->lcd_ids); i++) {
            if (pair->lcd_ids[i] == lcd_id) {
                ok = true;
            }
        }
        if (!ok) {
            error_setg(errp, "r8q panel: lcd-id=0x%x not in "
                       "the evidenced set for panel=%s "
                       "touch=%s", lcd_id, panel, touch);
            return false;
        }
    } else {
        lcd_id = pair->lcd_ids[0];
    }
    panel_configured = true;
    g_strlcpy(panel_name, panel, sizeof(panel_name));
    g_strlcpy(touch_name, touch, sizeof(touch_name));
    panel_lcd_id = lcd_id;
    panel_slave = pair->slave;
    info_report("r8q panel: panel=%s touch=%s lcd_id=0x%x",
                panel_name, touch_name, panel_lcd_id);
    return true;
}

bool r8q_panel_configured(void)
{
    return panel_configured;
}

uint32_t r8q_panel_lcd_id(void)
{
    return panel_configured ? panel_lcd_id : 0;
}

int r8q_panel_touch_slave(void)
{
    return panel_slave;
}

char *r8q_panel_describe(void)
{
    if (!panel_configured) {
        return g_strdup("unset");
    }
    return g_strdup_printf("%s/%s/0x%x", panel_name,
                           touch_name, panel_lcd_id);
}

/*
 * Vmstate pin, same shape as the quirks pin: the resolved
 * configuration travels with the snapshot and a destination
 * configured differently fails load instead of silently
 * changing the fitted panel mid-boot.
 */
static struct {
    uint8_t buf[96];
} panel_vmstate_state;

static int panel_vmstate_pre_save(void *opaque)
{
    g_autofree char *desc = r8q_panel_describe();

    g_strlcpy((char *)panel_vmstate_state.buf, desc,
              sizeof(panel_vmstate_state.buf));
    return 0;
}

static int panel_vmstate_post_load(void *opaque, int version)
{
    g_autofree char *desc = r8q_panel_describe();

    if (strcmp(desc, (char *)panel_vmstate_state.buf)) {
        error_report("r8q panel: vmstate configuration {%s} "
                     "does not match destination {%s}; "
                     "resume with the same panel=/touch=/"
                     "lcd-id=", panel_vmstate_state.buf, desc);
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription panel_vmstate = {
    .name = "r8q-panel",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = panel_vmstate_pre_save,
    .post_load = panel_vmstate_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BUFFER(buf, typeof(panel_vmstate_state)),
        VMSTATE_END_OF_LIST()
    },
};

void r8q_panel_register_vmstate(void)
{
    static bool done;

    if (!done) {
        done = true;
        vmstate_register(NULL, 0, &panel_vmstate,
                         &panel_vmstate_state);
    }
}
