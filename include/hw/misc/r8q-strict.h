/*
 * r8q strict validation: common helper API for peripheral models.
 *
 * Design/reference spec: contrib/r8q/STRICT-VALIDATION.md.  In
 * short: strictness is a lens, not a behaviour change.  In warn
 * mode (the r8q machine default) a check only observes and
 * reports; the guest-visible result of every access is identical
 * to the unvalidated model, so stock firmware keeps booting
 * exactly as before.  In assert mode a severity >= S2 violation
 * additionally aborts the process with the violation record, for
 * guest-driver conformance runs.  S0/S1 always just log.
 *
 * Every violation record names the guest: rule id
 * ("<peripheral>.<rule>"), guest PC (current_cpu's get_pc, or an
 * origin PC stashed at issue time for async work), vCPU index,
 * register name/offset, expected vs actual, and a reference note
 * saying what hardware would do.  Identical (rule, PC, register,
 * expected, actual) records are logged once and counted after
 * that; counters are readable via r8q_strict_summary(), the HMP
 * "info r8q-strict" command, and the r8q machine's
 * "strict-validation-summary" QOM property.
 *
 * Model authors: call the check helpers from MMIO/DMA/IRQ paths.
 * All helpers are no-ops (returning true) when the mode is off,
 * and none of them alter device state.  Keep rules to hardware
 * truth, not driver style, and check state rather than history
 * where the model pre-does init steps for the guest (pre-enabled
 * UFS, PMIC presets): see spec section 6 before adding a rule.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_R8Q_STRICT_H
#define HW_MISC_R8Q_STRICT_H

#include "qapi/error.h"

typedef enum R8qStrictMode {
    R8Q_STRICT_OFF = 0,
    R8Q_STRICT_WARN,
    R8Q_STRICT_ASSERT,
} R8qStrictMode;

/* Severity, spec section 2.  Assert mode stops on S2 and above. */
typedef enum R8qStrictSev {
    R8Q_STRICT_S0 = 0,  /* legal but noteworthy: spin, unmodelled */
    R8Q_STRICT_S1,      /* reserved/RO write, wrong size, ack-none */
    R8Q_STRICT_S2,      /* ordering/state hw would fail or hang on */
    R8Q_STRICT_S3,      /* would corrupt: DMA into MMIO/secure */
} R8qStrictSev;

typedef enum R8qStrictKind {
    R8Q_STRICT_KIND_RESERVED = 0,
    R8Q_STRICT_KIND_WIDTH,
    R8Q_STRICT_KIND_ALIGNMENT,
    R8Q_STRICT_KIND_READONLY,
    R8Q_STRICT_KIND_UNKNOWN,
    R8Q_STRICT_KIND_ORDERING,
    R8Q_STRICT_KIND_POLL,
    R8Q_STRICT_KIND_DMA,
    R8Q_STRICT_KIND_IRQ_ACK,
    R8Q_STRICT_KIND_MAX,
} R8qStrictKind;

/* Mode/config.  Set from the r8q machine properties. */
void r8q_strict_set_mode(R8qStrictMode mode);
R8qStrictMode r8q_strict_mode(void);
const char *r8q_strict_mode_name(R8qStrictMode mode);
bool r8q_strict_parse_mode(const char *str, R8qStrictMode *mode,
                           Error **errp);
/* Global poll-spin bound override; 0 = per-tracker default. */
void r8q_strict_set_poll_limit(uint64_t limit);
uint64_t r8q_strict_poll_limit(void);

/* Fast-path gate for hot MMIO paths. */
static inline bool r8q_strict_enabled(void)
{
    return r8q_strict_mode() != R8Q_STRICT_OFF;
}

/*
 * Error-injection config, spec section 7.  Spec string is
 * "<peripheral>:<point>[:<count>]" (count defaults to 1, 0 =
 * unlimited); empty/NULL clears it.  A model calls
 * r8q_strict_should_inject() at its injection point and, if it
 * returns true, deliberately returns the hardware error a correct
 * guest must handle.  Injection is never on by default and is
 * the only strict feature that changes guest-visible behaviour.
 */
bool r8q_strict_set_inject(const char *spec, Error **errp);
char *r8q_strict_inject_spec(void); /* g_strdup'd, "" if unset */
bool r8q_strict_should_inject(const char *peripheral,
                              const char *point);

/*
 * Guest PC of the accessing vCPU (0 outside vCPU context, e.g.
 * qtest).  Async paths (DMA, sendback, timers) must stash this at
 * issue time and pass it to r8q_strict_violation_pc() so the
 * record names the originating guest instruction, not a bottom
 * half.
 */
uint64_t r8q_strict_guest_pc(void);

/*
 * Core violation record.  @expected/@actual are the numeric
 * contract and the observed value (mask vs value, state mask vs
 * state, limit vs count, ...); @reference is a one-line
 * "hardware would..." note with its source.  Returns false
 * always, so checks can tail-return it.
 */
bool r8q_strict_violation(R8qStrictKind kind, R8qStrictSev sev,
                          const char *peripheral, const char *rule,
                          const char *reg, uint64_t offset,
                          uint64_t expected, uint64_t actual,
                          const char *reference);
bool r8q_strict_violation_pc(uint64_t pc, R8qStrictKind kind,
                             R8qStrictSev sev,
                             const char *peripheral, const char *rule,
                             const char *reg, uint64_t offset,
                             uint64_t expected, uint64_t actual,
                             const char *reference);

/* --- Check helpers: true = conformant (or validation off). --- */

/* Write sets bits outside @writable_mask (S1). */
bool r8q_strict_check_reserved(const char *peripheral,
                               const char *rule, const char *reg,
                               uint64_t offset, uint64_t value,
                               uint64_t writable_mask,
                               const char *reference);

/*
 * Access width/alignment (S1): @size must be in @allowed_sizes
 * (bitmask, bit n = n-byte accesses legal) and @offset must be
 * @align-aligned (align 0/1 = any).  Note the memory core may
 * already split/merge accesses per MemoryRegionOps; this catches
 * what reaches the model, and documents the legal set.
 */
bool r8q_strict_check_access(const char *peripheral,
                             const char *rule, const char *reg,
                             uint64_t offset, unsigned size,
                             unsigned allowed_sizes, unsigned align,
                             bool is_write, const char *reference);

/* Write to a read-only register (S1). */
bool r8q_strict_check_readonly(const char *peripheral,
                               const char *rule, const char *reg,
                               uint64_t offset, uint64_t value,
                               const char *reference);

/* Access to an unmodelled offset in a modelled window (S0). */
bool r8q_strict_check_unknown(const char *peripheral,
                              const char *rule, const char *reg,
                              uint64_t offset, bool is_write,
                              uint64_t value, const char *reference);

/*
 * DMA descriptor/buffer check (S2, or @sev for range hits):
 * @addr must be @align-aligned and non-zero when @len is
 * non-zero, @addr+@len must not overflow, and the range must lie
 * inside [@range_lo, @range_hi) when @range_hi is non-zero
 * (pass 0/0 for alignment/overflow only, e.g. generic PCI DMA).
 * @pc is the origin PC stashed at doorbell/issue time.
 */
bool r8q_strict_check_dma(uint64_t pc, const char *peripheral,
                          const char *rule, const char *reg,
                          uint64_t offset, uint64_t addr,
                          uint64_t len, uint64_t align,
                          uint64_t range_lo, uint64_t range_hi,
                          R8qStrictSev sev, const char *reference);

/*
 * IRQ ack semantics (S1): acking bits outside @writable_mask is
 * a reserved-bit ack; if @strict_pending, acking defined bits
 * that are not in @pending is ack-of-nothing.  Leave
 * @strict_pending false for plain W1C status registers where
 * ack-all is architecturally harmless (UFS IS); set it where
 * the ack itself is a command (channel/doorbell acks).
 */
bool r8q_strict_check_irq_ack(const char *peripheral,
                              const char *rule, const char *reg,
                              uint64_t offset, uint64_t ack,
                              uint64_t pending, uint64_t writable_mask,
                              bool strict_pending,
                              const char *reference);

/*
 * Ordering state machine hook.  The model owns the FSM storage
 * (usually embedded in device state); @allowed[from] is the
 * bitmask of legal next states (<= 64 states).  Transitioning
 * to the current state is always legal (idempotent re-enable).
 * An illegal transition records S2 and still moves the FSM, so
 * one guest bug does not cascade into a stream of records.
 * r8q_strict_fsm_expect() checks "must be in one of these
 * states" without transitioning (doorbell-before-enable).
 */
typedef struct R8qStrictFsm {
    const char *peripheral;
    const char *name;
    const char *const *state_names;
    const uint64_t *allowed; /* per from-state, bitmask of to */
    int n_states;
    int state;
    const char *reference;
} R8qStrictFsm;

void r8q_strict_fsm_init(R8qStrictFsm *fsm, const char *peripheral,
                         const char *name,
                         const char *const *state_names,
                         const uint64_t *allowed, int n_states,
                         int initial, const char *reference);
bool r8q_strict_fsm_transition(R8qStrictFsm *fsm, int to,
                               const char *reg, uint64_t offset);
bool r8q_strict_fsm_expect(R8qStrictFsm *fsm, uint64_t state_mask,
                           const char *rule, const char *reg,
                           uint64_t offset, uint64_t value);

/*
 * Poll-spin detection (S0, spec section 3): call on every status
 * read with the value read and whether it satisfies the poll.
 * Consecutive unsatisfied reads of an unchanged value count up;
 * progress (value change) or satisfaction resets.  Exceeding
 * the limit (global override, else @limit, else 5,000,000)
 * records once per episode.  This detects livelock; it never
 * enforces a deadline, because stock firmware polls against a
 * host-time timer and TCG speed varies.
 */
typedef struct R8qStrictPoll {
    const char *peripheral;
    const char *rule;
    const char *reg;
    uint64_t offset;
    uint64_t limit;
    const char *reference;
    uint64_t count;
    uint64_t last_value;
    bool reported;
    bool started;
} R8qStrictPoll;

bool r8q_strict_poll(R8qStrictPoll *poll, uint64_t value, bool done);
void r8q_strict_poll_reset(R8qStrictPoll *poll);

/*
 * Checker for the SM8250 ACK register-file stubs
 * (hw/arm/sm8250.c, sm8250_ack_read/write): SPMI arbiter/APID/EE
 * and GCC rules from spec sections 4.2/4.3.  Rules are
 * deliberately conservative per spec
 * section 6: both SPMI command-word conventions (mainline
 * opcode and SBL1's bit26 write) are accepted, GCC ones-mask
 * pollution is not blamed on the guest, 8-byte ACK accesses
 * stay legal.
 *
 * @kind is one of "gcc", "spmi-arbiter", "spmi-apid", "spmi-ee";
 * other names are ignored.  Returns the error-injection verdict
 * for the access (spmi:status-error / gcc:pll-nolock points) so
 * the caller can apply it when it wires this in; false today
 * unless injection is configured for that point.
 */
bool r8q_strict_ack_access(const char *name, const char *kind,
                           uint64_t offset, unsigned size,
                           bool is_write, uint64_t value);

/* Counters and summary (monitor/QOM/qtest readable). */
uint64_t r8q_strict_violation_count(void);
char *r8q_strict_summary(void); /* g_strdup'd, multi-line */
void r8q_strict_reset(void);    /* counters/dedup; config kept */

#endif /* HW_MISC_R8Q_STRICT_H */
