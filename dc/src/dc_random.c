/*
 * ge007-dreamcast: the game's random number generators (src/random.s and
 * src/game/chrObjRandom.s on the N64, written in 64-bit MIPS assembly), in C.
 *
 * One step: the seed's bits 1..32 with bit 0 put above them (a 33-bit rotate), xored with
 * its low 20 bits moved up by 12; then the result's bits 20..31 are folded into its low 12.
 * The new seed is kept whole (64 bits); the value returned is its low 32 bits. Demo
 * playback (ramrom) and the AI depend on this exact sequence.
 */
#include <ultra64.h>

/* The N64's initial seeds: the two words of the u64, high word first */
u64 g_randomSeed = 0xAB8D9F7781280783ULL;
u64 g_chrObjRandomSeed = 0xAB8D9F7781280783ULL;

static u32 step(u64 *seed) {
    const u64 x = *seed;
    u64 v = ((x & 1) << 32) | ((x >> 1) & 0xFFFFFFFFULL);

    v ^= (x & 0xFFFFF) << 12;
    v ^= (v >> 20) & 0xFFF;
    *seed = v;
    return (u32) v;
}

u32 randomGetNext(void) {
    return step(&g_randomSeed);
}

u32 randomGetNextFrom(u64 *seed) {
    return step(seed);
}

/* The MIPS register holds the u32 sign-extended to 64 bits before the +1 */
void randomSetSeed(u32 seed) {
    g_randomSeed = (u64) (s64) (s32) seed + 1;
}

u32 chrObjRandomGetNext(void) {
    return step(&g_chrObjRandomSeed);
}

void chrObjRandomSetSeed(u32 seed) {
    g_chrObjRandomSeed = (u64) (s64) (s32) seed + 1;
}
