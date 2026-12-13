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
 * colour. Lighting and texture generation as F3D does them; the combiner is evaluated per
 * vertex into the PowerVR's colour and offset colour (texel * colour + offset), fog (G_FOG,
 * the blender's fog cycle) folded into both.
 *
 * The PowerVR takes its opaque, punch-through and translucent polygons as three lists, each
 * sent whole: triangles are buffered per list while the display list is walked (the RDP
 * render mode picks the list), and sent in that order at the end of the frame. 2D: texture
 * rectangles (G_TEXRECT) and fill rectangles become screen-space quads, as do raw RDP
 * triangles (the sky's). Triangles are clipped against the near plane and the RDP's scissor.
 */
#include "../ultra/dc_ultra.h"
#include <dc/pvr.h>
#include "dc_tex.h"
#include <dc/vblank.h>
#include <kos/genwait.h>
#include <kos/thread.h>
#include <kos/sem.h>
#include <math.h>
#include <malloc.h>
#include <arch/timer.h>
#include <kos/timer.h>
#include <dc/matrix.h>
/* The display list's time by part (ns, summed between two reports; DC_PERF_DETAIL) */
static uint64_t pfVtx, pfRdp, pfRdpN, pfRect, pfRectN;
#ifndef DC_PERF_DETAIL
#define DC_PERF_DETAIL 0 /* 1: the display list's time by part (the timers cost time too) */
#endif
#define PF_T() (DC_PERF_DETAIL ? timer_ns_gettime64() : 0)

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
#define F3D_RDPHALF_1 0xB4
#define RDP_TEXRECT 0xE4
#define RDP_TEXRECTFLIP 0xE5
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
#define RDP_SETSCISSOR 0xED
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
#define RM_ZMODE_MASK 0x0C00
#define RM_ZMODE_DEC 0x0C00
/* Decals (the decal Z mode) lie on the surface they mark: drawn this much nearer (1/w scaled)
   and passing at equal depth, or the two fight over each pixel (the floor arrows flickered) */
#define DECAL_BIAS 1.0005f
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
#define RDP_SETFOGCOLOR 0xF8
#define GEO_FOG 0x00010000
#define MW_FOG 0x08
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
    u32 clip_gen;     /* outcode: bit p set if outside clip plane p, for the clip state sClipGen */
    u32 clip;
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
static float sMvp[4][4] __attribute__((aligned(8))); /* mat_load's fmov.d */
static int sMvpDirty;
static Vert sVerts[32];
/* Each loaded vertex's finished PowerVR vertex (screen position, depth, texture coordinates,
   colours) and the polygon state it was made for (sPolyGen; 0: none): a vertex is a corner of
   several triangles of its mesh, each of which worked it out again */
static pvr_vertex_t sVertPv[16] __attribute__((aligned(32)));
static u32 sVertPvGen[16];
static u32 sPolyGen = 1; /* bumped by poly_setup */
static float sVpScale[3], sVpTrans[3];
static u32 sGeoMode, sPrim = 0xFFFFFFFF, sEnv = 0xFFFFFFFF, sFillColor, sCimg, sZimg;
/* Bumped at every write to what the colours depend on (geometry and other modes, combiner,
   primitive, environment and fog colours): combine_compile and vertex_colors_state compare
   that state only after one */
static u32 sStateGen = 1;
/* Fog: the RSP's factor and offset (G_MW_FOG) and the RDP's fog colour (RGBA) */
static float sFogMul, sFogOff;
/* The RDP's scissor, in N64 pixels: what is drawn outside it is clipped away */
static float sScX0, sScY0, sScX1 = 320.0f, sScY1 = 240.0f;
static u32 sClipGen = 1; /* bumped when the clip planes move (scissor, viewport) */
static u32 sFogColor;

/* Lights (F3D): directional ones, then the ambient as light number sNumLights */
typedef struct {
    float r, g, b;
    float x, y, z; /* direction, unit length */
} DcLight;
static DcLight sLights[8];
static int sNumLights = 1;
static float sLookX[3] = { 1, 0, 0 }, sLookY[3] = { 0, 1, 0 };
static int sCombUsesTex = 1, sCombSrc = SRC_SHADE;
static int sCombTexA = 1; /* the combiner's alpha reads a texel's alpha */
static u32 sCombW0, sCombW1; /* the last G_SETCOMBINE */
static int sCombShade = 1, sCombPrim, sCombEnv;
static u32 sCombKeyW0, sCombKeyW1, sCombKeyTwo = 0xFFFFFFFF; /* what the evaluation was made for */
static u32 sTris, sTrisDropped, sTrisCulled, sTrisClipped;
/* Set once a depth-tested triangle is drawn this frame: what is drawn without the depth test
   after it is an overlay (the first-person gun, the HUD), drawn over what the RDP had drawn so
   far, each piece over the ones before it. The PowerVR draws its opaque list, then the
   punch-through, then the translucent one (sorted by depth, with an equal-or-nearer test),
   whatever the order they were sent in: so each overlay polygon gets a depth nearer than the
   scene's and than the overlay drawn before it (overlay_z), written, and an equal-or-nearer
   test. Else the railings and glass drawn before the gun came out over it, and the gun's
   translucent wooden handguard under the black block it covers on the N64 */
static int sDepthSeen;
static float sOverlayZ;
#define OVERLAY_Z Z_2D
#define OVERLAY_STEP 0.125f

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
    u8 spec;       /* the offset colour is added */
    u8 noTexA;     /* the texture's alpha is ignored (taken as opaque) */
} HdrKey;
static HdrKey sLastKey[L_COUNT];
static int sLastKeyValid[L_COUNT];
static u32 sLastHdrId[L_COUNT]; /* triangle_fast's last header in the list (0: someone else's) */
/* The room being recorded (see room_call), NULL if none */
static struct RoomEntry *sRec;
static void rec_tile_read(u32 tile, int tlut);

static void emit(int list, const void *blk) {
    if (sBlockCount[list] < sListCaps[list]) {
        /* may_alias: blk is a vertex or header just written field by field (floats), which
           plain u32 reads could be moved ahead of */
        typedef u32 __attribute__((may_alias)) Word;
        Word *d = (Word *) &sBlocks[list][sBlockCount[list]++];
        const Word *s = (const Word *) blk;

        d[0] = s[0], d[1] = s[1], d[2] = s[2], d[3] = s[3];
        d[4] = s[4], d[5] = s[5], d[6] = s[6], d[7] = s[7];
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
        cxt.gen.specular = k->spec;
        if (k->noTexA) {
            cxt.txr.alpha = PVR_TXRALPHA_DISABLE;
        }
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
    sLastHdrId[list] = 0; /* someone else's: triangle_fast and room_replay set theirs after */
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
    u32 in[8];
    int k, n = two ? 8 : 4;

    if (sCombW0 == sCombKeyW0 && sCombW1 == sCombKeyW1 && (u32) two == sCombKeyTwo) {
        return;
    }
    sCombKeyW0 = sCombW0, sCombKeyW1 = sCombW1, sCombKeyTwo = (u32) two;
    in[0] = (sCombW0 >> 20) & 15, in[1] = (sCombW1 >> 28) & 15, in[2] = (sCombW0 >> 15) & 31; /* cycle 1 */
    in[3] = (sCombW1 >> 15) & 7;
    in[4] = (sCombW0 >> 5) & 15, in[5] = (sCombW1 >> 24) & 15, in[6] = sCombW0 & 31; /* cycle 2 */
    in[7] = (sCombW1 >> 6) & 7;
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
    {
        /* Alpha's inputs, a b c d: TEXEL0 and TEXEL1 are 1 and 2 in every position. The
           second cycle reads the texels through COMBINED (0 in a, b, d) too */
        const u32 al[8] = { (sCombW0 >> 12) & 7, (sCombW1 >> 12) & 7, (sCombW0 >> 9) & 7, (sCombW1 >> 9) & 7,
                            (sCombW1 >> 21) & 7, (sCombW1 >> 3) & 7, (sCombW1 >> 18) & 7, sCombW1 & 7 };
        int tex1 = 0, tex2 = 0;

        for (k = 0; k < 4; k++) {
            tex1 |= al[k] == 1 || al[k] == 2;
            tex2 |= al[4 + k] == 1 || al[4 + k] == 2 || (k != 2 && al[4 + k] == 0 && tex1);
        }
        sCombTexA = two ? tex2 : tex1;
    }
}

/* The combiner's colour for a vertex, evaluated: each cycle is (a - b) * c + d per channel
   (RGB and alpha have their own inputs), two cycles in two-cycle mode, the second taking the
   first's result as COMBINED. Texels count as 1 (white): the PowerVR multiplies by the
   texture afterwards, which is exact for the usual texel-times-something formulas.
   GoldenEye fades with the environment colour (black, the opacity in its alpha): only the
   real formula keeps that from blackening what it fades. */
static void unpack(u32 rgba, float c[4]) {
    const float k = 1.0f / 255.0f;

    c[0] = (float) (rgba >> 24) * k, c[1] = (float) ((rgba >> 16) & 0xFF) * k;
    c[2] = (float) ((rgba >> 8) & 0xFF) * k, c[3] = (float) (rgba & 0xFF) * k;
}

/* The combiner compiled for the state it was compiled in (sCombState): each cycle's a, b, c,
   d for RGB and alpha as slots of a channel's inputs (CS_*), the constant colours unpacked.
   An RGB input's code depends on its position (c has more), as does alpha's; texels count as
   `texel` in RGB and as 1 in alpha */
enum { CS_COMB, CS_TEXEL, CS_PRIM, CS_SHADE, CS_ENV, CS_ONE, CS_ZERO, CS_COMB_A, CS_PRIM_A, CS_SHADE_A,
       CS_ENV_A, CS_HALF, CS_COUNT };
static u32 sCombState[6];
static u8 sCombRgb[2][4], sCombAlpha[2][4];
static int sCombTwo, sCombWhite, sCombCompiled;
static int sCombShadeA; /* an input used is the shade's alpha */
static int sCombShadeARgb; /* ... by the colour (not only the alpha) */
static int sCombReadsPrim, sCombReadsEnv; /* an input used is the primitive's, environment's colour */
static float sCombPrimF[4], sCombEnvF[4];

static u8 rgb_slot(int pos, u32 code) {
    switch (code) {
        case 0: return CS_COMB;
        case 1: case 2: return CS_TEXEL; /* TEXEL0, TEXEL1 */
        case 3: return CS_PRIM;
        case 4: return CS_SHADE;
        case 5: return CS_ENV;
        case 6: return CS_ONE; /* ONE (a, d); KEY_SCALE (c) */
        default: break;
    }
    if (pos == 2) {
        switch (code) {
            case 7: return CS_COMB_A;
            case 8: case 9: return CS_TEXEL;
            case 10: return CS_PRIM_A;
            case 11: return CS_SHADE_A;
            case 12: return CS_ENV_A;
            case 13: case 14: return CS_HALF; /* LOD fractions */
            default: return CS_ZERO;
        }
    }
    return CS_ZERO;
}

static u8 alpha_slot(int pos, u32 code) {
    switch (code) {
        case 0: return pos == 2 ? CS_HALF : CS_COMB_A; /* c: LOD_FRACTION */
        case 1: case 2: return CS_ONE;
        case 3: return CS_PRIM_A;
        case 4: return CS_SHADE_A;
        case 5: return CS_ENV_A;
        case 6: return pos == 2 ? CS_HALF : CS_ONE; /* c: PRIM_LOD_FRAC; else ONE */
        default: return CS_ZERO;
    }
}

static void combine_compile2(void);
static void combine_compile(void) {
    static u32 gen;

    if (gen != sStateGen) {
        gen = sStateGen;
        combine_compile2();
    }
}
static void combine_compile2(void) {
    const u32 st[6] = { sCombW0, sCombW1, sOtherH & (3u << 20), sPrim, sEnv, sGeoMode & (GEO_SHADE | GEO_LIGHTING) };
    const u32 w0 = sCombW0, w1 = sCombW1;
    const u32 rgb[2][4] = {
        { (w0 >> 20) & 15, (w1 >> 28) & 15, (w0 >> 15) & 31, (w1 >> 15) & 7 },
        { (w0 >> 5) & 15, (w1 >> 24) & 15, w0 & 31, (w1 >> 6) & 7 },
    };
    const u32 alpha[2][4] = {
        { (w0 >> 12) & 7, (w1 >> 12) & 7, (w0 >> 9) & 7, (w1 >> 9) & 7 },
        { (w1 >> 21) & 7, (w1 >> 3) & 7, (w1 >> 18) & 7, w1 & 7 },
    };
    int cyc, pos;

    if (sCombCompiled && memcmp(st, sCombState, sizeof(st)) == 0) {
        return;
    }
    memcpy(sCombState, st, sizeof(st));
    sCombCompiled = 1;
    combiner_eval();
    for (cyc = 0; cyc < 2; cyc++) {
        for (pos = 0; pos < 4; pos++) {
            sCombRgb[cyc][pos] = rgb_slot(pos, rgb[cyc][pos]);
            sCombAlpha[cyc][pos] = alpha_slot(pos, alpha[cyc][pos]);
        }
    }
    sCombTwo = ((sOtherH >> 20) & 3) == 1;
    /* without shading the RDP's shade is white */
    sCombWhite = !(sGeoMode & GEO_SHADE) && !(sGeoMode & GEO_LIGHTING);
    sCombShadeA = sCombShadeARgb = sCombReadsPrim = sCombReadsEnv = 0;
    for (cyc = 0; cyc < (sCombTwo ? 2 : 1); cyc++) {
        int alphaShadeA = 0;

        for (pos = 0; pos < 4; pos++) {
            const u8 r = sCombRgb[cyc][pos], al = sCombAlpha[cyc][pos];

            sCombReadsPrim |= r == CS_PRIM || r == CS_PRIM_A || al == CS_PRIM_A;
            sCombReadsEnv |= r == CS_ENV || r == CS_ENV_A || al == CS_ENV_A;
            sCombShadeA |= sCombRgb[cyc][pos] == CS_SHADE_A || sCombAlpha[cyc][pos] == CS_SHADE_A;
            alphaShadeA |= sCombAlpha[cyc][pos] == CS_SHADE_A;
        }
        for (pos = 0; pos < 4; pos++) {
            /* the second cycle's COMB_ALPHA: the first's alpha */
            sCombShadeARgb |= sCombRgb[cyc][pos] == CS_SHADE_A || (cyc == 1 && sCombRgb[1][pos] == CS_COMB_A &&
                                                                  sCombShadeA);
        }
        (void) alphaShadeA;
    }
    sCombShadeA &= !sCombWhite;
    sCombShadeARgb &= !sCombWhite;
    unpack(sPrim, sCombPrimF);
    unpack(sEnv, sCombEnvF);
}

/* The combiner's output for a vertex with every texel input at `texel` (1 or 0): as ARGB */
static u32 combine(u32 shade_argb, float texel) {
    float shade[4], comb[4] = { 0, 0, 0, 0 }, in[CS_COUNT], out[4];
    int cyc, ch;

    combine_compile();
    if (sCombWhite) {
        shade_argb = 0xFFFFFFFF;
    }
    unpack((shade_argb << 8) | (shade_argb >> 24), shade);
    in[CS_TEXEL] = texel;
    in[CS_ONE] = 1.0f;
    in[CS_ZERO] = 0.0f;
    in[CS_HALF] = 0.5f;
    in[CS_PRIM_A] = sCombPrimF[3];
    in[CS_SHADE_A] = shade[3];
    in[CS_ENV_A] = sCombEnvF[3];
    for (cyc = 0; cyc < (sCombTwo ? 2 : 1); cyc++) {
        const u8 *r = sCombRgb[cyc], *al = sCombAlpha[cyc];

        in[CS_COMB_A] = comb[3];
        for (ch = 0; ch < 3; ch++) {
            in[CS_COMB] = comb[ch];
            in[CS_PRIM] = sCombPrimF[ch];
            in[CS_SHADE] = shade[ch];
            in[CS_ENV] = sCombEnvF[ch];
            out[ch] = (in[r[0]] - in[r[1]]) * in[r[2]] + in[r[3]];
        }
        out[3] = (in[al[0]] - in[al[1]]) * in[al[2]] + in[al[3]];
        for (ch = 0; ch < 4; ch++) {
            comb[ch] = out[ch] < 0.0f ? 0.0f : out[ch] > 1.0f ? 1.0f : out[ch];
        }
    }
    return ((u32) (comb[3] * 255.0f + 0.5f) << 24) | ((u32) (comb[0] * 255.0f + 0.5f) << 16) |
           ((u32) (comb[1] * 255.0f + 0.5f) << 8) | (u32) (comb[2] * 255.0f + 0.5f);
}

static u32 source_argb(u32 shade_argb) {
    return combine(shade_argb, 1.0f);
}

/* A vertex's colour for the PowerVR, which draws texel * base + offset (the offset only on
   textured polygons): the combiner is linear in the texel for GoldenEye's formulas, so its
   output with the texels at 0 is the offset and the difference to that with them at 1 is the
   base (alpha: with them at 1, modulated by the texel's alpha). A sky's lerp from the
   environment colour to the shade colour by the texel keeps its environment colour this way.
   Then fog, the blender's first cycle mixing in the fog colour by the shade alpha (where the
   RSP put the fog factor, G_FOG): both scaled by 1 - f, the fog colour * f added to the offset.
   Untextured, the offset goes into the colour. */
/* vertex_colors' results by shade colour and the state they were computed in (the combiner,
   its constant colours, the fog colour, shading on or off: sColorState, as a hash): a level's
   vertex colours (its lighting) are the same each frame, and the combiner's evaluation is the
   costly part of a triangle. Entries of other states stay for when the game comes back to
   them (materials alternate) */
#define COLOR_MEMO 4096
static struct {
    u32 shade, state, base, offset;
} sColorMemo[COLOR_MEMO];
static u32 sColorState[7], sColorStateHash;

static void vertex_colors2(u32 shade_argb, int textured, int fog, u32 *base, u32 *offset);
static void vertex_colors_fog(u32 one, u32 zero, int textured, float f, u32 *base, u32 *offset);

/* Called before a polygon's vertex_colors: the state's hash, again if the state changed */
static void vertex_colors_state2(void);
static void vertex_colors_state(void) {
    static u32 gen;

    combine_compile(); /* sCombShadeA, for vertex_colors */
    if (gen != sStateGen) {
        gen = sStateGen;
        vertex_colors_state2();
    }
}
static void vertex_colors_state2(void) {
    const u32 st[7] = { sCombW0, sCombW1, sOtherH & (3u << 20), sPrim, sEnv, sFogColor,
                        sGeoMode & (GEO_SHADE | GEO_LIGHTING) };

    if (memcmp(st, sColorState, sizeof(st)) != 0) {
        u32 h = 2166136261u;
        int i;

        memcpy(sColorState, st, sizeof(st));
        for (i = 0; i < 7; i++) {
            h = (h ^ st[i]) * 16777619u;
        }
        sColorStateHash = (h ^ (h >> 13)) | 1; /* never 0: an empty entry's */
    }
}

static void vertex_colors(u32 shade_argb, int textured, int fog, u32 *base, u32 *offset) {
    const u32 state = sColorStateHash ^ ((u32) (textured != 0) << 1) ^ ((u32) (fog != 0) << 2);
    /* Fogged, the shade alpha is the fog's factor, different at nearly every vertex: unless
       the combiner reads it, the entry is the combiner's output for the shade's RGB (base:
       texels at 1, offset: at 0), and the fog is mixed in after */
    const int split = fog && !sCombShadeA;
    const u32 shade = split ? shade_argb & 0x00FFFFFF : shade_argb;
    u32 h = shade * 2654435761u ^ state * 40503u;

    h = (h ^ (h >> 16)) & (COLOR_MEMO - 1);
    if (sColorMemo[h].state == state && sColorMemo[h].shade == shade) {
        if (split) {
            vertex_colors_fog(sColorMemo[h].base, sColorMemo[h].offset, textured, (shade_argb >> 24) / 255.0f,
                              base, offset);
            return;
        }
        *base = sColorMemo[h].base;
        *offset = sColorMemo[h].offset;
        return;
    }
    if (split) {
        const u32 one = combine(shade, 1.0f), zero = textured ? combine(shade, 0.0f) : 0;

        sColorMemo[h].shade = shade;
        sColorMemo[h].state = state;
        sColorMemo[h].base = one;
        sColorMemo[h].offset = zero;
        vertex_colors_fog(one, zero, textured, (shade_argb >> 24) / 255.0f, base, offset);
        return;
    }
    vertex_colors2(shade_argb, textured, fog, base, offset);
    sColorMemo[h].shade = shade_argb;
    sColorMemo[h].state = state;
    sColorMemo[h].base = *base;
    sColorMemo[h].offset = *offset;
}

static void vertex_colors2(u32 shade_argb, int textured, int fog, u32 *base, u32 *offset) {
    const u32 one = combine(shade_argb, 1.0f);
    const u32 zero = textured ? combine(shade_argb, 0.0f) : 0;

    vertex_colors_fog(one, zero, textured, fog ? (shade_argb >> 24) / 255.0f : 0.0f, base, offset);
}

/* The combiner's outputs with the texels at 1 and 0 as the PowerVR's colours, the fog's colour
   mixed in by f */
static void vertex_colors_fog(u32 one, u32 zero, int textured, float f, u32 *base, u32 *offset) {
    u32 b = one & 0xFF000000, o = 0;
    int sh;

    for (sh = 0; sh < 24; sh += 8) {
        const float c1 = (float) ((one >> sh) & 0xFF), c0 = (float) ((zero >> sh) & 0xFF);
        const float fc = (float) ((sFogColor >> (sh + 8)) & 0xFF) * f;
        float bc = textured ? c1 - c0 : c1, oc = textured ? c0 : 0.0f;

        if (bc < 0.0f) {
            bc = 0.0f; /* darker where the texel is brighter: not expressible */
        }
        bc *= 1.0f - f;
        oc = oc * (1.0f - f) + fc;
        if (!textured) {
            bc += oc, oc = 0.0f;
        }
        b |= (u32) (bc > 255.0f ? 255 : (int) (bc + 0.5f)) << sh;
        o |= (u32) (oc > 255.0f ? 255 : (int) (oc + 0.5f)) << sh;
    }
    *base = b;
    *offset = o;
}

/* A list address as a pointer, or NULL if it does not point into RAM. Besides pointers and
   segmented addresses, the game passes physical ones (its K0_TO_PHYS: 0x0C...), the same
   form as segment 12's: physical when the game set no segment 12 */
static u32 sRecSegs; /* the segments resolved while recording a room (see room_call) */
static const void *resolve(u32 addr) {
    if ((addr & 0xFF000000) == 0x8C000000 || (addr & 0xFF000000) == 0xAC000000) {
        return (const void *) (addr | 0x80000000);
    }
    if ((addr & 0xFF000000) == 0x0C000000 && sSegments[12] == 0) {
        sRecSegs |= 1u << 12;
        return (const void *) (addr | 0x80000000);
    }
    if (addr < 0x10000000) {
        const u32 p = sSegments[(addr >> 24) & 0x0F] + (addr & 0x00FFFFFF);

        sRecSegs |= 1u << ((addr >> 24) & 0x0F);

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

static void load_vertices2(const u32 *w0w1);
static void load_vertices(const u32 *w0w1) {
    const uint64_t t = PF_T();

    load_vertices2(w0w1);
    pfVtx += PF_T() - t;
}
static void load_vertices2(const u32 *w0w1) {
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
    /* The SH4's matrix unit: sMvp in XMTRX (loaded at every call: nothing else may keep it), each
       vertex by ftrv, the same row-vector product as written out */
    mat_load((const matrix_t *) sMvp);
    for (i = 0; i < n && v0 + i < 16; i++) {
        const Vtx_t *v = &src[i];
        Vert *o = &sVerts[v0 + i];
        float x = v->ob[0], y = v->ob[1], z = v->ob[2], w = 1.0f;

        mat_trans_nodiv(x, y, z, w);
        o->x = x, o->y = y, o->z = z, o->w = w;
        o->clip_gen = 0; /* its outcode: when a triangle first needs it */
        sVertPvGen[v0 + i] = 0;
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
        if (sGeoMode & GEO_FOG) {
            /* The RSP's fog factor, in the shade alpha: z/w * multiplier + offset, 0-255 */
            float a = o->w > 0.0f ? o->z / o->w * sFogMul + sFogOff : 0.0f;

            a = a < 0.0f ? 0.0f : a > 255.0f ? 255.0f : a;
            o->argb = (o->argb & 0x00FFFFFF) | ((u32) a << 24);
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

/* What a tile's texels are, as a texture cache key */
static void tile_key(const Tile *tile, DcTexKey *out) {
    DcTexKey key;

    {
        memset(&key, 0, sizeof(key));
        key.src = sTmemSrc[tile->tmem & 511];
        key.block = sTmemDxt[tile->tmem & 511] >> 15;
        key.dxt = sTmemDxt[tile->tmem & 511] & 0xFFF;
        key.fmt = tile->fmt;
        key.siz = tile->siz;
        if (sRec != NULL) {
            const u32 tlut_mode = (sOtherH >> 14) & 3;

            rec_tile_read((u32) (tile - sTiles), (tile->fmt == 2 || (tlut_mode >= 2 && tile->siz <= 1)) && sTlut != NULL
                                                     ? (int) (tile->siz == 0 ? (tile->palette * 16) & 255 : 0)
                                                     : -1);
        }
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
        *out = key;
    }
}

/* Two-cycle combiners whose first cycle is TEXEL0 * TEXEL1 (G_CC_INTERFERENCE: the explosions'
   smoke times their fire colours): the PowerVR takes one texture, so it is their product */
static int combiner_texel_product(void) {
    const u32 a = (sCombW0 >> 20) & 15, b = (sCombW1 >> 28) & 15, c = (sCombW0 >> 15) & 31, d = (sCombW1 >> 15) & 7;

    return ((sOtherH >> 20) & 3) == 1 && b >= 8 && d == 7 && ((a == 1 && c == 2) || (a == 2 && c == 1));
}

/* The texture of a tile into the header key; FALSE if it cannot be had (then untextured) */
/* Bumped by every display list command that can change what a tile's texture is (all but
   the vertex, triangle and matrix commands and the like): tile_texture's last answer stands
   while it, the tile and the texture cache's own generation stay the same */
static u32 sTexState = 1;
static DcTexKey sTexKey; /* the key of tile_texture's last texture */
static int sTexNoMip;    /* a 2D rectangle's texture: not mipmapped (drawn at its size or larger) */

static int tile_texture2(const Tile *tile, DcTex *tex, HdrKey *hk);

static int tile_texture(const Tile *tile, DcTex *tex, HdrKey *hk) {
    static const Tile *lastTile;
    static u32 lastState, lastGen;
    static int lastOk, lastNoMip;
    static DcTex lastTex;
    static HdrKey lastHk;
    static DcTexKey lastKey;
    const u32 gen = dc_tex_generation();

    if (tile == lastTile && lastState == sTexState && lastGen == gen && lastNoMip == sTexNoMip) {
        if (lastOk) {
            *tex = lastTex;
            sTexKey = lastKey;
            hk->vram = lastHk.vram, hk->fmt = lastHk.fmt, hk->w = lastHk.w, hk->h = lastHk.h;
            hk->flip = lastHk.flip, hk->clamp = lastHk.clamp;
        } else {
            sTexMisses++;
        }
        return lastOk;
    }
    lastOk = tile_texture2(tile, tex, hk);
    lastTile = tile, lastState = sTexState, lastGen = dc_tex_generation(), lastNoMip = sTexNoMip;
    if (lastOk) {
        lastTex = *tex;
        lastHk = *hk;
        lastKey = sTexKey;
    }
    return lastOk;
}

static int tile_texture2(const Tile *tile, DcTex *tex, HdrKey *hk) {
    DcTexKey key;

    tile_key(tile, &key);
    if (tile == &sTiles[sTexTile & 7] && combiner_texel_product()) {
        /* TEXEL1 is the next tile, read where TEXEL0 is: its coordinates are the vertex's
           through its own shift and origin, so TEXEL0's texel x maps to (x + uls0) * f1 / f0
           - uls1 (f: the shift's factor) */
        const Tile *t1 = &sTiles[(sTexTile + 1) & 7];
        DcTexKey k1;

        tile_key(t1, &k1);
        if (k1.src != NULL) {
            const int s0 = tile->shifts > 10 ? tile->shifts - 16 : tile->shifts;
            const int t0 = tile->shiftt > 10 ? tile->shiftt - 16 : tile->shiftt;
            const int s1 = t1->shifts > 10 ? t1->shifts - 16 : t1->shifts;
            const int tt1 = t1->shiftt > 10 ? t1->shiftt - 16 : t1->shiftt;

            key.src2 = k1.src;
            key.tlut2 = k1.tlut;
            key.w2 = k1.w, key.h2 = k1.h, key.stride2 = k1.stride, key.dxt2 = k1.dxt;
            key.fmt2 = k1.fmt, key.siz2 = k1.siz, key.pad2 = k1.pad, key.block2 = k1.block;
            key.shift2_s = (s8) (s1 - s0);
            key.shift2_t = (s8) (tt1 - t0);
            key.off2_s = (s16) (((tile->uls >> 2) >> (key.shift2_s > 0 ? key.shift2_s : 0)) - (t1->uls >> 2));
            key.off2_t = (s16) (((tile->ult >> 2) >> (key.shift2_t > 0 ? key.shift2_t : 0)) - (t1->ult >> 2));
            key.clamp2 = ((t1->cms & 2) ? 1 : 0) | ((t1->cmt & 2) ? 2 : 0);
        }
    }
    key.edge = (tile->cms & 2 ? 1 : 0) | (tile->cmt & 2 ? 2 : 0) | (sTexNoMip ? 4 : 0) | (tile->cms & 1 ? 8 : 0) |
               (tile->cmt & 1 ? 16 : 0);
    {
        if (dc_tex_get(&key, tex)) {
            sTexKey = key;
            hk->vram = tex->vram;
            hk->fmt = tex->fmt;
            hk->w = tex->vw;
            hk->h = tex->vh;
            hk->flip = ((tile->cms & 1) ? PVR_UVFLIP_U : 0) | ((tile->cmt & 1) ? PVR_UVFLIP_V : 0);
            hk->clamp = ((tile->cms & 2) ? PVR_UVCLAMP_U : 0) | ((tile->cmt & 2) ? PVR_UVCLAMP_V : 0);
            return 1;
        }
        sTexMisses++;
    }
    return 0;
}

/* The planes a triangle is clipped against: the near plane (z >= -w), as the RSP clips, then
   the RDP's scissor rectangle, its edges as planes in clip space (screen x = x/w * scale +
   translation, so x >= left is x * scale + (translation - left) * w >= 0, w > 0 past the near
   plane). Besides cutting what the scissor leaves out (GoldenEye's letterboxed views), it keeps
   the PowerVR from the enormous screen coordinates of vertices close to the eye, which it does
   not take (the polygon is lost or drawn wrongly). Each function: the vertex's distance to the
   plane, >= 0 inside.
   While the scissor is the whole screen, the screen's edges only drop what is wholly outside
   one: the PowerVR draws the part on screen of a polygon past them, and clipping (a tenth of
   the triangles at Dam, the most costly part of them) is done instead against a guard band,
   the screen widened by its size on each side (planes 5 to 8), far enough for few triangles
   to cross it and near enough for the coordinates to stay small.
   GoldenEye's view is not the whole screen (its scissor leaves bars at the top and bottom): the
   same goes for the main view's scissor, what is drawn past it hidden at the frame's end under
   masks of the background colour (mask_outside), in front of the scene and behind the 2D
   overlays. The main view: the previous frame's largest scissor, if what was drawn under the
   others (the portals' scissors, inside it) did not reach out of it. Else (split screen, a
   menu drawing past it) the scissor is clipped against. */
#define CLIP_PLANES 9
#define CLIP_MAX (3 + CLIP_PLANES)
#define CLIP_SCREEN 0x01Fu /* near, and the scissor's edges */
#define CLIP_GUARD 0x1E1u  /* near, and the guard band's edges */
#define Z_MASK 900.0f      /* the masks' depth: in front of the scene, behind Z_2D */
typedef struct {
    float x0, y0, x1, y1;
} ScRect;
static float sGbX0, sGbY0, sGbX1, sGbY1;
static u32 sClipMask = CLIP_SCREEN, sGbGen;
static ScRect sMain;           /* the main view's scissor */
static int sMainValid, sGuardUsed;
static ScRect sTrackUnion, sTrackBig; /* this frame's scissors drawn under: their union, the largest */
static int sTrackAny;
static u32 sTrackGen;
static u32 sBgArgb = 0xFF000000;
#define MAX_CLEARS 8
static struct {
    ScRect r;
    u32 argb;
} sClears[MAX_CLEARS]; /* this frame's fills before the scene, inside their scissor */
static int sClearN, sNoTrack;

/* The guard band and the planes clipped against, for the clip state */
static void clip_state(void) {
    const float w = 640.0f / sScale, h = 480.0f / sScale;

    sGbGen = sClipGen;
    sGbX0 = -w, sGbY0 = -h, sGbX1 = 2.0f * w, sGbY1 = 2.0f * h;
    sClipMask = sMainValid && sScX0 >= sMain.x0 && sScY0 >= sMain.y0 && sScX1 <= sMain.x1 && sScY1 <= sMain.y1
                    ? CLIP_GUARD
                    : CLIP_SCREEN;
}

/* Something is drawn under the scissor: the frame's union and largest */
static void track_scissor2(void) {
    const ScRect r = { sScX0, sScY0, sScX1, sScY1 };

    sTrackGen = sClipGen;
    if (!sTrackAny) {
        sTrackUnion = sTrackBig = r;
        sTrackAny = 1;
        return;
    }
    sTrackUnion.x0 = r.x0 < sTrackUnion.x0 ? r.x0 : sTrackUnion.x0;
    sTrackUnion.y0 = r.y0 < sTrackUnion.y0 ? r.y0 : sTrackUnion.y0;
    sTrackUnion.x1 = r.x1 > sTrackUnion.x1 ? r.x1 : sTrackUnion.x1;
    sTrackUnion.y1 = r.y1 > sTrackUnion.y1 ? r.y1 : sTrackUnion.y1;
    if ((r.x1 - r.x0) * (r.y1 - r.y0) > (sTrackBig.x1 - sTrackBig.x0) * (sTrackBig.y1 - sTrackBig.y0)) {
        sTrackBig = r;
    }
}
#define track_scissor()                                                                                   \
    do {                                                                                                  \
        if (sTrackGen != sClipGen) {                                                                      \
            track_scissor2();                                                                             \
        }                                                                                                 \
    } while (0)

static int rect_within(const ScRect *in, const ScRect *out) {
    return in->x0 >= out->x0 && in->y0 >= out->y0 && in->x1 <= out->x1 && in->y1 <= out->y1;
}

static void emit(int list, const void *blk);
static void emit_header(int list, const HdrKey *k);

/* The frame's end: the masks over what is outside the main view, if the guard band was used
   for it and nothing else was drawn out of it; then the next frame's main view */
static void mask_rect(ScRect r, const ScRect *clip, float z, u32 argb) {
    int k;

    r.x0 = r.x0 > clip->x0 ? r.x0 : clip->x0, r.y0 = r.y0 > clip->y0 ? r.y0 : clip->y0;
    r.x1 = r.x1 < clip->x1 ? r.x1 : clip->x1, r.y1 = r.y1 < clip->y1 ? r.y1 : clip->y1;
    if (r.x1 <= r.x0 || r.y1 <= r.y0) {
        return;
    }
    for (k = 0; k < 4; k++) {
        pvr_vertex_t pv;

        pv.flags = k == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        pv.x = ((k & 1) ? r.x1 : r.x0) * sScale;
        pv.y = ((k & 2) ? r.y1 : r.y0) * sScale;
        pv.z = z;
        pv.u = pv.v = 0.0f;
        pv.argb = argb | 0xFF000000;
        pv.oargb = 0;
        emit(L_OP, &pv);
    }
}

/* The frame's end: the masks over what is outside the main view, if the guard band was used
   for it and nothing else was drawn out of it: the background colour, then the clears (fills
   before the scene: GoldenEye's black bars) as they were drawn there; then the next frame's
   main view */
static void guard_frame_end(void) {
    if (sGuardUsed && sMainValid && sTrackAny && rect_within(&sTrackUnion, &sMain)) {
        const float w = 640.0f / sScale, h = 480.0f / sScale;
        const ScRect m = sMain;
        const ScRect r[4] = { { 0, 0, w, m.y0 }, { 0, m.y1, w, h }, { 0, m.y0, m.x0, m.y1 }, { m.x1, m.y0, w, m.y1 } };
        HdrKey hk;
        int i, c;

        memset(&hk, 0, sizeof(hk));
        hk.depthcmp = PVR_DEPTHCMP_GEQUAL;
        hk.zwrite = 1;
        emit_header(L_OP, &hk);
        for (i = 0; i < 4; i++) {
            mask_rect(r[i], &r[i], Z_MASK, sBgArgb);
            for (c = 0; c < sClearN; c++) {
                mask_rect(sClears[c].r, &r[i], Z_MASK + 1.0f + c, sClears[c].argb);
            }
        }
    }
    sMainValid = sTrackAny && rect_within(&sTrackUnion, &sTrackBig);
    sMain = sTrackBig;
    sTrackAny = 0;
    sGuardUsed = 0;
    sClearN = 0;
}

static inline float plane_dist4(float x, float y, float z, float w, int plane) {
    switch (plane) {
        case 0:
            return z + w;
        case 1:
            return x * sVpScale[0] + (sVpTrans[0] - sScX0) * w;
        case 2:
            return (sScX1 - sVpTrans[0]) * w - x * sVpScale[0];
        case 3:
            return (sVpTrans[1] - sScY0) * w - y * sVpScale[1];
        case 4:
            return y * sVpScale[1] + (sScY1 - sVpTrans[1]) * w;
        case 5:
            return x * sVpScale[0] + (sVpTrans[0] - sGbX0) * w;
        case 6:
            return (sGbX1 - sVpTrans[0]) * w - x * sVpScale[0];
        case 7:
            return (sVpTrans[1] - sGbY0) * w - y * sVpScale[1];
        default:
            return y * sVpScale[1] + (sGbY1 - sVpTrans[1]) * w;
    }
}

static float plane_dist(const Vert *v, int plane) {
    return plane_dist4(v->x, v->y, v->z, v->w, plane);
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

/* The depth of the next overlay polygon (see sDepthSeen); its header compared and written */
static float overlay_z(HdrKey *hk, int list) {
    hk->depthcmp = PVR_DEPTHCMP_GEQUAL;
    hk->zwrite = list != L_TR;
    sOverlayZ += OVERLAY_STEP;
    return sOverlayZ;
}

/* Triangles without the depth test after depth-tested ones are held back here until it is
   known what follows them. Depth-tested triangles after them: they were part of the scene
   (Dam's mountains, drawn without depth through the fence's portal, its scissor their
   outline, then the fence over them), sent as they are, untested and at their own depth, in
   the order drawn. Else (the gun, the HUD, the frame's end): overlays (overlay_z) */
#define PEND_POLYS 1024
#define PEND_VERTS 4096
static struct {
    HdrKey hk;
    u8 list, n;
    u16 first;
} sPend[PEND_POLYS];
static pvr_vertex_t sPendV[PEND_VERTS];
static int sPendN, sPendVN;

static void emit(int list, const void *blk);
static void emit_header(int list, const HdrKey *k);

static void overlay_flush(int as_overlay) {
    int i, k;

    for (i = 0; i < sPendN; i++) {
        HdrKey hk = sPend[i].hk;
        const int list = sPend[i].list;
        pvr_vertex_t *pv = &sPendV[sPend[i].first];

        if (as_overlay) {
            const float z = overlay_z(&hk, list);

            for (k = 0; k < sPend[i].n; k++) {
                pv[k].z = z;
            }
        }
        emit_header(list, &hk);
        for (k = 0; k < sPend[i].n; k++) {
            emit(list, &pv[k]);
        }
    }
    sPendN = sPendVN = 0;
}

/* What draw_poly works out from the state alone (list, header, texture, its coordinates'
   factors), kept while no state command, texture command or texture cache change came in
   between: consecutive triangles of a mesh share it */
static struct {
    u32 stateGen, texState, texGen; /* 0: none */
    int list, decal, fog, texMiss;
    int blendSrc, blendDst;
    float alphaScale;
    HdrKey hk; /* before the overlay depth and the offset colour */
    const Tile *tile;
    float fs, ft, os, ot, iw2, ih2;
    DcTexKey texKey; /* the texture's, for a room's recording */
    int texDynamic;
} sPoly;

static void poly_setup(void) {
    DcTex tex;

    sPoly.stateGen = sStateGen, sPoly.texState = sTexState, sPoly.texGen = dc_tex_generation();
    sPolyGen++;
    sPoly.decal = (sOtherL & RM_ZMODE_MASK) == RM_ZMODE_DEC;
    /* Fog: the first cycle's blender is fog colour * shade alpha + the pixel * (1 - it) */
    sPoly.fog = ((sOtherL >> 30) & 3) == 3 && ((sOtherL >> 26) & 3) == 2;
    sPoly.list = pick_list();
    sPoly.blendSrc = sBlendSrc, sPoly.blendDst = sBlendDst, sPoly.alphaScale = sAlphaScale;
    memset(&sPoly.hk, 0, sizeof(sPoly.hk));
    sPoly.hk.depthcmp = (sGeoMode & GEO_ZBUFFER) && (sOtherL & RM_Z_CMP)
                            ? (sPoly.decal ? PVR_DEPTHCMP_GEQUAL : PVR_DEPTHCMP_GREATER)
                            : PVR_DEPTHCMP_ALWAYS;
    sPoly.hk.zwrite = sPoly.list != L_TR && (sOtherL & RM_Z_UPD);
    sPoly.hk.bsrc = (u8) sBlendSrc;
    sPoly.hk.bdst = (u8) sBlendDst;
    combiner_eval();
    sPoly.tile = NULL;
    sPoly.texMiss = 0;
    sPoly.fs = sPoly.ft = 1.0f, sPoly.os = sPoly.ot = sPoly.iw2 = sPoly.ih2 = 0.0f;
    if (sTexOn && sCombUsesTex) {
        const Tile *tile = &sTiles[sTexTile & 7];
        const int misses = sTexMisses;

        if (tile_texture(tile, &tex, &sPoly.hk)) {
            sPoly.tile = tile;
            /* The RDP's alpha is the combiner's: without a texel in it, the texture's alpha
               (a cut-out's holes) has no part in it */
            sPoly.hk.noTexA = !sCombTexA;
            sPoly.fs = shift_factor(tile->shifts);
            sPoly.ft = shift_factor(tile->shiftt);
            sPoly.os = tile->uls / 4.0f;
            sPoly.ot = tile->ult / 4.0f;
            sPoly.iw2 = 1.0f / tex.w;
            sPoly.ih2 = 1.0f / tex.h;
            sPoly.texKey = sTexKey;
            sPoly.texDynamic = tex.dynamic;
        }
        sPoly.texMiss = sTexMisses != misses;
    }
    vertex_colors_state(); /* for corner's vertex_colors */
}

/* A corner's PowerVR vertex for the polygon state (sPoly, after poly_setup): its position on
   screen, depth (1/w), texture coordinates, colours */
static void corner(const Vert *p, pvr_vertex_t *pv) {
    const float iw = 1.0f / p->w;
    u32 base, offset;

    vertex_colors(p->argb, sPoly.tile != NULL, sPoly.fog, &base, &offset);
    pv->x = (p->x * iw * sVpScale[0] + sVpTrans[0]) * SCALE;
    pv->y = (-p->y * iw * sVpScale[1] + sVpTrans[1]) * SCALE;
    pv->z = sPoly.decal ? iw * DECAL_BIAS : iw;
    if (sPoly.tile != NULL) {
        pv->u = (p->s * sPoly.fs - sPoly.os) * sPoly.iw2;
        pv->v = (p->t * sPoly.ft - sPoly.ot) * sPoly.ih2;
    } else {
        pv->u = pv->v = 0.0f;
    }
    if (sPoly.list == L_OP) {
        base |= 0xFF000000;
    } else if (sPoly.alphaScale != 1.0f) {
        base = (base & 0x00FFFFFF) | ((u32) ((base >> 24) * sPoly.alphaScale) << 24);
    }
    pv->argb = base;
    pv->oargb = offset;
}

/* Face culling as the RSP does it, on the screen-space winding (clipping does not change it).
   The screen area of (x/w * a, y/w * b) is a * b * det(x y w) / (w0 w1 w2): its sign, without
   divisions. 1: culled */
static inline int culled(const Vert *p0, const Vert *p1, const Vert *p2) {
    const float det = p0->x * (p1->y * p2->w - p2->y * p1->w) - p0->y * (p1->x * p2->w - p2->x * p1->w) +
                      p0->w * (p1->x * p2->y - p2->x * p1->y);
    const float area = -sVpScale[0] * sVpScale[1] * det * (p0->w * p1->w * p2->w);

    return (DC_CULL_SIGN * area > 0.0f ? (sGeoMode & GEO_CULL_FRONT) : (sGeoMode & GEO_CULL_BACK)) != 0;
}

/* sPoly for the current state; pick_list's side effects as poly_setup left them */
static inline void poly_current(void) {
    if (sPoly.stateGen != sStateGen || sPoly.texState != sTexState || sPoly.texGen != dc_tex_generation()) {
        poly_setup();
    } else {
        sBlendSrc = sPoly.blendSrc, sBlendDst = sPoly.blendDst, sAlphaScale = sPoly.alphaScale;
        sTexMisses += sPoly.texMiss;
    }
}

/* A convex polygon of 3 to CLIP_MAX corners (clipped, or not depth-tested: see sPend), drawn
   as one strip: p0 p1 pn-1 p2 pn-2 ... (zigzag over a convex polygon). idx: the corners'
   vertex buffer slots (their sVertPv), or NULL (clipped) */
static void draw_poly(const Vert *const *v, const u8 *idx, int n) {
    HdrKey hk;
    pvr_vertex_t own[CLIP_MAX];
    pvr_vertex_t *pvs[CLIP_MAX];
    int k, list, pend;

    if ((sGeoMode & (GEO_CULL_FRONT | GEO_CULL_BACK)) && culled(v[0], v[1], v[2])) {
        sTrisCulled++;
        return;
    }
    sTris++;
    poly_current();
    list = sPoly.list, hk = sPoly.hk;
    pend = 0;
    if (hk.depthcmp != PVR_DEPTHCMP_ALWAYS) {
        if (sPendN != 0) {
            overlay_flush(0); /* the untested triangles before were the scene's */
        }
        sDepthSeen = 1;
    } else if (sDepthSeen) {
        if (sPendN == PEND_POLYS || sPendVN + n > PEND_VERTS) {
            overlay_flush(1);
        }
        pend = 1;
    }
    for (k = 0; k < n; k++) {
        const int j = (k & 1) ? (k + 1) / 2 : (k == 0 ? 0 : n - k / 2); /* the strip's order */
        pvr_vertex_t *pv;

        if (idx != NULL) {
            pv = &sVertPv[idx[j]];
            if (sVertPvGen[idx[j]] != sPolyGen) {
                corner(v[j], pv);
                sVertPvGen[idx[j]] = sPolyGen;
            }
        } else {
            pv = &own[k];
            corner(v[j], pv);
        }
        hk.spec |= pv->oargb != 0;
        pvs[k] = pv;
    }
    if (pend) {
        sPend[sPendN].hk = hk;
        sPend[sPendN].list = (u8) list;
        sPend[sPendN].n = (u8) n;
        sPend[sPendN].first = (u16) sPendVN;
        sPendN++;
    } else {
        emit_header(list, &hk);
        sLastHdrId[list] = 0;
    }
    for (k = 0; k < n; k++) {
        pvs[k]->flags = k == n - 1 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        if (pend) {
            sPendV[sPendVN++] = *pvs[k];
        } else {
            emit(list, pvs[k]);
        }
    }
}

/* The usual triangle: from the vertex buffer (slots a, b, c), inside the planes clipped against
   and depth-tested. Its corners are the slots' PowerVR vertices (sVertPv, made once per
   vertex and polygon state); the header goes out only when the polygon state, or the offset
   colour's use, changed since the list's last one (sLastHdrId) */
static void triangle_fast(int a, int b, int c) {
    const Vert *p0 = &sVerts[a], *p1 = &sVerts[b], *p2 = &sVerts[c];
    pvr_vertex_t *v0 = &sVertPv[a], *v1 = &sVertPv[b], *v2 = &sVertPv[c];
    int list;
    u32 id;

    if ((sGeoMode & (GEO_CULL_FRONT | GEO_CULL_BACK)) && culled(p0, p1, p2)) {
        sTrisCulled++;
        return;
    }
    poly_current();
    if (sPoly.hk.depthcmp == PVR_DEPTHCMP_ALWAYS) {
        const Vert *v[3] = { p0, p1, p2 };
        const u8 idx[3] = { (u8) a, (u8) b, (u8) c };

        draw_poly(v, idx, 3); /* the depth test off in the render mode: perhaps held back */
        return;
    }
    sTris++;
    if (sPendN != 0) {
        overlay_flush(0); /* the untested triangles before were the scene's */
    }
    sDepthSeen = 1;
    if (sVertPvGen[a] != sPolyGen) {
        corner(p0, v0);
        sVertPvGen[a] = sPolyGen;
    }
    if (sVertPvGen[b] != sPolyGen) {
        corner(p1, v1);
        sVertPvGen[b] = sPolyGen;
    }
    if (sVertPvGen[c] != sPolyGen) {
        corner(p2, v2);
        sVertPvGen[c] = sPolyGen;
    }
    list = sPoly.list;
    id = sPolyGen * 2 + ((v0->oargb | v1->oargb | v2->oargb) != 0);
    if (sLastHdrId[list] != id) {
        HdrKey hk = sPoly.hk;

        hk.spec = (u8) (id & 1);
        emit_header(list, &hk);
        sLastHdrId[list] = id;
    }
    if (sBlockCount[list] + 3 <= sListCaps[list]) {
        typedef u32 __attribute__((may_alias)) Word;
        Word *d = (Word *) &sBlocks[list][sBlockCount[list]];
        int k;

        v0->flags = v1->flags = PVR_CMD_VERTEX;
        v2->flags = PVR_CMD_VERTEX_EOL;
        for (k = 0; k < 3; k++, d += 8) {
            const Word *s = (const Word *) (k == 0 ? v0 : k == 1 ? v1 : v2);

            d[0] = s[0], d[1] = s[1], d[2] = s[2], d[3] = s[3];
            d[4] = s[4], d[5] = s[5], d[6] = s[6], d[7] = s[7];
        }
        sBlockCount[list] += 3;
    }
}

/* A vertex's outcode: bit p set if outside clip plane p (plane_dist's planes, written out) */
static void outcode(Vert *p) {
    const float sx = p->x * sVpScale[0], sy = p->y * sVpScale[1];

    p->clip = (u32) (p->z + p->w < 0.0f) | (u32) (sx + (sVpTrans[0] - sScX0) * p->w < 0.0f) << 1 |
              (u32) ((sScX1 - sVpTrans[0]) * p->w - sx < 0.0f) << 2 |
              (u32) ((sVpTrans[1] - sScY0) * p->w - sy < 0.0f) << 3 |
              (u32) (sy + (sScY1 - sVpTrans[1]) * p->w < 0.0f) << 4 |
              (u32) (sx + (sVpTrans[0] - sGbX0) * p->w < 0.0f) << 5 |
              (u32) ((sGbX1 - sVpTrans[0]) * p->w - sx < 0.0f) << 6 |
              (u32) ((sVpTrans[1] - sGbY0) * p->w - sy < 0.0f) << 7 |
              (u32) (sy + (sGbY1 - sVpTrans[1]) * p->w < 0.0f) << 8;
    p->clip_gen = sClipGen;
}

static void triangle_clip(int a, int b, int c, u32 any);
static void rec_triangle(int a, int b, int c);

/* A triangle of the vertex buffer. Each corner's outcode, once per vertex and clip state:
   wholly outside one of the scissor's planes is dropped, wholly inside the planes clipped
   against (the usual case) drawn as it is, the rest clipped. The planes clipped against: the
   guard band's for depth-tested polygons under the main view's scissor or one inside it (a
   room's, its portal's outline on screen: past it, the room is behind nearer walls or seen
   through another opening), else the scissor's */
static void triangle(int a, int b, int c) {
    Vert *p0, *p1, *p2;
    u32 any;
    int tested;

    a &= 15, b &= 15, c &= 15;
    if (sRec != NULL) {
        rec_triangle(a, b, c);
    }
    p0 = &sVerts[a], p1 = &sVerts[b], p2 = &sVerts[c];
    if (sGbGen != sClipGen) {
        clip_state();
    }
    if (p0->clip_gen != sClipGen) {
        outcode(p0);
    }
    if (p1->clip_gen != sClipGen) {
        outcode(p1);
    }
    if (p2->clip_gen != sClipGen) {
        outcode(p2);
    }
    if (p0->clip & p1->clip & p2->clip & CLIP_SCREEN) {
        sTrisDropped++;
        return;
    }
    any = p0->clip | p1->clip | p2->clip;
    tested = (sGeoMode & GEO_ZBUFFER) && (sOtherL & RM_Z_CMP);
    if (tested || !sDepthSeen) {
        track_scissor(); /* not an overlay */
    }
    if (tested && sClipMask == CLIP_GUARD) {
        sGuardUsed = 1;
        any &= CLIP_GUARD;
    } else {
        any &= CLIP_SCREEN;
    }
    if (any != 0) {
        triangle_clip(a, b, c, any);
    } else if (tested) {
        triangle_fast(a, b, c);
    } else {
        const Vert *v[3] = { p0, p1, p2 };
        const u8 idx[3] = { (u8) a, (u8) b, (u8) c };

        draw_poly(v, idx, 3);
    }
}

/* A triangle crossing the planes in `any`: clipped (Sutherland-Hodgman, one plane after
   another), up to CLIP_MAX corners left, or none */
static void triangle_clip(int a, int b, int c, u32 any) {
    Vert store[2][CLIP_MAX];
    const Vert *in[CLIP_MAX], *out[CLIP_MAX];
    float d[CLIP_MAX];
    int k, n = 3, plane, buf = 0;

    in[0] = &sVerts[a], in[1] = &sVerts[b], in[2] = &sVerts[c];
    for (plane = 0; plane < CLIP_PLANES; plane++) {
        Vert *dst = store[buf]; /* the other buffer than the one in[] points into */
        int outside = 0, m = 0;

        if (!(any & (1u << plane))) {
            continue; /* every corner inside: so is every point of the polygon */
        }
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
        buf ^= 1;
    }
    sTrisClipped++;
    draw_poly(in, NULL, n);
}

/* A fill colour (two RGBA5551 pixels) as ARGB8888 */
static u32 fill_argb(u32 c) {
    const u32 p = c >> 16;

    return 0xFF000000 | ((p >> 11 & 31) << 19) | ((p >> 6 & 31) << 11) | ((p >> 1 & 31) << 3);
}

/* A screen-space quad (N64 pixels): textured from a tile if tile != NULL, else in argb.
   s0..s1 is the texture coordinate across x, t0..t1 the one down y; with sRectFlip
   (G_TEXRECTFLIP: the texture transposed) they are the texture's t and s. */
static int sRectFlip;
static void quad2(float x0, float y0, float x1, float y1, const Tile *tile, float s0, float t0, float s1, float t1,
                  u32 argb);
static void quad(float x0, float y0, float x1, float y1, const Tile *tile, float s0, float t0, float s1, float t1,
                 u32 argb) {
    const uint64_t t = PF_T();

    quad2(x0, y0, x1, y1, tile, s0, t0, s1, t1, argb);
    pfRect += PF_T() - t;
    pfRectN++;
}
static void quad2(float x0, float y0, float x1, float y1, const Tile *tile, float s0, float t0, float s1, float t1,
                  u32 argb) {
    const int list = pick_list();
    HdrKey hk;
    DcTex tex;
    pvr_vertex_t pv;
    float z;
    int k;

    {
        /* Clipped to the scissor, the texture coordinates with it */
        const float ds = x1 != x0 ? (s1 - s0) / (x1 - x0) : 0.0f, dt = y1 != y0 ? (t1 - t0) / (y1 - y0) : 0.0f;

        if (x0 < sScX0) {
            s0 += (sScX0 - x0) * ds, x0 = sScX0;
        }
        if (y0 < sScY0) {
            t0 += (sScY0 - y0) * dt, y0 = sScY0;
        }
        if (x1 > sScX1) {
            s1 -= (x1 - sScX1) * ds, x1 = sScX1;
        }
        if (y1 > sScY1) {
            t1 -= (y1 - sScY1) * dt, y1 = sScY1;
        }
        if (x1 <= x0 || y1 <= y0) {
            return;
        }
    }
    memset(&hk, 0, sizeof(hk));
    hk.depthcmp = PVR_DEPTHCMP_ALWAYS;
    hk.zwrite = 0;
    if (!sDepthSeen && !sNoTrack) {
        track_scissor(); /* at Z_2D, under the masks */
    }
    overlay_flush(1); /* in the order drawn */
    z = sDepthSeen ? overlay_z(&hk, list) : Z_2D;
    hk.bsrc = (u8) sBlendSrc;
    hk.bdst = (u8) sBlendDst;
    sTexNoMip = 1;
    if (tile != NULL && !tile_texture(tile, &tex, &hk)) {
        tile = NULL;
    }
    sTexNoMip = 0;
    emit_header(list, &hk);
    for (k = 0; k < 4; k++) {
        const int right = k & 1, bottom = k >> 1;
        const float across = right ? s1 : s0, down = bottom ? t1 : t0;

        pv.flags = k == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        pv.x = (right ? x1 : x0) * SCALE;
        pv.y = (bottom ? y1 : y0) * SCALE;
        pv.z = z;
        pv.u = tile != NULL ? ((sRectFlip ? down : across) - tile->uls / 4.0f) / tex.w : 0.0f;
        pv.v = tile != NULL ? ((sRectFlip ? across : down) - tile->ult / 4.0f) / tex.h : 0.0f;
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
    float z;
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
    key.edge = 7; /* clamped, not mipmapped */
    memset(&hk, 0, sizeof(hk));
    hk.depthcmp = PVR_DEPTHCMP_ALWAYS;
    overlay_flush(1); /* in the order drawn */
    z = sDepthSeen ? overlay_z(&hk, list) : Z_2D;
    hk.bsrc = (u8) sBlendSrc;
    hk.bdst = (u8) sBlendDst;
    if (dc_tex_get(&key, &tex)) {
        hk.vram = tex.vram;
        hk.fmt = tex.fmt;
        hk.w = tex.vw;
        hk.h = tex.vh;
        hk.clamp = PVR_UVCLAMP_UV;
    }
    emit_header(list, &hk);
    for (k = 0; k < 4; k++) {
        const int right = k & 1, bottom = k >> 1;
        const u32 argb = bottom ? sStrip.bottom : sStrip.top;

        pv.flags = k == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        pv.x = (right ? sStrip.x1 : sStrip.x0) * SCALE;
        pv.y = (sStrip.y0 + (bottom ? sStrip.rows : 0)) * SCALE;
        pv.z = z;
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

/* Raw RDP triangles, sent through the RSP as RDPHALF_1 (high word) + RDPHALF_CONT (low word)
   pairs (GoldenEye's sky: sky.c works out the edges and the colour and texture gradients on
   the CPU). The command: 4 double words of edges (YL, YM, YH in s11.2; XL, XH, XM and their
   slopes in s15.16), then 8 of shade (RGBA, d/dx, d/de along the major edge, d/dy: 16-bit
   integer halves, then fractions) if bit 2, then 8 of texture (S, T, W likewise) if bit 1,
   then 2 of depth if bit 0. The triangle's three corners are taken back from the edges, each
   with its colour and S/T/W from the gradients; the PowerVR interpolates them again
   (perspective-correct, from W). */
static u32 sRdp[44];
static int sRdpCount, sRdpNeed;
static u32 sRdpHi;

static float rdp_fixed(u32 ints, u32 fracs, int lo) {
    const u32 i = lo ? ints & 0xFFFF : ints >> 16, f = lo ? fracs & 0xFFFF : fracs >> 16;

    return (float) (s32) ((i << 16) | f) * (1.0f / 65536.0f);
}

/* Attribute k (0-3) of a block of 8 double words at a: value, d/dx, d/de */
static void rdp_attr(const u32 *a, int k, float out[3]) {
    const int word = k >> 1, lo = k & 1;

    out[0] = rdp_fixed(a[0 * 2 + word], a[2 * 2 + word], lo);
    out[1] = rdp_fixed(a[1 * 2 + word], a[3 * 2 + word], lo);
    out[2] = rdp_fixed(a[4 * 2 + word], a[6 * 2 + word], lo);
}

/* The RDP interpolates colour linearly on the screen, the PowerVR with perspective (from the
   same 1/w as the texture): over a sky whose W falls twentyfold to the horizon, the corner
   nearest the eye would colour nearly all of it. So each triangle is cut into a grid of small
   ones, every corner's colour and S/T/W worked out from the gradients */
#define RDP_GRID 8

typedef struct {
    const u32 *shade, *tex;
    u32 cmd;
    float yh0, xh, dxhdy;
    float gs[4][3], gt[3][3]; /* the shade's and S/T/W's gradients, decoded once (rdp_attr) */
} RdpTri;

/* Colour (ARGB from the shade gradients, white without) and S/T/W at a point on the screen */
static u32 rdp_eval(const RdpTri *r, float x, float y, float stw[3]) {
    const float dy = y - r->yh0, dx = x - (r->xh + r->dxhdy * dy);
    float g[3];
    u32 argb = 0xFFFFFFFF;
    int a;

    (void) g;
    if (r->cmd & 4) {
        argb = 0;
        for (a = 0; a < 4; a++) {
            float c;

            c = r->gs[a][0] + r->gs[a][2] * dy + r->gs[a][1] * dx;
            c = c < 0.0f ? 0.0f : c > 255.0f ? 255.0f : c;
            argb |= (u32) c << (a == 3 ? 24 : 16 - a * 8);
        }
    }
    for (a = 0; a < 3; a++) {
        stw[a] = 0.0f;
        if (r->cmd & 2) {
            stw[a] = r->gt[a][0] + r->gt[a][2] * dy + r->gt[a][1] * dx;
        }
    }
    return argb;
}

static void rdp_triangle2(void);
static void rdp_triangle(void) {
    const uint64_t t = PF_T();

    rdp_triangle2();
    pfRdp += PF_T() - t;
    pfRdpN++;
}
static void rdp_triangle2(void) {
    if (sDepthSeen) {
        /* before the scene: GoldenEye's sky, for the view (under the screen's scissor) */
        track_scissor();
    }
    const u32 *e = sRdp;
    RdpTri r;
    const int tile_idx = (e[0] >> 16) & 7;
    float y[3], px5[5], py5[5];
    DcTex tex;
    HdrKey hk;
    const Tile *tile = &sTiles[tile_idx];
    const int list = pick_list();
    const int fog = ((sOtherL >> 30) & 3) == 3 && ((sOtherL >> 26) & 3) == 2;
    const u32 geo = sGeoMode;
    int textured = 0, i, j, k;
    float fs = 1, ft = 1, os = 0, ot = 0;

    r.cmd = (e[0] >> 24) & 0x3F;
    r.shade = &e[8];
    r.tex = &e[(r.cmd & 4) ? 24 : 8];
    {
        int a;

        for (a = 0; a < 4; a++) {
            rdp_attr(r.shade, a, r.gs[a]);
        }
        for (a = 0; a < 3; a++) {
            rdp_attr(r.tex, a, r.gt[a]);
        }
    }
    {
        const s32 yl = (s32) ((e[0] & 0x3FFF) << 18) >> 18, ym = (s32) (((e[1] >> 16) & 0x3FFF) << 18) >> 18;
        const s32 yh = (s32) ((e[1] & 0x3FFF) << 18) >> 18;

        y[0] = yh / 4.0f, y[1] = ym / 4.0f, y[2] = yl / 4.0f;
    }
    r.xh = (float) (s32) e[4] / 65536.0f;
    r.dxhdy = (float) (s32) e[5] / 65536.0f;
    r.yh0 = floorf(y[0]); /* XH and XM are given on the top vertex's scanline */
    {
        /* The shape: the major edge H from YH to YL, the edge M from YH to YM, then L from YM
           to YL. A triangle when M starts where H does, else a trapezoid (flat top) or more:
           its corners in order around, H's top, M's top, M's end (XL), L's end, H's end */
        const float xl = (float) (s32) e[2] / 65536.0f, dxldy = (float) (s32) e[3] / 65536.0f;
        const float xm = (float) (s32) e[6] / 65536.0f, dxmdy = (float) (s32) e[7] / 65536.0f;

        px5[0] = r.xh + r.dxhdy * (y[0] - r.yh0), py5[0] = y[0];
        px5[1] = xm + dxmdy * (y[0] - r.yh0), py5[1] = y[0];
        px5[2] = xl, py5[2] = y[1];
        px5[3] = xl + dxldy * (y[2] - y[1]), py5[3] = y[2];
        px5[4] = r.xh + r.dxhdy * (y[2] - r.yh0), py5[4] = y[2];
    }

    memset(&hk, 0, sizeof(hk));
    hk.depthcmp = PVR_DEPTHCMP_ALWAYS; /* no depth coefficients: the RDP did not test them */
    hk.bsrc = (u8) sBlendSrc;
    hk.bdst = (u8) sBlendDst;
    combiner_eval();
    if ((r.cmd & 2) && sCombUsesTex && tile_texture(tile, &tex, &hk)) {
        textured = 1;
        fs = shift_factor(tile->shifts), ft = shift_factor(tile->shiftt);
        os = tile->uls / 4.0f, ot = tile->ult / 4.0f;
    }
    hk.spec = 1;
    overlay_flush(1); /* in the order drawn */
    emit_header(list, &hk);
    sGeoMode |= GEO_SHADE; /* the shade is the command's own */
    sStateGen++;
    vertex_colors_state();
    for (k = 1; k < 4; k++) {
        /* A fan from H's top; each piece that is not flat, as a grid */
        const float x[3] = { px5[0], px5[k], px5[k + 1] }, y[3] = { py5[0], py5[k], py5[k + 1] };

        if (fabsf((x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0])) < 0.05f) {
            continue;
        }
    {
        /* The grid's points (i steps along 0-1, j along 0-2, i + j <= RDP_GRID), each worked
           out once, then its triangles: (i, j) (i+1, j) (i, j+1), and the one beside it if
           inside */
        pvr_vertex_t gv[RDP_GRID + 1][RDP_GRID + 1];

        for (j = 0; j <= RDP_GRID; j++) {
            for (i = 0; i + j <= RDP_GRID; i++) {
                const float fi = (float) i / RDP_GRID, fj = (float) j / RDP_GRID;
                const float px = x[0] + (x[1] - x[0]) * fi + (x[2] - x[0]) * fj;
                const float py = y[0] + (y[1] - y[0]) * fi + (y[2] - y[0]) * fj;
                float stw[3];
                const u32 shade = rdp_eval(&r, px, py, stw);
                /* W: 1/w, 0x7FFF for 1 (s15.16 here); S and T: s10.5 texels times it */
                const float w = stw[2] > 1.0f ? stw[2] : 1.0f;
                pvr_vertex_t *pv = &gv[j][i];
                u32 base, offset;

                vertex_colors(shade, textured, fog, &base, &offset);
                pv->x = px * SCALE;
                pv->y = py * SCALE;
                pv->z = (r.cmd & 2) ? w * (1.0f / 32768.0f) * 1e-4f : Z_2D;
                pv->u = textured ? (stw[0] / w * 1024.0f * fs - os) / tex.w : 0.0f;
                pv->v = textured ? (stw[1] / w * 1024.0f * ft - ot) / tex.h : 0.0f;
                pv->argb = list == L_OP ? (base | 0xFF000000) : base;
                pv->oargb = offset;
            }
        }
        for (j = 0; j < RDP_GRID; j++) {
            for (i = 0; i + j < RDP_GRID; i++) {
                const int tris = i + j + 1 < RDP_GRID ? 2 : 1;
                int q, c;

                for (q = 0; q < tris; q++) {
                    static const int pts[2][3][2] = { { { 0, 0 }, { 1, 0 }, { 0, 1 } }, { { 1, 0 }, { 1, 1 }, { 0, 1 } } };

                    for (c = 0; c < 3; c++) {
                        pvr_vertex_t pv = gv[j + pts[q][c][1]][i + pts[q][c][0]];

                        pv.flags = c == 2 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
                        emit(list, &pv);
                    }
                }
            }
        }
    }
    }
    sGeoMode = geo;
    sStateGen++;
    sTris++;
}

/* ---- Rooms: recorded once, replayed ----

   A room's display lists (bg.c: its primary, opaque one and its secondary, translucent one) are
   the same every frame while it stays loaded: only the matrix, the fog and the clip planes
   they are drawn with change. bg.c tags each (ROOM_TAG, the room and which list) before
   calling it. The first time, the list is walked as any other while its triangles are
   recorded: per triangle its corners, each a room vertex (by address) and a material (the
   polygon state poly_setup made: header, list, texture, the factors of its coordinates) with
   what does not change from frame to frame worked out (texture coordinates, colours; under fog,
   the colours before it). After that the list is not walked: its vertices are transformed, its
   triangles tested, culled and sent from the recording (room_replay), and the state it leaves
   behind set as it was left (the RDP's modes, tiles and TMEM, the vertex buffer).
   A list is recorded only if what it does can be replayed (no matrix, light, scissor, fog
   setting, rectangle or raw triangle in it, no lighting, every triangle depth-tested, no
   colour that changes with the fog's shade alpha) and only uses the textures it loads itself.
   A recording is dropped when its room is loaded or unloaded or a vertex of it is darkened (a
   light shot: dc_gfx_room_forget), when the state the list starts in differs from the one it
   was recorded in, and (a check) when a room vertex turns out to have changed. */
#define DC_ROOM_LOG 0 /* debug: 1 logs why rooms are not recorded or replayed */
#define ROOM_TAG 0xC0DC0000u /* G_NOOP's (0xC0) low bits: the tag; its w1: room * 2 + secondary */
#define ROOM_KEYS 512
#define ROOM_VBITS 12 /* the recording's hash tables: twice the most vertices, corners */
#define ROOM_PBITS 13
#define ROOM_MAX_V (1 << (ROOM_VBITS - 1))
#define ROOM_MAX_P (1 << (ROOM_PBITS - 1))
#define ROOM_MAX_T 4096
#define ROOM_MAX_M 512
#define ROOM_BUDGET (1536 * 1024) /* bytes of recordings kept */

/* The state a room's list depends on and leaves behind */
typedef struct {
    u32 geo, otherL, otherH, combW0, combW1, prim, env, fogColor, fillColor;
    int texOn, texTile;
    float texScaleS, texScaleT;
    Tile tiles[8];
    const void *timg;
    u32 timgRaw;
    u8 timgFmt, timgSiz;
    u16 timgWidth;
    const u16 *tlut;
    u32 seg[16];
} RoomState;

static void room_state_get(RoomState *r) {
    memset(r, 0, sizeof(*r));
    r->geo = sGeoMode, r->otherL = sOtherL, r->otherH = sOtherH, r->combW0 = sCombW0, r->combW1 = sCombW1;
    r->prim = sPrim, r->env = sEnv, r->fogColor = sFogColor, r->fillColor = sFillColor;
    r->texOn = sTexOn, r->texTile = sTexTile, r->texScaleS = sTexScaleS, r->texScaleT = sTexScaleT;
    memcpy(r->tiles, sTiles, sizeof(sTiles));
    r->timg = sTimg, r->timgRaw = sTimgRaw, r->timgFmt = sTimgFmt, r->timgSiz = sTimgSiz, r->timgWidth = sTimgWidth;
    r->tlut = sTlut;
    memcpy(r->seg, sSegments, sizeof(sSegments));
}

/* Which of that state a list writes, and which it reads before writing it (what it depends
   on): geometry and other mode bits, and fields */
enum { RF_COMB = 1, RF_PRIM = 2, RF_ENV = 4, RF_FOG = 8, RF_FILL = 16, RF_TEX = 32, RF_TIMG = 64, RF_TLUT = 128 };
#define RF_TILE(i) (0x100u << ((i) & 7))    /* G_SETTILE's part of tile i */
#define RF_TSIZE(i) (0x10000u << ((i) & 7)) /* G_SETTILESIZE's */
typedef struct {
    u32 geo, otherL, otherH, f, seg;
} RoomMask;
static RoomMask sRecW, sRecR;

static void rec_write(u32 geo, u32 otherL, u32 otherH, u32 f) {
    sRecW.geo |= geo, sRecW.otherL |= otherL, sRecW.otherH |= otherH, sRecW.f |= f;
}

static void rec_read(u32 geo, u32 otherL, u32 otherH, u32 f) {
    sRecR.geo |= geo & ~sRecW.geo, sRecR.otherL |= otherL & ~sRecW.otherL;
    sRecR.otherH |= otherH & ~sRecW.otherH, sRecR.f |= f & ~sRecW.f;
}

static int tile_equal(const Tile *a, const Tile *b, int size) {
    if (size) {
        return a->uls == b->uls && a->ult == b->ult && a->lrs == b->lrs && a->lrt == b->lrt;
    }
    return a->fmt == b->fmt && a->siz == b->siz && a->palette == b->palette && a->cms == b->cms &&
           a->cmt == b->cmt && a->masks == b->masks && a->maskt == b->maskt && a->shifts == b->shifts &&
           a->shiftt == b->shiftt && a->line == b->line && a->tmem == b->tmem;
}

/* The state now against the one recorded in, where the list depends on it: 0 if the same, else
   which part differs (for the log) */
static int room_state_differs(const RoomState *in, const RoomMask *d) {
    int i;

    if ((sGeoMode ^ in->geo) & d->geo) return 1;
    if ((sOtherL ^ in->otherL) & d->otherL) return 2;
    if ((sOtherH ^ in->otherH) & d->otherH) return 3;
    if ((d->f & RF_COMB) && (sCombW0 != in->combW0 || sCombW1 != in->combW1)) return 4;
    if ((d->f & RF_PRIM) && sPrim != in->prim) return 5;
    if ((d->f & RF_ENV) && sEnv != in->env) return 6;
    if ((d->f & RF_FOG) && sFogColor != in->fogColor) return 7;
    if ((d->f & RF_TEX) && (sTexOn != in->texOn || sTexTile != in->texTile || sTexScaleS != in->texScaleS ||
                            sTexScaleT != in->texScaleT)) return 8;
    if ((d->f & RF_TIMG) && (sTimg != in->timg || sTimgFmt != in->timgFmt || sTimgSiz != in->timgSiz ||
                             sTimgWidth != in->timgWidth)) return 9;
    if ((d->f & RF_TLUT) && sTlut != in->tlut) return 10;
    for (i = 0; i < 8; i++) {
        if ((d->f & RF_TILE(i)) && !tile_equal(&sTiles[i], &in->tiles[i], 0)) return 16 + i;
        if ((d->f & RF_TSIZE(i)) && !tile_equal(&sTiles[i], &in->tiles[i], 1)) return 24 + i;
    }
    for (i = 0; i < 16; i++) {
        if ((d->seg & (1u << i)) && sSegments[i] != in->seg[i]) return 32 + i;
    }
    return 0;
}

/* What the list writes, set as it left it */
static void room_state_apply(const RoomState *r, const RoomMask *w) {
    int i;

    sGeoMode = (sGeoMode & ~w->geo) | (r->geo & w->geo);
    sOtherL = (sOtherL & ~w->otherL) | (r->otherL & w->otherL);
    sOtherH = (sOtherH & ~w->otherH) | (r->otherH & w->otherH);
    if (w->f & RF_COMB) sCombW0 = r->combW0, sCombW1 = r->combW1;
    if (w->f & RF_PRIM) sPrim = r->prim;
    if (w->f & RF_ENV) sEnv = r->env;
    if (w->f & RF_FOG) sFogColor = r->fogColor;
    if (w->f & RF_FILL) sFillColor = r->fillColor;
    if (w->f & RF_TEX) sTexOn = r->texOn, sTexTile = r->texTile, sTexScaleS = r->texScaleS, sTexScaleT = r->texScaleT;
    if (w->f & RF_TIMG) {
        sTimg = r->timg, sTimgRaw = r->timgRaw, sTimgFmt = r->timgFmt, sTimgSiz = r->timgSiz, sTimgWidth = r->timgWidth;
    }
    if (w->f & RF_TLUT) sTlut = r->tlut;
    for (i = 0; i < 8; i++) {
        Tile *t = &sTiles[i];
        const Tile *o = &r->tiles[i];

        if (w->f & RF_TILE(i)) {
            t->fmt = o->fmt, t->siz = o->siz, t->palette = o->palette, t->cms = o->cms, t->cmt = o->cmt;
            t->masks = o->masks, t->maskt = o->maskt, t->shifts = o->shifts, t->shiftt = o->shiftt;
            t->line = o->line, t->tmem = o->tmem;
        }
        if (w->f & RF_TSIZE(i)) {
            t->uls = o->uls, t->ult = o->ult, t->lrs = o->lrs, t->lrt = o->lrt;
        }
    }
    sStateGen++;
    sTexState++;
}

typedef struct {
    HdrKey hk;      /* spec 0 */
    DcTexKey key;   /* the texture's (hk.vram NULL: none) */
    u32 id;         /* the header's sLastHdrId, with its spec bit */
    u32 fogColor;
    float alphaScale;
    u8 list, decal, fog, textured, cull, dynamic;
} RoomMat;

typedef struct {
    float u, v;
    u32 c0, c1; /* base and offset; under fog, the combiner's output at texels 1 and 0 */
    u16 vtx, mat;
} RoomPv;

typedef struct {
    u16 tmem;
    u16 stride, dxt;
    const void *src;
} RoomTmem;

/* A run of a recording's triangles and the box around their vertices (object space): a box
   wholly outside the scissor drops them all, one wholly inside it spares their tests */
#define ROOM_CHUNK 32
typedef struct {
    float lo[3], hi[3];
    u16 first, count;
} RoomChunk;

typedef struct RoomEntry {
    u32 key;
    const u32 *dl;
    int state; /* 0 empty, 1 ready, 2 failed (until retry) */
    u32 retry, used, forgetGen, epoch, records, recordFrame;
    RoomState in, out;
    RoomMask dep, wr; /* what it depends on of `in`, what it writes of `out` */
    int nv, np, nt, nm, ntmem, ntlut, nvtx, nc, anyFog;
    RoomChunk *chunks;
    float *planes;       /* each triangle's plane (object space: normal, offset), for culling */
    const Vtx_t **vsrc;
    u8 *vfog;            /* the vertex's shade alpha is the fog's (G_FOG when loaded) */
    RoomPv *pv;
    u16 *tris;           /* 3 corners each */
    RoomMat *mats;
    RoomTmem *tmem;
    u16 *tlutIdx;
    const u16 **tlutSrc;
    const u32 **vtxCmds; /* the VTX commands that left the vertex buffer as the list left it */
    u32 sum;             /* the vertices' contents (the check) */
    u32 bytes;
} RoomEntry;

static RoomEntry sRooms[ROOM_KEYS];
static volatile u32 sRoomForget[ROOM_KEYS / 2];
static u32 sRoomBytes, sRoomFrame, sRoomCheck, sMatSerial;
static int sRecDepth, sRecBad;
#ifdef DC_ROOMS_OFF
static int sRoomOff = 1;       /* debug: rooms walked as any list (DC_BENCH: its first pass) */
#else
static int sRoomOff;
#endif
static uint64_t sRoomNs, sRoomT0; /* debug (DC_BENCH): the time in rooms' lists */
static int sRoomTimedDepth;
static u32 sRoomCalls;
static u32 sRoomStats[6];
static u32 sRoomWhy[18], sRoomUnfinished; /* debug: recordings failed by reason (17: a command), never ended */     /* replays, records, failures, mismatches, forgets, check failures */

/* bg.c's hooks: the room's data is loaded, unloaded or changed */
void dc_gfx_room_forget(s32 room) {
    if (room >= 0 && room < ROOM_KEYS / 2) {
        sRoomForget[room]++;
    }
}

static void room_free(RoomEntry *e) {
    if (e->bytes != 0) {
        free(e->chunks);
        sRoomBytes -= e->bytes;
    }
    memset(e, 0, sizeof(*e));
}

/* The recording's buffers (one room at a time) */
static struct {
    const Vtx_t *vsrc[ROOM_MAX_V];
    u8 vfog[ROOM_MAX_V];
    s16 vhash[1 << ROOM_VBITS];
    RoomPv pv[ROOM_MAX_P];
    s16 phash[1 << ROOM_PBITS];
    u16 tris[ROOM_MAX_T * 3];
    RoomMat mats[ROOM_MAX_M];
    u32 tmemW[16], tlutW[8];
    int slotVtx[16];             /* the room vertex in each vertex buffer slot (-1: none) */
    const u32 *slotCmd[16];      /* the VTX command that loaded it */
    u32 matGen;                  /* sPolyGen of the last material */
    int nv, np, nt, nm;
} sRecBuf;

static void rec_fail(int why) {
    if (!sRecBad) {
        static int logged;

        sRecBad = why;
        if (DC_ROOM_LOG && logged++ < 64) {
            dc_log("room %u: not recorded (%d)\n", (unsigned int) sRec->key, why);
        }
    }
}

static void rec_begin(RoomEntry *e, u32 key, const u32 *dl, int depth) {
    if (e->state != 0) {
        room_free(e);
    }
    e->key = key, e->dl = dl;
    e->forgetGen = sRoomForget[key / 2];
    room_state_get(&e->in);
    memset(&sRecW, 0, sizeof(sRecW));
    memset(&sRecR, 0, sizeof(sRecR));
    sRecSegs = 0;
    sRec = e;
    sRecDepth = depth;
    sRecBad = 0;
    sRecBuf.nv = sRecBuf.np = sRecBuf.nt = sRecBuf.nm = 0;
    memset(sRecBuf.vhash, 0xFF, sizeof(sRecBuf.vhash));
    memset(sRecBuf.phash, 0xFF, sizeof(sRecBuf.phash));
    memset(sRecBuf.tmemW, 0, sizeof(sRecBuf.tmemW));
    memset(sRecBuf.tlutW, 0, sizeof(sRecBuf.tlutW));
    memset(sRecBuf.slotVtx, 0xFF, sizeof(sRecBuf.slotVtx));
    memset(sRecBuf.slotCmd, 0, sizeof(sRecBuf.slotCmd));
    sRecBuf.matGen = 0;
    sRoomStats[1]++;
}

/* A display list command while recording: those a replay cannot redo stop the recording; the
   state the others write and read */
static void rec_cmd(u32 w0, u32 w1) {
    const u32 op = w0 >> 24;

    switch (op) {
        case F3D_SETGEOMETRYMODE: case F3D_CLEARGEOMETRYMODE:
            rec_write(w1, 0, 0, 0);
            break;
        case F3D_SETOTHERMODE_L: case F3D_SETOTHERMODE_H: {
            const u32 shift = (w0 >> 8) & 0xFF, len = w0 & 0xFF;
            const u32 mask = (len >= 32 ? 0xFFFFFFFF : ((1u << len) - 1)) << shift;

            rec_write(0, op == F3D_SETOTHERMODE_L ? mask : 0, op == F3D_SETOTHERMODE_H ? mask : 0, 0);
            break;
        }
        case F3D_TEXTURE: rec_write(0, 0, 0, RF_TEX); break;
        case RDP_SETTIMG: rec_write(0, 0, 0, RF_TIMG); break;
        case RDP_SETTILE: rec_write(0, 0, 0, RF_TILE(w1 >> 24)); break;
        case RDP_SETTILESIZE: rec_write(0, 0, 0, RF_TSIZE(w1 >> 24)); break;
        case RDP_LOADBLOCK: case RDP_LOADTILE: rec_read(0, 0, 0, RF_TIMG | RF_TILE(w1 >> 24)); break;
        case RDP_LOADTLUT:
            rec_read(0, 0, 0, RF_TIMG | RF_TILE(w1 >> 24));
            rec_write(0, 0, 0, RF_TLUT);
            break;
        case RDP_SETENVCOLOR: rec_write(0, 0, 0, RF_ENV); break;
        case RDP_SETFOGCOLOR: rec_write(0, 0, 0, RF_FOG); break;
        case RDP_SETCOMBINE: rec_write(0, 0, 0, RF_COMB); break;
        case RDP_SETPRIMCOLOR: rec_write(0, 0, 0, RF_PRIM); break;
        case RDP_SETFILLCOLOR: rec_write(0, 0, 0, RF_FILL); break;
        case F3D_VTX: rec_read(GEO_LIGHTING | GEO_TEXTURE_GEN | GEO_FOG, 0, 0, RF_TEX); break;
        default: break;
    }
    switch (op) {
        case F3D_DL: case F3D_ENDDL: case F3D_VTX: case F3D_TRI1: case F3D_TRI4:
        case F3D_SETGEOMETRYMODE: case F3D_CLEARGEOMETRYMODE: case F3D_TEXTURE:
        case F3D_SETOTHERMODE_L: case F3D_SETOTHERMODE_H:
        case RDP_SETTIMG: case RDP_SETTILE: case RDP_SETTILESIZE: case RDP_LOADBLOCK: case RDP_LOADTILE:
        case RDP_LOADTLUT: case RDP_SETENVCOLOR: case RDP_SETFOGCOLOR: case RDP_SETCOMBINE:
        case RDP_SETPRIMCOLOR: case RDP_SETFILLCOLOR:
        case 0x00: case 0xC0: case 0xE6: case 0xE7: case 0xE8: case 0xE9: /* no-ops and syncs */
            break;
        default:
            rec_fail(0x100 | (int) op);
            break;
    }
}

/* A VTX command while recording: the room vertex each slot now holds */
static void rec_vtx(const u32 *cmd) {
    const u32 w0 = cmd[0];
    const int n = ((w0 >> 20) & 0x0F) + 1, v0 = (w0 >> 16) & 0x0F;
    const Vtx_t *src = resolve(cmd[1]);
    int i;

    if (sGeoMode & (GEO_LIGHTING | GEO_TEXTURE_GEN)) {
        rec_fail(1);
        return;
    }
    if (src == NULL) {
        rec_fail(15);
        return;
    }
    for (i = 0; i < n && v0 + i < 16; i++) {
        const Vtx_t *v = &src[i];
        u32 h = ((u32) v >> 4) * 2654435761u >> (32 - ROOM_VBITS);
        int idx = -1;

        for (; sRecBuf.vhash[h] >= 0; h = (h + 1) & ((1 << ROOM_VBITS) - 1)) {
            if (sRecBuf.vsrc[sRecBuf.vhash[h]] == v) {
                idx = sRecBuf.vhash[h];
                break;
            }
        }
        if (idx < 0) {
            if (sRecBuf.nv == ROOM_MAX_V) {
                rec_fail(2);
                return;
            }
            idx = sRecBuf.nv++;
            sRecBuf.vsrc[idx] = v;
            sRecBuf.vfog[idx] = (sGeoMode & GEO_FOG) != 0;
            sRecBuf.vhash[h] = (s16) idx;
        } else if (sRecBuf.vfog[idx] != ((sGeoMode & GEO_FOG) != 0)) {
            rec_fail(3);
        }
        sRecBuf.slotVtx[v0 + i] = idx;
        sRecBuf.slotCmd[v0 + i] = cmd;
    }
}

/* A TMEM entry (or palette entries) written while recording */
static void rec_tmem(u32 tmem) {
    sRecBuf.tmemW[(tmem & 511) >> 5] |= 1u << (tmem & 31);
}

static void rec_tlut(u32 first, u32 count) {
    u32 i;

    for (i = first; i < first + count && i < 256; i++) {
        sRecBuf.tlutW[i >> 5] |= 1u << (i & 31);
    }
}

/* tile_key reads tile i, its TMEM entry and palette entry tlut (-1: none): an entry the list
   did not load itself makes it depend on what came before */
static void rec_tile_read(u32 i, int tlut) {
    const u32 tmem = sTiles[i & 7].tmem & 511;

    rec_read(0, 0, 0, RF_TILE(i) | RF_TSIZE(i) | (tlut >= 0 ? RF_TLUT : 0));
    if (!(sRecBuf.tmemW[(tmem & 511) >> 5] & (1u << (tmem & 31)))) {
        rec_fail(4);
    }
    if (tlut >= 0 && !(sRecBuf.tlutW[(tlut & 255) >> 5] & (1u << (tlut & 31)))) {
        rec_fail(5);
    }
}

/* A triangle of slots a, b, c while recording (before it is tested or drawn) */
static void rec_triangle(int a, int b, int c) {
    const int slot[3] = { a & 15, b & 15, c & 15 };
    int k, m, fogShadeA;

    if (sRecBad) {
        return;
    }
    poly_current();
    /* what the polygon's state came from: the other mode H's cycle type and palette mode, the
       constant colours the combiner reads, the fog's colour if fogged */
    rec_read(0xFFFFFFFF, 0xFFFFFFFF, (3u << 20) | (3u << 14),
             RF_COMB | RF_TEX | (sCombReadsPrim ? RF_PRIM : 0) | (sCombReadsEnv ? RF_ENV : 0) | (sPoly.fog ? RF_FOG : 0));
    if (sPoly.texMiss || (sTexOn && sCombUsesTex && sPoly.tile == NULL)) {
        rec_fail(7);
        return;
    }
    /* Colours that change with the fog factor (in the shade alpha): only where the alpha alone
       reads it, in the opaque list (where alpha is not used) */
    fogShadeA = sCombShadeA && (sCombShadeARgb || sPoly.list != L_OP);
    if (fogShadeA && sPoly.fog) {
        rec_fail(8);
        return;
    }
    if (sRecBuf.matGen != sPolyGen || sRecBuf.nm == 0) {
        RoomMat *mt;

        if (sRecBuf.nm == ROOM_MAX_M) {
            rec_fail(9);
            return;
        }
        mt = &sRecBuf.mats[sRecBuf.nm++];
        memset(mt, 0, sizeof(*mt));
        mt->hk = sPoly.hk;
        mt->hk.spec = 0;
        mt->textured = sPoly.tile != NULL;
        if (mt->textured) {
            mt->key = sPoly.texKey;
            mt->dynamic = sPoly.texDynamic;
        }
        mt->list = (u8) sPoly.list, mt->decal = (u8) sPoly.decal, mt->fog = (u8) sPoly.fog;
        mt->cull = (u8) ((sGeoMode & (GEO_CULL_FRONT | GEO_CULL_BACK)) >> 12);
        mt->alphaScale = sPoly.alphaScale;
        mt->fogColor = sFogColor;
        sRecBuf.matGen = sPolyGen;
    }
    m = sRecBuf.nm - 1;
    if (sRecBuf.nt == ROOM_MAX_T) {
        rec_fail(10);
        return;
    }
    for (k = 0; k < 3; k++) {
        const int vtx = sRecBuf.slotVtx[slot[k]];
        u32 h;
        int idx = -1;

        if (vtx < 0) {
            rec_fail(11);
            return;
        }
        if (fogShadeA && sRecBuf.vfog[vtx]) {
            rec_fail(16); /* a colour from the fog factor */
            return;
        }
        h = ((u32) vtx * 2654435761u ^ (u32) m * 40503u) >> (32 - ROOM_PBITS);
        for (; sRecBuf.phash[h] >= 0; h = (h + 1) & ((1 << ROOM_PBITS) - 1)) {
            const RoomPv *q = &sRecBuf.pv[sRecBuf.phash[h]];

            if (q->vtx == vtx && q->mat == m) {
                idx = sRecBuf.phash[h];
                break;
            }
        }
        if (idx < 0) {
            const Vert *p = &sVerts[slot[k]];
            RoomPv *q;

            if (sRecBuf.np == ROOM_MAX_P) {
                rec_fail(12);
                return;
            }
            idx = sRecBuf.np++;
            sRecBuf.phash[h] = (s16) idx;
            q = &sRecBuf.pv[idx];
            q->vtx = (u16) vtx, q->mat = (u16) m;
            if (sPoly.tile != NULL) {
                q->u = (p->s * sPoly.fs - sPoly.os) * sPoly.iw2;
                q->v = (p->t * sPoly.ft - sPoly.ot) * sPoly.ih2;
            } else {
                q->u = q->v = 0.0f;
            }
            if (sPoly.fog) {
                /* vertex_colors_fog's colours before the fog (f = 0), mixed in at each replay:
                   base * (1 - f), offset * (1 - f) + fog colour * f (untextured: into the base) */
                const u32 one = combine(p->argb & 0x00FFFFFF, 1.0f);
                const u32 zero = sPoly.tile != NULL ? combine(p->argb & 0x00FFFFFF, 0.0f) : 0;
                u32 base, offset, a = one >> 24;

                vertex_colors_fog(one, zero, sPoly.tile != NULL, 0.0f, &base, &offset);
                if (sPoly.list == L_OP) {
                    a = 0xFF;
                } else if (sPoly.alphaScale != 1.0f) {
                    a = (u32) (a * sPoly.alphaScale);
                }
                q->c0 = (a << 24) | (base & 0x00FFFFFF), q->c1 = offset & 0x00FFFFFF;
            } else {
                u32 base, offset;

                vertex_colors(p->argb, sPoly.tile != NULL, 0, &base, &offset);
                if (sPoly.list == L_OP) {
                    base |= 0xFF000000;
                } else if (sPoly.alphaScale != 1.0f) {
                    base = (base & 0x00FFFFFF) | ((u32) ((base >> 24) * sPoly.alphaScale) << 24);
                }
                q->c0 = base, q->c1 = offset;
            }
        }
        sRecBuf.tris[sRecBuf.nt * 3 + k] = (u16) idx;
    }
    sRecBuf.nt++;
}

static u32 room_sum(const Vtx_t *const *v, int n) {
    u32 s = 0;
    int i;

    for (i = 0; i < n; i++) {
        const u32 *w = (const u32 *) v[i];

        s = (s ^ w[0]) * 16777619u;
        s = (s ^ w[1]) * 16777619u;
        s = (s ^ w[2]) * 16777619u;
        s = (s ^ w[3]) * 16777619u;
    }
    return s;
}

/* Room memory over the budget: the least recently used recordings go */
static void room_make_room(u32 bytes) {
    while (sRoomBytes + bytes > ROOM_BUDGET) {
        RoomEntry *old = NULL;
        int i;

        for (i = 0; i < ROOM_KEYS; i++) {
            if (sRooms[i].bytes != 0 && &sRooms[i] != sRec && (old == NULL || sRooms[i].used < old->used)) {
                old = &sRooms[i];
            }
        }
        if (old == NULL) {
            return;
        }
        room_free(old);
    }
}

/* The list's end while recording: what it left, kept with the recording */
static void rec_end(void) {
    RoomEntry *e = sRec;
    const int nv = sRecBuf.nv, np = sRecBuf.np, nt = sRecBuf.nt, nm = sRecBuf.nm;
    int ntmem = 0, ntlut = 0, nvtx = 0, nc, i, k;
    const u32 *cmds[16];
    u32 bytes;
    u8 *mem;

    sRec = NULL;
    if (!sRecBad && sRoomForget[e->key / 2] != e->forgetGen) {
        sRecBad = 13; /* changed while it was drawn */
    }
    if (sRecBad || nt == 0) {
        sRoomWhy[sRecBad > 16 ? 17 : sRecBad]++;
        e->state = 2;
        e->retry = sRoomFrame + 300;
        sRoomStats[2]++;
        return;
    }
    for (i = 0; i < 512; i++) {
        ntmem += (sRecBuf.tmemW[i >> 5] >> (i & 31)) & 1;
    }
    for (i = 0; i < 256; i++) {
        ntlut += (sRecBuf.tlutW[i >> 5] >> (i & 31)) & 1;
    }
    /* the VTX commands that loaded the slots the list left loaded, each once, in order */
    for (i = 0; i < 16; i++) {
        const u32 *c = sRecBuf.slotCmd[i];

        if (c == NULL) {
            continue;
        }
        for (k = 0; k < nvtx && cmds[k] != c; k++) {
        }
        if (k == nvtx) {
            cmds[nvtx++] = c;
        }
    }
    for (i = 1; i < nvtx; i++) { /* by address: the order they came in */
        const u32 *c = cmds[i];

        for (k = i; k > 0 && cmds[k - 1] > c; k--) {
            cmds[k] = cmds[k - 1];
        }
        cmds[k] = c;
    }
    nc = (nt + ROOM_CHUNK - 1) / ROOM_CHUNK;
    bytes = (u32) (nc * sizeof(RoomChunk) + nt * 4 * sizeof(float) + nv * sizeof(Vtx_t *) + nm * sizeof(RoomMat) + np * sizeof(RoomPv) + ntmem * sizeof(RoomTmem) +
                   ntlut * sizeof(const u16 *) + nvtx * sizeof(u32 *) + nt * 3 * sizeof(u16) + ntlut * sizeof(u16) +
                   nv + 64);
    room_make_room(bytes);
    if ((mem = malloc(bytes)) == NULL) {
        e->state = 2;
        e->retry = sRoomFrame + 600;
        return;
    }
    /* the pointer-sized and float arrays first, then the 16- and 8-bit ones */
    e->chunks = (RoomChunk *) mem, mem += nc * sizeof(RoomChunk);
    e->planes = (float *) mem, mem += nt * 4 * sizeof(float);
    e->vsrc = (const Vtx_t **) mem, mem += nv * sizeof(Vtx_t *);
    e->mats = (RoomMat *) mem, mem += nm * sizeof(RoomMat);
    e->pv = (RoomPv *) mem, mem += np * sizeof(RoomPv);
    e->tmem = (RoomTmem *) mem, mem += ntmem * sizeof(RoomTmem);
    e->tlutSrc = (const u16 **) mem, mem += ntlut * sizeof(const u16 *);
    e->vtxCmds = (const u32 **) mem, mem += nvtx * sizeof(u32 *);
    e->tris = (u16 *) mem, mem += nt * 3 * sizeof(u16);
    e->tlutIdx = (u16 *) mem, mem += ntlut * sizeof(u16);
    e->vfog = mem;
    memcpy(e->vsrc, sRecBuf.vsrc, nv * sizeof(Vtx_t *));
    memcpy(e->vfog, sRecBuf.vfog, nv);
    memcpy(e->mats, sRecBuf.mats, nm * sizeof(RoomMat));
    memcpy(e->pv, sRecBuf.pv, np * sizeof(RoomPv));
    memcpy(e->tris, sRecBuf.tris, nt * 3 * sizeof(u16));
    memcpy(e->vtxCmds, cmds, nvtx * sizeof(u32 *));
    for (i = 0, k = 0; i < 512; i++) {
        if ((sRecBuf.tmemW[i >> 5] >> (i & 31)) & 1) {
            e->tmem[k].tmem = (u16) i, e->tmem[k].src = sTmemSrc[i];
            e->tmem[k].stride = sTmemStride[i], e->tmem[k].dxt = sTmemDxt[i];
            k++;
        }
    }
    for (i = 0, k = 0; i < 256; i++) {
        if ((sRecBuf.tlutW[i >> 5] >> (i & 31)) & 1) {
            e->tlutIdx[k] = (u16) i, e->tlutSrc[k] = sTlutSrc[i];
            k++;
        }
    }
    e->anyFog = 0;
    for (i = 0; i < nm; i++) {
        e->mats[i].id = 0x80000000u | (++sMatSerial << 1);
        e->anyFog |= e->mats[i].fog;
    }
    e->nv = nv, e->np = np, e->nt = nt, e->nm = nm, e->ntmem = ntmem, e->ntlut = ntlut, e->nvtx = nvtx, e->nc = nc;
    for (i = 0; i < nt; i++) {
        const Vtx_t *v0 = e->vsrc[e->pv[e->tris[i * 3]].vtx];
        const Vtx_t *v1 = e->vsrc[e->pv[e->tris[i * 3 + 1]].vtx];
        const Vtx_t *v2 = e->vsrc[e->pv[e->tris[i * 3 + 2]].vtx];
        const float ax = v1->ob[0] - v0->ob[0], ay = v1->ob[1] - v0->ob[1], az = v1->ob[2] - v0->ob[2];
        const float bx = v2->ob[0] - v0->ob[0], by = v2->ob[1] - v0->ob[1], bz = v2->ob[2] - v0->ob[2];
        float *pl = &e->planes[i * 4];

        pl[0] = ay * bz - az * by, pl[1] = az * bx - ax * bz, pl[2] = ax * by - ay * bx;
        pl[3] = -(pl[0] * v0->ob[0] + pl[1] * v0->ob[1] + pl[2] * v0->ob[2]);
    }
    for (i = 0; i < nc; i++) {
        RoomChunk *c = &e->chunks[i];
        int t;

        c->first = (u16) (i * ROOM_CHUNK);
        c->count = (u16) (nt - c->first < ROOM_CHUNK ? nt - c->first : ROOM_CHUNK);
        c->lo[0] = c->lo[1] = c->lo[2] = 1e30f;
        c->hi[0] = c->hi[1] = c->hi[2] = -1e30f;
        for (t = c->first * 3; t < (c->first + c->count) * 3; t++) {
            const Vtx_t *v = e->vsrc[e->pv[e->tris[t]].vtx];

            for (k = 0; k < 3; k++) {
                c->lo[k] = v->ob[k] < c->lo[k] ? v->ob[k] : c->lo[k];
                c->hi[k] = v->ob[k] > c->hi[k] ? v->ob[k] : c->hi[k];
            }
        }
    }
    room_state_get(&e->out);
    e->dep = sRecR, e->wr = sRecW;
    e->dep.seg = sRecSegs;
    e->epoch = dc_tex_epoch;
    e->sum = room_sum(e->vsrc, nv);
    e->bytes = bytes;
    sRoomBytes += bytes;
    e->used = sRoomFrame;
    e->state = 1;
}

/* The materials' textures again, after the texture cache may have moved them: FALSE if one
   cannot be had */
static int room_textures(RoomEntry *e, int all) {
    int i;

    for (i = 0; i < e->nm; i++) {
        RoomMat *m = &e->mats[i];
        DcTex tex;

        if (!m->textured || (!all && !m->dynamic)) {
            continue;
        }
        if (!dc_tex_get(&m->key, &tex)) {
            return 0;
        }
        if (m->hk.w != tex.vw || m->hk.h != tex.vh) {
            return 0; /* its coordinates' factors were the other size's */
        }
        if (m->hk.vram != tex.vram || m->hk.fmt != tex.fmt) {
            m->hk.vram = tex.vram, m->hk.fmt = tex.fmt;
            m->id = 0x80000000u | (++sMatSerial << 1); /* another header */
        }
        m->dynamic = tex.dynamic;
    }
    return 1;
}

/* The replay's per-frame data: each room vertex transformed (clip space, outcode, fog factor;
   projected when a drawn triangle needs it), each corner's PowerVR vertex when first drawn */
typedef struct {
    float x, y, z, w;
    u32 gen;   /* transformed for this replay (sReplayGen) */
    u32 cgen;  /* its outcode (clip) worked out */
    u32 pgen;  /* projected (iw, sx, sy) */
    u32 clip;
    float iw, sx, sy;
    u32 fa;    /* the shade alpha: the fog factor (0-255) */
} RoomV;
static RoomV sRV[ROOM_MAX_V] __attribute__((aligned(32)));
static pvr_vertex_t sRP[ROOM_MAX_P] __attribute__((aligned(32)));
static u32 sRPGen[ROOM_MAX_P], sReplayGen;

static void room_project(RoomV *r) {
    r->iw = 1.0f / r->w;
    r->sx = (r->x * r->iw * sVpScale[0] + sVpTrans[0]) * SCALE;
    r->sy = (-r->y * r->iw * sVpScale[1] + sVpTrans[1]) * SCALE;
    r->pgen = sReplayGen;
}

/* A point's outcode (see outcode) */
static inline u32 outcode4(float x, float y, float z, float w) {
    const float sx = x * sVpScale[0], sy = y * sVpScale[1];

    return (u32) (z + w < 0.0f) | (u32) (sx + (sVpTrans[0] - sScX0) * w < 0.0f) << 1 |
           (u32) ((sScX1 - sVpTrans[0]) * w - sx < 0.0f) << 2 | (u32) ((sVpTrans[1] - sScY0) * w - sy < 0.0f) << 3 |
           (u32) (sy + (sScY1 - sVpTrans[1]) * w < 0.0f) << 4 | (u32) (sx + (sVpTrans[0] - sGbX0) * w < 0.0f) << 5 |
           (u32) ((sGbX1 - sVpTrans[0]) * w - sx < 0.0f) << 6 | (u32) ((sVpTrans[1] - sGbY0) * w - sy < 0.0f) << 7 |
           (u32) (sy + (sGbY1 - sVpTrans[1]) * w < 0.0f) << 8;
}

/* Room vertex i in clip space (the matrix unit holding sMvp), its fog factor */
static inline __attribute__((always_inline)) RoomV *room_vertex(const RoomEntry *e, int i) {
    RoomV *r = &sRV[i];

    if (r->gen != sReplayGen) {
        const Vtx_t *v = e->vsrc[i];
        float x = v->ob[0], y = v->ob[1], z = v->ob[2], w = 1.0f;

        mat_trans_nodiv(x, y, z, w);
        r->x = x, r->y = y, r->z = z, r->w = w;
        r->gen = sReplayGen;
        if (e->anyFog) {
            if (e->vfog[i]) {
                float a = w > 0.0f ? z / w * sFogMul + sFogOff : 0.0f;

                a = a < 0.0f ? 0.0f : a > 255.0f ? 255.0f : a;
                r->fa = (u32) a;
            } else {
                r->fa = v->cn[3];
            }
        }
    }
    return r;
}

static inline __attribute__((always_inline)) u32 room_clipcode(RoomV *r) {
    if (r->cgen != sReplayGen) {
        r->clip = outcode4(r->x, r->y, r->z, r->w);
        r->cgen = sReplayGen;
    }
    return r->clip;
}

/* A corner's final colours: the fog mixed in, the list's alpha */
/* The RGB channels of c times k / 256 (k 0-256) */
static inline u32 rgb_scale(u32 c, u32 k) {
    return ((((c & 0x00FF00FF) * k) >> 8) & 0x00FF00FF) | ((((c >> 8) & 0x000000FF) * k) & 0x0000FF00);
}

static inline __attribute__((always_inline)) void room_colors(const RoomMat *m, const RoomPv *q, u32 *base,
                                                             u32 *offset) {
    if (m->fog) {
        const u32 fa = sRV[q->vtx].fa, f = fa + (fa >> 7), g = 256 - f; /* f: 0-256 */
        const u32 fog = rgb_scale(m->fogColor >> 8, f);

        if (m->textured) {
            *base = (q->c0 & 0xFF000000) | rgb_scale(q->c0, g);
            *offset = rgb_scale(q->c1, g) + fog;
        } else {
            *base = (q->c0 & 0xFF000000) | (rgb_scale(q->c0, g) + fog);
            *offset = 0;
        }
    } else {
        *base = q->c0, *offset = q->c1;
    }
}

static inline __attribute__((always_inline)) pvr_vertex_t *room_corner(const RoomEntry *e, int p) {
    pvr_vertex_t *pv = &sRP[p];

    if (sRPGen[p] != sReplayGen) {
        const RoomPv *q = &e->pv[p];
        const RoomMat *m = &e->mats[q->mat];
        RoomV *r = &sRV[q->vtx];

        if (r->pgen != sReplayGen) {
            room_project(r);
        }
        pv->x = r->sx, pv->y = r->sy;
        pv->z = m->decal ? r->iw * DECAL_BIAS : r->iw;
        pv->u = q->u, pv->v = q->v;
        {
            u32 base, offset;

            room_colors(m, q, &base, &offset);
            pv->argb = base, pv->oargb = offset;
        }
        sRPGen[p] = sReplayGen;
    }
    return pv;
}

/* A replayed triangle crossing the planes in `any`: clipped with its final attributes (the
   colours interpolated after the combiner, not before as for others: the same for its usual
   modulations), then drawn as one strip */
typedef struct {
    float x, y, z, w, u, v;
    u32 base, offset;
} RoomCV;

static void room_cv_lerp(RoomCV *o, const RoomCV *a, const RoomCV *b, float f) {
    int sh;

    o->x = a->x + (b->x - a->x) * f, o->y = a->y + (b->y - a->y) * f;
    o->z = a->z + (b->z - a->z) * f, o->w = a->w + (b->w - a->w) * f;
    o->u = a->u + (b->u - a->u) * f, o->v = a->v + (b->v - a->v) * f;
    o->base = o->offset = 0;
    for (sh = 0; sh < 32; sh += 8) {
        const float ba = (float) ((a->base >> sh) & 0xFF), bb = (float) ((b->base >> sh) & 0xFF);
        const float oa = (float) ((a->offset >> sh) & 0xFF), ob = (float) ((b->offset >> sh) & 0xFF);
        const int cb = (int) (ba + (bb - ba) * f + 0.5f), co = (int) (oa + (ob - oa) * f + 0.5f);

        o->base |= (u32) (cb < 0 ? 0 : cb > 255 ? 255 : cb) << sh;
        o->offset |= (u32) (co < 0 ? 0 : co > 255 ? 255 : co) << sh;
    }
}

/* A polygon of n corners (in strip order) out as draw_poly sends it: not depth-tested after
   depth-tested ones, held back (see sPend) */
static void room_poly_out(const RoomMat *m, pvr_vertex_t *const *pvs, int n) {
    const int list = m->list, pend = m->hk.depthcmp == PVR_DEPTHCMP_ALWAYS && sDepthSeen;
    HdrKey hk = m->hk;
    int k;

    for (k = 0; k < n; k++) {
        hk.spec |= pvs[k]->oargb != 0;
        pvs[k]->flags = k == n - 1 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
    }
    if (pend) {
        if (sPendN == PEND_POLYS || sPendVN + n > PEND_VERTS) {
            overlay_flush(1);
        }
        sPend[sPendN].hk = hk;
        sPend[sPendN].list = (u8) list;
        sPend[sPendN].n = (u8) n;
        sPend[sPendN].first = (u16) sPendVN;
        sPendN++;
        for (k = 0; k < n; k++) {
            sPendV[sPendVN++] = *pvs[k];
        }
        return;
    }
    emit_header(list, &hk);
    sLastHdrId[list] = 0;
    for (k = 0; k < n; k++) {
        emit(list, pvs[k]);
    }
}

static void room_clip(const RoomEntry *e, const RoomMat *m, const u16 *t, u32 any) {
    RoomCV store[2][CLIP_MAX], tri[3];
    const RoomCV *in[CLIP_MAX], *out[CLIP_MAX];
    float d[CLIP_MAX];
    int k, n = 3, plane, buf = 0;

    for (k = 0; k < 3; k++) {
        const RoomPv *q = &e->pv[t[k]];
        const RoomV *r = &sRV[q->vtx];

        tri[k].x = r->x, tri[k].y = r->y, tri[k].z = r->z, tri[k].w = r->w;
        tri[k].u = q->u, tri[k].v = q->v;
        room_colors(m, q, &tri[k].base, &tri[k].offset);
        in[k] = &tri[k];
    }
    for (plane = 0; plane < CLIP_PLANES; plane++) {
        RoomCV *dst = store[buf];
        int outside = 0, mm = 0;

        if (!(any & (1u << plane))) {
            continue;
        }
        for (k = 0; k < n; k++) {
            d[k] = plane_dist4(in[k]->x, in[k]->y, in[k]->z, in[k]->w, plane);
            outside += d[k] < 0.0f;
        }
        if (outside == 0) {
            continue;
        }
        if (outside == n) {
            sTrisDropped++;
            return;
        }
        for (k = 0; k < n; k++) {
            const int nk = (k + 1) % n;
            const int cin = d[k] >= 0.0f, nin = d[nk] >= 0.0f;

            if (cin) {
                dst[mm] = *in[k];
                out[mm] = &dst[mm];
                mm++;
            }
            if (cin != nin) {
                room_cv_lerp(&dst[mm], in[k], in[nk], d[k] / (d[k] - d[nk]));
                out[mm] = &dst[mm];
                mm++;
            }
        }
        for (k = 0; k < mm; k++) {
            in[k] = out[k];
        }
        n = mm;
        buf ^= 1;
    }
    sTrisClipped++;
    sTris++;
    {
        pvr_vertex_t pv[CLIP_MAX];
        pvr_vertex_t *pvs[CLIP_MAX];

        for (k = 0; k < n; k++) {
            const RoomCV *p = in[(k & 1) ? (k + 1) / 2 : (k == 0 ? 0 : n - k / 2)];
            const float iw = 1.0f / p->w;

            pv[k].x = (p->x * iw * sVpScale[0] + sVpTrans[0]) * SCALE;
            pv[k].y = (-p->y * iw * sVpScale[1] + sVpTrans[1]) * SCALE;
            pv[k].z = m->decal ? iw * DECAL_BIAS : iw;
            pv[k].u = p->u, pv[k].v = p->v;
            pv[k].argb = p->base, pv[k].oargb = p->offset;
            pvs[k] = &pv[k];
        }
        room_poly_out(m, pvs, n);
    }
}

/* The list drawn from its recording, and the state it leaves set */
static void room_replay(RoomEntry *e) {
    u32 guard;
    int i, c;
    float G[4], frontSign;

    sRoomStats[0]++;
    e->used = sRoomFrame;
    if (++sReplayGen == 0) {
        memset(sRPGen, 0, sizeof(sRPGen));
        sReplayGen = 1;
    }
    if (sMvpDirty) {
        mtx_mul(sMvp, sModel[sModelTop], sProj);
        sMvpDirty = 0;
    }
    if (sGbGen != sClipGen) {
        clip_state();
    }
    guard = sClipMask == CLIP_GUARD ? CLIP_GUARD : CLIP_SCREEN;
    strip_flush();
    {
        /* culled()'s determinant of a triangle's clip x, y, w is its plane (object space)
           dotted with G: the eye as the 3x3 minors of sMvp's x, y, w columns (Cauchy-Binet) */
        const float (*M)[4] = (const float (*)[4]) sMvp;
        int k;

        for (k = 0; k < 4; k++) {
            const int a = k == 0 ? 1 : 0, b = k <= 1 ? 2 : 1, d = k <= 2 ? 3 : 2;
            const float m = M[a][0] * (M[b][1] * M[d][3] - M[d][1] * M[b][3]) -
                            M[b][0] * (M[a][1] * M[d][3] - M[d][1] * M[a][3]) +
                            M[d][0] * (M[a][1] * M[b][3] - M[b][1] * M[a][3]);

            G[k] = (k & 1) ? -m : m;
        }
        frontSign = -(float) DC_CULL_SIGN * sVpScale[0] * sVpScale[1];
    }
    mat_load((const matrix_t *) sMvp);
    for (c = 0; c < e->nc; c++) {
        const RoomChunk *ch = &e->chunks[c];
        u32 cand = 0xFFFFFFFF, cor = 0;
        int k, need;

        for (k = 0; k < 8; k++) {
            float x = (k & 1) ? ch->hi[0] : ch->lo[0], y = (k & 2) ? ch->hi[1] : ch->lo[1];
            float z = (k & 4) ? ch->hi[2] : ch->lo[2], w = 1.0f;
            u32 code;

            mat_trans_nodiv(x, y, z, w);
            code = outcode4(x, y, z, w);
            cand &= code, cor |= code;
        }
        if (cand & CLIP_SCREEN) {
            sTrisDropped += ch->count; /* the box wholly outside one of the scissor's planes */
            continue;
        }
        need = (cor & (CLIP_SCREEN | guard)) != 0; /* else every triangle wholly inside */
    for (i = ch->first; i < ch->first + ch->count; i++) {
        const u16 *t = &e->tris[i * 3];
        const RoomPv *q0 = &e->pv[t[0]];
        const RoomMat *m = &e->mats[q0->mat];
        RoomV *p0, *p1, *p2;
        u32 any = 0;

        if (m->cull) {
            /* The winding on screen: the determinant's sign. As draw_poly culls after clipping
               (every corner then in front of the eye), without culled()'s w0 w1 w2, whose
               sign flips for a triangle crossing the near plane */
            const float *pl = &e->planes[i * 4];
            const float det = G[0] * pl[0] + G[1] * pl[1] + G[2] * pl[2] + G[3] * pl[3];

            if ((frontSign * det > 0.0f ? (m->cull & (GEO_CULL_FRONT >> 12)) : (m->cull & (GEO_CULL_BACK >> 12))) != 0) {
                sTrisCulled++;
                continue;
            }
        }
        const int tested = m->hk.depthcmp != PVR_DEPTHCMP_ALWAYS;
        pvr_vertex_t *v0, *v1, *v2;
        int list;
        u32 id;

        p0 = room_vertex(e, q0->vtx), p1 = room_vertex(e, e->pv[t[1]].vtx), p2 = room_vertex(e, e->pv[t[2]].vtx);
        if (need) {
            const u32 c0 = room_clipcode(p0), c1 = room_clipcode(p1), c2 = room_clipcode(p2);

            if (c0 & c1 & c2 & CLIP_SCREEN) {
                sTrisDropped++;
                continue;
            }
            any = (c0 | c1 | c2) & (tested ? guard : CLIP_SCREEN);
        }
        /* as triangle() */
        if (tested) {
            track_scissor();
            sGuardUsed |= guard == CLIP_GUARD;
        } else if (!sDepthSeen) {
            track_scissor();
        }
        if (tested) {
            if (sPendN != 0) {
                overlay_flush(0); /* the untested triangles before were the scene's */
            }
            sDepthSeen = 1;
        }
        if (any != 0) {
            room_clip(e, m, t, any);
            continue;
        }
        sTris++;
        v0 = room_corner(e, t[0]), v1 = room_corner(e, t[1]), v2 = room_corner(e, t[2]);
        if (!tested) {
            pvr_vertex_t *const pvs[3] = { v0, v1, v2 };

            room_poly_out(m, pvs, 3);
            continue;
        }
        list = m->list;
        id = m->id + ((v0->oargb | v1->oargb | v2->oargb) != 0);
        if (sLastHdrId[list] != id) {
            HdrKey hk = m->hk;

            hk.spec = (u8) (id & 1);
            emit_header(list, &hk);
            sLastHdrId[list] = id;
        }
        if (sBlockCount[list] + 3 <= sListCaps[list]) {
            typedef u32 __attribute__((may_alias)) Word;
            Word *d = (Word *) &sBlocks[list][sBlockCount[list]];
            int k;

            v0->flags = v1->flags = PVR_CMD_VERTEX;
            v2->flags = PVR_CMD_VERTEX_EOL;
            for (k = 0; k < 3; k++, d += 8) {
                const Word *s = (const Word *) (k == 0 ? v0 : k == 1 ? v1 : v2);

                d[0] = s[0], d[1] = s[1], d[2] = s[2], d[3] = s[3];
                d[4] = s[4], d[5] = s[5], d[6] = s[6], d[7] = s[7];
            }
            sBlockCount[list] += 3;
        }
    }
    }
    /* the state the list leaves */
    room_state_apply(&e->out, &e->wr);
    for (i = 0; i < e->ntmem; i++) {
        const RoomTmem *t = &e->tmem[i];

        sTmemSrc[t->tmem] = t->src, sTmemStride[t->tmem] = t->stride, sTmemDxt[t->tmem] = t->dxt;
    }
    for (i = 0; i < e->ntlut; i++) {
        sTlutSrc[e->tlutIdx[i]] = e->tlutSrc[i];
    }
    for (i = 0; i < e->nvtx; i++) {
        load_vertices(e->vtxCmds[i]);
    }
    sPoly.stateGen = 0;
}


#ifdef DC_ROOM_VERIFY
/* Debug (DC_CFLAGS=-DDC_ROOM_VERIFY): each replay checked against the list walked from the same
   state; the walk's output is kept, differences logged */
static void walk(const u32 *dl);
static void room_verify(RoomEntry *e, const u32 *sub) {
    static Blk *rb[L_COUNT];
    static int logged;
    static const void *tmemSrc[512], *tlutSrc[256];
    static u16 tmemStride[512], tmemDxt[512];
    RoomState st, outR, outW;
    Vert verts[16];
    HdrKey lastKey[L_COUNT];
    int lastValid[L_COUNT], c0[L_COUNT], nr[L_COUNT], l, pendN = sPendN, pendVN = sPendVN, depthSeen = sDepthSeen;
    u32 lastId[L_COUNT];

    for (l = 0; l < L_COUNT; l++) {
        if (rb[l] == NULL) {
            rb[l] = memalign(32, 8192 * sizeof(Blk));
        }
        c0[l] = sBlockCount[l], lastKey[l] = sLastKey[l], lastValid[l] = sLastKeyValid[l], lastId[l] = sLastHdrId[l];
    }
    room_state_get(&st);
    memcpy(tmemSrc, sTmemSrc, sizeof(tmemSrc)), memcpy(tmemStride, sTmemStride, sizeof(tmemStride));
    memcpy(tmemDxt, sTmemDxt, sizeof(tmemDxt)), memcpy(tlutSrc, sTlutSrc, sizeof(tlutSrc));
    memcpy(verts, sVerts, sizeof(verts));
    room_replay(e);
    room_state_get(&outR);
    for (l = 0; l < L_COUNT; l++) {
        nr[l] = sBlockCount[l] - c0[l];
        if (nr[l] > 8192) nr[l] = 8192;
        memcpy(rb[l], &sBlocks[l][c0[l]], nr[l] * sizeof(Blk));
        sBlockCount[l] = c0[l], sLastKey[l] = lastKey[l], sLastKeyValid[l] = lastValid[l], sLastHdrId[l] = lastId[l];
    }
    sPendN = pendN, sPendVN = pendVN, sDepthSeen = depthSeen;
    {
        RoomMask all;

        memset(&all, 0xFF, sizeof(all));
        room_state_apply(&st, &all);
    }
    memcpy(sTmemSrc, tmemSrc, sizeof(tmemSrc)), memcpy(sTmemStride, tmemStride, sizeof(tmemStride));
    memcpy(sTmemDxt, tmemDxt, sizeof(tmemDxt)), memcpy(sTlutSrc, tlutSrc, sizeof(tlutSrc));
    memcpy(sVerts, verts, sizeof(verts));
    for (l = 0; l < 16; l++) {
        sVertPvGen[l] = 0;
        sVerts[l].clip_gen = 0;
    }
    sPoly.stateGen = 0;
    sRoomOff = 1;
    walk(sub);
    sRoomOff = 0;
    room_state_get(&outW);
    for (l = 0; l < L_COUNT; l++) {
        const Blk *wb = &sBlocks[l][c0[l]];
        const int nw = sBlockCount[l] - c0[l];
        int a = 0, b = 0, nv = 0, bad = 0;

        while (a < nw && b < nr[l]) {
            const pvr_vertex_t *va = (const pvr_vertex_t *) &wb[a], *vb = (const pvr_vertex_t *) &rb[l][b];
            float dx, dy;

            if ((va->flags >> 29) != 7) { a++; continue; }
            if ((vb->flags >> 29) != 7) { b++; continue; }
            nv++;
            dx = va->x - vb->x, dy = va->y - vb->y;
            if (dx > 0.01f || dx < -0.01f || dy > 0.01f || dy < -0.01f || va->flags != vb->flags) {
                if (bad++ == 0 && logged < 200) {
                    logged++;
                    dc_log("verify: room %u list %d vertex %d: walked %08x %.2f %.2f %f, replayed %08x %.2f %.2f %f\n",
                           (unsigned int) e->key, l, nv, (unsigned int) va->flags, va->x, va->y, va->z,
                           (unsigned int) vb->flags, vb->x, vb->y, vb->z);
                }
            }
            a++, b++;
        }
        {
            int ra = 0, rbv = 0;

            for (; a < nw; a++) ra += (((const pvr_vertex_t *) &wb[a])->flags >> 29) == 7;
            for (; b < nr[l]; b++) rbv += (((const pvr_vertex_t *) &rb[l][b])->flags >> 29) == 7;
            if ((bad || ra || rbv) && logged < 200) {
                logged++;
                dc_log("verify: room %u list %d: %d vertices compared, %d differ; left walked %d, replayed %d "
                       "(frame %u, scissor %.0f %.0f %.0f %.0f, guard %d)\n",
                       (unsigned int) e->key, l, nv, bad, ra, rbv, (unsigned int) sRoomFrame, sScX0, sScY0, sScX1,
                       sScY1, sClipMask == CLIP_GUARD);
            }
        }
    }
    if (memcmp(&outR, &outW, sizeof(outR)) != 0 && logged < 200) {
        logged++;
        dc_log("verify: room %u: the state left differs\n", (unsigned int) e->key);
    }
}
#endif

/* A tagged G_DL: TRUE if replayed (the list is not to be walked); else perhaps recorded from
   now until it returns to `depth` */
static int room_call(u32 tag, const u32 *sub, int depth) {
    const u32 key = tag & (ROOM_KEYS - 1);
    RoomEntry *e = &sRooms[key];

    sRoomCalls++;
    if (sRec != NULL || tag >= ROOM_KEYS || sRoomOff) {
        return 0;
    }
    if (e->state == 1) {
        const int differs = room_state_differs(&e->in, &e->dep);

        if (DC_ROOM_LOG && differs && sRoomStats[3] < 4) {
            dc_log("room %u: state %d differs\n", (unsigned int) key, differs);
        }
        if (e->dl == sub && e->forgetGen == sRoomForget[key / 2] && !differs &&
            room_textures(e, e->epoch != dc_tex_epoch)) {
            e->epoch = dc_tex_epoch;
#ifdef DC_ROOM_VERIFY
            room_verify(e, sub);
#else
            room_replay(e);
#endif
            return 1;
        }
        if (e->forgetGen != sRoomForget[key / 2]) {
            sRoomStats[4]++;
        } else {
            sRoomStats[3]++;
        }
    } else if (e->state == 2 && sRoomFrame < e->retry) {
        return 0;
    }
    {
        /* recorded again and again within a few seconds: its state keeps changing */
        const u32 records = sRoomFrame - e->recordFrame < 240 ? e->records + 1 : 0;

        if (records >= 4) {
            room_free(e);
            e->state = 2;
            e->retry = sRoomFrame + 600;
            sRoomStats[2]++;
            return 0;
        }
        rec_begin(e, key, sub, depth);
        e->records = records;
        e->recordFrame = sRoomFrame;
    }
    return 0;
}

/* Once a frame: one recording's vertices checked against their contents when recorded */
static void room_frame(void) {
    int i;

    sRoomFrame++;
    if (sRec != NULL) {
        sRoomUnfinished++;
    }
    sRec = NULL; /* if the frame ended inside a list: not a whole recording */
    for (i = 0; i < ROOM_KEYS; i++) {
        RoomEntry *e = &sRooms[(sRoomCheck + i) & (ROOM_KEYS - 1)];

        if (e->state == 1) {
            if (e->forgetGen == sRoomForget[e->key / 2] && room_sum(e->vsrc, e->nv) != e->sum) {
                static int logged;

                if (logged++ < 8) {
                    dc_log("room %u: its vertices changed\n", (unsigned int) e->key);
                }
                sRoomStats[5]++;
                room_free(e);
            }
            sRoomCheck = (sRoomCheck + i + 1) & (ROOM_KEYS - 1);
            break;
        }
    }
    if (sRoomFrame % 120 == 0) {
        dc_log("rooms: %u replays, %u records, %u failed, %u state changes, %u forgotten, %u changed; %u KB\n",
               (unsigned int) sRoomStats[0], (unsigned int) sRoomStats[1], (unsigned int) sRoomStats[2],
               (unsigned int) sRoomStats[3], (unsigned int) sRoomStats[4], (unsigned int) sRoomStats[5],
               (unsigned int) (sRoomBytes / 1024));
        memset(sRoomStats, 0, sizeof(sRoomStats));
        if (DC_ROOM_LOG) {
            dc_log("rooms: failed by reason: %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u; unfinished %u\n",
                   sRoomWhy[0], sRoomWhy[1], sRoomWhy[2], sRoomWhy[3], sRoomWhy[4], sRoomWhy[5], sRoomWhy[6],
                   sRoomWhy[7], sRoomWhy[8], sRoomWhy[9], sRoomWhy[10], sRoomWhy[11], sRoomWhy[12], sRoomWhy[13],
                   sRoomWhy[14], sRoomWhy[15], sRoomWhy[16], sRoomWhy[17], sRoomUnfinished);
        }
    }
}

static void walk(const u32 *dl) {
    const u32 *stack[DL_DEPTH];
    int depth = 0, cmds = 0;
    u32 roomTag = 0; /* ROOM_TAG's w1 + 1, for the next command */

    while (dl != NULL && cmds++ < MAX_CMDS) {
        const u32 w0 = dl[0], w1 = dl[1];
        const u32 *cur = dl;
        const u32 tag = roomTag;

        dl += 2;
        roomTag = 0;
        if (sRec != NULL) {
            rec_cmd(w0, w1);
        }
        switch (w0 >> 24) {
            case F3D_VTX: case F3D_TRI1: case F3D_TRI4: case F3D_MTX: case F3D_POPMTX:
            case F3D_SETGEOMETRYMODE: case F3D_CLEARGEOMETRYMODE: case RDP_SETPRIMCOLOR:
            case RDP_SETENVCOLOR: case RDP_SETFOGCOLOR:
                break;
            default:
                sTexState++; /* see tile_texture */
                break;
        }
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
#ifdef DC_BENCH
                    if (tag != 0 && sRoomTimedDepth == 0) {
                        sRoomT0 = timer_ns_gettime64();
                        sRoomTimedDepth = depth + 1;
                    }
#endif
                    if (tag != 0 && depth < DL_DEPTH - 1 && room_call(tag - 1, sub, depth + 1)) {
#ifdef DC_BENCH
                        sRoomNs += timer_ns_gettime64() - sRoomT0;
                        sRoomTimedDepth = 0;
#endif
                        break; /* replayed */
                    }
                    stack[depth++] = dl;
                }
                dl = sub;
                break;
            }
            case F3D_ENDDL:
                if (sRec != NULL && depth == sRecDepth) {
                    rec_end();
                }
#ifdef DC_BENCH
                if (depth == sRoomTimedDepth) {
                    sRoomNs += timer_ns_gettime64() - sRoomT0;
                    sRoomTimedDepth = 0;
                }
#endif
                dl = depth > 0 ? stack[--depth] : NULL;
                break;
            case 0xC0: /* G_NOOP; bg.c's tag before a room's list */
                if (w0 == ROOM_TAG) {
                    if (sRec != NULL) {
                        rec_fail(14);
                    }
                    roomTag = w1 + 1;
                }
                break;
            case F3D_MOVEWORD:
                if ((w0 & 0xFF) == MW_SEGMENT) {
                    sSegments[(((w0 >> 8) & 0xFFFF) / 4) & 0x0F] = (w1 & 0x1FFFFFFF) ? (w1 | 0x80000000) : 0;
                } else if ((w0 & 0xFF) == MW_FOG) {
                    sFogMul = (float) (s16) (w1 >> 16);
                    sFogOff = (float) (s16) (w1 & 0xFFFF);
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
                            sClipGen++;
                            sVpTrans[k] = vp[4 + k] / 4.0f;
                        }
                    }
                }
                break;
            }
            case F3D_VTX:
                if (sRec != NULL) {
                    rec_vtx(cur);
                }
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
                sStateGen++;
                break;
            case F3D_CLEARGEOMETRYMODE:
                sGeoMode &= ~w1;
                sStateGen++;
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

                if (sRec != NULL) {
                    rec_tmem(tmem);
                }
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

                if (sRec != NULL) {
                    rec_tmem(tmem);
                }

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
                    if (sRec != NULL) {
                        rec_tlut(tmem - 256, count);
                    }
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
                sStateGen++;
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
            case RDP_TEXRECTFLIP: {
                /* As G_TEXRECT with the texture transposed: s steps down y (dsdx), t across x
                   (dtdy). Rotated text (front.c's folder tabs, setTextOrientation) */
                const float xh = ((w0 >> 12) & 0xFFF) / 4.0f, yh = (w0 & 0xFFF) / 4.0f;
                const float xl = ((w1 >> 12) & 0xFFF) / 4.0f, yl = (w1 & 0xFFF) / 4.0f;
                const Tile *tile = &sTiles[(w1 >> 24) & 7];
                const float s = (s16) (dl[1] >> 16) / 32.0f, t = (s16) (dl[1] & 0xFFFF) / 32.0f;
                const float dsdx = (s16) (dl[3] >> 16) / 1024.0f;
                float dtdy = (s16) (dl[3] & 0xFFFF) / 1024.0f;
                float x1 = xh;

                if (((sOtherH >> 20) & 3) == CYC_COPY) {
                    dtdy /= 4.0f; /* as G_TEXRECT: four texels a pixel across x, the edge inclusive */
                    x1 += 1.0f;
                }
                dl += 4;
                strip_flush();
                sRectFlip = 1;
                quad(xl, yl, x1, yh, tile, t, s, t + (x1 - xl) * dtdy, s + (yh - yl) * dsdx,
                     source_argb(0xFFFFFFFF));
                sRectFlip = 0;
                break;
            }
            case F3D_RDPHALF_1:
                sRdpHi = w1;
                if (sRdpCount == 0 && ((w1 >> 24) & 0x38) == 0x08) {
                    const u32 c = (w1 >> 24) & 7;

                    sRdpNeed = 4 + ((c & 4) ? 8 : 0) + ((c & 2) ? 8 : 0) + ((c & 1) ? 2 : 0);
                }
                break;
            case F3D_RDPHALF_CONT:
            case F3D_RDPHALF_2: /* the command's last double word */
                if (sRdpNeed != 0) {
                    sRdp[sRdpCount * 2] = sRdpHi;
                    sRdp[sRdpCount * 2 + 1] = w1;
                    if (++sRdpCount == sRdpNeed) {
                        strip_flush();
                        rdp_triangle();
                        sRdpCount = sRdpNeed = 0;
                    }
                }
                break;
            case RDP_SETENVCOLOR:
                sEnv = w1;
                sStateGen++;
                break;
            case RDP_SETFOGCOLOR:
                sFogColor = w1;
                sStateGen++;
                break;
            case RDP_SETCOMBINE:
                sCombW0 = w0;
                sCombW1 = w1;
                sStateGen++;
                break;
            case RDP_SETPRIMCOLOR:
                sPrim = w1;
                sStateGen++;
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
            case RDP_SETSCISSOR:
                strip_flush();
                sScX0 = ((w0 >> 12) & 0xFFF) / 4.0f, sScY0 = (w0 & 0xFFF) / 4.0f;
                sScX1 = ((w1 >> 12) & 0xFFF) / 4.0f, sScY1 = (w1 & 0xFFF) / 4.0f;
                sClipGen++;
                break;
            case RDP_FILLRECT: {
                /* Over the Z buffer: nothing to draw. A fill of the colour buffer over most of
                   the screen: the background colour. Otherwise a quad (fill mode: the fill
                   colour, inclusive edges; else the combiner's colour) */
                const float x1 = ((w0 >> 12) & 0xFFF) / 4.0f, y1 = (w0 & 0xFFF) / 4.0f;
                const float x0 = ((w1 >> 12) & 0xFFF) / 4.0f, y0 = (w1 & 0xFFF) / 4.0f;
                const int fill = ((sOtherH >> 20) & 3) == CYC_FILL;

                if ((sCimg & 0x1FFFFFFF) == (sZimg & 0x1FFFFFFF)) {
                    break; /* the depth buffer's clear (set as a physical address, or virtual) */
                }
                strip_flush();
                if (fill && x1 - x0 >= 300.0f && y1 - y0 >= 200.0f) {
                    sBgArgb = fill_argb(sFillColor);
                    pvr_set_bg_color(((fill_argb(sFillColor) >> 16) & 0xFF) / 255.0f,
                                     ((fill_argb(sFillColor) >> 8) & 0xFF) / 255.0f,
                                     (fill_argb(sFillColor) & 0xFF) / 255.0f);
                } else {
                    if (fill && !sDepthSeen && sClearN < MAX_CLEARS) {
                        /* a clear: not something drawn past the main view (guard_frame_end) */
                        const ScRect r = { x0 > sScX0 ? x0 : sScX0, y0 > sScY0 ? y0 : sScY0,
                                           x1 + 1.0f < sScX1 ? x1 + 1.0f : sScX1, y1 + 1.0f < sScY1 ? y1 + 1.0f : sScY1 };

                        sClears[sClearN].r = r;
                        sClears[sClearN].argb = fill_argb(sFillColor);
                        sClearN++;
                        sNoTrack = 1;
                    }
                    quad(x0, y0, x1 + (fill ? 1.0f : 0.0f), y1 + (fill ? 1.0f : 0.0f), NULL, 0, 0, 0, 0,
                         fill ? fill_argb(sFillColor) : source_argb(0xFFFFFFFF));
                    sNoTrack = 0;
                }
                break;
            }
            default:
                break;
        }
    }
}

/* A graphics task (osSpTaskStartGo): its list is task->t.data_ptr, drawn as one frame */
/* The state a frame's display list starts in */
static void frame_begin(void) {
    int l;

    memset(sSegments, 0, sizeof(sSegments));
    mtx_ident(sProj);
    mtx_ident(sModel[0]);
    sModelTop = 0;
    sMvpDirty = 1;
    sGeoMode = 0;
    sStateGen++;
    sVpScale[0] = 160.0f, sVpScale[1] = 120.0f, sVpScale[2] = 511.0f;
    sVpTrans[0] = 160.0f, sVpTrans[1] = 120.0f, sVpTrans[2] = 511.0f;
    sTris = sTrisDropped = sTrisCulled = sTrisClipped = 0;
    sDepthSeen = 0;
    sPoly.stateGen = 0;
    sOverlayZ = OVERLAY_Z;
    sTexOn = 0;
    sTexMisses = 0;
    memset(sTlutSrc, 0, sizeof(sTlutSrc));
    sCombKeyTwo = 0xFFFFFFFF;
    for (l = 0; l < L_COUNT; l++) {
        sBlockCount[l] = 0;
        sLastKeyValid[l] = 0;
        sLastHdrId[l] = 0;
    }
    dc_tex_new_frame();
    room_frame();

    sStrip.rows = 0;
    sRdpCount = sRdpNeed = 0;
    sScX0 = sScY0 = 0.0f;
    sScX1 = 640.0f / sScale, sScY1 = 480.0f / sScale;
    sClipGen++;
}

/* The retraces each frame is shown for at least: 2, 30 fps (with the game's own limit in
   boss.c, fixups.py's boss_frame_limit) */
#ifndef DC_FRAME_VBLANKS
#define DC_FRAME_VBLANKS 2
#endif

/* The retraces counted, the flips (a new scene shown) and the retrace of the last, by a
   vblank handler after KallistiOS's own (which flips) */
static volatile size_t sVbl, sFlips, sFlipVbl;
static volatile uint64_t sVblUs; /* the last retrace's time */

static void frame_vblank(uint32_t code, void *data) {
    static size_t lastFc;
    pvr_stats_t st;

    (void) code;
    (void) data;
    pvr_get_stats(&st);
    sVblUs = timer_us_gettime64();
    sVbl = st.vbl_count;
    if (st.frame_count != lastFc) {
        lastFc = st.frame_count;
        sFlips++;
        sFlipVbl = st.vbl_count;
    }
    genwait_wake_all((const void *) &sVbl);
    thd_schedule(true); /* the woken thread runs on the interrupt's return, as pvr_irq.c does */
}

/* The lists are sent to the PowerVR by a thread of their own (send_thread), at an even pace:
   a scene once the last one has been on screen for DC_FRAME_VBLANKS - 1 retraces, at a
   retrace's start, drawn in time to be flipped in at the next one, so each is shown that many
   retraces (the game's frames are as long: boss.c's limit, fixups.py). Sent as soon as it
   was ready, a frame whose logic and display list ended either side of a retrace was shown
   for one and the next for three; sent later in a retrace, its drawing could end past the
   next one, a retrace late. Waiting on the scheduler's thread (dc_gfx_run_task's) held up
   the game's retrace messages and its next task. Two sets of lists: the next frame's are
   made while the last ones wait */
static Blk *sSets[2][L_COUNT];
static int sSendCount[2][L_COUNT];
static int sSet; /* the set being made */
static semaphore_t sSetFree[2], sSendReq;
static volatile uint64_t sSendWait, sSendTime; /* summed until the timing report takes them */
static volatile size_t sScenes; /* scenes sent */

static void *send_thread(void *param) {
    int set = 0, l;
    size_t sent = 0;

    (void) param;
    for (;;) {
        uint64_t t0, t1;
        size_t v0;

        sem_wait(&sSendReq);
        t0 = timer_us_gettime64();
        pvr_wait_ready();
        v0 = sVbl;
        if (DC_FRAME_VBLANKS > 1) {
            /* the last one flipped in, then a retrace's start DC_FRAME_VBLANKS - 1 after it
               (within 2 ms of it); at most 8 retraces' wait */
            while (sFlips < sent && sVbl - v0 < 8) {
                genwait_wait((void *) &sVbl, "frame pace", 20);
            }
            while ((sVbl - sFlipVbl < DC_FRAME_VBLANKS - 1 || timer_us_gettime64() - sVblUs > 2000) && sVbl - v0 < 8) {
                genwait_wait((void *) &sVbl, "frame pace", 20); /* woken at the retrace */
            }
        }
        sent = sFlips + 1;
        t1 = timer_us_gettime64();
        pvr_scene_begin();
        for (l = 0; l < L_COUNT; l++) {
            pvr_list_begin(sListIds[l]);
            if (sSendCount[set][l] != 0) {
                pvr_prim(sSets[set][l], sSendCount[set][l] * 32); /* the whole list in one store-queue copy */
            }
            pvr_list_finish();
        }
        pvr_scene_finish();
        sScenes++;
        sSendWait += t1 - t0;
        sSendTime += timer_us_gettime64() - t1;
        sem_signal(&sSetFree[set]);
        set ^= 1;
    }
    return NULL;
}

/* The frame rate counter: the frames a second over the last half second, in the screen's top
   left corner over everything (translucent list, in front of any depth the scene and the
   overlays use), in a 3x5 pixel font drawn as untextured rectangles. DC_FPS=0 removes it */
#ifndef DC_FPS
#define DC_FPS 1
#endif
#define FPS_Z 100000.0f
#define FPS_PX 3.0f /* a font pixel's size on the 640x480 screen */
static void fps_rect(float x0, float y0, float x1, float y1, float z, u32 argb) {
    int k;

    for (k = 0; k < 4; k++) {
        pvr_vertex_t pv;

        pv.flags = k == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        pv.x = (k & 1) ? x1 : x0;
        pv.y = (k & 2) ? y1 : y0;
        pv.z = z;
        pv.u = pv.v = 0.0f;
        pv.argb = argb;
        pv.oargb = 0;
        emit(L_TR, &pv);
    }
}

static void fps_overlay(uint64_t now) {
    /* The glyphs' rows, top first, 3 bits each (bit 2 the left column) */
    static const u8 font[14][5] = {
        { 7, 5, 5, 5, 7 }, { 2, 6, 2, 2, 7 }, { 7, 1, 7, 4, 7 }, { 7, 1, 7, 1, 7 }, { 5, 5, 7, 1, 1 },
        { 7, 4, 7, 1, 7 }, { 7, 4, 7, 5, 7 }, { 7, 1, 1, 1, 1 }, { 7, 5, 7, 5, 7 }, { 7, 5, 7, 1, 7 },
        { 0, 0, 0, 0, 2 }, /* . */ { 7, 4, 7, 4, 4 }, /* F */ { 7, 5, 7, 4, 4 }, /* P */ { 7, 4, 7, 1, 7 } /* S */
    };
    static uint64_t last, sum;
    static u32 n, fps10; /* frames a second, times 10 */
    u8 text[8];
    int len = 0, i, row, col, runs = 0;
    float x;
    HdrKey hk;

    if (last != 0) {
        sum += now - last;
        n++;
        if (sum >= 500000) {
            fps10 = (u32) ((n * 10000000ull + sum / 2) / sum);
            sum = 0, n = 0;
        }
    }
    last = now;
    if (fps10 == 0) {
        return;
    }
    if (fps10 >= 1000) {
        text[len++] = fps10 / 1000 % 10;
    }
    if (fps10 >= 100) {
        text[len++] = fps10 / 100 % 10;
    }
    text[len++] = fps10 / 10 % 10;
    text[len++] = 10;
    text[len++] = fps10 % 10;
    text[len++] = 255; /* a space */
    text[len++] = 11, text[len++] = 12;
    text[len++] = 13;
    for (i = 0; i < len; i++) {
        if (text[i] != 255) {
            for (row = 0; row < 5; row++) {
                runs += font[text[i]][row] == 5 ? 2 : font[text[i]][row] != 0;
            }
        }
    }
    if (sBlockCount[L_TR] + 2 + 4 * (runs + 1) > sListCaps[L_TR]) {
        return;
    }
    memset(&hk, 0, sizeof(hk));
    hk.depthcmp = PVR_DEPTHCMP_GEQUAL;
    hk.zwrite = 1;
    hk.bsrc = PVR_BLEND_SRCALPHA;
    hk.bdst = PVR_BLEND_INVSRCALPHA;
    emit_header(L_TR, &hk);
    x = 24.0f;
    fps_rect(x - FPS_PX, 20.0f - FPS_PX, x + (len * 4 - 1) * FPS_PX + FPS_PX, 20.0f + 6 * FPS_PX, FPS_Z, 0x90000000);
    for (i = 0; i < len; i++, x += 4 * FPS_PX) {
        if (text[i] == 255) {
            continue;
        }
        for (row = 0; row < 5; row++) {
            const float y = 20.0f + row * FPS_PX;
            const u8 bits = font[text[i]][row];

            for (col = 0; col < 3;) {
                int end;

                if (!(bits & (4 >> col))) {
                    col++;
                    continue;
                }
                for (end = col; end < 3 && (bits & (4 >> end)); end++) {
                }
                fps_rect(x + col * FPS_PX, y, x + end * FPS_PX, y + FPS_PX, FPS_Z + 1.0f,
                         fps10 >= 295 ? 0xFF60FF60 : fps10 >= 200 ? 0xFFFFE040 : 0xFFFF5050);
                col = end;
            }
        }
    }
}

void dc_gfx_run_task(OSTask *task) {
    static u32 frame;
    /* Timing (microseconds, summed over the frames between two reports): the time from one
       frame's start to the next's (the frame period), the display list's interpretation (with
       the wait for a free set of lists), the sending thread's wait (the PowerVR, the pace)
       and its submission */
    static uint64_t tPrev, sumPeriod, sumWalk, sumWait, sumSubmit;
    static u32 nTimed;
    const uint64_t t0 = timer_us_gettime64();
    uint64_t t1;
    const u32 *dl = resolve((u32) task->t.data_ptr);
    int l;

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
        vblank_handler_add(frame_vblank, NULL);
        for (l = 0; l < L_COUNT; l++) {
            sSets[0][l] = memalign(32, sListCaps[l] * sizeof(Blk));
            sSets[1][l] = memalign(32, sListCaps[l] * sizeof(Blk));
        }
        sem_init(&sSetFree[0], 1);
        sem_init(&sSetFree[1], 1);
        sem_init(&sSendReq, 0);
        {
            kthread_attr_t attr;

            memset(&attr, 0, sizeof(attr));
            attr.prio = PRIO_DEFAULT - 1; /* above every game thread (thread.c's kos_prio) */
            attr.label = "pvr send";
            thd_create_ex(&attr, send_thread, NULL);
        }
        sInited = 1;
    }
    /* this frame's set of lists, once the sending thread is done with it */
    sem_wait(&sSetFree[sSet]);
    if (dc_tex_frees_pending()) {
        /* textures about to be freed (their VRAM given to others): the last scene sent and
           drawn first (flipped in), as it may still use them */
        const size_t v0 = sVbl;

        sem_wait(&sSetFree[sSet ^ 1]);
        sem_signal(&sSetFree[sSet ^ 1]);
        while (sFlips < sScenes && sVbl - v0 < 8) {
            genwait_wait((void *) &sVbl, "texture free", 20);
        }
    }
    for (l = 0; l < L_COUNT; l++) {
        sBlocks[l] = sSets[sSet][l];
    }
    frame_begin();
#ifdef DC_BENCH
    /* benchmark: the walk without interrupts, its time without other threads'. On the 300th
       frame of the mission (DC_AUTOPAD=11), the same list walked 30 times over: its average */
    {
        const irq_mask_t irqs = irq_disable();
        uint64_t tb;
        extern s32 current_menu;
        static uint64_t missionStart;
        static int benched;

        if (current_menu == 11 && missionStart == 0) {
            missionStart = timer_ms_gettime64();
        }
        if (missionStart != 0 && !benched && timer_ms_gettime64() - missionStart > 45000) {
            int pass;

            benched = 1;
            for (pass = 0; pass < 2; pass++) {
            uint64_t sum = 0, mn = ~0ull;
            int r;
            u32 tris = 0, clipped = 0, dropped = 0, culled = 0, blocks[L_COUNT] = { 0, 0, 0 };

            sRoomOff = pass == 0; /* the rooms walked, then replayed */
            sRoomNs = 0;
            memset(sRoomStats, 0, sizeof(sRoomStats));
            sRoomCalls = 0;
            for (r = 0; r < 30; r++) {
                uint64_t ta, d;

                irq_restore(irqs); /* a moment for the timer's interrupt: its count wraps */
                irq_disable();
                ta = timer_us_gettime64();

                walk(dl);
                strip_flush();
                overlay_flush(1);
                guard_frame_end();
                d = timer_us_gettime64() - ta;
                sum += d;
                mn = d < mn ? d : mn;
                tris = sTris, clipped = sTrisClipped, dropped = sTrisDropped, culled = sTrisCulled;
                blocks[0] = sBlockCount[0], blocks[1] = sBlockCount[1], blocks[2] = sBlockCount[2];
                if (r == 29) {
                    /* the lists walked against the lists replayed: their vertices in order */
                    static Blk *saved[L_COUNT];
                    static int savedN[L_COUNT];
                    int l;

                    for (l = 0; l < L_COUNT; l++) {
                        if (pass == 0) {
                            saved[l] = malloc(sBlockCount[l] * sizeof(Blk) + 32);
                            if (saved[l] != NULL) {
                                memcpy(saved[l], sBlocks[l], sBlockCount[l] * sizeof(Blk));
                            }
                            savedN[l] = sBlockCount[l];
                        } else if (saved[l] != NULL) {
                            int a = 0, b = 0, nv = 0, same = 0, pos = 0, col = 0, ha = 0, hb = 0;

                            while (a < savedN[l] && b < sBlockCount[l]) {
                                const pvr_vertex_t *va = (const pvr_vertex_t *) &saved[l][a];
                                const pvr_vertex_t *vb = (const pvr_vertex_t *) &sBlocks[l][b];

                                if ((va->flags >> 29) != 7) { a++, ha++; continue; } /* headers: skipped */
                                if ((vb->flags >> 29) != 7) { b++, hb++; continue; }
                                nv++;
                                if (memcmp(va, vb, 32) == 0) {
                                    same++;
                                } else if (va->x != vb->x || va->y != vb->y || va->z != vb->z || va->u != vb->u ||
                                           va->v != vb->v || va->flags != vb->flags) {
                                    if (pos++ < 4) {
                                        dc_log("bench: list %d vertex %d: %08x %f %f %f %f %f | %08x %f %f %f %f %f\n", l, nv,
                                               (unsigned int) va->flags, va->x, va->y, va->z, va->u, va->v,
                                               (unsigned int) vb->flags, vb->x, vb->y, vb->z, vb->u, vb->v);
                                    }
                                } else {
                                    int sh, big = 0;

                                    for (sh = 0; sh < 32; sh += 8) {
                                        const int d1 = (int) ((va->argb >> sh) & 255) - (int) ((vb->argb >> sh) & 255);
                                        const int d2 = (int) ((va->oargb >> sh) & 255) - (int) ((vb->oargb >> sh) & 255);

                                        big |= d1 > 2 || d1 < -2 || d2 > 2 || d2 < -2;
                                    }
                                    col += big;
                                    if (big && col <= 4) {
                                        dc_log("bench: list %d vertex %d colours %08x %08x | %08x %08x\n", l, nv,
                                               (unsigned int) va->argb, (unsigned int) va->oargb,
                                               (unsigned int) vb->argb, (unsigned int) vb->oargb);
                                    }
                                }
                                a++, b++;
                            }
                            dc_log("bench: list %d: %d vertices, %d identical, %d moved, %d colours off by > 2; "
                                   "headers %d / %d; left %d / %d\n",
                                   l, nv, same, pos, col, ha, hb, savedN[l] - a, sBlockCount[l] - b);
                        }
                    }
                }
                frame_begin();
            }
            dc_log("bench: rooms %u us a frame; %u lists, %u replays, %u records, %u failed, %u state changes\n",
                   (unsigned int) (sRoomNs / 30000), (unsigned int) sRoomCalls / 30, (unsigned int) sRoomStats[0] / 30,
                   (unsigned int) sRoomStats[1], (unsigned int) sRoomStats[2], (unsigned int) sRoomStats[3]);
            dc_log("bench: frozen frame%s %u us avg, %u min (%u triangles, %u clipped, %u dropped, %u culled; "
                   "blocks %u %u %u)\n",
                   pass == 0 ? " (rooms walked)" : "", (unsigned int) (sum / 30), (unsigned int) mn,
                   (unsigned int) tris, (unsigned int) clipped, (unsigned int) dropped, (unsigned int) culled,
                   (unsigned int) blocks[0], (unsigned int) blocks[1], (unsigned int) blocks[2]);
            }
#ifndef DC_ROOMS_OFF
            sRoomOff = 0;
#endif
        }
        tb = timer_us_gettime64();
#endif
    walk(dl);
    strip_flush();
    overlay_flush(1);
    guard_frame_end();
    if (DC_FPS) {
        fps_overlay(t0);
    }
#ifdef DC_BENCH
        {
            static uint64_t sum;
            static u32 nb;

            sum += timer_us_gettime64() - tb;
            irq_restore(irqs);
            if (++nb == 240) {
                dc_log("bench: walk %u us\n", (unsigned int) (sum / nb));
                sum = 0, nb = 0;
            }
        }
    }
#endif
    t1 = timer_us_gettime64();

    /* the lists to the sending thread; this set's buffers are kept until they are sent */
    for (l = 0; l < L_COUNT; l++) {
        sSendCount[sSet][l] = sBlockCount[l];
    }
    sem_signal(&sSendReq);
    sSet ^= 1;
    if (tPrev != 0) {
        sumPeriod += t0 - tPrev;
        sumWalk += t1 - t0;
        sumWait += sSendWait; /* the sending thread's, since the last frame */
        sumSubmit += sSendTime;
        sSendWait = sSendTime = 0;
        nTimed++;
    }
    tPrev = t0;
    {
        extern void dc_prof_frame(void); /* dc/src/dc_prof.c: nothing unless DC_PROF */

        dc_prof_frame();
    }

    frame++;
    if (frame % 120 == 0 && nTimed != 0) {
        dc_log("gfx time: %u.%u ms a frame (%u.%u fps): display list %u.%u ms, send wait %u.%u ms, "
               "submission %u.%u ms\n",
               (unsigned int) (sumPeriod / nTimed / 1000), (unsigned int) (sumPeriod / nTimed / 100 % 10),
               (unsigned int) (nTimed * 1000000ull / sumPeriod), (unsigned int) (nTimed * 10000000ull / sumPeriod % 10),
               (unsigned int) (sumWalk / nTimed / 1000), (unsigned int) (sumWalk / nTimed / 100 % 10),
               (unsigned int) (sumWait / nTimed / 1000), (unsigned int) (sumWait / nTimed / 100 % 10),
               (unsigned int) (sumSubmit / nTimed / 1000), (unsigned int) (sumSubmit / nTimed / 100 % 10));
        {
            extern u32 dc_tex_calls, dc_tex_convs, dc_tex_sums, dc_tex_flushes;
            extern uint64_t dc_tex_us, dc_tex_conv_us, dc_tex_sum_us;

            if (DC_PERF_DETAIL) dc_log("tex time: %u calls/frame %u us/frame, %u conversions %u us, %u checksums %u us, %u flushes, cache %d\n",
                   (unsigned int) (dc_tex_calls / nTimed), (unsigned int) (dc_tex_us / nTimed),
                   (unsigned int) dc_tex_convs, (unsigned int) (dc_tex_conv_us / nTimed),
                   (unsigned int) dc_tex_sums, (unsigned int) (dc_tex_sum_us / nTimed), (unsigned int) dc_tex_flushes, dc_tex_count());
            if (DC_PERF_DETAIL) dc_log("dl parts: vertices %u us\n", (unsigned int) (pfVtx / nTimed / 1000));
            if (DC_PERF_DETAIL) dc_log("dl parts: %u raw RDP triangles %u us, %u rectangles %u us\n", (unsigned int) (pfRdpN / nTimed),
                   (unsigned int) (pfRdp / nTimed / 1000), (unsigned int) (pfRectN / nTimed), (unsigned int) (pfRect / nTimed / 1000));
            pfVtx = pfRdp = pfRdpN = pfRect = pfRectN = 0;
            dc_tex_calls = dc_tex_convs = dc_tex_sums = dc_tex_flushes = 0;
            dc_tex_us = dc_tex_conv_us = dc_tex_sum_us = 0;
        }
        sumPeriod = sumWalk = sumWait = sumSubmit = 0;
        nTimed = 0;
    }
    if (frame == 30 || frame % 120 == 0) {
        dc_log("gfx frame %u: %u triangles (%d/%d/%d blocks op/pt/tr), %u clipped, %u dropped, %u culled, %u without "
               "their texture\n",
               (unsigned int) frame, (unsigned int) sTris, sBlockCount[L_OP], sBlockCount[L_PT], sBlockCount[L_TR],
               (unsigned int) sTrisClipped, (unsigned int) sTrisDropped, (unsigned int) sTrisCulled,
               (unsigned int) sTexMisses);
    }
}
