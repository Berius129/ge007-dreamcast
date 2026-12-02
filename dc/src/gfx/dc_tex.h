/*
 * ge007-dreamcast: N64 textures in the PowerVR's VRAM (dc_tex.c)
 */
#ifndef DC_TEX_H
#define DC_TEX_H

#include <dc/pvr.h>

/* What identifies a texture: its texels and how to read them */
typedef struct {
    const void *src;   /* first texel */
    const u16 *tlut;   /* CI: the palette (RGBA16; CI4: its 16 entries) */
    u16 w, h;          /* texels */
    u16 stride;        /* texels between rows */
    u8 fmt, siz;       /* G_IM_FMT_*, G_IM_SIZ_* */
    u8 n64words;       /* set by dc_tex_get: texels in the N64 word layout (C data) */
    u8 pad;            /* CI: 1 for an IA16 palette (else RGBA16) */
    u8 be;             /* set by dc_tex_get: big-endian texels (inside a model file) */
    u8 block;          /* loaded by LOADBLOCK (else LOADTILE: rows as they are) */
    u16 dxt;           /* LOADBLOCK's dxt: which words it swaps while loading */
} DcTexKey;

typedef struct {
    pvr_ptr_t vram;
    u16 w, h; /* power-of-two size in VRAM */
    u32 fmt;  /* PVR_TXRFMT_* */
} DcTex;

void dc_tex_new_frame(void);
void dc_tex_note_swapped(const void *p, u32 bytes);
void dc_tex_note_be(const void *p, u32 bytes);
void dc_tex_forget(const void *p, u32 bytes);
int dc_tex_get(const DcTexKey *key, DcTex *out);

#endif
