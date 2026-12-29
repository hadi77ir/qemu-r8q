/*
 * r8q panel/touch device configuration.
 *
 * The fitted panel+touch pairing is a board configuration,
 * selected with -machine r8q,panel=<panel>,touch=<touch>
 * [,lcd-id=<hex>]; see contrib/r8q/TOUCH-SURFACE.md for the
 * configuration matrix and evidence.  Default (no panel=)
 * is the historical behaviour: no DSI panel-id surface,
 * lcd_id=0 in the ABL cmdline, no SE5 touch device unless
 * the tsp-se5-* quirks ask for one.  The dsi-panel-id-*
 * quirks remain as aliases for the two original pairings
 * when panel= is unset; combining them with panel= is
 * refused.  The resolved configuration is pinned in
 * vmstate: a snapshot resumes only under the same
 * panel/touch/lcd-id.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_ARM_R8Q_PANEL_H
#define HW_ARM_R8Q_PANEL_H

#include "qapi/error.h"

/* Touch slave selection for the SE5 GENI I2C device. */
enum R8qTouchSlave {
    R8Q_TOUCH_SLAVE_UNSET = -1, /* no panel=; quirks decide */
    R8Q_TOUCH_SLAVE_NONE = 0,   /* no SE5 device */
    R8Q_TOUCH_SLAVE_NACK,       /* SE5, both controllers NACK */
    R8Q_TOUCH_SLAVE_STM,        /* STM FTS5CU56A at 0x49 */
    R8Q_TOUCH_SLAVE_ZINITIX,    /* Zinitix ZT7650(M) at 0x20 */
};

/*
 * Validate and resolve panel/touch/lcd-id (any may be NULL
 * for unset; lcd_id 0 = pair default).  Invalid or
 * evidence-less combinations fail with a named reason.
 * Called once from machine init, before SoC realize.
 */
bool r8q_panel_configure(const char *panel, const char *touch,
                         uint32_t lcd_id, Error **errp);

/* True when panel= was given (configuration resolved). */
bool r8q_panel_configured(void);

/* Resolved lcd_id presented over DSI DA/DB/DC, 0 if none. */
uint32_t r8q_panel_lcd_id(void);

/* Resolved SE5 touch slave, R8Q_TOUCH_SLAVE_* above. */
int r8q_panel_touch_slave(void);

/* "panel/touch/lcd-id" description for logs (g_free). */
char *r8q_panel_describe(void);

/* Pin the resolved configuration in vmstate. */
void r8q_panel_register_vmstate(void);

#endif
