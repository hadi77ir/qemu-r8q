/*
 * r8q strict validation core: mode/config, violation records,
 * dedup + counters, check helpers, FSM/poll hooks, error
 * injection, and the SM8250 ACK-stub (SPMI/GCC) checker.
 * See include/hw/misc/r8q-strict.h and
 * contrib/r8q/STRICT-VALIDATION.md.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/misc/r8q-strict.h"
#include "hw/core/cpu.h"
#include "qemu/error-report.h"
#include "qemu/log.h"

static R8qStrictMode strict_mode = R8Q_STRICT_WARN;
static uint64_t strict_poll_limit;
static char *inject_peripheral;
static char *inject_point;
static uint64_t inject_remaining; /* UINT64_MAX = unlimited */
static uint64_t inject_fired;

static GMutex strict_lock;
static uint64_t kind_counts[R8Q_STRICT_KIND_MAX];
static uint64_t sev_counts[4];
static uint64_t total_violations;
static uint64_t logged_violations;
static uint64_t suppressed_violations;
static GHashTable *seen; /* dedup keys, capped */
static char *last_violation;

#define R8Q_STRICT_SEEN_MAX 4096
#define R8Q_STRICT_POLL_DEFAULT 5000000ULL

static const char *const kind_names[R8Q_STRICT_KIND_MAX] = {
    [R8Q_STRICT_KIND_RESERVED] = "reserved",
    [R8Q_STRICT_KIND_WIDTH] = "width",
    [R8Q_STRICT_KIND_ALIGNMENT] = "alignment",
    [R8Q_STRICT_KIND_READONLY] = "readonly",
    [R8Q_STRICT_KIND_UNKNOWN] = "unknown",
    [R8Q_STRICT_KIND_ORDERING] = "ordering",
    [R8Q_STRICT_KIND_POLL] = "poll",
    [R8Q_STRICT_KIND_DMA] = "dma",
    [R8Q_STRICT_KIND_IRQ_ACK] = "irq-ack",
};

void r8q_strict_set_mode(R8qStrictMode mode)
{
    strict_mode = mode;
}

R8qStrictMode r8q_strict_mode(void)
{
    return strict_mode;
}

const char *r8q_strict_mode_name(R8qStrictMode mode)
{
    switch (mode) {
    case R8Q_STRICT_OFF:
        return "off";
    case R8Q_STRICT_WARN:
        return "warn";
    case R8Q_STRICT_ASSERT:
        return "assert";
    }
    return "?";
}

bool r8q_strict_parse_mode(const char *str, R8qStrictMode *mode,
                           Error **errp)
{
    if (!strcmp(str, "off")) {
        *mode = R8Q_STRICT_OFF;
    } else if (!strcmp(str, "warn")) {
        *mode = R8Q_STRICT_WARN;
    } else if (!strcmp(str, "assert")) {
        *mode = R8Q_STRICT_ASSERT;
    } else {
        error_setg(errp, "strict-validation must be off|warn|assert, "
                   "got '%s'", str);
        return false;
    }
    return true;
}

void r8q_strict_set_poll_limit(uint64_t limit)
{
    strict_poll_limit = limit;
}

uint64_t r8q_strict_poll_limit(void)
{
    return strict_poll_limit;
}

bool r8q_strict_set_inject(const char *spec, Error **errp)
{
    g_auto(GStrv) parts = NULL;
    uint64_t count = 1;

    g_mutex_lock(&strict_lock);
    g_clear_pointer(&inject_peripheral, g_free);
    g_clear_pointer(&inject_point, g_free);
    inject_remaining = 0;
    inject_fired = 0;
    g_mutex_unlock(&strict_lock);

    if (!spec || !*spec) {
        return true;
    }
    parts = g_strsplit(spec, ":", 3);
    if (!parts[0] || !*parts[0] || !parts[1] || !*parts[1] ||
        (parts[2] && !*parts[2])) {
        error_setg(errp, "strict-validation-inject must be "
                   "<peripheral>:<point>[:<count>], got '%s'", spec);
        return false;
    }
    if (parts[2]) {
        char *end = NULL;

        count = g_ascii_strtoull(parts[2], &end, 0);
        if (!end || *end) {
            error_setg(errp, "strict-validation-inject count '%s' "
                       "is not a number", parts[2]);
            return false;
        }
        if (count == 0) {
            count = UINT64_MAX; /* 0 = unlimited */
        }
    }
    g_mutex_lock(&strict_lock);
    inject_peripheral = g_strdup(parts[0]);
    inject_point = g_strdup(parts[1]);
    inject_remaining = count;
    g_mutex_unlock(&strict_lock);
    return true;
}

char *r8q_strict_inject_spec(void)
{
    char *spec;

    g_mutex_lock(&strict_lock);
    if (!inject_peripheral) {
        spec = g_strdup("");
    } else if (inject_remaining == UINT64_MAX) {
        spec = g_strdup_printf("%s:%s:0", inject_peripheral,
                               inject_point);
    } else {
        spec = g_strdup_printf("%s:%s:%" PRIu64, inject_peripheral,
                               inject_point, inject_remaining);
    }
    g_mutex_unlock(&strict_lock);
    return spec;
}

bool r8q_strict_should_inject(const char *peripheral,
                              const char *point)
{
    bool fire = false;

    if (!r8q_strict_enabled()) {
        return false;
    }
    g_mutex_lock(&strict_lock);
    if (inject_peripheral && inject_remaining &&
        !strcmp(inject_peripheral, peripheral) &&
        !strcmp(inject_point, point)) {
        fire = true;
        inject_fired++;
        if (inject_remaining != UINT64_MAX) {
            inject_remaining--;
        }
    }
    g_mutex_unlock(&strict_lock);
    if (fire) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "strict-inject[%s:%s] pc=%#018" PRIx64 "\n",
                      peripheral, point, r8q_strict_guest_pc());
    }
    return fire;
}

uint64_t r8q_strict_guest_pc(void)
{
    CPUState *cs = current_cpu;

    if (!cs || !cs->cc->get_pc) {
        return 0;
    }
    return cs->cc->get_pc(cs);
}

static void strict_summary_at_exit(void)
{
    if (strict_mode != R8Q_STRICT_OFF && total_violations) {
        g_autofree char *summary = r8q_strict_summary();

        fprintf(stderr, "%s", summary);
    }
}

bool r8q_strict_violation_pc(uint64_t pc, R8qStrictKind kind,
                             R8qStrictSev sev,
                             const char *peripheral, const char *rule,
                             const char *reg, uint64_t offset,
                             uint64_t expected, uint64_t actual,
                             const char *reference)
{
    static bool atexit_registered;
    g_autofree char *key = NULL;
    g_autofree char *record = NULL;
    bool duplicate = false;
    bool stop;

    if (!r8q_strict_enabled()) {
        return false;
    }
    if (!pc) {
        pc = r8q_strict_guest_pc();
    }
    record = g_strdup_printf(
        "strict[S%d] %s.%s kind=%s pc=%#018" PRIx64 " cpu=%d "
        "reg=%s off=%#010" PRIx64 " expected=%#018" PRIx64
        " actual=%#018" PRIx64 " hw=\"%s\"\n",
        sev, peripheral, rule, kind_names[kind], pc,
        current_cpu ? current_cpu->cpu_index : -1,
        reg ? reg : "-", offset, expected, actual,
        reference ? reference : "");
    key = g_strdup_printf("%s.%s|%s|%" PRIx64 "|%" PRIx64 "|%" PRIx64
                          "|%" PRIx64,
                          peripheral, rule, reg ? reg : "-",
                          offset, pc, expected, actual);

    g_mutex_lock(&strict_lock);
    if (!atexit_registered) {
        atexit_registered = true;
        atexit(strict_summary_at_exit);
    }
    if (!seen) {
        seen = g_hash_table_new_full(g_str_hash, g_str_equal,
                                     g_free, NULL);
    }
    total_violations++;
    kind_counts[kind]++;
    sev_counts[sev]++;
    g_free(last_violation);
    last_violation = g_strdup(record);
    if (g_hash_table_contains(seen, key)) {
        duplicate = true;
        suppressed_violations++;
    } else {
        if (g_hash_table_size(seen) < R8Q_STRICT_SEEN_MAX) {
            g_hash_table_add(seen, g_steal_pointer(&key));
        }
        logged_violations++;
    }
    g_mutex_unlock(&strict_lock);

    if (!duplicate) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s", record);
    }
    stop = strict_mode == R8Q_STRICT_ASSERT && sev >= R8Q_STRICT_S2;
    if (stop) {
        error_report("%sstrict-validation=assert: stopping on "
                     "S%d violation", record, sev);
        abort();
    }
    return false;
}

bool r8q_strict_violation(R8qStrictKind kind, R8qStrictSev sev,
                          const char *peripheral, const char *rule,
                          const char *reg, uint64_t offset,
                          uint64_t expected, uint64_t actual,
                          const char *reference)
{
    return r8q_strict_violation_pc(0, kind, sev, peripheral, rule,
                                   reg, offset, expected, actual,
                                   reference);
}

bool r8q_strict_check_reserved(const char *peripheral,
                               const char *rule, const char *reg,
                               uint64_t offset, uint64_t value,
                               uint64_t writable_mask,
                               const char *reference)
{
    if (!r8q_strict_enabled() || !(value & ~writable_mask)) {
        return true;
    }
    return r8q_strict_violation(R8Q_STRICT_KIND_RESERVED,
                                R8Q_STRICT_S1, peripheral, rule, reg,
                                offset, writable_mask, value,
                                reference);
}

bool r8q_strict_check_access(const char *peripheral,
                             const char *rule, const char *reg,
                             uint64_t offset, unsigned size,
                             unsigned allowed_sizes, unsigned align,
                             bool is_write, const char *reference)
{
    bool ok = true;

    if (!r8q_strict_enabled()) {
        return true;
    }
    if (allowed_sizes && !(allowed_sizes & (1u << size))) {
        ok = r8q_strict_violation(R8Q_STRICT_KIND_WIDTH,
                                  R8Q_STRICT_S1, peripheral, rule,
                                  reg, offset, allowed_sizes, size,
                                  reference);
    }
    if (align > 1 && (offset & (align - 1))) {
        ok = r8q_strict_violation(R8Q_STRICT_KIND_ALIGNMENT,
                                  R8Q_STRICT_S1, peripheral, rule,
                                  reg, offset, align, offset,
                                  reference) && ok;
    }
    (void)is_write;
    return ok;
}

bool r8q_strict_check_readonly(const char *peripheral,
                               const char *rule, const char *reg,
                               uint64_t offset, uint64_t value,
                               const char *reference)
{
    if (!r8q_strict_enabled()) {
        return true;
    }
    return r8q_strict_violation(R8Q_STRICT_KIND_READONLY,
                                R8Q_STRICT_S1, peripheral, rule, reg,
                                offset, 0, value, reference);
}

bool r8q_strict_check_unknown(const char *peripheral,
                              const char *rule, const char *reg,
                              uint64_t offset, bool is_write,
                              uint64_t value, const char *reference)
{
    if (!r8q_strict_enabled()) {
        return true;
    }
    (void)is_write;
    return r8q_strict_violation(R8Q_STRICT_KIND_UNKNOWN,
                                R8Q_STRICT_S0, peripheral, rule, reg,
                                offset, 0, value, reference);
}

bool r8q_strict_check_dma(uint64_t pc, const char *peripheral,
                          const char *rule, const char *reg,
                          uint64_t offset, uint64_t addr,
                          uint64_t len, uint64_t align,
                          uint64_t range_lo, uint64_t range_hi,
                          R8qStrictSev sev, const char *reference)
{
    bool ok = true;

    if (!r8q_strict_enabled() || !len) {
        return true;
    }
    if (!addr || (align > 1 && (addr & (align - 1)))) {
        ok = r8q_strict_violation_pc(pc, R8Q_STRICT_KIND_DMA, sev,
                                     peripheral, rule, reg, offset,
                                     align, addr, reference);
    }
    if (addr + len < addr) {
        ok = r8q_strict_violation_pc(pc, R8Q_STRICT_KIND_DMA, sev,
                                     peripheral, rule, reg, offset,
                                     UINT64_MAX - len, addr,
                                     reference) && ok;
    } else if (range_hi &&
               (addr < range_lo || addr + len > range_hi)) {
        ok = r8q_strict_violation_pc(pc, R8Q_STRICT_KIND_DMA, sev,
                                     peripheral, rule, reg, offset,
                                     range_hi, addr + len,
                                     reference) && ok;
    }
    return ok;
}

bool r8q_strict_check_irq_ack(const char *peripheral,
                              const char *rule, const char *reg,
                              uint64_t offset, uint64_t ack,
                              uint64_t pending, uint64_t writable_mask,
                              bool strict_pending,
                              const char *reference)
{
    bool ok = true;

    if (!r8q_strict_enabled() || !ack) {
        return true;
    }
    if (ack & ~writable_mask) {
        ok = r8q_strict_violation(R8Q_STRICT_KIND_IRQ_ACK,
                                  R8Q_STRICT_S1, peripheral, rule,
                                  reg, offset, writable_mask, ack,
                                  reference);
    }
    if (strict_pending && (ack & writable_mask & ~pending)) {
        ok = r8q_strict_violation(R8Q_STRICT_KIND_IRQ_ACK,
                                  R8Q_STRICT_S1, peripheral, rule,
                                  reg, offset, pending, ack,
                                  reference) && ok;
    }
    return ok;
}

void r8q_strict_fsm_init(R8qStrictFsm *fsm, const char *peripheral,
                         const char *name,
                         const char *const *state_names,
                         const uint64_t *allowed, int n_states,
                         int initial, const char *reference)
{
    *fsm = (R8qStrictFsm) {
        .peripheral = peripheral,
        .name = name,
        .state_names = state_names,
        .allowed = allowed,
        .n_states = n_states,
        .state = initial,
        .reference = reference,
    };
}

bool r8q_strict_fsm_transition(R8qStrictFsm *fsm, int to,
                               const char *reg, uint64_t offset)
{
    bool ok = true;

    if (r8q_strict_enabled() && to != fsm->state &&
        (to < 0 || to >= fsm->n_states ||
         !(fsm->allowed[fsm->state] & (1ULL << to)))) {
        g_autofree char *rule = g_strdup_printf(
            "%s-%s-to-%s", fsm->name,
            fsm->state_names[fsm->state],
            (to >= 0 && to < fsm->n_states) ?
                fsm->state_names[to] : "?");

        ok = r8q_strict_violation(R8Q_STRICT_KIND_ORDERING,
                                  R8Q_STRICT_S2, fsm->peripheral,
                                  rule, reg, offset,
                                  fsm->allowed[fsm->state],
                                  to >= 0 ? (1ULL << to) : 0,
                                  fsm->reference);
    }
    if (to >= 0 && to < fsm->n_states) {
        fsm->state = to;
    }
    return ok;
}

bool r8q_strict_fsm_expect(R8qStrictFsm *fsm, uint64_t state_mask,
                           const char *rule, const char *reg,
                           uint64_t offset, uint64_t value)
{
    if (!r8q_strict_enabled() ||
        (state_mask & (1ULL << fsm->state))) {
        return true;
    }
    return r8q_strict_violation(R8Q_STRICT_KIND_ORDERING,
                                R8Q_STRICT_S2, fsm->peripheral, rule,
                                reg, offset, state_mask, value,
                                fsm->reference);
}

bool r8q_strict_poll(R8qStrictPoll *poll, uint64_t value, bool done)
{
    uint64_t limit;

    if (!r8q_strict_enabled()) {
        return true;
    }
    if (done || (poll->started && value != poll->last_value)) {
        poll->count = 0;
        poll->reported = false;
    }
    poll->started = true;
    poll->last_value = value;
    if (done) {
        return true;
    }
    poll->count++;
    limit = strict_poll_limit ? strict_poll_limit :
            (poll->limit ? poll->limit : R8Q_STRICT_POLL_DEFAULT);
    if (poll->count > limit && !poll->reported) {
        poll->reported = true;
        return r8q_strict_violation(R8Q_STRICT_KIND_POLL,
                                    R8Q_STRICT_S0, poll->peripheral,
                                    poll->rule, poll->reg,
                                    poll->offset, limit, poll->count,
                                    poll->reference);
    }
    return true;
}

void r8q_strict_poll_reset(R8qStrictPoll *poll)
{
    poll->count = 0;
    poll->reported = false;
    poll->started = false;
}

/*
 * SPMI/GCC ACK-stub checker, called from sm8250_ack_read/write.
 * Rules follow spec sections 4.2/4.3/6 and must stay silent on
 * stock.
 */
bool r8q_strict_ack_access(const char *name, const char *kind,
                           uint64_t offset, unsigned size,
                           bool is_write, uint64_t value)
{
    bool is_spmi = !strncmp(kind, "spmi-", 5);
    bool is_gcc = !strcmp(kind, "gcc");

    if (!r8q_strict_enabled() || (!is_spmi && !is_gcc)) {
        return false;
    }
    /* ACK windows: 1/2/4-byte legal, 8-byte split by the core. */
    r8q_strict_check_access(name, "access-size", kind, offset, size,
                            (1u << 1) | (1u << 2) | (1u << 4), 1,
                            is_write,
                            "SM8250 MMIO blocks are 4-byte register "
                            "files; byte access only via SPMI arbiter");
    if (!is_write) {
        return false;
    }
    if (is_gcc) {
        /*
         * CBCR CLK_OFF (bit31) and FSM (bits30:28) are RO status;
         * writing them is ignored by hardware.  Only flag the
         * full-word write that sets both, to stay silent on the
         * RMW readback pollution the ones-mask creates (spec 6.3).
         */
        if (size == 4 && (value & 0xf0000000U) == 0xf0000000U) {
            r8q_strict_check_readonly(
                name, "cbcr-status-write", "CBCR", offset, value,
                "clk-branch: CLK_OFF/FSM are RO; hw ignores the "
                "write, enable is bit0 + CLK_OFF poll");
        }
        return r8q_strict_should_inject("gcc", "pll-nolock");
    }
    /* SPMI channel command word: EE stride 0x80, APID 0x10000. */
    if (size == 4 &&
        ((!strcmp(kind, "spmi-ee") && (offset & 0x7f) == 0) ||
         (!strcmp(kind, "spmi-apid") && (offset & 0xffff) == 0))) {
        unsigned opc = value >> 27;
        bool mainline = opc <= 16;
        bool sbl1 = value & ((1U << 27) | (1U << 26));

        if (!mainline && !sbl1) {
            r8q_strict_violation(
                R8Q_STRICT_KIND_ORDERING, R8Q_STRICT_S2, name,
                "cmd-opcode", "CMD", offset, 16, opc,
                "spmi-pmic-arb fmt_cmd: opc>16 is not a command; "
                "arbiter drops it, STATUS never DONE");
        }
        /*
         * bc (bits2:0) is byte_count-1 <= 7 by construction in
         * mainline fmt; SBL1 uses bits3:0 as len-1 (spec 6.1),
         * so only flag lengths legal under neither: len-1 > 7
         * with bit26/27 set is SBL1-legal up to 15.  Nothing to
         * flag today; the check lands with the opcode fix.
         */
    }
    if (!strcmp(kind, "spmi-arbiter") && size == 4 &&
        offset >= 0x900 && (offset & 3)) {
        r8q_strict_check_access(
            name, "apid-map-align", "PPID_MAP", offset, size,
            1u << 4, 4, true,
            "arbiter PPID map is a 4-byte register array at +0x900");
    }
    return r8q_strict_should_inject("spmi", "status-error");
}

uint64_t r8q_strict_violation_count(void)
{
    uint64_t total;

    g_mutex_lock(&strict_lock);
    total = total_violations;
    g_mutex_unlock(&strict_lock);
    return total;
}

char *r8q_strict_summary(void)
{
    GString *s = g_string_new(NULL);
    int i;

    g_mutex_lock(&strict_lock);
    g_string_append_printf(
        s, "strict-validation: mode=%s violations=%" PRIu64
        " logged=%" PRIu64 " suppressed=%" PRIu64
        " injected=%" PRIu64 "\n",
        r8q_strict_mode_name(strict_mode), total_violations,
        logged_violations, suppressed_violations, inject_fired);
    g_string_append_printf(s, "strict-validation: sev S0=%" PRIu64
                           " S1=%" PRIu64 " S2=%" PRIu64
                           " S3=%" PRIu64 "\n",
                           sev_counts[0], sev_counts[1],
                           sev_counts[2], sev_counts[3]);
    for (i = 0; i < R8Q_STRICT_KIND_MAX; i++) {
        if (kind_counts[i]) {
            g_string_append_printf(s, "strict-validation: kind %s=%"
                                   PRIu64 "\n", kind_names[i],
                                   kind_counts[i]);
        }
    }
    if (last_violation) {
        g_string_append_printf(s, "strict-validation: last %s",
                               last_violation);
    }
    g_mutex_unlock(&strict_lock);
    return g_string_free(s, false);
}

void r8q_strict_reset(void)
{
    g_mutex_lock(&strict_lock);
    memset(kind_counts, 0, sizeof(kind_counts));
    memset(sev_counts, 0, sizeof(sev_counts));
    total_violations = logged_violations = suppressed_violations = 0;
    inject_fired = 0;
    g_clear_pointer(&last_violation, g_free);
    if (seen) {
        g_hash_table_remove_all(seen);
    }
    g_mutex_unlock(&strict_lock);
}
