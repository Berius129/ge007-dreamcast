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
    /* A second texture multiplied in (a combiner of TEXEL0 * TEXEL1: the explosions' smoke by
       their fire colours), NULL src2 for none: read at this one's texel (x, y) shifted right by
       shift2 (TEXEL1's tile steps that much slower), plus off2; clamp2 bits 0/1 clamp it in s/t
       (else it repeats) */
    const void *src2;
    const u16 *tlut2;
    u16 w2, h2, stride2, dxt2;
    u8 fmt2, siz2, pad2, block2;
    s8 shift2_s, shift2_t;
    s16 off2_s, off2_t;
    u8 clamp2, n64words2, be2;
    u8 edge; /* how it is read past its edges: bits 0 and 1 clamped in s and t, 3 and 4
                mirrored (else it repeats); bit 2: never mipmapped (2D images, drawn at their
                size or larger) */
} DcTexKey;

typedef struct {
    pvr_ptr_t vram;
    u16 w, h;   /* power-of-two size the coordinates are for (u = s / w): mipmapped, a repeating side is the square's */
    u16 vw, vh; /* size in VRAM (the header's): a mipmapped texture is square, w x h stretched */
    u32 fmt;    /* PVR_TXRFMT_*, with bit 31 (the header's mode 3: mipmapped) */
    u8 dynamic; /* its texels may change in place: checked (and converted again) once a frame
                   when asked for */
} DcTex;

void dc_tex_new_frame(void);
int dc_tex_frees_pending(void);
void dc_tex_note_swapped(const void *p, u32 bytes);
void dc_tex_note_be(const void *p, u32 bytes);
void dc_tex_forget(const void *p, u32 bytes);
int dc_tex_get(const DcTexKey *key, DcTex *out);
int dc_tex_count(void);
extern u32 dc_tex_gen;
/* changes when a VRAM address dc_tex_get gave may stop being that texture's */
extern u32 dc_tex_epoch;
/* changes when dc_tex_get's answers can */
static inline u32 dc_tex_generation(void) {
    return dc_tex_gen;
}

#endif
