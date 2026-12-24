/*
 * Quirks subsystem (see include/hw/quirks.h).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/quirks.h"
#include "migration/vmstate.h"
#include "qemu/error-report.h"

static const QuirkInfo *quirks_table;
static const QuirkPreset *quirks_presets;
static const char *const *quirks_scopes;
static GHashTable *quirks_resolved; /* id -> TRUE */

void quirks_register(const QuirkInfo *quirks, const QuirkPreset *presets,
                     const char *const *machine_scopes)
{
    quirks_table = quirks;
    quirks_presets = presets;
    quirks_scopes = machine_scopes;
    if (!quirks_resolved) {
        quirks_resolved = g_hash_table_new(g_str_hash, g_str_equal);
    }
}

static const QuirkInfo *quirks_find(const char *id)
{
    int i;

    for (i = 0; quirks_table && quirks_table[i].id; i++) {
        if (!strcmp(quirks_table[i].id, id)) {
            return &quirks_table[i];
        }
    }
    return NULL;
}

static const QuirkPreset *quirks_find_preset(const char *name)
{
    int i;

    for (i = 0; quirks_presets && quirks_presets[i].name; i++) {
        if (!strcmp(quirks_presets[i].name, name)) {
            return &quirks_presets[i];
        }
    }
    return NULL;
}

static bool quirks_scope_applies(const char *scope)
{
    int i;

    if (!strcmp(scope, "generic")) {
        return true;
    }
    for (i = 0; quirks_scopes && quirks_scopes[i]; i++) {
        if (!strcmp(scope, quirks_scopes[i])) {
            return true;
        }
    }
    return false;
}

static bool quirks_apply(GHashTable *set, const char *token,
                         GHashTable *expanding, Error **errp)
{
    const QuirkPreset *preset;
    const QuirkInfo *quirk;
    bool enable = true;
    const char *id = token;

    if (token[0] == '+' || token[0] == '-') {
        enable = token[0] == '+';
        id = token + 1;
    }
    preset = quirks_find_preset(id);
    if (preset && token[0] != '+' && token[0] != '-') {
        int i;

        if (g_hash_table_contains(expanding, id)) {
            error_setg(errp, "quirks: preset cycle involving '%s'", id);
            return false;
        }
        g_hash_table_insert(expanding, (gpointer)id, GINT_TO_POINTER(1));
        for (i = 0; preset->members[i]; i++) {
            if (!quirks_apply(set, preset->members[i], expanding, errp)) {
                return false;
            }
        }
        g_hash_table_remove(expanding, id);
        return true;
    }
    quirk = quirks_find(id);
    if (!quirk) {
        error_setg(errp, "quirks: unknown quirk or preset '%s'", token);
        return false;
    }
    if (enable && !quirks_scope_applies(quirk->scope)) {
        error_setg(errp,
                   "quirks: quirk '%s' scope '%s' does not apply "
                   "to this machine", id, quirk->scope);
        return false;
    }
    if (enable) {
        g_hash_table_insert(set, (gpointer)quirk->id,
                            GINT_TO_POINTER(1));
    } else {
        g_hash_table_remove(set, quirk->id);
    }
    return true;
}

bool quirks_resolve(const char *spec, Error **errp)
{
    /*
     * A spec starting with +id/-id applies onto the current
     * resolved set, so -machine quirks=stock-hyj1,quirks=-id
     * composes (machine option values cannot carry ';').
     */
    GHashTable *set = (spec[0] == '+' || spec[0] == '-') &&
                      quirks_resolved
        ? g_hash_table_ref(quirks_resolved)
        : g_hash_table_new(g_str_hash, g_str_equal);
    GHashTable *expanding = g_hash_table_new(g_str_hash, g_str_equal);
    g_auto(GStrv) tokens = g_strsplit_set(spec, ";/", -1);
    int i;
    char *resolved;

    for (i = 0; tokens[i]; i++) {
        char *token = g_strstrip(tokens[i]);

        if (!*token) {
            continue;
        }
        if (!quirks_apply(set, token, expanding, errp)) {
            if (set != quirks_resolved) {
                g_hash_table_destroy(set);
            }
            g_hash_table_destroy(expanding);
            return false;
        }
    }
    g_hash_table_destroy(expanding);
    if (quirks_resolved && quirks_resolved != set) {
        g_hash_table_destroy(quirks_resolved);
    }
    quirks_resolved = set;
    resolved = quirks_resolved_string();
    info_report("quirks: spec '%s' resolved to {%s}", spec, resolved);
    g_free(resolved);
    return true;
}

bool quirks_enabled(const char *id)
{
    return quirks_resolved &&
           g_hash_table_contains(quirks_resolved, id);
}

static gint quirks_strcmp(gconstpointer a, gconstpointer b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

char *quirks_resolved_string(void)
{
    GList *keys, *l;
    GString *out = g_string_new(NULL);
    g_autoptr(GPtrArray) sorted = g_ptr_array_new();
    guint i;

    if (!quirks_resolved) {
        return g_strdup("");
    }
    keys = g_hash_table_get_keys(quirks_resolved);
    for (l = keys; l; l = l->next) {
        g_ptr_array_add(sorted, l->data);
    }
    g_list_free(keys);
    g_ptr_array_sort(sorted, quirks_strcmp);
    for (i = 0; i < sorted->len; i++) {
        if (out->len) {
            g_string_append_c(out, ',');
        }
        g_string_append(out, g_ptr_array_index(sorted, i));
    }
    return g_string_free(out, false);
}

/*
 * Vmstate pin: the resolved set travels with the snapshot; a
 * destination resolving a different set fails load loudly
 * instead of silently changing quirk behaviour mid-boot.
 */
static struct {
    uint8_t buf[2048];
} quirks_vmstate_state;
#define quirks_vmstate_buf ((char *)quirks_vmstate_state.buf)

static int quirks_pre_save(void *opaque)
{
    char *resolved = quirks_resolved_string();

    g_strlcpy(quirks_vmstate_buf, resolved,
              sizeof(quirks_vmstate_state.buf));
    g_free(resolved);
    return 0;
}

static bool quirks_set_contains(const char *set, const char *id)
{
    g_auto(GStrv) tokens = g_strsplit(set, ",", -1);
    int i;

    for (i = 0; tokens[i]; i++) {
        if (!strcmp(tokens[i], id)) {
            return true;
        }
    }
    return false;
}

/*
 * Snapshot-compat superset resume: destination may add quirks
 * the capture set lacked, only under the explicit
 * snapshot-compat quirk.  Added devices instantiate at reset
 * state at kernel entry and are probed fresh by the guest
 * kernel; the boot chain never saw them, which is a labelled
 * deviation from silicon (where ABL would probe them too).
 * Removing or changing a capture quirk still fails.  The one
 * implication folded in: dwc3-virtual-host implies
 * dwc3-gadget-core.
 */
static bool quirks_superset_ok(const char *capture,
                               const char *destination)
{
    g_auto(GStrv) tokens = g_strsplit(capture, ",", -1);
    int i;

    if (!quirks_set_contains(destination, "snapshot-compat")) {
        return false;
    }
    for (i = 0; tokens[i]; i++) {
        if (!*tokens[i] ||
            quirks_set_contains(destination, tokens[i])) {
            continue;
        }
        if (!strcmp(tokens[i], "dwc3-gadget-core") &&
            quirks_set_contains(destination, "dwc3-virtual-host")) {
            continue;
        }
        return false;
    }
    return true;
}

static int quirks_post_load(void *opaque, int version_id)
{
    char *resolved = quirks_resolved_string();
    int ret = 0;

    if (strcmp(resolved, quirks_vmstate_buf)) {
        if (quirks_superset_ok(quirks_vmstate_buf, resolved)) {
            warn_report("quirks: snapshot-compat superset resume: "
                        "capture {%s} destination {%s}; added "
                        "devices at reset state, boot chain never "
                        "saw them (labelled deviation)",
                        quirks_vmstate_buf, resolved);
        } else {
            error_report("quirks: vmstate resolved set {%s} does "
                         "not match destination {%s}",
                         quirks_vmstate_buf, resolved);
            ret = -EINVAL;
        }
    }
    g_free(resolved);
    return ret;
}

static const VMStateDescription quirks_vmstate = {
    .name = "quirks",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = quirks_pre_save,
    .post_load = quirks_post_load,
    .fields = (VMStateField[]) {
        VMSTATE_BUFFER(buf, typeof(quirks_vmstate_state)),
        VMSTATE_END_OF_LIST()
    },
};

void quirks_register_vmstate(void)
{
    vmstate_register(NULL, 0, &quirks_vmstate,
                     &quirks_vmstate_state);
}
