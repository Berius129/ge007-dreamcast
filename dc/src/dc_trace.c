/*
 * ge007-dreamcast: a debugging aid. With DC_TRACE=1, dc/trial_compile.sh compiles the game
 * with -finstrument-functions, and these hooks print each game function the first time it
 * runs (its address, for sh-elf-addr2line): the last lines before a crash show where it was.
 * This file is not instrumented (the port's C is compiled without the flag).
 */
#include "ultra/dc_ultra.h"

#ifndef DC_TRACE_WATCH_PTR
#define DC_TRACE_WATCH_PTR 0
#endif
#ifndef DC_TRACE_WATCH_STACKS
#define DC_TRACE_WATCH_STACKS 0
#endif
#ifndef DC_TRACE_WATCH_THREADS
#define DC_TRACE_WATCH_THREADS 0
#endif
#ifndef DC_TRACE_WATCH
#define DC_TRACE_WATCH 0
#endif
#ifndef DC_TRACE_QUIET
#define DC_TRACE_QUIET 0
#endif

#define TRACE_SLOTS 16384
static void *sTraceSeen[TRACE_SLOTS];

void __cyg_profile_func_enter(void *fn, void *site) __attribute__((no_instrument_function));
void __cyg_profile_func_exit(void *fn, void *site) __attribute__((no_instrument_function));

/* From the first call of this function on, every call is printed (up to a limit): set by
   name below when chasing a crash (NULL: first calls only) */
extern void updateFrameCounters(void);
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

#if DC_TRACE_WATCH_PTR
    {
        /* Debug: the first function entered after the watched word (dc_watch_ptr, set by
           the port where it matters) stops holding dc_watch_expect */
        extern volatile u32 *dc_watch_ptr;
        extern u32 dc_watch_expect;
        static int fired;

        if (!fired && dc_watch_ptr != NULL && *dc_watch_ptr != dc_watch_expect) {
            fired = 1;
            dbgio_printf("W ptr %08x = %08x: tid %d now %08x from %08x, before %08x from %08x\n",
                         (unsigned int) dc_watch_ptr, (unsigned int) *dc_watch_ptr,
                         self != NULL ? (int) self->tid : -1, (unsigned int) fn, (unsigned int) site,
                         self != NULL && self->tid < TRACE_TIDS ? (unsigned int) sLastFn[self->tid] : 0,
                         self != NULL && self->tid < TRACE_TIDS ? (unsigned int) sLastSite[self->tid] : 0);
        }
    }
#endif
#if DC_TRACE_WATCH_STACKS
    {
        /* Debug: the first function entered after a write into a stack guard zone */
        extern int dc_stack_guards_check(void);
        static int fired;
        int g;

        if (!fired && (g = dc_stack_guards_check()) >= 0) {
            fired = 1;
            dbgio_printf("W stack guard %08x: tid %d now %08x from %08x, before %08x from %08x\n", g,
                         self != NULL ? (int) self->tid : -1, (unsigned int) fn, (unsigned int) site,
                         self != NULL && self->tid < TRACE_TIDS ? (unsigned int) sLastFn[self->tid] : 0,
                         self != NULL && self->tid < TRACE_TIDS ? (unsigned int) sLastSite[self->tid] : 0);
        }
    }
#endif
#if DC_TRACE_WATCH_THREADS
    {
        /* Debug: the first function entered after a game thread's KOS structure breaks */
        extern int dc_threads_check(void);
        extern void dc_threads_describe(void);
        static int fired, described;

        if (!described && self != NULL && self->tid == 4) {
            /* once, early: the layout while it is intact */
            described = 1;
            dbgio_printf("threads at start:\n");
            dc_threads_describe();
        }
        if (!fired && dc_threads_check() >= 0) {
            fired = 1;
            dbgio_printf("broken slot %d\n", dc_threads_check());
            dc_threads_describe();
            dbgio_printf("W threads: tid %d now %08x from %08x, before %08x from %08x\n",
                         self != NULL ? (int) self->tid : -1, (unsigned int) fn, (unsigned int) site,
                         self != NULL && self->tid < TRACE_TIDS ? (unsigned int) sLastFn[self->tid] : 0,
                         self != NULL && self->tid < TRACE_TIDS ? (unsigned int) sLastSite[self->tid] : 0);
        }
    }
#endif
#if DC_TRACE_WATCH
    {
        /* Debug: the first function entered after gfxFrameMsgQ's capacity changes, and the
           one this thread entered before it */
        extern OSMesgQueue gfxFrameMsgQ;
        static int armed, fired;

        if (!fired) {
            if (gfxFrameMsgQ.msgCount == 32) {
                armed = 1;
            } else if (armed) {
                fired = 1;
                dbgio_printf("W tid %d now %08x from %08x, before %08x from %08x, msgCount %08x\n",
                             self != NULL ? (int) self->tid : -1, (unsigned int) fn, (unsigned int) site,
                             self != NULL && self->tid < TRACE_TIDS ? (unsigned int) sLastFn[self->tid] : 0,
                             self != NULL && self->tid < TRACE_TIDS ? (unsigned int) sLastSite[self->tid] : 0,
                             (unsigned int) gfxFrameMsgQ.msgCount);
            }
        }
    }
#endif
    if (self != NULL && self->tid < TRACE_TIDS) {
        sLastFn[self->tid] = fn;
        sLastSite[self->tid] = site;
    }
#if DC_TRACE_QUIET
    /* Only the last-function table: no printing, so no thread waits on the debug port */
    return;
#endif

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

/* Every thread's last function, now (not only the ones that changed) */
void dc_trace_dump_all(void) __attribute__((no_instrument_function));
void dc_trace_dump_all(void) {
    int t;

    for (t = 0; t < TRACE_TIDS; t++) {
        if (sLastFn[t] != NULL) {
            dbgio_printf("D %d %08x %08x\n", t, (unsigned int) sLastFn[t], (unsigned int) sLastSite[t]);
        }
    }
}

/* DC_SSP=1 (dc/trial_compile.sh): the guard word the game's functions keep after their
   locals, and what runs when one finds it changed on return: the function's address */
unsigned long __stack_chk_guard = 0x5a3c9e17;
void __stack_chk_fail(void) __attribute__((no_instrument_function, noreturn));
void __stack_chk_fail(void) {
    dbgio_printf("stack smashed: in the function returning through %08x (thread %d)\n",
                 (unsigned int) __builtin_return_address(0),
                 thd_get_current() != NULL ? (int) thd_get_current()->tid : -1);
    for (;;) {
        thd_sleep(1000);
    }
}
