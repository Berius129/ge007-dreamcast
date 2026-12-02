/*
 * ge007-dreamcast: libultra's threads, message queues, events, interrupt mask, time and
 * timers on KallistiOS.
 *
 * N64 threads become KOS threads (preemptive with priorities as on the N64; KOS's scale is
 * inverted: lower is more urgent). A message queue keeps the N64 fields (validCount, first,
 * msgCount, msg: the game reads them) and blocks on one condition variable shared by all
 * queues. On the N64, masking interrupts stops other threads from running: here it disables
 * the SH-4's interrupts, which stops the KOS scheduler's preemption the same way.
 */
#include "dc_ultra.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

static mutex_t sMqLock = MUTEX_INITIALIZER;
static condvar_t sMqCond = COND_INITIALIZER;

/* ---- Threads ---- */

static OSThread *current(void);

#define MAX_THREADS 16

static struct {
    OSThread *t;
    void (*entry)(void *);
    void *arg;
    kthread_t *kt;
} sThreads[MAX_THREADS];

static prio_t kos_prio(OSPri p) {
    /* N64 0..255, higher runs first; KOS's main thread is PRIO_DEFAULT (10) */
    if (p < 0) {
        p = 0;
    }
    if (p > 255) {
        p = 255;
    }
    return (prio_t) (PRIO_DEFAULT + 1 + (255 - p));
}

static int thread_slot(OSThread *t) {
    int i;

    for (i = 0; i < MAX_THREADS; i++) {
        if (sThreads[i].t == t) {
            return i;
        }
    }
    return -1;
}

/* The game threads' stacks: ours, not KOS's, each between two guard zones filled with a
   pattern, so a write past either end lands in a guard (checked by dc_stack_guards_check)
   instead of KallistiOS's own structures next to the stack in its heap */
#define DC_STACK_SIZE (64 * 1024)
#define DC_GUARD_SIZE 4096
#define DC_GUARD_WORD 0xC0DEF00Du
static struct {
    u32 lo[DC_GUARD_SIZE / 4];
    u8 stack[DC_STACK_SIZE];
    u32 hi[DC_GUARD_SIZE / 4];
} sStacks[MAX_THREADS] __attribute__((aligned(32)));

static void guards_fill(int i) {
    int k;

    for (k = 0; k < DC_GUARD_SIZE / 4; k++) {
        sStacks[i].lo[k] = DC_GUARD_WORD;
        sStacks[i].hi[k] = DC_GUARD_WORD;
    }
}

/* Debug: the first guard word overwritten near a stack's ends (the 16 words closest to it:
   the first an overflow reaches), as (slot << 16 | word), +0x8000 for the upper guard; or -1 */
int dc_stack_guards_check(void) {
    int i, k;

    for (i = 0; i < MAX_THREADS; i++) {
        if (sThreads[i].kt == NULL) {
            continue;
        }
        for (k = 0; k < 16; k++) {
            if (sStacks[i].hi[k] != DC_GUARD_WORD) {
                return (i << 16) | 0x8000 | k;
            }
            if (sStacks[i].lo[DC_GUARD_SIZE / 4 - 1 - k] != DC_GUARD_WORD) {
                return (i << 16) | k;
            }
        }
    }
    return -1;
}

static void *thread_start(void *param) {
    const int i = (int) param;

    sThreads[i].entry(sThreads[i].arg);
    /* The thread's function returned (on the N64 the thread is then destroyed). The KOS
       thread is kept, asleep: letting it end had KOS free and reuse its memory while the
       game could still name it (osSetThreadPri, the crash handler's thread lists) */
    dc_log("thread %d ended\n", (int) sThreads[i].t->id);
    sThreads[i].t->state = OS_STATE_STOPPED;
    for (;;) {
        thd_sleep(1000000);
    }
    return NULL;
}

void osCreateThread(OSThread *t, OSId id, void (*entry)(void *), void *arg, void *sp, OSPri pri) {
    int i = thread_slot(t);

    (void) sp; /* KOS gives each thread its own stack */
    if (i < 0) {
        for (i = 0; i < MAX_THREADS && sThreads[i].t != NULL; i++) {
        }
        if (i == MAX_THREADS) {
            dc_log("osCreateThread: too many threads (id %d)\n", (int) id);
            return;
        }
    }
    sThreads[i].t = t;
    sThreads[i].entry = entry;
    sThreads[i].arg = arg;
    sThreads[i].kt = NULL;
    t->id = id;
    t->priority = pri;
    t->state = OS_STATE_STOPPED;
}

void osStartThread(OSThread *t) {
    const int i = thread_slot(t);
    kthread_attr_t attr;

    if (i < 0 || sThreads[i].kt != NULL) {
        return;
    }
    memset(&attr, 0, sizeof(attr));
    attr.create_detached = true;
    guards_fill(i);
    attr.stack_ptr = sStacks[i].stack;
    attr.stack_size = DC_STACK_SIZE;
    attr.prio = kos_prio(t->priority);
    attr.label = "n64";
    t->state = OS_STATE_RUNNABLE;
    dc_log("thread %d start (pri %d -> kos %d)\n", (int) t->id, (int) t->priority, (int) attr.prio);
    sThreads[i].kt = thd_create_ex(&attr, thread_start, (void *) i);
}

static OSThread *current(void) {
    kthread_t *self = thd_get_current();
    int i;

    for (i = 0; i < MAX_THREADS; i++) {
        if (sThreads[i].kt == self) {
            return sThreads[i].t;
        }
    }
    return NULL;
}

void osSetThreadPri(OSThread *t, OSPri pri) {
    int i;

    if (t == NULL) {
        t = current();
    }
    if (t == NULL) {
        return;
    }
    t->priority = pri;
    i = thread_slot(t);
    if (i >= 0 && sThreads[i].kt != NULL) {
        thd_set_prio(sThreads[i].kt, kos_prio(pri));
    }
}

OSPri osGetThreadPri(OSThread *t) {
    if (t == NULL) {
        t = current();
    }
    return t != NULL ? t->priority : 0;
}

void osYieldThread(void) {
    thd_pass();
}

void osStopThread(OSThread *t) {
    /* Only stopping oneself is possible with KOS threads: sleep for good */
    if (t == NULL || t == current()) {
        for (;;) {
            thd_sleep(1000);
        }
    }
    dc_log("osStopThread: thread %d not stopped\n", t != NULL ? (int) t->id : -1);
}

/* Debug: where each game thread is (its saved PC and stack pointer) and its stack's bounds;
   a "!" marks a stack pointer outside its stack */
void dc_thread_report(void) {
    int i;

    for (i = 0; i < MAX_THREADS; i++) {
        kthread_t *kt = sThreads[i].kt;

        if (kt != NULL && kt != thd_get_current()) {
            const u32 sp = kt->context.r[15];
            const u32 lo = (u32) kt->stack, hi = lo + (u32) kt->stack_size;

            dc_log("  t%d pc %08x pr %08x sp %08x [%08x-%08x]%s\n", (int) sThreads[i].t->id,
                   (unsigned int) kt->context.pc, (unsigned int) kt->context.pr, (unsigned int) sp,
                   (unsigned int) lo, (unsigned int) hi, sp < lo || sp > hi ? " !" : "");
            { /* code addresses on its stack: the calls it is in (resolve with sh-elf-addr2line) */
                extern char dc_text_end_t[] __asm__("_etext");
                const u32 *w = (const u32 *) sp;
                char line[200];
                int n = 0, j, len = 0;

                for (j = 0; j < 256 && (u32) &w[j] < hi && n < 14; j++) {
                    if (w[j] >= 0x8C010000 && w[j] < (u32) dc_text_end_t) {
                        len += sprintf(line + len, " %08x", (unsigned int) w[j]);
                        n++;
                    }
                }
                line[len] = 0;
                dc_log("    stack%s\n", line);
            }
        }
    }
}

/* Debug: the first game thread whose KOS structure looks broken (tid out of range, stack
   outside RAM), or -1 */
int dc_threads_check(void) {
    int i;

    for (i = 0; i < MAX_THREADS; i++) {
        kthread_t *kt = sThreads[i].kt;

        if (kt != NULL) {
            const u32 st = (u32) kt->stack;

            if (kt->tid <= 0 || kt->tid > 1000 || st < 0x8C000000 || st >= 0x8D000000) {
                return i;
            }
        }
    }
    return -1;
}

/* Debug: describe every game thread's KOS structure and stack */
void dc_threads_describe(void) {
    int i;

    for (i = 0; i < MAX_THREADS; i++) {
        kthread_t *kt = sThreads[i].kt;

        if (kt != NULL) {
            dbgio_printf("  slot %d id %d kt %08x tid %d stack %08x-%08x\n", i, (int) sThreads[i].t->id,
                         (unsigned int) kt, (int) kt->tid, (unsigned int) kt->stack,
                         (unsigned int) kt->stack + (unsigned int) kt->stack_size);
        }
    }
}

/* ---- Message queues ---- */

void osCreateMesgQueue(OSMesgQueue *mq, OSMesg *msg, s32 count) {
    mq->mtqueue = NULL;
    mq->fullqueue = NULL;
    mq->validCount = 0;
    mq->first = 0;
    mq->msgCount = count;
    mq->msg = msg;
}

/* Debug (DC_MQ_DEBUG=1): the first send to, and the first block on, each queue */
#ifndef DC_MQ_DEBUG
#define DC_MQ_DEBUG 0
#endif
static OSMesgQueue *sMqSeenSend[64], *sMqSeenBlock[64];

static void mq_note(OSMesgQueue **seen, const char *what, OSMesgQueue *mq) {
    int i;

    for (i = 0; i < 64 && seen[i] != NULL; i++) {
        if (seen[i] == mq) {
            return;
        }
    }
    if (i < 64) {
        OSThread *t = current();

        seen[i] = mq;
        dc_log("mq %s %08x by t%d\n", what, (unsigned int) mq, t != NULL ? (int) t->id : -1);
    }
}

static s32 put(OSMesgQueue *mq, OSMesg msg, s32 flag, int jam) {
    if (DC_MQ_DEBUG) {
        mq_note(sMqSeenSend, "send", mq);
    }
    mutex_lock(&sMqLock);
    while (mq->validCount >= mq->msgCount) {
        if (flag == OS_MESG_NOBLOCK) {
            mutex_unlock(&sMqLock);
            return -1;
        }
        cond_wait(&sMqCond, &sMqLock);
    }
    if (jam) {
        /* At the front: received next */
        mq->first = (mq->first + mq->msgCount - 1) % mq->msgCount;
        mq->msg[mq->first] = msg;
    } else {
        mq->msg[(mq->first + mq->validCount) % mq->msgCount] = msg;
    }
    mq->validCount++;
    cond_broadcast(&sMqCond);
    mutex_unlock(&sMqLock);
    return 0;
}

s32 osSendMesg(OSMesgQueue *mq, OSMesg msg, s32 flag) {
    return put(mq, msg, flag, 0);
}

s32 osJamMesg(OSMesgQueue *mq, OSMesg msg, s32 flag) {
    return put(mq, msg, flag, 1);
}

s32 osRecvMesg(OSMesgQueue *mq, OSMesg *msg, s32 flag) {
    mutex_lock(&sMqLock);
    while (mq->validCount == 0) {
        if (flag == OS_MESG_NOBLOCK) {
            mutex_unlock(&sMqLock);
            return -1;
        }
        if (DC_MQ_DEBUG) {
            mutex_unlock(&sMqLock);
            mq_note(sMqSeenBlock, "block", mq);
            mutex_lock(&sMqLock);
            if (mq->validCount != 0) {
                break;
            }
        }
        cond_wait(&sMqCond, &sMqLock);
    }
    if (msg != NULL) {
        *msg = mq->msg[mq->first];
    }
    mq->first = (mq->first + 1) % mq->msgCount;
    mq->validCount--;
    cond_broadcast(&sMqCond);
    mutex_unlock(&sMqLock);
    return 0;
}

/* ---- Events ---- */

#define MAX_EVENTS 24

static struct {
    OSMesgQueue *mq;
    OSMesg msg;
} sEvents[MAX_EVENTS];

void osSetEventMesg(OSEvent e, OSMesgQueue *mq, OSMesg msg) {
    if (e < MAX_EVENTS) {
        sEvents[e].mq = mq;
        sEvents[e].msg = msg;
    }
}

/* Events whose message did not fit in a full queue (the SP and DP ones must not be lost: the
   scheduler waits for them to finish a task, while a long frame fills its queue with
   retraces); sent again at the next retrace (dc_retry_events) */
static volatile u32 sPendingEvents;

void dc_post_event(OSEvent e) {
    if (e < MAX_EVENTS && sEvents[e].mq != NULL) {
        if (osSendMesg(sEvents[e].mq, sEvents[e].msg, OS_MESG_NOBLOCK) != 0 && e != OS_EVENT_VI) {
            sPendingEvents |= 1u << e;
        }
    }
}

/* Called by the VI thread before its retrace message */
void dc_retry_events(void) {
    OSEvent e;

    for (e = 0; e < MAX_EVENTS && sPendingEvents != 0; e++) {
        if ((sPendingEvents & (1u << e)) && sEvents[e].mq != NULL &&
            osSendMesg(sEvents[e].mq, sEvents[e].msg, OS_MESG_NOBLOCK) == 0) {
            sPendingEvents &= ~(1u << e);
        }
    }
}

/* ---- Interrupt mask ----
   Like the N64's: returns the previous mask and sets the new one, on the calling thread's
   own status register (each KOS thread has its own SR, so nothing is shared between
   threads). Masked = the SH-4's interrupt level at 15; any mask but OS_IM_NONE unmasks.
   The previous state comes back as OS_IM_ALL or OS_IM_NONE, which restores it exactly when
   the game passes it back (nesting included). */

OSIntMask osSetIntMask(OSIntMask mask) {
    const irq_mask_t old = irq_disable();
    const int was_enabled = ((old >> 4) & 0xF) != 0xF;

    if (mask != OS_IM_NONE) {
        irq_restore(old & ~(irq_mask_t) 0xF0); /* the same SR, interrupt level 0 */
    }
    return was_enabled ? OS_IM_ALL : OS_IM_NONE;
}

/* ---- Time: the N64's count register runs at 46.875 MHz ---- */

u64 osClockRate = 62500000;

u32 osGetCount(void) {
    return (u32) (timer_us_gettime64() * 375 / 8);
}

OSTime osGetTime(void) {
    return (OSTime) (timer_us_gettime64() * 375 / 8);
}

/* ---- Timers: each one a thread that sleeps, then sends ---- */

static void *timer_thread(void *param) {
    OSTimer *t = param;
    u64 wait = t->value;

    for (;;) {
        thd_sleep((int) (wait * 8 / 375 / 1000) + 1);
        if (t->mq == NULL) {
            return NULL;
        }
        osSendMesg(t->mq, t->msg, OS_MESG_NOBLOCK);
        if (t->interval == 0) {
            return NULL;
        }
        wait = t->interval;
    }
}

int osSetTimer(OSTimer *t, OSTime countdown, OSTime interval, OSMesgQueue *mq, OSMesg msg) {
    t->value = countdown != 0 ? countdown : interval;
    t->interval = interval;
    t->mq = mq;
    t->msg = msg;
    thd_create(true, timer_thread, t);
    return 0;
}

/* ---- Debug output ---- */

/* Straight to the debug port (dbgio), unbuffered: stdio's buffer would hold the last
   lines back, and lose them when the machine stops. One writer at a time: KallistiOS's
   serial writer waits for room in the FIFO and clears its status flags after each byte;
   two threads at once can each clear the other's "room" flag, and a writer that waits too
   long turns the serial port off for good (every later line lost) */
static mutex_t sLogLock = MUTEX_INITIALIZER;

void dc_log(const char *fmt, ...) {
    char buf[256];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (irq_inside_int()) {
        dbgio_write_str(buf);
        return;
    }
    mutex_lock(&sLogLock);
    dbgio_write_str(buf);
    mutex_unlock(&sLogLock);
}
