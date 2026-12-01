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

extern OSThread mainThread;
void mainproc(void *args);

int main(int argc, char **argv) {
    (void) argc;
    (void) argv;
    dc_log("ge007-dreamcast\n");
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
