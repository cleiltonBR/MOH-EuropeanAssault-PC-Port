/*
 * Small host-side diagnostics used by generated Xbox code.
 *
 * These functions report unresolved indirect calls and explicit
 * recompilation gaps. They do not fabricate game behavior or return fake
 * translated functions.
 */
#include <stdint.h>
#include <stdio.h>

void recomp_icall_fail_log(uint32_t va)
{
    fprintf(stderr, "[recomp] indirect call target 0x%08X has no translation\n",
            (unsigned)va);
    fflush(stderr);
}

void recomp_icall_not_code_log(uint32_t va)
{
    fprintf(stderr, "[recomp] indirect call target 0x%08X is not known game code\n",
            (unsigned)va);
    fflush(stderr);
}

/*
 * Manual dispatch hook. Returning NULL is the documented "no override"
 * result; generated dispatch then falls through to recomp_lookup().
 * Game-specific overrides remain in the title's recomp_manual.c when present.
 */
typedef void (*recomp_func_t)(void);

recomp_func_t recomp_lookup_manual(uint32_t xbox_va)
{
    (void)xbox_va;
    return (recomp_func_t)0;
}

void recomp_unimpl(const char *text, uint32_t va)
{
    fprintf(stderr, "[recomp] unimplemented operation at Xbox VA 0x%08X: %s\n",
            (unsigned)va, text ? text : "(no description)");
    fflush(stderr);
}

/*
 * Lote A (2026-12-13): runtime symbols the XRecomp 0.19.6 generated code
 * references that the 0.19.0 gen did not. Contracts are the declarations
 * and comments in the generated recomp_types.h (cleiltonBR/Xrecomp,
 * MIT, head c34529a); these are the smallest correct implementations for
 * this runtime, not stubs that skip guest execution:
 *
 * - recomp_seh_anchor: real per-thread registry of the native setjmp
 *   anchors lifted SEH frames arm. SEH dispatch itself is Lote B; until
 *   then an anchor simply never fires, which is exactly the pre-Lote-A
 *   behaviour (no anchors existed), and the registry is what dispatch
 *   will longjmp through.
 * - recomp_divide_error / recomp_cut_body / recomp_misdecoded: the
 *   fork's no-handler path -- report the exact guest site and stop,
 *   instead of silently corrupting registers/stack by returning.
 * - recomp_resume_*: save-state resume (XBA-250) is never armed in this
 *   runtime (g_cpu.r_resume stays NULL), so the resume blocks in lifted
 *   code are unreachable; recomp_resume_lost is fatal if that changes.
 * - recomp_stack_switch_*: one site in this title (0x002BFFFF ret).
 *   Returning at once is the fork's own switching-off behaviour and the
 *   pre-Lote-A behaviour; the hit is logged once so a device log proves
 *   whether the site is reached at all before anyone ports host-stack
 *   switching (Lote B candidate).
 * - xbox_ReadCr/WriteCr/ReadDr/WriteDr: one stored value per register,
 *   console reset values, first write of each logged (the header's
 *   contract). No gen call site in this title today; link completeness.
 */
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include "xbox_memory_layout.h"

typedef struct recomp_seh_desc {
    uint32_t        func_va;
    uint32_t        n_resume;
    const uint32_t *resume;
} recomp_seh_desc;

#define RECOMP_SEH_ANCHORS 256
typedef struct {
    uint32_t reg;       /* guest VA of the fs:[0] registration record */
    uint32_t ebp;       /* frame ebp the anchor was armed with */
    uint32_t func_va;
    jmp_buf  native;
    int      used;
} recomp_seh_anchor_slot;
static RECOMP_TLS recomp_seh_anchor_slot s_seh_anchors[RECOMP_SEH_ANCHORS];
static RECOMP_TLS unsigned s_seh_anchor_next;

jmp_buf *recomp_seh_anchor(uint32_t reg, uint32_t ebp, const recomp_seh_desc *d)
{
    uint32_t func_va = d ? d->func_va : 0;
    int i;
    for (i = 0; i < RECOMP_SEH_ANCHORS; i++) {
        recomp_seh_anchor_slot *s = &s_seh_anchors[i];
        if (s->used && s->reg == reg && s->ebp == ebp && s->func_va == func_va)
            return &s->native;   /* re-armed by the same frame */
    }
    for (i = 0; i < RECOMP_SEH_ANCHORS; i++) {
        recomp_seh_anchor_slot *s = &s_seh_anchors[i];
        if (!s->used) {
            s->used = 1; s->reg = reg; s->ebp = ebp; s->func_va = func_va;
            fprintf(stderr, "[LOTE-A][SEH] anchor armed func=0x%08X reg=0x%08X ebp=0x%08X resume=%u\n",
                    (unsigned)func_va, (unsigned)reg, (unsigned)ebp,
                    d ? (unsigned)d->n_resume : 0u);
            fflush(stderr);
            return &s->native;
        }
    }
    /* Full: recycle round-robin. A recycled anchor belongs to a frame
     * that has long returned in every realistic nesting (256 live SEH
     * frames on one thread do not occur in this title). */
    {
        recomp_seh_anchor_slot *s = &s_seh_anchors[s_seh_anchor_next++ % RECOMP_SEH_ANCHORS];
        s->used = 1; s->reg = reg; s->ebp = ebp; s->func_va = func_va;
        return &s->native;
    }
}

void recomp_divide_error(uint32_t va, uint32_t divisor)
{
    fprintf(stderr,
        "[LOTE-A][DIVIDE] guest divide error at 0x%08X divisor=0x%08X "
        "eax=0x%08X edx=0x%08X esp=0x%08X ebp=0x%08X -- no SEH dispatch yet (Lote B), stopping\n",
        (unsigned)va, (unsigned)divisor, (unsigned)g_eax, (unsigned)g_edx,
        (unsigned)g_esp, (unsigned)g_ebp);
    fflush(stderr);
    abort();
}

void recomp_cut_body(uint32_t va)
{
    fprintf(stderr,
        "[LOTE-A][CUT-BODY] lifted body ran off its end at 0x%08X esp=0x%08X ebp=0x%08X -- stopping\n",
        (unsigned)va, (unsigned)g_esp, (unsigned)g_ebp);
    fflush(stderr);
    abort();
}

void recomp_misdecoded(const char *text, uint32_t va)
{
    const char *trap = getenv("RECOMP_MISDECODE_TRAP");
    fprintf(stderr, "[LOTE-A][MISDECODE] %s at 0x%08X\n",
            text ? text : "?", (unsigned)va);
    fflush(stderr);
    if (!trap || trap[0] != '0')
        abort();
}

uint32_t recomp_resume_site(uint32_t func)
{
    /* Unreachable while no resume plan is armed (g_cpu.r_resume NULL):
     * the lifter only enters a resume block in resume mode. */
    fprintf(stderr, "[LOTE-A][RESUME] site asked for func=0x%08X with no plan armed\n",
            (unsigned)func);
    fflush(stderr);
    return 0;
}

uint32_t recomp_resume_ebp(void) { return g_ebp; }
uint32_t recomp_resume_target(void) { return g_eax; }

void recomp_resume_lost(uint32_t func, uint32_t site)
{
    fprintf(stderr, "[LOTE-A][RESUME] lost: func=0x%08X site=0x%08X -- stopping\n",
            (unsigned)func, (unsigned)site);
    fflush(stderr);
    abort();
}

void recomp_stack_switch_ret(uint32_t saved_esp, uint32_t loaded_esp,
                             uint32_t entry_ret, uint32_t ret_imm, uint32_t site)
{
    static volatile int logged;
    if (logged < 4) {
        logged++;
        fprintf(stderr,
            "[LOTE-A][STACK-SWITCH] site=0x%08X saved_esp=0x%08X loaded_esp=0x%08X "
            "entry_ret=0x%08X ret_imm=%u esp=0x%08X -- host-stack switching off (old behaviour)\n",
            (unsigned)site, (unsigned)saved_esp, (unsigned)loaded_esp,
            (unsigned)entry_ret, (unsigned)ret_imm, (unsigned)g_esp);
        fflush(stderr);
    }
}

void recomp_stack_switch_unhandled(uint32_t site)
{
    static volatile int logged;
    if (logged < 4) {
        logged++;
        fprintf(stderr, "[LOTE-A][STACK-SWITCH] unhandled site=0x%08X esp=0x%08X\n",
                (unsigned)site, (unsigned)g_esp);
        fflush(stderr);
    }
}

uint32_t recomp_stack_context(void) { return 0; }   /* one host stack */

static uint32_t s_cr[8] = { 0x00000011u, 0, 0, 0, 0x00000690u, 0, 0, 0 };
static uint32_t s_dr[8];
static volatile int s_cr_logged[8], s_dr_logged[8];

uint32_t xbox_ReadCr(int n) { return (n >= 0 && n < 8) ? s_cr[n] : 0; }
void xbox_WriteCr(int n, uint32_t value)
{
    if (n < 0 || n >= 8) return;
    if (!s_cr_logged[n]) {
        s_cr_logged[n] = 1;
        fprintf(stderr, "[LOTE-A][CR] write cr%d=0x%08X (stored, no host TLB to flush)\n",
                n, (unsigned)value);
        fflush(stderr);
    }
    s_cr[n] = value;
}
uint32_t xbox_ReadDr(int n) { return (n >= 0 && n < 8) ? s_dr[n] : 0; }
void xbox_WriteDr(int n, uint32_t value)
{
    if (n < 0 || n >= 8) return;
    if (!s_dr_logged[n]) {
        s_dr_logged[n] = 1;
        fprintf(stderr, "[LOTE-A][DR] write dr%d=0x%08X (stored)\n", n, (unsigned)value);
        fflush(stderr);
    }
    s_dr[n] = value;
}

/* Lote A, second symbol batch (measured with llvm-nm over all 26 gen
 * chunks + dispatch): the only remaining non-libc externals were these
 * plus weak hooks (recomp_call_sites_register, recomp_icall_hits_register,
 * xbox_InterpIcallMiss -- absent weak = the documented old behaviour:
 * no call-site table, icall miss keeps the logged skip; the interpreter
 * is Lote B). */
#include <sched.h>
#include <time.h>

/* Unaligned atomics lock (recomp_types.h recomp_atomic_cas64/ua_*). */
volatile int g_recomp_cas64_lock;

static RECOMP_TLS int s_guest_if = 1;
void xbox_GuestInterruptFlag(int enabled)
{
    static volatile int logged;
    s_guest_if = enabled ? 1 : 0;
    if (logged < 8) {
        logged++;
        fprintf(stderr, "[LOTE-A][IF] guest interrupts %s (flag stored; IRQ gating not wired yet, pre-Lote-A cli/sti were no-ops)\n",
                enabled ? "enabled" : "masked");
        fflush(stderr);
    }
}
int xbox_GuestInterruptsEnabled(void) { return s_guest_if; }

int xbox_GuestPollWait(volatile uint32_t *word, uint32_t mask, int while_set,
                       uint32_t va)
{
    /* The loop retests the word after we return. Wait briefly for the
     * condition to clear, yielding the host CPU so the thread that
     * changes the word can run (the fork blocks properly; a bounded
     * yield-poll keeps the same progress guarantee here). */
    static volatile int logged;
    int i;
    if (logged < 4) {
        logged++;
        fprintf(stderr, "[LOTE-A][POLL] wait at 0x%08X mask=0x%08X while_set=%d word=0x%08X\n",
                (unsigned)va, (unsigned)mask, while_set, (unsigned)*word);
        fflush(stderr);
    }
    for (i = 0; i < 50; i++) {
        int set = (*word & mask) != 0;
        if (set != (while_set != 0))
            return 1;   /* condition cleared; loop will exit */
        sched_yield();
        {
            struct timespec ts = { 0, 20000 };   /* 20 us */
            nanosleep(&ts, NULL);
        }
    }
    return 0;   /* timed out; loop retests and may wait again */
}

static uint64_t s_dtr[2];
uint64_t xbox_ReadDtr(int which) { return (which >= 0 && which < 2) ? s_dtr[which] : 0; }
void xbox_WriteDtr(int which, uint64_t value)
{
    static volatile int logged[2];
    if (which < 0 || which >= 2) return;
    if (!logged[which]) {
        logged[which] = 1;
        fprintf(stderr, "[LOTE-A][DTR] write %s=0x%016llX (stored)\n",
                which ? "IDTR" : "GDTR", (unsigned long long)value);
        fflush(stderr);
    }
    s_dtr[which] = value;
}
