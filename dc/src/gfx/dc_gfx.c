/*
 * ge007-dreamcast: the N64 display lists, drawn with the PowerVR2 (phase 3).
 *
 * GoldenEye uses Fast3D's encoding (G_VTX 0x04, G_DL 0x06, G_TRI1 0xBF, G_ENDDL 0xB8) and
 * Rare's G_TRI4 (0xB1: four triangles, 4-bit vertex indices). Each Gfx is two native u32
 * words (see dc/PORTING.md). Addresses are either plain pointers (0x8C...:
 * osVirtualToPhysical is the identity here) or segmented (segment number in bits 24-27,
 * offset below), resolved with the segment table the list sets with G_MOVEWORD.
 *
 * Each graphics task is one PowerVR frame. The RSP's work is done here on the CPU: the
 * matrix stack, the 16-vertex buffer transformed to clip space, the viewport, texture
 * coordinates scaled at vertex load (G_TEXTURE). The RDP's texture state (images, tiles,
 * TMEM loads, palettes) picks each triangle's texture (dc_tex.c), modulated by the vertex
 * colour. Lighting and texture generation as F3D does them; the combiner's first cycle
 * picks the colour source.
 *
 * The PowerVR takes its opaque, punch-through and translucent polygons as three lists, each
 * sent whole: triangles are buffered per list while the display list is walked (the RDP
 * render mode picks the list), and sent in that order at the end of the frame. 2D: texture
 * rectangles (G_TEXRECT) and fill rectangles become screen-space quads. Triangles behind the
 * eye are still dropped rather than clipped.
 */
#include "../ultra/dc_ultra.h"
#include <dc/pvr.h>
#include "dc_tex.h"
#include <math.h>
#include <malloc.h>

/* Fast3D opcodes */
#define F3D_MTX 0x01
#define F3D_MOVEMEM 0x03
#define F3D_VTX 0x04
#define F3D_DL 0x06
#define F3D_TRI4 0xB1
#define F3D_CLEARGEOMETRYMODE 0xB6
#define F3D_SETGEOMETRYMODE 0xB7
#define F3D_ENDDL 0xB8
#define F3D_MOVEWORD 0xBC
#define F3D_POPMTX 0xBD
#define F3D_TRI1 0xBF
#define F3D_TEXTURE 0xBB
#define F3D_SETOTHERMODE_L 0xB9
#define F3D_SETOTHERMODE_H 0xBA
#define F3D_RDPHALF_2 0xB3
#define F3D_RDPHALF_CONT 0xB2
#define RDP_TEXRECT 0xE4
#define RDP_LOADTLUT 0xF0
#define RDP_SETTILESIZE 0xF2
#define RDP_LOADBLOCK 0xF3
#define RDP_LOADTILE 0xF4
#define RDP_SETTILE 0xF5
#define RDP_SETTIMG 0xFD
#define RDP_FILLRECT 0xF6
#define RDP_SETFILLCOLOR 0xF7
#define RDP_SETPRIMCOLOR 0xFA
#define RDP_SETZIMG 0xFE
#define RDP_SETCIMG 0xFF

#define MTX_PROJECTION 0x01
#define MTX_LOAD 0x02
#define MTX_PUSH 0x04
#define MV_VIEWPORT 0x80
#define MW_SEGMENT 0x06
#define GEO_ZBUFFER 0x00000001
#define GEO_SHADE 0x00000004
#define GEO_CULL_FRONT 0x00001000
#define GEO_CULL_BACK 0x00002000
#ifndef DC_CULL_SIGN
#define DC_CULL_SIGN -1 /* which screen winding is the front (checked against the Rare logo: its lettering reads right) */
#endif
/* Render mode (other mode, low word) */
#define RM_Z_CMP 0x0010
#define RM_Z_UPD 0x0020
#define RM_ZMODE_XLU 0x0800
#define RM_CVG_X_ALPHA 0x1000
#define RM_FORCE_BL 0x4000
#define CYC_COPY 2
#define CYC_FILL 3
#define Z_2D 1000.0f /* in front of every 1/w the scene has */
#define GEO_LIGHTING 0x00020000
#define GEO_TEXTURE_GEN 0x00040000
#define MV_LOOKATY 0x82
#define MV_LOOKATX 0x84
#define MV_L0 0x86
#define MW_NUMLIGHT 0x02
#define RDP_SETENVCOLOR 0xFB
#define RDP_SETCOMBINE 0xFC

/* Where a triangle's colour comes from, read from the combiner's first cycle (RGB):
   (a - b) * c + d, the inputs that are not the texture */
enum { SRC_WHITE, SRC_SHADE, SRC_PRIM, SRC_ENV };

#define DL_DEPTH 18
#define MTX_DEPTH 16
#define MAX_CMDS 400000
/* N64 pixels to the Dreamcast's 640x480: 640 / the colour image's width (320 or 440...) */
static float sScale = 2.0f;
#define SCALE sScale

typedef struct {
    float x, y, z, w; /* clip space */
    float s, t;       /* texels, scaled by G_TEXTURE (before the tile's shift and origin) */
    u32 argb;
} Vert;

typedef struct {
    u8 fmt, siz, palette, cms, cmt, masks, maskt, shifts, shiftt;
    u16 line, tmem;
    u16 uls, ult, lrs, lrt; /* 10.2 */
} Tile;

static Tile sTiles[8];
static const void *sTmemSrc[512]; /* what each TMEM address was loaded from */
static u16 sTmemStride[512];     /* LOADTILE: texels between the source's rows (0: the tile's line) */
static u16 sTmemDxt[512];        /* LOADBLOCK's dxt, + 0x8000 (0: LOADTILE) */
static const u16 *sTlut;         /* palette entry 0 (TMEM 256), set by the last load */
static const u16 *sTlutSrc[256]; /* where each palette entry (TMEM 256 + i) was loaded from */
static const void *sTimg;
static u8 sTimgFmt, sTimgSiz;
static u16 sTimgWidth;
static u32 sTimgRaw; /* debug: the last G_SETTIMG's address word */
static int sTexOn, sTexTile;
static float sTexScaleS = 1.0f, sTexScaleT = 1.0f;
static u32 sTexMisses;

static u32 sSegments[16];
static float sProj[4][4];
static float sModel[MTX_DEPTH][4][4];
static int sModelTop;
static float sMvp[4][4];
static int sMvpDirty;
static Vert sVerts[32];
static float sVpScale[3], sVpTrans[3];
static u32 sGeoMode, sPrim = 0xFFFFFFFF, sEnv = 0xFFFFFFFF, sFillColor, sCimg, sZimg;

/* Lights (F3D): directional ones, then the ambient as light number sNumLights */
typedef struct {
    float r, g, b;
    float x, y, z; /* direction, unit length */
} DcLight;
static DcLight sLights[8];
static int sNumLights = 1;
static float sLookX[3] = { 1, 0, 0 }, sLookY[3] = { 0, 1, 0 };
static int sCombUsesTex = 1, sCombSrc = SRC_SHADE;
static u32 sCombW0, sCombW1; /* the last G_SETCOMBINE */
static int sCombShade = 1, sCombPrim, sCombEnv;
static u32 sCombKey = 0xFFFFFFFF; /* what the evaluation was made for */
static u32 sTris, sTrisDropped, sTrisCulled, sTrisClipped;
static int sInited;
static u32 sOtherL, sOtherH;

/* The three PowerVR lists, buffered as 32-byte blocks (headers and vertices) */
enum { L_OP, L_PT, L_TR, L_COUNT };
static const int sListIds[L_COUNT] = { PVR_LIST_OP_POLY, PVR_LIST_PT_POLY, PVR_LIST_TR_POLY };
static const int sListCaps[L_COUNT] = { 24576, 8192, 12288 };
typedef struct {
    u32 w[8];
} Blk;
static Blk *sBlocks[L_COUNT];
static int sBlockCount[L_COUNT];

/* What a header depends on: a new one is sent when it changes within a list */
typedef struct {
    pvr_ptr_t vram; /* NULL: untextured */
    u32 fmt;
    u16 w, h;
    u8 flip, clamp, depthcmp, zwrite;
    u8 bsrc, bdst; /* translucent list: PVR blend factors */
} HdrKey;
static HdrKey sLastKey[L_COUNT];
static int sLastKeyValid[L_COUNT];

static void emit(int list, const void *blk) {
    if (sBlockCount[list] < sListCaps[list]) {
        memcpy(&sBlocks[list][sBlockCount[list]++], blk, 32);
    }
}

/* A new header in the list if the state differs from the last one sent there */
static void emit_header(int list, const HdrKey *k) {
    pvr_poly_cxt_t cxt;
    pvr_poly_hdr_t hdr;

    if (sLastKeyValid[list] && memcmp(&sLastKey[list], k, sizeof(*k)) == 0) {
        return;
    }
    if (k->vram != NULL) {
        pvr_poly_cxt_txr(&cxt, sListIds[list], k->fmt, k->w, k->h, k->vram, PVR_FILTER_BILINEAR);
        cxt.txr.env = list == L_OP ? PVR_TXRENV_MODULATE : PVR_TXRENV_MODULATEALPHA;
        cxt.txr.uv_flip = k->flip;
        cxt.txr.uv_clamp = k->clamp;
    } else {
        pvr_poly_cxt_col(&cxt, sListIds[list]);
    }
    cxt.gen.culling = PVR_CULLING_NONE;
    if (list == L_TR) {
        cxt.blend.src = k->bsrc;
        cxt.blend.dst = k->bdst;
    }
    cxt.depth.comparison = k->depthcmp;
    cxt.depth.write = k->zwrite ? PVR_DEPTHWRITE_ENABLE : PVR_DEPTHWRITE_DISABLE;
    pvr_poly_compile(&hdr, &cxt);
    emit(list, &hdr);
    sLastKey[list] = *k;
    sLastKeyValid[list] = 1;
}

/* The list the RDP's render mode puts the next polygons in */
/* How the RDP's blender combines a polygon with what is drawn (P*A + M*B), read from the
   other mode L of the cycle that blends last; picks the PowerVR list, its blend factors and
   an alpha scale:
     - M is the memory and B = 1-A, with FORCE_BL (or the translucent Z mode): alpha blending;
     - B = A_MEM: an average of the two (alpha 0.5);
     - B = 1: additive;
     - no memory term (IN*0 + IN*1, B = 0), or no FORCE_BL (blending only at edges): opaque;
     - coverage from alpha or alpha compare: cut-outs. */
static int sBlendSrc = PVR_BLEND_SRCALPHA, sBlendDst = PVR_BLEND_INVSRCALPHA;
static float sAlphaScale = 1.0f;

#ifndef DC_FORCE_OP
#define DC_FORCE_OP 0 /* debug: everything in the opaque list */
#endif
static int pick_list(void) {
    const int two = ((sOtherH >> 20) & 3) == 1;
    const u32 p = two ? (sOtherL >> 28) & 3 : (sOtherL >> 30) & 3;
    const u32 m = two ? (sOtherL >> 20) & 3 : (sOtherL >> 22) & 3;
    const u32 b = two ? (sOtherL >> 16) & 3 : (sOtherL >> 18) & 3;
    const int xlu_z = (sOtherL & RM_ZMODE_XLU) && !(sOtherL & 0x0400);

    sBlendSrc = PVR_BLEND_SRCALPHA;
    sBlendDst = PVR_BLEND_INVSRCALPHA;
    sAlphaScale = 1.0f;
    if (DC_FORCE_OP) {
        return L_OP;
    }
    if ((sOtherL & RM_CVG_X_ALPHA) || (sOtherL & 3) == 1) {
        return L_PT; /* coverage from alpha, or alpha compare: cut-outs */
    }
    /* Without FORCE_BL (or the translucent Z mode) the RDP blends only at the edges, where
       coverage is partial (anti-aliasing: IN*A_IN + MEM*A_MEM with alpha from coverage); the
       inside of the polygon is opaque */
    if (m == 1 && p != 1 && ((sOtherL & RM_FORCE_BL) || xlu_z)) { /* the memory colour is blended in */
        if (b == 1) {
            sAlphaScale = 0.5f; /* IN*A + MEM*A_MEM: an average */
            return L_TR;
        }
        if (b == 2) {
            sBlendDst = PVR_BLEND_ONE; /* IN*A + MEM: additive */
            return L_TR;
        }
        if (b == 0) {
            return L_TR; /* IN*A + MEM*(1-A): alpha blending */
        }
    }
    if (xlu_z) {
        return L_TR;
    }
    return L_OP;
}

/* What the combiner uses, from its RGB inputs (a - b) * c + d: cycle 1, and in two-cycle
   mode cycle 2 too (GoldenEye's models: cycle 1 blends two texture levels, cycle 2
   multiplies by the shade colour) */
static void combiner_eval(void) {
    const int two = ((sOtherH >> 20) & 3) == 1;
    const u32 key = sCombW0 ^ (sCombW1 * 3) ^ (u32) two;
    const u32 in[8] = {
        (sCombW0 >> 20) & 15, (sCombW1 >> 28) & 15, (sCombW0 >> 15) & 31, (sCombW1 >> 15) & 7, /* cycle 1 */
        (sCombW0 >> 5) & 15, (sCombW1 >> 24) & 15, sCombW0 & 31, (sCombW1 >> 6) & 7,            /* cycle 2 */
    };
    int k, n = two ? 8 : 4;

    if (key == sCombKey) {
        return;
    }
    sCombKey = key;
    sCombUsesTex = 0;
    sCombShade = sCombPrim = sCombEnv = 0;
    for (k = 0; k < n; k++) {
        const int pos = k & 3; /* 0 a, 1 b, 2 c, 3 d */

        if (in[k] == 1 || in[k] == 2 || (pos == 2 && (in[k] == 8 || in[k] == 9))) {
            sCombUsesTex = 1;
        }
        sCombShade |= in[k] == 4 || (pos == 2 && in[k] == 11);
        sCombPrim |= in[k] == 3 || (pos == 2 && in[k] == 10);
        sCombEnv |= in[k] == 5 || (pos == 2 && in[k] == 12);
    }
    sCombSrc = sCombShade ? SRC_SHADE : sCombPrim ? SRC_PRIM : sCombEnv ? SRC_ENV : SRC_WHITE;
}

/* The combiner's colour for a vertex, evaluated: each cycle is (a - b) * c + d per channel
   (RGB and alpha have their own inputs), two cycles in two-cycle mode, the second taking the
   first's result as COMBINED. Texels count as 1 (white): the PowerVR multiplies by the
   texture afterwards, which is exact for the usual texel-times-something formulas.
   GoldenEye fades with the environment colour (black, the opacity in its alpha): only the
   real formula keeps that from blackening what it fades. */
static void unpack(u32 rgba, float c[4]) {
    c[0] = (rgba >> 24) / 255.0f, c[1] = ((rgba >> 16) & 0xFF) / 255.0f;
    c[2] = ((rgba >> 8) & 0xFF) / 255.0f, c[3] = (rgba & 0xFF) / 255.0f;
}

/* An RGB input (code per position: 0 a, 1 b, 2 c, 3 d) as a value for channel ch */
static float rgb_input(int pos, u32 code, int ch, const float *comb, const float *shade, const float *prim,
                       const float *env) {
    switch (code) {
        case 0: return comb[ch];
        case 1: case 2: return 1.0f; /* TEXEL0, TEXEL1 */
        case 3: return prim[ch];
        case 4: return shade[ch];
        case 5: return env[ch];
        case 6: return pos == 2 ? 1.0f : 1.0f; /* ONE (a, d); KEY_SCALE (c) */
        default: break;
    }
    if (pos == 2) {
        switch (code) {
            case 7: return comb[3];
            case 8: case 9: return 1.0f;
            case 10: return prim[3];
            case 11: return shade[3];
            case 12: return env[3];
            case 13: case 14: return 0.5f; /* LOD fractions */
            default: return 0.0f;
        }
    }
    return 0.0f;
}

static float alpha_input(int pos, u32 code, const float *comb, const float *shade, const float *prim,
                         const float *env) {
    switch (code) {
        case 0: return pos == 2 ? 0.5f : comb[3]; /* c: LOD_FRACTION */
        case 1: case 2: return 1.0f;
        case 3: return prim[3];
        case 4: return shade[3];
        case 5: return env[3];
        case 6: return pos == 2 ? 0.5f : 1.0f; /* c: PRIM_LOD_FRAC; else ONE */
        default: return 0.0f;
    }
}

static u32 source_argb(u32 shade_argb) {
    const int two = ((sOtherH >> 20) & 3) == 1;
    const u32 w0 = sCombW0, w1 = sCombW1;
    const u32 rgb[2][4] = {
        { (w0 >> 20) & 15, (w1 >> 28) & 15, (w0 >> 15) & 31, (w1 >> 15) & 7 },
        { (w0 >> 5) & 15, (w1 >> 24) & 15, w0 & 31, (w1 >> 6) & 7 },
    };
    const u32 alpha[2][4] = {
        { (w0 >> 12) & 7, (w1 >> 12) & 7, (w0 >> 9) & 7, (w1 >> 9) & 7 },
        { (w1 >> 21) & 7, (w1 >> 3) & 7, (w1 >> 18) & 7, w1 & 7 },
    };
    float shade[4], prim[4], env[4], comb[4] = { 0, 0, 0, 0 }, out[4];
    int cyc, ch;

    combiner_eval();
    /* shade as RGBA from ARGB; without shading the RDP's shade is white */
    if (!(sGeoMode & GEO_SHADE) && !(sGeoMode & GEO_LIGHTING)) {
        shade_argb = 0xFFFFFFFF;
    }
    unpack((shade_argb << 8) | (shade_argb >> 24), shade);
    unpack(sPrim, prim);
    unpack(sEnv, env);
    for (cyc = 0; cyc < (two ? 2 : 1); cyc++) {
        for (ch = 0; ch < 3; ch++) {
            const float a = rgb_input(0, rgb[cyc][0], ch, comb, shade, prim, env);
            const float b = rgb_input(1, rgb[cyc][1], ch, comb, shade, prim, env);
            const float c = rgb_input(2, rgb[cyc][2], ch, comb, shade, prim, env);
            const float d = rgb_input(3, rgb[cyc][3], ch, comb, shade, prim, env);

            out[ch] = (a - b) * c + d;
        }
        {
            const float a = alpha_input(0, alpha[cyc][0], comb, shade, prim, env);
            const float b = alpha_input(1, alpha[cyc][1], comb, shade, prim, env);
            const float c = alpha_input(2, alpha[cyc][2], comb, shade, prim, env);
            const float d = alpha_input(3, alpha[cyc][3], comb, shade, prim, env);

            out[3] = (a - b) * c + d;
        }
        for (ch = 0; ch < 4; ch++) {
            comb[ch] = out[ch] < 0.0f ? 0.0f : out[ch] > 1.0f ? 1.0f : out[ch];
        }
    }
    {
        /* debug: each distinct combiner state, once (the first 24) */
        static u32 seen[24][3];
        static int nseen;
        int i;

        for (i = 0; i < nseen; i++) {
            if (seen[i][0] == w0 && seen[i][1] == w1 && seen[i][2] == (u32) two) {
                break;
            }
        }
        if (i == nseen && nseen < 24) {
            seen[nseen][0] = w0, seen[nseen][1] = w1, seen[nseen][2] = (u32) two;
            nseen++;
            dc_log("comb %08x %08x two %d prim %08x env %08x shade %08x geo %08x othL %08x list %d -> %.2f %.2f %.2f "
                   "%.2f\n",
                   (unsigned int) w0, (unsigned int) w1, two, (unsigned int) sPrim, (unsigned int) sEnv,
                   (unsigned int) shade_argb, (unsigned int) sGeoMode, (unsigned int) sOtherL, pick_list(), comb[0],
                   comb[1], comb[2], comb[3]);
        }
    }
    return ((u32) (comb[3] * 255.0f + 0.5f) << 24) | ((u32) (comb[0] * 255.0f + 0.5f) << 16) |
           ((u32) (comb[1] * 255.0f + 0.5f) << 8) | (u32) (comb[2] * 255.0f + 0.5f);
}

/* A list address as a pointer, or NULL if it does not point into RAM. Besides pointers and
   segmented addresses, the game passes physical ones (its K0_TO_PHYS: 0x0C...), the same
   form as segment 12's: physical when the game set no segment 12 */
static const void *resolve(u32 addr) {
    if ((addr & 0xFF000000) == 0x8C000000 || (addr & 0xFF000000) == 0xAC000000) {
        return (const void *) (addr | 0x80000000);
    }
    if ((addr & 0xFF000000) == 0x0C000000 && sSegments[12] == 0) {
        return (const void *) (addr | 0x80000000);
    }
    if (addr < 0x10000000) {
        const u32 p = sSegments[(addr >> 24) & 0x0F] + (addr & 0x00FFFFFF);

        if ((p & 0xFF000000) == 0x8C000000) {
            return (const void *) p;
        }
    }
    return NULL;
}

static void mtx_ident(float m[4][4]) {
    int i, j;

    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            m[i][j] = i == j ? 1.0f : 0.0f;
        }
    }
}

static void mtx_mul(float out[4][4], const float a[4][4], const float b[4][4]) {
    float t[4][4];
    int i, j;

    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            t[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j] + a[i][3] * b[3][j];
        }
    }
    memcpy(out, t, sizeof(t));
}

/* An Mtx (16.16, integer halves then fractions, as native words) to floats */
static void mtx_from_n64(float m[4][4], const u32 *w) {
    int i, j;

    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            const u32 iw = w[i * 2 + j / 2], fw = w[8 + i * 2 + j / 2];
            const u32 ip = (j & 1) ? (iw & 0xFFFF) : (iw >> 16);
            const u32 fp = (j & 1) ? (fw & 0xFFFF) : (fw >> 16);

            m[i][j] = (float) (s32) ((ip << 16) | fp) * (1.0f / 65536.0f);
        }
    }
}

static void load_vertices(const u32 *w0w1) {
    const u32 w0 = w0w1[0];
    const int n = ((w0 >> 20) & 0x0F) + 1, v0 = (w0 >> 16) & 0x0F;
    const Vtx_t *src = resolve(w0w1[1]);
    int i;

    if (src == NULL) {
        return;
    }
    if (sMvpDirty) {
        mtx_mul(sMvp, sModel[sModelTop], sProj);
        sMvpDirty = 0;
    }
    for (i = 0; i < n && v0 + i < 16; i++) {
        const Vtx_t *v = &src[i];
        Vert *o = &sVerts[v0 + i];
        const float x = v->ob[0], y = v->ob[1], z = v->ob[2];

        o->x = x * sMvp[0][0] + y * sMvp[1][0] + z * sMvp[2][0] + sMvp[3][0];
        o->y = x * sMvp[0][1] + y * sMvp[1][1] + z * sMvp[2][1] + sMvp[3][1];
        o->z = x * sMvp[0][2] + y * sMvp[1][2] + z * sMvp[2][2] + sMvp[3][2];
        o->w = x * sMvp[0][3] + y * sMvp[1][3] + z * sMvp[2][3] + sMvp[3][3];
        o->s = v->tc[0] * (1.0f / 32.0f) * sTexScaleS;
        o->t = v->tc[1] * (1.0f / 32.0f) * sTexScaleT;
        if (sGeoMode & GEO_LIGHTING) {
            /* cn holds the normal: into eye space with the modelview, then lit */
            const float (*m)[4] = sModel[sModelTop];
            const float nx = (s8) v->cn[0], ny = (s8) v->cn[1], nz = (s8) v->cn[2];
            float ex = nx * m[0][0] + ny * m[1][0] + nz * m[2][0];
            float ey = nx * m[0][1] + ny * m[1][1] + nz * m[2][1];
            float ez = nx * m[0][2] + ny * m[1][2] + nz * m[2][2];
            const float len = sqrtf(ex * ex + ey * ey + ez * ez);
            const DcLight *amb = &sLights[sNumLights & 7];
            float r = amb->r, g = amb->g, b = amb->b;
            int l;

            if (len > 0.0f) {
                ex /= len, ey /= len, ez /= len;
            }
            for (l = 0; l < sNumLights && l < 7; l++) {
                const float d = ex * sLights[l].x + ey * sLights[l].y + ez * sLights[l].z;

                if (d > 0.0f) {
                    r += sLights[l].r * d;
                    g += sLights[l].g * d;
                    b += sLights[l].b * d;
                }
            }
            o->argb = ((u32) v->cn[3] << 24) | ((u32) (r > 255.0f ? 255.0f : r) << 16) |
                      ((u32) (g > 255.0f ? 255.0f : g) << 8) | (u32) (b > 255.0f ? 255.0f : b);
            if (sGeoMode & GEO_TEXTURE_GEN) {
                /* Reflection mapping: the normal against the lookat axes, -1..1 to the
                   texture scale's range */
                const float gx = ex * sLookX[0] + ey * sLookX[1] + ez * sLookX[2];
                const float gy = ex * sLookY[0] + ey * sLookY[1] + ez * sLookY[2];

                o->s = (gx * 0.5f + 0.5f) * 1024.0f * sTexScaleS;
                o->t = (gy * 0.5f + 0.5f) * 1024.0f * sTexScaleT;
            }
        } else {
            o->argb = ((u32) v->cn[3] << 24) | ((u32) v->cn[0] << 16) | ((u32) v->cn[1] << 8) | v->cn[2];
        }
    }
}

/* The tile's shift as a factor: 1-10 divide, 11-15 multiply */
static float shift_factor(u8 shift) {
    if (shift == 0) {
        return 1.0f;
    }
    return shift <= 10 ? 1.0f / (float) (1 << shift) : (float) (1 << (16 - shift));
}

/* The texture of a tile into the header key; FALSE if it cannot be had (then untextured) */
static int tile_texture(const Tile *tile, DcTex *tex, HdrKey *hk) {
    DcTexKey key;

    {
        memset(&key, 0, sizeof(key));
        key.src = sTmemSrc[tile->tmem & 511];
        key.block = sTmemDxt[tile->tmem & 511] >> 15;
        key.dxt = sTmemDxt[tile->tmem & 511] & 0xFFF;
        key.fmt = tile->fmt;
        key.siz = tile->siz;
        key.w = ((tile->lrs - tile->uls) >> 2) + 1;
        key.h = ((tile->lrt - tile->ult) >> 2) + 1;
        if (sTmemStride[tile->tmem & 511] != 0) {
            key.stride = sTmemStride[tile->tmem & 511];
        } else if (tile->line != 0) {
            key.stride = (u16) (tile->line * 64u / (tile->siz == 3 ? 16u : (4u << tile->siz)));
        } else {
            key.stride = key.w;
        }
        {
            /* With the TLUT mode on (other mode H, bits 14-15: 2 = RGBA16 palette, 3 = IA16),
               4- and 8-bit textures are palette indices whatever their format says */
            const u32 tlut_mode = (sOtherH >> 14) & 3;

            if ((tile->fmt == 2 || (tlut_mode >= 2 && tile->siz <= 1)) && sTlut != NULL) {
                key.fmt = 2;
                /* The palette's entries where they were loaded from (CI4: its 16) */
                key.tlut = sTlutSrc[tile->siz == 0 ? (tile->palette * 16) & 255 : 0];
                if (key.tlut == NULL) {
                    key.tlut = sTlut + (tile->siz == 0 ? tile->palette * 16 : 0);
                }
                key.pad = tlut_mode == 3; /* IA16 entries */
            }
        }
        if (dc_tex_get(&key, tex)) {
            hk->vram = tex->vram;
            hk->fmt = tex->fmt;
            hk->w = tex->w;
            hk->h = tex->h;
            hk->flip = ((tile->cms & 1) ? PVR_UVFLIP_U : 0) | ((tile->cmt & 1) ? PVR_UVFLIP_V : 0);
            hk->clamp = ((tile->cms & 2) ? PVR_UVCLAMP_U : 0) | ((tile->cmt & 2) ? PVR_UVCLAMP_V : 0);
            return 1;
        }
        sTexMisses++;
    }
    return 0;
}

/* The planes a triangle is clipped against, as the RSP clips: the near plane (z >= -w) and a
   guard band of twice the screen around it (|x|, |y| <= 2w: the screen's edges are x, y = +-w).
   What lies beyond the guard band would only be off screen, but unclipped, a vertex close to the
   eye projects to enormous screen coordinates, which the PVR does not take (the polygon is lost
   or drawn wrongly). Each function: the vertex's distance to the plane, >= 0 inside. */
#define GUARD 2.0f
#define CLIP_PLANES 5
#define CLIP_MAX (3 + CLIP_PLANES)

static float plane_dist(const Vert *v, int plane) {
    switch (plane) {
        case 0:
            return v->z + v->w;
        case 1:
            return GUARD * v->w - v->x;
        case 2:
            return GUARD * v->w + v->x;
        case 3:
            return GUARD * v->w - v->y;
        default:
            return GUARD * v->w + v->y;
    }
}

/* a + (b - a) * f, for a clipped vertex: position, texture coordinates and each colour channel */
static void vert_lerp(Vert *out, const Vert *a, const Vert *b, float f) {
    u32 argb = 0;
    int sh;

    out->x = a->x + (b->x - a->x) * f;
    out->y = a->y + (b->y - a->y) * f;
    out->z = a->z + (b->z - a->z) * f;
    out->w = a->w + (b->w - a->w) * f;
    out->s = a->s + (b->s - a->s) * f;
    out->t = a->t + (b->t - a->t) * f;
    for (sh = 0; sh < 32; sh += 8) {
        const float ca = (float) ((a->argb >> sh) & 0xFF), cb = (float) ((b->argb >> sh) & 0xFF);
        int c = (int) (ca + (cb - ca) * f + 0.5f);

        argb |= (u32) (c < 0 ? 0 : c > 255 ? 255 : c) << sh;
    }
    out->argb = argb;
}

/* A convex polygon of 3 to CLIP_MAX vertices, inside the clip planes: culled as the RSP culls
   its triangle (clipping does not change the winding), then drawn as one strip: p0 p1 pn-1 p2
   pn-2 ... (zigzag over a convex polygon) */
static void draw_poly(const Vert *const *v, int n) {
    pvr_vertex_t pv;
    DcTex tex;
    const Tile *tile = NULL;
    HdrKey hk;
    float fs = 1.0f, ft = 1.0f, os = 0.0f, ot = 0.0f, iw2 = 0.0f, ih2 = 0.0f;
    int k, list;

    if (sGeoMode & (GEO_CULL_FRONT | GEO_CULL_BACK)) {
        /* Face culling as the RSP does it, on the screen-space winding */
        float sx[3], sy[3], area;

        for (k = 0; k < 3; k++) {
            sx[k] = v[k]->x / v[k]->w * sVpScale[0];
            sy[k] = -v[k]->y / v[k]->w * sVpScale[1];
        }
        area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
        if (DC_CULL_SIGN * area > 0.0f ? (sGeoMode & GEO_CULL_FRONT) : (sGeoMode & GEO_CULL_BACK)) {
            sTrisCulled++;
            return;
        }
    }
    sTris++;
    list = pick_list();
    memset(&hk, 0, sizeof(hk));
    hk.depthcmp = (sGeoMode & GEO_ZBUFFER) && (sOtherL & RM_Z_CMP) ? PVR_DEPTHCMP_GREATER : PVR_DEPTHCMP_ALWAYS;
    hk.zwrite = list != L_TR && (sOtherL & RM_Z_UPD);
    hk.bsrc = (u8) sBlendSrc;
    hk.bdst = (u8) sBlendDst;
    combiner_eval();
    if (sTexOn && sCombUsesTex && tile_texture(&sTiles[sTexTile & 7], &tex, &hk)) {
        tile = &sTiles[sTexTile & 7];
    }
    emit_header(list, &hk);
    if (tile != NULL) {
        fs = shift_factor(tile->shifts);
        ft = shift_factor(tile->shiftt);
        os = tile->uls / 4.0f;
        ot = tile->ult / 4.0f;
        iw2 = 1.0f / tex.w;
        ih2 = 1.0f / tex.h;
    }
    for (k = 0; k < n; k++) {
        const Vert *p = v[(k & 1) ? (k + 1) / 2 : (k == 0 ? 0 : n - k / 2)];
        const float iw = 1.0f / p->w;

        pv.flags = k == n - 1 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        pv.x = (p->x * iw * sVpScale[0] + sVpTrans[0]) * SCALE;
        pv.y = (-p->y * iw * sVpScale[1] + sVpTrans[1]) * SCALE;
        pv.z = iw;
        pv.u = tile != NULL ? (p->s * fs - os) * iw2 : 0.0f;
        pv.v = tile != NULL ? (p->t * ft - ot) * ih2 : 0.0f;
        pv.argb = source_argb(p->argb);
        if (list == L_OP) {
            pv.argb |= 0xFF000000;
        } else if (sAlphaScale != 1.0f) {
            pv.argb = (pv.argb & 0x00FFFFFF) | ((u32) ((pv.argb >> 24) * sAlphaScale) << 24);
        }
        pv.oargb = 0;
        emit(list, &pv);
    }
}

/* A triangle of the vertex buffer, clipped against the clip planes (Sutherland-Hodgman, one
   plane after another): up to CLIP_MAX vertices left, or none */
static void triangle(int a, int b, int c) {
    const Vert *v[3] = { &sVerts[a & 15], &sVerts[b & 15], &sVerts[c & 15] };
    Vert store[2][CLIP_MAX];
    const Vert *in[CLIP_MAX], *out[CLIP_MAX];
    float d[CLIP_MAX];
    int k, n = 3, plane, clipped = 0, buf = 0;

    for (k = 0; k < 3; k++) {
        in[k] = v[k];
    }
    for (plane = 0; plane < CLIP_PLANES; plane++) {
        Vert *dst = store[buf]; /* the other buffer than the one in[] points into */
        int outside = 0, m = 0;

        for (k = 0; k < n; k++) {
            d[k] = plane_dist(in[k], plane);
            outside += d[k] < 0.0f;
        }
        if (outside == 0) {
            continue;
        }
        if (outside == n) {
            sTrisDropped++; /* wholly outside: behind the near plane, or far off screen */
            return;
        }
        for (k = 0; k < n; k++) {
            const int nk = (k + 1) % n;
            const int cin = d[k] >= 0.0f, nin = d[nk] >= 0.0f;

            if (cin) {
                dst[m] = *in[k];
                out[m] = &dst[m];
                m++;
            }
            if (cin != nin) {
                vert_lerp(&dst[m], in[k], in[nk], d[k] / (d[k] - d[nk]));
                out[m] = &dst[m];
                m++;
            }
        }
        for (k = 0; k < m; k++) {
            in[k] = out[k];
        }
        n = m;
        clipped = 1;
        buf ^= 1;
    }
    if (clipped) {
        sTrisClipped++;
    }
    draw_poly(in, n);
}

/* A fill colour (two RGBA5551 pixels) as ARGB8888 */
static u32 fill_argb(u32 c) {
    const u32 p = c >> 16;

    return 0xFF000000 | ((p >> 11 & 31) << 19) | ((p >> 6 & 31) << 11) | ((p >> 1 & 31) << 3);
}

/* A screen-space quad (N64 pixels): textured from a tile if tile != NULL, else in argb */
static void quad(float x0, float y0, float x1, float y1, const Tile *tile, float s0, float t0, float s1, float t1,
                 u32 argb) {
    const int list = pick_list();
    HdrKey hk;
    DcTex tex;
    pvr_vertex_t pv;
    int k;

    memset(&hk, 0, sizeof(hk));
    hk.depthcmp = PVR_DEPTHCMP_ALWAYS;
    hk.zwrite = 0;
    hk.bsrc = (u8) sBlendSrc;
    hk.bdst = (u8) sBlendDst;
    if (tile != NULL && !tile_texture(tile, &tex, &hk)) {
        tile = NULL;
    }
    emit_header(list, &hk);
    for (k = 0; k < 4; k++) {
        const int right = k & 1, bottom = k >> 1;

        pv.flags = k == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        pv.x = (right ? x1 : x0) * SCALE;
        pv.y = (bottom ? y1 : y0) * SCALE;
        pv.z = Z_2D;
        pv.u = tile != NULL ? ((right ? s1 : s0) - tile->uls / 4.0f) / tex.w : 0.0f;
        pv.v = tile != NULL ? ((bottom ? t1 : t0) - tile->ult / 4.0f) / tex.h : 0.0f;
        pv.argb = list == L_OP ? (argb | 0xFF000000) : argb;
        pv.oargb = 0;
        emit(list, &pv);
    }
}

/* Images drawn a row at a time (title screens: one texture rectangle per row of a block in
   memory, each with its own colour for a gradient): consecutive rows are gathered into one
   quad over one texture of the whole block, the first and last rows' colours at its top and
   bottom edges (the PowerVR's interpolation is the game's gradient). */
static struct {
    int rows;                /* 0: none pending */
    float x0, x1, y0, s0, s1;
    const u8 *src;
    u32 row_bytes, top, bottom;
    Tile tile;
} sStrip;

static void strip_flush(void) {
    DcTexKey key;
    DcTex tex;
    HdrKey hk;
    pvr_vertex_t pv;
    int list, k;

    if (sStrip.rows == 0) {
        return;
    }
    list = pick_list();
    memset(&key, 0, sizeof(key));
    key.src = sStrip.src;
    key.fmt = sStrip.tile.fmt;
    key.siz = sStrip.tile.siz;
    key.w = ((sStrip.tile.lrs - sStrip.tile.uls) >> 2) + 1;
    key.h = (u16) sStrip.rows;
    key.stride = (u16) (sStrip.row_bytes * 8 / (sStrip.tile.siz == 3 ? 32u : (4u << sStrip.tile.siz)));
    memset(&hk, 0, sizeof(hk));
    hk.depthcmp = PVR_DEPTHCMP_ALWAYS;
    hk.bsrc = (u8) sBlendSrc;
    hk.bdst = (u8) sBlendDst;
    if (dc_tex_get(&key, &tex)) {
        hk.vram = tex.vram;
        hk.fmt = tex.fmt;
        hk.w = tex.w;
        hk.h = tex.h;
        hk.clamp = PVR_UVCLAMP_UV;
    }
    emit_header(list, &hk);
    for (k = 0; k < 4; k++) {
        const int right = k & 1, bottom = k >> 1;
        const u32 argb = bottom ? sStrip.bottom : sStrip.top;

        pv.flags = k == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        pv.x = (right ? sStrip.x1 : sStrip.x0) * SCALE;
        pv.y = (sStrip.y0 + (bottom ? sStrip.rows : 0)) * SCALE;
        pv.z = Z_2D;
        pv.u = hk.vram != NULL ? (right ? sStrip.s1 : sStrip.s0) / tex.w : 0.0f;
        pv.v = hk.vram != NULL ? (bottom ? (float) sStrip.rows : 0.0f) / tex.h : 0.0f;
        pv.argb = list == L_OP ? (argb | 0xFF000000) : argb;
        pv.oargb = 0;
        emit(list, &pv);
    }
    sStrip.rows = 0;
}

/* A one-row texture rectangle: continues the pending strip, or starts one. FALSE if it is
   not a row of an image in memory (then drawn on its own) */
static int strip_add(float x0, float x1, float y0, float s0, float s1, const Tile *tile, u32 argb) {
    const u8 *src = sTmemSrc[tile->tmem & 511];
    const u32 bits = tile->siz == 3 ? 32u : (4u << tile->siz);
    const u32 row_bytes = ((((tile->lrs - tile->uls) >> 2) + 1) * bits + 7) / 8;

    if (src == NULL || tile->lrt != tile->ult) {
        return 0;
    }
    if (sStrip.rows != 0 && sStrip.x0 == x0 && sStrip.x1 == x1 && sStrip.s0 == s0 &&
        sStrip.y0 + sStrip.rows == y0 && sStrip.src + sStrip.rows * row_bytes == src &&
        sStrip.tile.fmt == tile->fmt && sStrip.tile.siz == tile->siz && sStrip.rows < 1024) {
        sStrip.rows++;
        sStrip.bottom = argb;
        return 1;
    }
    strip_flush();
    sStrip.rows = 1;
    sStrip.x0 = x0, sStrip.x1 = x1, sStrip.y0 = y0, sStrip.s0 = s0, sStrip.s1 = s1;
    sStrip.src = src;
    sStrip.row_bytes = row_bytes;
    sStrip.top = sStrip.bottom = argb;
    sStrip.tile = *tile;
    return 1;
}

static void walk(const u32 *dl) {
    const u32 *stack[DL_DEPTH];
    int depth = 0, cmds = 0;

    while (dl != NULL && cmds++ < MAX_CMDS) {
        const u32 w0 = dl[0], w1 = dl[1];
        const u32 *cur = dl;

        dl += 2;
        switch (w0 >> 24) {
            case F3D_DL: {
                const u32 *sub = resolve(w1);

                if (sub == NULL) {
                    break;
                }
                if (((w0 >> 16) & 0xFF) == 0) {
                    if (depth == DL_DEPTH) {
                        return;
                    }
                    stack[depth++] = dl;
                }
                dl = sub;
                break;
            }
            case F3D_ENDDL:
                dl = depth > 0 ? stack[--depth] : NULL;
                break;
            case F3D_MOVEWORD:
                if ((w0 & 0xFF) == MW_SEGMENT) {
                    sSegments[(((w0 >> 8) & 0xFFFF) / 4) & 0x0F] = (w1 & 0x1FFFFFFF) ? (w1 | 0x80000000) : 0;
                } else if ((w0 & 0xFF) == MW_NUMLIGHT) {
                    sNumLights = (int) ((w1 & 0x7FFFFFFF) / 32) - 1;
                    if (sNumLights < 0 || sNumLights > 7) {
                        sNumLights = 1;
                    }
                }
                break;
            case F3D_MTX: {
                const u32 *m = resolve(w1);
                const u32 p = (w0 >> 16) & 0xFF;
                float t[4][4];

                if (m == NULL) {
                    break;
                }
                mtx_from_n64(t, m);
                if (p & MTX_PROJECTION) {
                    if (p & MTX_LOAD) {
                        memcpy(sProj, t, sizeof(t));
                    } else {
                        mtx_mul(sProj, t, sProj);
                    }
                } else {
                    if ((p & MTX_PUSH) && sModelTop < MTX_DEPTH - 1) {
                        memcpy(sModel[sModelTop + 1], sModel[sModelTop], sizeof(t));
                        sModelTop++;
                    }
                    if (p & MTX_LOAD) {
                        memcpy(sModel[sModelTop], t, sizeof(t));
                    } else {
                        mtx_mul(sModel[sModelTop], t, sModel[sModelTop]);
                    }
                }
                sMvpDirty = 1;
                break;
            }
            case F3D_POPMTX:
                if (sModelTop > 0) {
                    sModelTop--;
                }
                sMvpDirty = 1;
                break;
            case F3D_MOVEMEM: {
                const u32 idx = (w0 >> 16) & 0xFF;

                if (idx >= MV_L0 && idx < MV_L0 + 16) {
                    /* A light: colour bytes 0-2, direction (signed) bytes 8-10 */
                    const u8 *l = resolve(w1);
                    DcLight *o = &sLights[((idx - MV_L0) / 2) & 7];

                    if (l != NULL) {
                        const float dx = (s8) l[8], dy = (s8) l[9], dz = (s8) l[10];
                        const float len = sqrtf(dx * dx + dy * dy + dz * dz);

                        o->r = l[0], o->g = l[1], o->b = l[2];
                        o->x = len > 0 ? dx / len : 0, o->y = len > 0 ? dy / len : 0, o->z = len > 0 ? dz / len : 0;
                    }
                    break;
                }
                if (idx == MV_LOOKATX || idx == MV_LOOKATY) {
                    const u8 *l = resolve(w1);
                    float *d = idx == MV_LOOKATX ? sLookX : sLookY;

                    if (l != NULL) {
                        const float dx = (s8) l[8], dy = (s8) l[9], dz = (s8) l[10];
                        const float len = sqrtf(dx * dx + dy * dy + dz * dz);

                        if (len > 0) {
                            d[0] = dx / len, d[1] = dy / len, d[2] = dz / len;
                        }
                    }
                    break;
                }
                if (idx == MV_VIEWPORT) {
                    const s16 *vp = resolve(w1);

                    if (vp != NULL) {
                        int k;

                        for (k = 0; k < 3; k++) {
                            sVpScale[k] = vp[k] / 4.0f;
                            sVpTrans[k] = vp[4 + k] / 4.0f;
                        }
                    }
                }
                break;
            }
            case F3D_VTX:
                load_vertices(cur);
                break;
            case F3D_TRI1:
                strip_flush();
                triangle(((w1 >> 16) & 0xFF) / 10, ((w1 >> 8) & 0xFF) / 10, (w1 & 0xFF) / 10);
                break;
            case F3D_TRI4: {
                int k;

                strip_flush();
                for (k = 0; k < 4; k++) {
                    const int x = (w1 >> (8 * k)) & 15, y = (w1 >> (8 * k + 4)) & 15, z = (w0 >> (4 * k)) & 15;

                    if (x | y | z) {
                        triangle(x, y, z);
                    }
                }
                break;
            }
            case F3D_SETGEOMETRYMODE:
                sGeoMode |= w1;
                break;
            case F3D_CLEARGEOMETRYMODE:
                sGeoMode &= ~w1;
                break;
            case F3D_TEXTURE:
                sTexOn = (w0 & 0xFF) != 0;
                sTexTile = (w0 >> 8) & 7;
                sTexScaleS = (w1 >> 16) / 65536.0f;
                sTexScaleT = (w1 & 0xFFFF) / 65536.0f;
                break;
            case RDP_SETTIMG:
                sTimgRaw = w1;
                sTimg = resolve(w1);
                sTimgFmt = (w0 >> 21) & 7;
                sTimgSiz = (w0 >> 19) & 3;
                sTimgWidth = (w0 & 0xFFF) + 1;
                break;
            case RDP_SETTILE: {
                Tile *t = &sTiles[(w1 >> 24) & 7];

                t->fmt = (w0 >> 21) & 7;
                t->siz = (w0 >> 19) & 3;
                t->line = (w0 >> 9) & 0x1FF;
                t->tmem = w0 & 0x1FF;
                t->palette = (w1 >> 20) & 15;
                t->cmt = (w1 >> 18) & 3;
                t->maskt = (w1 >> 14) & 15;
                t->shiftt = (w1 >> 10) & 15;
                t->cms = (w1 >> 8) & 3;
                t->masks = (w1 >> 4) & 15;
                t->shifts = w1 & 15;
                break;
            }
            case RDP_SETTILESIZE: {
                Tile *t = &sTiles[(w1 >> 24) & 7];

                t->uls = (w0 >> 12) & 0xFFF;
                t->ult = w0 & 0xFFF;
                t->lrs = (w1 >> 12) & 0xFFF;
                t->lrt = w1 & 0xFFF;
                break;
            }
            case RDP_LOADBLOCK: {
                const u32 tmem = sTiles[(w1 >> 24) & 7].tmem & 511;

                sTmemSrc[tmem] = sTimg;
                sTmemStride[tmem] = 0;
                sTmemDxt[tmem] = 0x8000 | (w1 & 0xFFF);
                break;
            }
            case RDP_LOADTILE: {
                /* A rectangle of a wider image: its rows are the image's */
                const u32 tmem = sTiles[(w1 >> 24) & 7].tmem & 511;
                const u32 uls = ((w0 >> 12) & 0xFFF) >> 2, ult = (w0 & 0xFFF) >> 2;
                const u32 bits = sTimgSiz == 3 ? 32 : (4u << sTimgSiz);

                sTmemSrc[tmem] = sTimg != NULL ? (const u8 *) sTimg + (ult * sTimgWidth + uls) * bits / 8 : NULL;
                sTmemStride[tmem] = sTimgWidth;
                sTmemDxt[tmem] = 0;
                break;
            }
            case RDP_LOADTLUT: {
                /* Entries go to TMEM 256 + index, one per 64-bit word. Like a tile load, they
                   are read from the image at (uls, ult): GoldenEye keeps a texture's palette
                   in the same image, after its texels and their smaller levels */
                const u32 tmem = sTiles[(w1 >> 24) & 7].tmem & 511;

                if (tmem >= 256 && sTimg != NULL) {
                    const u32 uls = ((w0 >> 12) & 0xFFF) >> 2, ult = (w0 & 0xFFF) >> 2;
                    const u32 lrs = ((w1 >> 12) & 0xFFF) >> 2;
                    const u16 *src = (const u16 *) sTimg + ult * sTimgWidth + uls;
                    const u32 count = lrs >= uls ? lrs - uls + 1 : 0;
                    u32 i;

                    sTlut = src - (tmem - 256);
                    for (i = 0; i < count && tmem - 256 + i < 256; i++) {
                        sTlutSrc[tmem - 256 + i] = src + i;
                    }
                }
                break;
            }
            case F3D_SETOTHERMODE_L:
            case F3D_SETOTHERMODE_H: {
                const u32 shift = (w0 >> 8) & 0xFF, len = w0 & 0xFF;
                const u32 mask = (len >= 32 ? 0xFFFFFFFF : ((1u << len) - 1)) << shift;
                u32 *mode = (w0 >> 24) == F3D_SETOTHERMODE_L ? &sOtherL : &sOtherH;

                *mode = (*mode & ~mask) | (w1 & mask);
                break;
            }
            case RDP_TEXRECT: {
                /* Followed by RDPHALF_2 (s, t: s10.5) and RDPHALF_CONT (dsdx, dtdy: s5.10) */
                const float xh = ((w0 >> 12) & 0xFFF) / 4.0f, yh = (w0 & 0xFFF) / 4.0f;
                const float xl = ((w1 >> 12) & 0xFFF) / 4.0f, yl = (w1 & 0xFFF) / 4.0f;
                const Tile *tile = &sTiles[(w1 >> 24) & 7];
                const float s = (s16) (dl[1] >> 16) / 32.0f, t = (s16) (dl[1] & 0xFFFF) / 32.0f;
                float dsdx = (s16) (dl[3] >> 16) / 1024.0f;
                const float dtdy = (s16) (dl[3] & 0xFFFF) / 1024.0f;
                float x1 = xh;

                if (((sOtherH >> 20) & 3) == CYC_COPY) {
                    dsdx /= 4.0f; /* copy mode steps four texels a pixel; the edge is inclusive */
                    x1 += 1.0f;
                }
                dl += 4;
                if (yh - yl <= 1.0f && dsdx == 1.0f &&
                    strip_add(xl, x1, yl, s, s + (x1 - xl) * dsdx, tile, source_argb(0xFFFFFFFF))) {
                    break;
                }
                strip_flush();
                quad(xl, yl, x1, yh, tile, s, t, s + (x1 - xl) * dsdx, t + (yh - yl) * dtdy,
                     source_argb(0xFFFFFFFF));
                break;
            }
            case RDP_SETENVCOLOR:
                sEnv = w1;
                break;
            case RDP_SETCOMBINE:
                sCombW0 = w0;
                sCombW1 = w1;
                sCombKey = 0xFFFFFFFF;
                break;
            case RDP_SETPRIMCOLOR:
                sPrim = w1;
                break;
            case RDP_SETFILLCOLOR:
                sFillColor = w1;
                break;
            case RDP_SETCIMG:
                sCimg = w1;
                if ((w0 & 0xFFF) + 1 >= 160) {
                    sScale = 640.0f / (float) ((w0 & 0xFFF) + 1);
                }
                break;
            case RDP_SETZIMG:
                sZimg = w1;
                break;
            case RDP_FILLRECT: {
                /* Over the Z buffer: nothing to draw. A fill of the colour buffer over most of
                   the screen: the background colour. Otherwise a quad (fill mode: the fill
                   colour, inclusive edges; else the combiner's colour) */
                const float x1 = ((w0 >> 12) & 0xFFF) / 4.0f, y1 = (w0 & 0xFFF) / 4.0f;
                const float x0 = ((w1 >> 12) & 0xFFF) / 4.0f, y0 = (w1 & 0xFFF) / 4.0f;
                const int fill = ((sOtherH >> 20) & 3) == CYC_FILL;

                if (sCimg == sZimg) {
                    break;
                }
                strip_flush();
                if (fill && x1 - x0 >= 300.0f && y1 - y0 >= 200.0f) {
                    pvr_set_bg_color(((fill_argb(sFillColor) >> 16) & 0xFF) / 255.0f,
                                     ((fill_argb(sFillColor) >> 8) & 0xFF) / 255.0f,
                                     (fill_argb(sFillColor) & 0xFF) / 255.0f);
                } else {
                    quad(x0, y0, x1 + (fill ? 1.0f : 0.0f), y1 + (fill ? 1.0f : 0.0f), NULL, 0, 0, 0, 0,
                         fill ? fill_argb(sFillColor) : source_argb(0xFFFFFFFF));
                }
                break;
            }
            default:
                break;
        }
    }
}

/* A graphics task (osSpTaskStartGo): its list is task->t.data_ptr, drawn as one frame */
void dc_gfx_run_task(OSTask *task) {
    static u32 frame;
    const u32 *dl = resolve((u32) task->t.data_ptr);
    int l, i;

    if (!sInited) {
        /* The three polygon lists the renderer uses (no modifier volumes) */
        pvr_init_params_t params;

        memset(&params, 0, sizeof(params));
        params.opb_sizes[PVR_LIST_OP_POLY] = PVR_BINSIZE_16;
        params.opb_sizes[PVR_LIST_TR_POLY] = PVR_BINSIZE_16;
        params.opb_sizes[PVR_LIST_PT_POLY] = PVR_BINSIZE_16;
        params.vertex_buf_size = 1024 * 1024;
        pvr_init(&params);
        {
            /* The background plane's depth: KallistiOS puts it at 1/w = 0.0001, and anything
               farther fails the depth test against it. The N64's w runs far larger than a
               Dreamcast game's (1/w down to 1e-8 for its models): at 0, every 1/w in front of
               the eye is in front of the background (as on hardware, and on current Flycast) */
            extern void pvr_set_zclip(float zc);

            pvr_set_zclip(0.0f);
        }
        for (l = 0; l < L_COUNT; l++) {
            sBlocks[l] = memalign(32, sListCaps[l] * sizeof(Blk));
        }
        sInited = 1;
    }
    memset(sSegments, 0, sizeof(sSegments));
    mtx_ident(sProj);
    mtx_ident(sModel[0]);
    sModelTop = 0;
    sMvpDirty = 1;
    sGeoMode = 0;
    sVpScale[0] = 160.0f, sVpScale[1] = 120.0f, sVpScale[2] = 511.0f;
    sVpTrans[0] = 160.0f, sVpTrans[1] = 120.0f, sVpTrans[2] = 511.0f;
    sTris = sTrisDropped = sTrisCulled = sTrisClipped = 0;
    sTexOn = 0;
    sTexMisses = 0;
    memset(sTlutSrc, 0, sizeof(sTlutSrc));
    sCombKey = 0xFFFFFFFF;
    for (l = 0; l < L_COUNT; l++) {
        sBlockCount[l] = 0;
        sLastKeyValid[l] = 0;
    }
    dc_tex_new_frame();

    sStrip.rows = 0;
    walk(dl);
    strip_flush();

    pvr_wait_ready();
    pvr_scene_begin();
    for (l = 0; l < L_COUNT; l++) {
        pvr_list_begin(sListIds[l]);
        for (i = 0; i < sBlockCount[l]; i++) {
            pvr_prim(&sBlocks[l][i], 32);
        }
        pvr_list_finish();
    }
    pvr_scene_finish();

    frame++;
    if (frame == 30 || frame % 120 == 0) {
        dc_log("gfx frame %u: %u triangles (%d/%d/%d blocks op/pt/tr), %u clipped, %u dropped, %u culled, %u without "
               "their texture\n",
               (unsigned int) frame, (unsigned int) sTris, sBlockCount[L_OP], sBlockCount[L_PT], sBlockCount[L_TR],
               (unsigned int) sTrisClipped, (unsigned int) sTrisDropped, (unsigned int) sTrisCulled,
               (unsigned int) sTexMisses);
    }
}
