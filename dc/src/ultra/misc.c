/*
 * ge007-dreamcast: the rest of libultra: caches, TLB, the RSP/RDP tasks, the FPU control
 * register, and the internals the game's crash handler reads.
 *
 * Addresses: the port has no N64 segments in KSEG0, so a "physical" address is the pointer
 * itself; the display list interpreter (phase 3) resolves what the game passes it.
 */
#include "dc_ultra.h"

void osInitialize(void) {
    extern char _sfxtblSegmentRomStart[], _instrumentstblSegmentRomEnd[];

    dc_rom_open();
    /* the sound effects' and the instruments' samples (with the instruments' bank between) */
    dc_rom_preload((u32) _sfxtblSegmentRomStart, (u32) _instrumentstblSegmentRomEnd);
}

u32 osVirtualToPhysical(void *addr) {
    return (u32) addr;
}

/* The SH-4's caches are coherent with the CPU; DMA to the PowerVR is the renderer's care */
void osWritebackDCache(void *vaddr, s32 nbytes) {
    (void) vaddr;
    (void) nbytes;
}

void osWritebackDCacheAll(void) {
}

void osInvalDCache(void *vaddr, s32 nbytes) {
    (void) vaddr;
    (void) nbytes;
}

void osInvalICache(void *vaddr, s32 nbytes) {
    (void) vaddr;
    (void) nbytes;
}

/* ---- TLB: the game maps its code segment at 0x7F000000 on the N64; here it is linked ---- */

void osUnmapTLB(s32 index) {
    (void) index;
}

u32 __osGetTLBHi(s32 index) {
    (void) index;
    return 0;
}

/* ---- RSP / RDP: a task is "done" at once. Drawing the graphics task's display list is
   dc_gfx.c draws the graphics task's display list, aspmain.c runs the audio task's command
   list. ---- */

void osSpTaskLoad(OSTask *task) {
    (void) task;
}

void osSpTaskStartGo(OSTask *task) {
    static u32 n[3];
    const int type = task != NULL && task->t.type >= 1 && task->t.type <= 2 ? (int) task->t.type : 0;

    if (++n[type] <= 3 || n[type] % 300 == 0) {
        dc_log("sp: %s task %u\n", type == M_GFXTASK ? "gfx" : type == M_AUDTASK ? "audio" : "other",
               (unsigned int) n[type]);
    }
    if (task != NULL && task->t.type == M_GFXTASK) {
        extern void dc_gfx_run_task(OSTask *task);

        dc_gfx_run_task(task);
    } else if (task != NULL && task->t.type == M_AUDTASK) {
        dc_audio_run_task(task);
    }
    dc_post_event(OS_EVENT_SP);
    if (task != NULL && task->t.type == M_GFXTASK) {
        dc_post_event(OS_EVENT_DP);
    }
}

void osSpTaskYield(void) {
}

OSYieldResult osSpTaskYielded(OSTask *task) {
    (void) task;
    return 0;
}

s32 osDpSetNextBuffer(void *buf, u64 size) {
    (void) buf;
    (void) size;
    return 0;
}

void osDpSetStatus(u32 data) {
    (void) data;
}

void osDpGetCounters(u32 *array) {
    array[0] = array[1] = array[2] = array[3] = 0;
}

/* ---- The MIPS FPU control register: the game enables exceptions; nothing to do here ---- */

u32 __osGetFpcCsr(void) {
    return 0;
}

u32 __osSetFpcCsr(u32 value) {
    (void) value;
    return 0;
}

/* ---- Thread internals the crash handler and the debugger (rmon) read ---- */

OSThread *__osRunQueue;

OSThread *__osGetCurrFaultedThread(void) {
    return NULL;
}

void __osEnqueueThread(OSThread **queue, OSThread *t) {
    (void) queue;
    (void) t;
}
