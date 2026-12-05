/*
 * ge007-dreamcast: the N64's video interface (VI). The retrace message comes from the
 * Dreamcast's own vertical blank: its interrupt signals a semaphore, and a thread sends the
 * message osViSetEvent registered (sending blocks on a mutex, so not from the interrupt).
 * Frame buffers are only recorded: drawing is the renderer's (phase 3).
 */
#include "dc_ultra.h"

/* Debug: every second, where each game thread is (thread.c) */
#ifndef DC_TRACE_QUIET
#define DC_TRACE_QUIET 0
#endif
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

/* Debug: the retrace semaphore, for abort() to show */
semaphore_t *dc_vi_retrace_sem(void) {
    return &sRetrace;
}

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
        sFbCurrent = sFbNext; /* the VI shows what was swapped in */
        {
            /* Debug: a write past the game's arena (dc_main.c), once */
            extern int dc_arena_guard_check(u32 *value);
            extern void dc_trace_dump_all(void) __attribute__((weak));
            static int reported;
            u32 v;
            int at;

            /* once a second: the scan of the guard's 64 KB costs ~3% of the CPU at every retrace */
            if (!reported && count % 60 == 0 && (at = dc_arena_guard_check(&v)) >= 0) {
                reported = 1;
                dc_log("arena guard: word %d overwritten with %08x at retrace %u\n", at, (unsigned int) v,
                       (unsigned int) count);
                if (dc_trace_dump_all != NULL) {
                    dc_trace_dump_all();
                }
            }
        }
        if (DC_THREAD_REPORT) {
            /* Debug: catch the frame gfxFrameMsgQ's capacity gets overwritten */
            extern OSMesgQueue gfxFrameMsgQ;
            extern void dc_trace_dump_all(void) __attribute__((weak));
            static s32 last = -12345;

            if (gfxFrameMsgQ.msgCount != last) {
                dc_log("gfxFrameMsgQ.msgCount %d -> %d at retrace %u\n", (int) last,
                       (int) gfxFrameMsgQ.msgCount, (unsigned int) count);
                last = gfxFrameMsgQ.msgCount;
                if (dc_trace_dump_all != NULL) {
                    dc_trace_dump_all();
                }
            }
        }
        {
            /* With DC_TRACE: the last function each thread entered, when it changed */
            extern void dc_trace_report(void) __attribute__((weak));

            if (dc_trace_report != NULL) {
                dc_trace_report();
            }
        }
        if (count <= 3 || count % 60 == 0) {
            extern void dc_thread_report(void);

            dc_log("vi: retrace %u\n", (unsigned int) count);
            if (DC_THREAD_REPORT && count % 60 == 0) {
                extern OSMesgQueue gfxFrameMsgQ;
                extern s32 g_MainStageNum;
                extern u32 copy_of_osgetcount_value_1;

                dc_thread_report();
                dc_log("  gfxFrameMsgQ valid %d/%d, stage %d, elapsed %u\n", (int) gfxFrameMsgQ.validCount,
                       (int) gfxFrameMsgQ.msgCount, (int) g_MainStageNum,
                       (unsigned int) (osGetCount() - copy_of_osgetcount_value_1));
            }
        }
        dc_retry_events();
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
    {
        /* Debug (DC_TRACE_WATCH_PTR): who overwrites this semaphore */
        extern volatile u32 *dc_watch_ptr;
        extern u32 dc_watch_expect;

        extern semaphore_t _g1_ata_sem;

        dc_watch_expect = 1;
        dc_watch_ptr = (volatile u32 *) &_g1_ata_sem.initialized;
    }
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

/* As on the N64: the swap only names the next frame buffer; the VI takes it at the next
   retrace (vi_thread). Until then current != next, which the scheduler waits on before
   starting the next graphics task. */
void osViSwapBuffer(void *fb) {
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
