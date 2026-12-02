/*
 * ge007-dreamcast: N64 segments the game copies from ROM each time it uses them, compiled in
 * C here instead. The game writes into its copy, so the compiled data is kept pristine once
 * and put back where the N64 would have copied the segment again.
 *
 * The global image table (assets/oddtextures.c, in section dc_globalimages by a fixup):
 * texReset copies it from ROM at every level start, then the texture loads replace the
 * texture numbers in its image entries and display lists with the loaded textures'
 * addresses. Used in place without the copy, the second texReset read those addresses as
 * texture numbers: sizes from outside the texture table, a ROM read of hundreds of KB into
 * texLoad's 4000-byte stack buffer, and the threads' stacks after it destroyed.
 */
#include "ultra/dc_ultra.h"
#include <stdlib.h>

extern u8 __start_dc_globalimages[], __stop_dc_globalimages[];
static u8 *sGlobalImages;

/* At start-up, before the game touches the table */
void dc_globalimages_init(void) {
    const u32 n = (u32) (__stop_dc_globalimages - __start_dc_globalimages);

    sGlobalImages = malloc(n);
    if (sGlobalImages != NULL) {
        memcpy(sGlobalImages, __start_dc_globalimages, n);
    }
    dc_log("global image table: %u bytes at %08x\n", (unsigned int) n, (unsigned int) __start_dc_globalimages);
}

/* texReset: the table as the N64's fresh copy */
void dc_globalimages_restore(void) {
    if (sGlobalImages != NULL) {
        memcpy(__start_dc_globalimages, sGlobalImages, (u32) (__stop_dc_globalimages - __start_dc_globalimages));
    }
}
