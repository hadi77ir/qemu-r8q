/*
 * Quirks subsystem: every device-emulation quirk (nullification,
 * stub, responder, invented harness) behind a named flag, so
 * upstream can exclude quirks or adopt the subsystem for full
 * device emulation.  A machine registers its quirk table and
 * named presets; presets are aliases expanding to whole quirk
 * combinations, composable left-to-right with +id/-id overrides.
 * The resolved set (not the preset name) is logged at startup,
 * queryable, and pinned in vmstate.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_QUIRKS_H
#define HW_QUIRKS_H

#include "qapi/error.h"

typedef struct QuirkInfo {
    const char *id;
    /* "generic", "soc:<name>", "board:<name>", "firmware:<name>" */
    const char *scope;
    const char *category;
    const char *evidence;
} QuirkInfo;

typedef struct QuirkPreset {
    const char *name;
    const char *description;
    /* Members: preset names or quirk ids, expanded in order. */
    const char *const *members;
} QuirkPreset;

/*
 * Register a machine's quirks and presets.  machine_scopes lists
 * the scopes applicable to this machine (besides "generic");
 * enabling a quirk outside them is a loud error.  Idempotent
 * for the same tables.
 */
void quirks_register(const QuirkInfo *quirks, const QuirkPreset *presets,
                     const char *const *machine_scopes);

/*
 * Resolve a spec: semicolon-separated tokens applied left-to-right,
 * each a preset name, a quirk id, +id (enable) or -id (disable).
 * Unknown preset/quirk, preset cycles and inapplicable scopes
 * are loud errors.  On success the resolved set replaces the
 * previous one and is logged.
 */
bool quirks_resolve(const char *spec, Error **errp);

bool quirks_enabled(const char *id);

/* Resolved set as a sorted comma-separated string (g_free). */
char *quirks_resolved_string(void);

/* Pin the resolved set in vmstate; mismatch on load is an error. */
void quirks_register_vmstate(void);

#endif
