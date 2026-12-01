/* ge007-dreamcast: symbols the N64 link script (ge007.ld) defined, for the KOS link.
   The ROM offsets of files and segments are generated (dc/tools/gen_romsyms.py). */

/* The game's memory starts at the port's arena (dc/src/dc_main.c; boss.c) */
__bssSegmentEnd = _dc_game_arena_block;

/* The code: the crash handler's stack walk checks addresses against it */
__codeSegmentStart = 0x8C010000;
__codeSegmentEnd = _etext;

/* N64 boot and TLB-mapped code: init() and the TLB miss handler are not run here */
__codeSegmentRomStart = 0;
__inflateSegmentRomStart = 0;
__alt_startSegmentRomStart = 0;
__alt_startSegmentStart = 0;
__gameSegmentRomStart = 0;

/* RSP microcode: the tasks name it, the display list interpreter ignores it */
_gsp3DTextStart = 0;
_gsp3DDataStart = 0;
_aspMainTextStart = 0;
_aspMainDataStart = 0;
_rspbootTextStart = 0;
_rspbootTextEnd = 0;

/* image.c: the texture pool is a whole struct texpool at this symbol (dc/tools/fixups.py) */
_ptr_texture_alloc_start = _dc_texpool_storage;

/* objecthandler.c: entry 598 of the ModelHitEntry[600] pool (dc/tools/fixups.py) */
_g_ModelHitEntriesPenultimate = _g_ModelHitEntries + 598 * 0x14;
