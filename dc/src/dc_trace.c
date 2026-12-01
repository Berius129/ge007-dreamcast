/*
 * ge007-dreamcast: a debugging aid. With DC_TRACE=1, dc/trial_compile.sh compiles the game
 * with -finstrument-functions, and these hooks print each game function the first time it
 * runs (its address, for sh-elf-addr2line): the last lines before a crash show where it was.
 * This file is not instrumented (the port's C is compiled without the flag).
 */
#include "ultra/dc_ultra.h"

#define TRACE_SLOTS 16384
static void *sTraceSeen[TRACE_SLOTS];

void __cyg_profile_func_enter(void *fn, void *site) __attribute__((no_instrument_function));
void __cyg_profile_func_exit(void *fn, void *site) __attribute__((no_instrument_function));

/* From the first call of this function on, every call is printed (up to a limit): set by
   name below when chasing a crash (NULL: first calls only) */
extern void texInflateNonZlib(void);
static void *const sTraceAllFrom = NULL;
static int sTraceAll;
static u32 sTraceAllCount;

/* The last function each KOS thread entered (by thread id), printed every frame by
   dc_trace_report so the last report before a crash shows where every thread was */
#define TRACE_TIDS 64
static void *volatile sLastFn[TRACE_TIDS];
static void *volatile sLastSite[TRACE_TIDS];

void dc_trace_report(void) __attribute__((no_instrument_function));
void dc_trace_report(void) {
    static void *shown[TRACE_TIDS];
    int t;

    for (t = 0; t < TRACE_TIDS; t++) {
        if (sLastFn[t] != NULL && sLastFn[t] != shown[t]) {
            shown[t] = sLastFn[t];
            dbgio_printf("L %d %08x %08x\n", t, (unsigned int) sLastFn[t], (unsigned int) sLastSite[t]);
        }
    }
}

void __cyg_profile_func_enter(void *fn, void *site) {
    u32 h = ((u32) fn >> 1) * 2654435761u;
    u32 i;
    kthread_t *self = thd_get_current();

    if (self != NULL && self->tid < TRACE_TIDS) {
        sLastFn[self->tid] = fn;
        sLastSite[self->tid] = site;
    }

    if (fn == sTraceAllFrom) {
        sTraceAll = 1;
    }
    if (sTraceAll && sTraceAllCount < 20000) {
        sTraceAllCount++;
        dbgio_printf(">> %08x from %08x\n", (unsigned int) fn, (unsigned int) site);
        return;
    }

    for (i = 0; i < 64; i++) {
        void **slot = &sTraceSeen[(h + i) % TRACE_SLOTS];

        if (*slot == fn) {
            return;
        }
        if (*slot == NULL) {
            *slot = fn;
            dbgio_printf("> %08x from %08x\n", (unsigned int) fn, (unsigned int) site);
            return;
        }
    }
}

void __cyg_profile_func_exit(void *fn, void *site) {
    (void) fn;
    (void) site;
}
