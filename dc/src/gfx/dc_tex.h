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
    u8 pad;
} DcTexKey;

typedef struct {
    pvr_ptr_t vram;
    u16 w, h; /* power-of-two size in VRAM */
    u32 fmt;  /* PVR_TXRFMT_* */
} DcTex;

void dc_tex_new_frame(void);
int dc_tex_get(const DcTexKey *key, DcTex *out);

#endif
