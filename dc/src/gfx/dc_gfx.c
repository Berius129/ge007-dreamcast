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
 * matrix stack, the 16-vertex buffer transformed to clip space, the viewport. Triangles go
 * to the opaque list with depth 1/w. So far: vertex colours (or flat grey under lighting), no
 * textures, triangles behind the eye dropped rather than clipped.
 */
#include "../ultra/dc_ultra.h"
#include <dc/pvr.h>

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
#define GEO_SHADE 0x00000004
#define GEO_LIGHTING 0x00020000

#define DL_DEPTH 18
#define MTX_DEPTH 16
#define MAX_CMDS 400000
#define SCALE 2.0f /* 320x240 -> 640x480 */

typedef struct {
    float x, y, z, w; /* clip space */
    u32 argb;
} Vert;

static u32 sSegments[16];
static float sProj[4][4];
static float sModel[MTX_DEPTH][4][4];
static int sModelTop;
static float sMvp[4][4];
static int sMvpDirty;
static Vert sVerts[32];
static float sVpScale[3], sVpTrans[3];
static u32 sGeoMode, sPrim = 0xFFFFFFFF, sFillColor, sCimg, sZimg;
static u32 sTris, sTrisDropped;
static int sInited;
static pvr_poly_hdr_t sHdr;

/* A list address as a pointer, or NULL if it does not point into RAM */
static const void *resolve(u32 addr) {
    if ((addr & 0xFF000000) == 0x8C000000 || (addr & 0xFF000000) == 0xAC000000) {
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
        if (sGeoMode & GEO_LIGHTING) {
            o->argb = 0xFFA0A0A0; /* normals in cn: lighting comes later */
        } else if (sGeoMode & GEO_SHADE) {
            o->argb = 0xFF000000 | ((u32) v->cn[0] << 16) | ((u32) v->cn[1] << 8) | v->cn[2];
        } else {
            o->argb = 0xFF000000 | (sPrim >> 8);
        }
    }
}

static void triangle(int a, int b, int c) {
    const Vert *v[3] = { &sVerts[a & 15], &sVerts[b & 15], &sVerts[c & 15] };
    pvr_vertex_t pv;
    int k;

    for (k = 0; k < 3; k++) {
        if (v[k]->w <= 0.01f) {
            sTrisDropped++; /* behind the eye: no clipping yet */
            return;
        }
    }
    sTris++;
    for (k = 0; k < 3; k++) {
        const float iw = 1.0f / v[k]->w;

        pv.flags = k == 2 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        pv.x = (v[k]->x * iw * sVpScale[0] + sVpTrans[0]) * SCALE;
        pv.y = (-v[k]->y * iw * sVpScale[1] + sVpTrans[1]) * SCALE;
        pv.z = iw;
        pv.u = pv.v = 0.0f;
        pv.argb = v[k]->argb;
        pv.oargb = 0;
        pvr_prim(&pv, sizeof(pv));
    }
}

/* A fill colour (two RGBA5551 pixels) as ARGB8888 */
static u32 fill_argb(u32 c) {
    const u32 p = c >> 16;

    return 0xFF000000 | ((p >> 11 & 31) << 19) | ((p >> 6 & 31) << 11) | ((p >> 1 & 31) << 3);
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
            case F3D_MOVEMEM:
                if (((w0 >> 16) & 0xFF) == MV_VIEWPORT) {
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
            case F3D_VTX:
                load_vertices(cur);
                break;
            case F3D_TRI1:
                triangle(((w1 >> 16) & 0xFF) / 10, ((w1 >> 8) & 0xFF) / 10, (w1 & 0xFF) / 10);
                break;
            case F3D_TRI4: {
                int k;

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
            case RDP_SETPRIMCOLOR:
                sPrim = w1;
                break;
            case RDP_SETFILLCOLOR:
                sFillColor = w1;
                break;
            case RDP_SETCIMG:
                sCimg = w1;
                break;
            case RDP_SETZIMG:
                sZimg = w1;
                break;
            case RDP_FILLRECT:
                /* A fill of the colour buffer over most of the screen: the background */
                if (sCimg != sZimg && ((w0 >> 14) & 0x3FF) >= 300) {
                    pvr_set_bg_color(((fill_argb(sFillColor) >> 16) & 0xFF) / 255.0f,
                                     ((fill_argb(sFillColor) >> 8) & 0xFF) / 255.0f,
                                     (fill_argb(sFillColor) & 0xFF) / 255.0f);
                }
                break;
            default:
                break;
        }
    }
}

/* A graphics task (osSpTaskStartGo): its list is task->t.data_ptr, drawn as one frame */
void dc_gfx_run_task(OSTask *task) {
    static u32 frame;
    const u32 *dl = resolve((u32) task->t.data_ptr);

    if (!sInited) {
        pvr_poly_cxt_t cxt;

        pvr_init_defaults();
        pvr_poly_cxt_col(&cxt, PVR_LIST_OP_POLY);
        cxt.gen.culling = PVR_CULLING_NONE;
        pvr_poly_compile(&sHdr, &cxt);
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
    sTris = sTrisDropped = 0;

    pvr_wait_ready();
    pvr_scene_begin();
    pvr_list_begin(PVR_LIST_OP_POLY);
    pvr_prim(&sHdr, sizeof(sHdr));
    walk(dl);
    pvr_list_finish();
    pvr_scene_finish();

    frame++;
    if (frame == 30 || frame % 300 == 0) {
        dc_log("gfx frame %u: %u triangles, %u dropped\n", (unsigned int) frame, (unsigned int) sTris,
               (unsigned int) sTrisDropped);
    }
}
