/*
 * ge007-dreamcast: a sampling profiler (built with DC_CFLAGS=-DDC_PROF=1). Timer unit 1
 * interrupts 2000 times a second; its handler counts the interrupted program counter in
 * 16-byte buckets of the program's code. dc_prof_frame (from the renderer, once a frame)
 * reports the busiest buckets every DC_PROF_FRAMES frames and starts counting again:
 *   prof: <samples> samples, <outside> outside the code
 *   prof <bucket address> <count>
 * Buckets map to functions with the ELF's symbols (sh-elf-nm -n build/dc/ge007.elf).
 */
#include "ultra/dc_ultra.h"

#if DC_PROF
#include <arch/timer.h>
#include <arch/irq.h>
#include <kos/irq.h>
#include <string.h>

#define DC_PROF_FRAMES 240
#define DC_PROF_TOP 80
#define TEXT_START 0x8C010000u
#define BUCKETS (1u << 17) /* 2 MB of code in 16-byte buckets */

extern char dc_prof_text_end[] __asm__("_etext");

static u16 sCounts[BUCKETS];
static volatile u32 sSamples, sOutside;
static int sStarted;

static void sample(irq_t src, irq_context_t *ctx, void *data) {
    const u32 pc = ctx->pc;

    (void) src;
    (void) data;
    timer_clear(TMU1);
    sSamples++;
    if (pc >= TEXT_START && pc < (u32) dc_prof_text_end && ((pc - TEXT_START) >> 4) < BUCKETS) {
        u16 *c = &sCounts[(pc - TEXT_START) >> 4];

        if (*c != 0xFFFF) {
            (*c)++;
        }
    } else {
        sOutside++;
    }
}

void dc_prof_frame(void) {
    static u32 frames;

    if (!sStarted) {
        memset(sCounts, 0, sizeof(sCounts));
        irq_set_handler(EXC_TMU1_TUNI1, sample, NULL);
        timer_prime(TMU1, 2000, 1);
        timer_start(TMU1);
        sStarted = 1;
        return;
    }
    if (++frames % DC_PROF_FRAMES != 0) {
        return;
    }
    {
        /* the busiest buckets: picked one at a time (the report is rare) */
        static u8 taken[BUCKETS / 8];
        const u32 n = ((u32) dc_prof_text_end - TEXT_START) >> 4;
        int k;

        dc_log("prof: %u samples, %u outside the code\n", (unsigned int) sSamples, (unsigned int) sOutside);
        memset(taken, 0, sizeof(taken));
        for (k = 0; k < DC_PROF_TOP; k++) {
            u32 i, best = 0, bestCount = 0;

            for (i = 0; i < n && i < BUCKETS; i++) {
                if (sCounts[i] > bestCount && !(taken[i >> 3] & (1 << (i & 7)))) {
                    best = i, bestCount = sCounts[i];
                }
            }
            if (bestCount == 0) {
                break;
            }
            taken[best >> 3] |= 1 << (best & 7);
            dc_log("prof %08x %u\n", (unsigned int) (TEXT_START + (best << 4)), (unsigned int) bestCount);
        }
        memset(sCounts, 0, sizeof(sCounts));
        sSamples = sOutside = 0;
    }
}
#else
void dc_prof_frame(void) {
}
#endif
