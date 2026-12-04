/*
 * ge007-dreamcast: the Dreamcast's entry point and what replaces the N64's boot.
 *
 * On the N64, init() (src/init.c) decompresses the code, installs the TLB miss handler
 * (the game code at 0x7F000000 is mapped page by page from ROM), sets the FPU up and starts
 * the main thread. Here the code is linked as it is: main() opens the ROM and starts the
 * same main thread, running the game's own mainproc.
 */
#include "ultra/dc_ultra.h"
#include <math.h>
#include <thread_config.h>

KOS_INIT_FLAGS(INIT_DEFAULT);

/* The game's memory: boss.c hands it out from the end of the N64's BSS up to the TLB area
   (tlb_manage.c). Here that span is this arena: the link script sets _bssSegmentEnd to it,
   and a fixup ends the TLB area at dc_game_arena_end. 4 MB, the N64's whole RAM. */
#define DC_ARENA_SIZE (4 * 1024 * 1024)
/* The arena, then a guard zone right after it (debug: a pattern checked every frame by
   dc_arena_guard_check, to catch writes past the game's memory) */
#define DC_GUARD_WORDS (64 * 1024 / 4)
struct {
    u8 arena[DC_ARENA_SIZE];
    u32 guard[DC_GUARD_WORDS];
} dc_game_arena_block __attribute__((aligned(64)));
#define sArena dc_game_arena_block
u8 *const dc_game_arena = sArena.arena;
u8 *const dc_game_arena_end = sArena.arena + DC_ARENA_SIZE;

void dc_arena_guard_init(void) {
    int i;

    for (i = 0; i < DC_GUARD_WORDS; i++) {
        sArena.guard[i] = 0xDEADBEEF;
    }
}

/* The first guard word overwritten (and its value), or -1 */
int dc_arena_guard_check(u32 *value) {
    int i;

    for (i = 0; i < DC_GUARD_WORDS; i++) {
        if (sArena.guard[i] != 0xDEADBEEF) {
            *value = sArena.guard[i];
            return i;
        }
    }
    return -1;
}

/* Debug: a word the tracer watches (dc_trace.c, DC_TRACE_WATCH_PTR) */
volatile u32 *dc_watch_ptr;
u32 dc_watch_expect;

extern OSThread mainThread;
void mainproc(void *args);

/* Debug: a CPU exception reported with the whole context (KOS prints only the PC, then
   reboots): the registers, the thread, and the code addresses on its stack (resolve them
   with sh-elf-addr2line). The machine then stays stopped, for the log to be read. */
static void exception_report(irq_t code, irq_context_t *c, void *data) {
    kthread_t *self = thd_get_current();
    const u32 *sp = (const u32 *) (c->r[15] & ~3u);
    int k, shown = 0;

    (void) data;
    dbgio_printf("\nexception %03x: pc %08x pr %08x sr %08x thread %d '%s'\n", (unsigned int) code,
                 (unsigned int) c->pc, (unsigned int) c->pr, (unsigned int) c->sr, self != NULL ? (int) self->tid : -1,
                 self != NULL ? self->label : "?");
    for (k = 0; k < 16; k += 4) {
        dbgio_printf("  r%-2d %08x %08x %08x %08x\n", k, (unsigned int) c->r[k], (unsigned int) c->r[k + 1],
                     (unsigned int) c->r[k + 2], (unsigned int) c->r[k + 3]);
    }
    if ((u32) sp >= 0x8C000000 && (u32) sp < 0x8D000000 - 4096) {
        dbgio_printf("  stack:");
        for (k = 0; k < 1024 && shown < 24; k++) {
            if (sp[k] >= 0x8C010000 && sp[k] < 0x8C200000) {
                dbgio_printf(" %x:%08x", k * 4, (unsigned int) sp[k]);
                shown++;
            }
        }
        dbgio_printf("\n");
    }
    for (;;) {
    }
}

int main(int argc, char **argv) {
    (void) argc;
    (void) argv;
    irq_set_handler(EXC_ILLEGAL_INSTR, exception_report, NULL);
    irq_set_handler(EXC_SLOT_ILLEGAL_INSTR, exception_report, NULL);
    irq_set_handler(EXC_DATA_ADDRESS_READ, exception_report, NULL);
    irq_set_handler(EXC_DATA_ADDRESS_WRITE, exception_report, NULL);
    irq_set_handler(EXC_GENERAL_FPU, exception_report, NULL);
    irq_set_handler(EXC_SLOT_FPU, exception_report, NULL);
    dc_log("ge007-dreamcast\n");
    {
        extern void dc_globalimages_init(void);

        dc_globalimages_init();
    }
    dc_arena_guard_init();
    osInitialize();
    {
        u32 w = 0;

        osPiReadIo(0, &w);
        dc_log("ROM header %08x (80371240 expected)\n", (unsigned int) w);
    }
    osCreateThread(&mainThread, MAIN_THREAD_ID, mainproc, NULL, NULL, MAIN_THREAD_PRIORITY);
    osStartThread(&mainThread);
    for (;;) {
        thd_sleep(1000);
    }
    return 0;
}

/* ---- libultra's fixed-point sine and cosine: angle 0..65535 = one turn, result +-32767 ---- */

signed short sins(unsigned short angle) {
    return (signed short) (sinf((float) angle * (2.0f * (float) M_PI / 65536.0f)) * 32767.0f);
}

signed short coss(unsigned short angle) {
    return (signed short) (cosf((float) angle * (2.0f * (float) M_PI / 65536.0f)) * 32767.0f);
}

/* ---- The N64 boot (boot.s) and TLB code (tlb_*.s): not called here (init() is not run, and
   no TLB miss happens with the code linked), only linked ---- */

u32 get_csegmentSegmentStart(void) {
    return 0;
}

u32 get_cdataSegmentRomStart(void) {
    return 0;
}

u32 get_cdataSegmentRomEnd(void) {
    return 0;
}

u32 get_inflateSegmentRomStart(void) {
    return 0;
}

u32 get_inflateSegmentRomEnd(void) {
    return 0;
}

u32 jump_decompressfile(u32 source, u32 target, u32 buffer) {
    (void) source;
    (void) target;
    (void) buffer;
    return 0;
}

void initTLBPrepareContext(void) {
}

void resolve_TLBaddress_for_InvalidHit(void) {
}

u32 tlbRandomGetNext(void) {
    return 0;
}

/* A trap GCC inserted, or a real abort: on KOS it would reboot silently, so say where from
   and stop here */
void abort(void) {
    dbgio_printf("abort() called from %08x\n", (unsigned int) __builtin_return_address(0));
    {
        /* Debug: the GD-ROM bus semaphore KOS asserted on, and the watched word */
        extern semaphore_t _g1_ata_sem;
        extern semaphore_t *dc_vi_retrace_sem(void);
        semaphore_t *r = dc_vi_retrace_sem();

        dbgio_printf("  sRetrace at %08x: initialized %08x count %08x\n", (unsigned int) r,
                     (unsigned int) r->initialized, (unsigned int) r->count);
        if (irq_inside_int()) {
            /* The thread the interrupt stopped: where it was, and its stack's return
               addresses into code (the callers) */
            kthread_t *t = thd_get_current();

            if (t != NULL) {
                const u32 *sp = (const u32 *) t->context.r[15];
                int k, n = 0;

                dbgio_printf("  interrupted tid %d pc %08x pr %08x sp %08x\n", (int) t->tid,
                             (unsigned int) t->context.pc, (unsigned int) t->context.pr, (unsigned int) sp);
                for (k = 0; k < 256 && n < 12; k++) {
                    if (sp[k] >= 0x8C010000 && sp[k] < 0x8C200000) {
                        dbgio_printf("  stack+%d: %08x\n", k * 4, (unsigned int) sp[k]);
                        n++;
                    }
                }
            }
        }
        {
            /* The extent of the run of 0xFFFFFFFF words around it */
            const u32 *lo = (const u32 *) r, *hi = (const u32 *) r;

            while ((u32) lo > 0x8C010000 && lo[-1] == 0xFFFFFFFF) {
                lo--;
            }
            while ((u32) hi < 0x8CFFFFF0 && *hi == 0xFFFFFFFF) {
                hi++;
            }
            dbgio_printf("  0xFFFFFFFF run: %08x-%08x (%u bytes)\n", (unsigned int) lo, (unsigned int) hi,
                         (unsigned int) ((u32) hi - (u32) lo));
        }
        {
            const u32 *w = (const u32 *) r - 16;
            int k;

            for (k = 0; k < 48; k += 8) {
                dbgio_printf("  %08x: %08x %08x %08x %08x %08x %08x %08x %08x\n", (unsigned int) &w[k],
                             (unsigned int) w[k], (unsigned int) w[k + 1], (unsigned int) w[k + 2],
                             (unsigned int) w[k + 3], (unsigned int) w[k + 4], (unsigned int) w[k + 5],
                             (unsigned int) w[k + 6], (unsigned int) w[k + 7]);
            }
        }

        dbgio_printf("  _g1_ata_sem at %08x: initialized %d count %d; watch %08x = %08x\n",
                     (unsigned int) &_g1_ata_sem, _g1_ata_sem.initialized, _g1_ata_sem.count,
                     (unsigned int) dc_watch_ptr, dc_watch_ptr != NULL ? (unsigned int) *dc_watch_ptr : 0);
    }
    if (irq_inside_int()) {
        /* inside an interrupt (a failed assert there): no sleeping, just stop */
        irq_disable();
        for (;;) {
        }
    }
    for (;;) {
        thd_sleep(1000);
    }
}

/* Where the game would stop itself for good (an empty endless loop on bad data: see
   report_hangs in dc/tools/fixups.py): reported, then this thread sleeps for ever */
void dc_hang(const char *file, int line) {
    dc_log("game stopped itself: %s:%d (called from %08x)\n", file, line,
           (unsigned int) __builtin_return_address(0));
    for (;;) {
        thd_sleep(1000);
    }
}

/* Debug: the demo the attract mode plays (ramromreplay.c's select_ramrom_to_play, by a fixup):
   with DC_DEMO=n (DC_CFLAGS=-DDC_DEMO=n dc/build.sh) always entry n of ramrom_table, else
   the game's random pick. The random number is drawn either way: the sequence stays the same. */
#ifndef DC_DEMO
#define DC_DEMO -1
#endif
extern u32 randomGetNext(void);

/* the blocks the demo playing has replayed (ramromreplay.c, by a fixup: its sync log) */
s32 dc_demo_blocks;

s32 dc_demo_pick(s32 count) {
    const u32 r = randomGetNext();

    if (DC_DEMO >= 0 && DC_DEMO < count) {
        return DC_DEMO;
    }
    return (s32) (r % (u32) count);
}
