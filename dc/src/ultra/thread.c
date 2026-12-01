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

static void *thread_start(void *param) {
    const int i = (int) param;

    sThreads[i].entry(sThreads[i].arg);
    /* The thread ended (on the N64 it would just stop): KOS frees it, forget it */
    dc_log("thread %d ended\n", (int) sThreads[i].t->id);
    sThreads[i].t->state = OS_STATE_STOPPED;
    sThreads[i].kt = NULL;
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
    attr.stack_size = 64 * 1024;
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

static s32 put(OSMesgQueue *mq, OSMesg msg, s32 flag, int jam) {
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

void dc_post_event(OSEvent e) {
    if (e < MAX_EVENTS && sEvents[e].mq != NULL) {
        osSendMesg(sEvents[e].mq, sEvents[e].msg, OS_MESG_NOBLOCK);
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
   lines back, and lose them when the machine stops */
void dc_log(const char *fmt, ...) {
    char buf[256];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    dbgio_write_str(buf);
}
