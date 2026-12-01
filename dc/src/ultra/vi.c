/*
 * ge007-dreamcast: the N64's video interface (VI). The retrace message comes from the
 * Dreamcast's own vertical blank: its interrupt signals a semaphore, and a thread sends the
 * message osViSetEvent registered (sending blocks on a mutex, so not from the interrupt).
 * Frame buffers are only recorded: drawing is the renderer's (phase 3).
 */
#include "dc_ultra.h"

/* Debug: every second, where each game thread is (thread.c) */
#ifndef DC_THREAD_REPORT
#define DC_THREAD_REPORT 0
#endif

u32 osTvType = OS_TV_NTSC;
OSViMode osViModeTable[56];

static semaphore_t sRetrace;
static OSMesgQueue *sViMq;
static OSMesg sViMsg;
static u32 sViEvery = 1;
static void *sFbCurrent;
static void *sFbNext;
static int sViStarted;

static void vblank_irq(uint32_t code, void *data) {
    (void) code;
    (void) data;
    sem_signal(&sRetrace);
}

static void *vi_thread(void *param) {
    u32 count = 0;

    (void) param;
    for (;;) {
        sem_wait(&sRetrace);
        count++;
        {
            extern void dc_trace_report(void) __attribute__((weak));

            if (dc_trace_report != NULL) {
                dc_trace_report();
            }
        }
        if (count <= 3 || count % 60 == 0) {
            extern void dc_thread_report(void);

            dc_log("vi: retrace %u\n", (unsigned int) count);
            if (DC_THREAD_REPORT && count % 60 == 0) {
                dc_thread_report();
            }
        }
        if (sViMq != NULL && count % sViEvery == 0) {
            osSendMesg(sViMq, sViMsg, OS_MESG_NOBLOCK);
        }
        dc_post_event(OS_EVENT_VI);
    }
    return NULL;
}

void osCreateViManager(OSPri pri) {
    kthread_attr_t attr;

    if (sViStarted) {
        return;
    }
    sViStarted = 1;
    sem_init(&sRetrace, 0);
    memset(&attr, 0, sizeof(attr));
    attr.create_detached = true;
    attr.stack_size = 16 * 1024;
    attr.prio = PRIO_DEFAULT - 1 - (pri > 0); /* above every game thread, like the VI manager */
    attr.label = "vi";
    thd_create_ex(&attr, vi_thread, NULL);
    vblank_handler_add(vblank_irq, NULL);
}

void osViSetEvent(OSMesgQueue *mq, OSMesg msg, u32 retraceCount) {
    sViMq = mq;
    sViMsg = msg;
    sViEvery = retraceCount != 0 ? retraceCount : 1;
}

void osViSwapBuffer(void *fb) {
    sFbCurrent = sFbNext;
    sFbNext = fb;
}

void *osViGetCurrentFramebuffer(void) {
    return sFbCurrent;
}

void *osViGetNextFramebuffer(void) {
    return sFbNext;
}

void osViSetMode(OSViMode *mode) {
    (void) mode;
}

void osViBlack(u8 active) {
    (void) active;
}

void osViRepeatLine(u8 active) {
    (void) active;
}

void osViSetSpecialFeatures(u32 func) {
    (void) func;
}

void osViSetXScale(f32 value) {
    (void) value;
}

void osViSetYScale(f32 value) {
    (void) value;
}
