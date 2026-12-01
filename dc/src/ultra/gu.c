/*
 * ge007-dreamcast: the matrix helpers (gu*) the game calls, written from the standard
 * formulas. N64 matrices take row vectors (v' = v * M: the translation is the last row),
 * and an Mtx is the float matrix in 16.16 fixed point: the integer halves of all 16
 * elements first, then the fraction halves, two elements per 32-bit word (the first of each
 * pair in the high half). The port keeps an Mtx as native words (see dc/PORTING.md), so it
 * is written word by word, not as halves in memory.
 */
#include "dc_ultra.h"
#include <math.h>

#define DEG2RAD(d) ((d) * (float) M_PI / 180.0f)

static void ident(float mf[4][4]) {
    int i, j;

    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            mf[i][j] = i == j ? 1.0f : 0.0f;
        }
    }
}

void guMtxF2L(float mf[4][4], Mtx *m) {
    s32 *w = (s32 *) m;
    int i, j;

    for (i = 0; i < 4; i++) {
        for (j = 0; j < 2; j++) {
            const s32 a = (s32) (mf[i][j * 2] * 65536.0f);
            const s32 b = (s32) (mf[i][j * 2 + 1] * 65536.0f);

            w[i * 2 + j] = (s32) (((u32) a & 0xFFFF0000) | (((u32) b >> 16) & 0xFFFF));
            w[8 + i * 2 + j] = (s32) (((u32) a << 16) | ((u32) b & 0xFFFF));
        }
    }
}

void guNormalize(float *x, float *y, float *z) {
    const float len = sqrtf(*x * *x + *y * *y + *z * *z);

    if (len > 0.0f) {
        const float inv = 1.0f / len;

        *x *= inv;
        *y *= inv;
        *z *= inv;
    }
}

void guScaleF(float mf[4][4], float x, float y, float z) {
    ident(mf);
    mf[0][0] = x;
    mf[1][1] = y;
    mf[2][2] = z;
}

void guScale(Mtx *m, float x, float y, float z) {
    float mf[4][4];

    guScaleF(mf, x, y, z);
    guMtxF2L(mf, m);
}

void guTranslateF(float mf[4][4], float x, float y, float z) {
    ident(mf);
    mf[3][0] = x;
    mf[3][1] = y;
    mf[3][2] = z;
}

void guTranslate(Mtx *m, float x, float y, float z) {
    float mf[4][4];

    guTranslateF(mf, x, y, z);
    guMtxF2L(mf, m);
}

/* a degrees about the axis (x, y, z), counter-clockwise looking down the axis */
void guRotateF(float mf[4][4], float a, float x, float y, float z) {
    float s, c, t;

    guNormalize(&x, &y, &z);
    a = DEG2RAD(a);
    s = sinf(a);
    c = cosf(a);
    t = 1.0f - c;
    ident(mf);
    mf[0][0] = t * x * x + c;
    mf[0][1] = t * x * y + s * z;
    mf[0][2] = t * x * z - s * y;
    mf[1][0] = t * x * y - s * z;
    mf[1][1] = t * y * y + c;
    mf[1][2] = t * y * z + s * x;
    mf[2][0] = t * x * z + s * y;
    mf[2][1] = t * y * z - s * x;
    mf[2][2] = t * z * z + c;
}

void guRotate(Mtx *m, float a, float x, float y, float z) {
    float mf[4][4];

    guRotateF(mf, a, x, y, z);
    guMtxF2L(mf, m);
}

/* A rotation of a degrees about the direction (x, y, z), built by turning that direction
   onto the z axis, rotating about z, and turning back. TO CHECK against the game's uses. */
void guAlignF(float mf[4][4], float a, float x, float y, float z) {
    float to_z[4][4], rot[4][4], tmp[4][4], back[4][4];
    const float h = sqrtf(x * x + z * z);
    int i, j, k;

    guNormalize(&x, &y, &z);
    ident(to_z);
    if (h > 1e-6f) {
        /* the basis (right, up, dir) as rows */
        const float rx = z / h, rz = -x / h;

        to_z[0][0] = rx;
        to_z[1][0] = 0.0f;
        to_z[2][0] = rz;
        to_z[0][1] = -y * rz;
        to_z[1][1] = h;
        to_z[2][1] = y * rx;
        to_z[0][2] = x;
        to_z[1][2] = y;
        to_z[2][2] = z;
    }
    guRotateF(rot, a, 0.0f, 0.0f, 1.0f);
    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            back[i][j] = to_z[j][i];
        }
    }
    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            tmp[i][j] = 0.0f;
            for (k = 0; k < 4; k++) {
                tmp[i][j] += to_z[i][k] * rot[k][j];
            }
        }
    }
    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            mf[i][j] = 0.0f;
            for (k = 0; k < 4; k++) {
                mf[i][j] += tmp[i][k] * back[k][j];
            }
        }
    }
}

void guOrthoF(float mf[4][4], float l, float r, float b, float t, float n, float f, float scale) {
    int i, j;

    ident(mf);
    mf[0][0] = 2.0f / (r - l);
    mf[1][1] = 2.0f / (t - b);
    mf[2][2] = -2.0f / (f - n);
    mf[3][0] = -(r + l) / (r - l);
    mf[3][1] = -(t + b) / (t - b);
    mf[3][2] = -(f + n) / (f - n);
    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            mf[i][j] *= scale;
        }
    }
}

void guOrtho(Mtx *m, float l, float r, float b, float t, float n, float f, float scale) {
    float mf[4][4];

    guOrthoF(mf, l, r, b, t, n, f, scale);
    guMtxF2L(mf, m);
}

/* perspNorm: the RSP's w scale, 2^17 / (near + far), so the divide keeps its precision */
void guPerspectiveF(float mf[4][4], u16 *perspNorm, float fovy, float aspect, float near, float far,
                    float scale) {
    const float cot = 1.0f / tanf(DEG2RAD(fovy) / 2.0f);
    int i, j;

    ident(mf);
    mf[0][0] = cot / aspect;
    mf[1][1] = cot;
    mf[2][2] = (near + far) / (near - far);
    mf[2][3] = -1.0f;
    mf[3][2] = 2.0f * near * far / (near - far);
    mf[3][3] = 0.0f;
    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            mf[i][j] *= scale;
        }
    }
    if (perspNorm != NULL) {
        if (near + far <= 2.0f) {
            *perspNorm = 65535;
        } else {
            const float v = 131072.0f / (near + far);

            *perspNorm = v <= 0.0f ? 1 : v > 65535.0f ? 65535 : (u16) v;
        }
    }
}

void guPerspective(Mtx *m, u16 *perspNorm, float fovy, float aspect, float near, float far, float scale) {
    float mf[4][4];

    guPerspectiveF(mf, perspNorm, fovy, aspect, near, far, scale);
    guMtxF2L(mf, m);
}

/* A view matrix: the eye at the origin looking down -z, up on +y. Gives the right and up
   axes for guLookAtReflect. */
static void look_at(float mf[4][4], float r[3], float u[3], float xEye, float yEye, float zEye, float xAt,
                    float yAt, float zAt, float xUp, float yUp, float zUp) {
    float lx = xAt - xEye, ly = yAt - yEye, lz = zAt - zEye;

    guNormalize(&lx, &ly, &lz);
    /* right = look x up */
    r[0] = ly * zUp - lz * yUp;
    r[1] = lz * xUp - lx * zUp;
    r[2] = lx * yUp - ly * xUp;
    guNormalize(&r[0], &r[1], &r[2]);
    /* up = right x look */
    u[0] = r[1] * lz - r[2] * ly;
    u[1] = r[2] * lx - r[0] * lz;
    u[2] = r[0] * ly - r[1] * lx;
    guNormalize(&u[0], &u[1], &u[2]);
    ident(mf);
    mf[0][0] = r[0];
    mf[1][0] = r[1];
    mf[2][0] = r[2];
    mf[3][0] = -(xEye * r[0] + yEye * r[1] + zEye * r[2]);
    mf[0][1] = u[0];
    mf[1][1] = u[1];
    mf[2][1] = u[2];
    mf[3][1] = -(xEye * u[0] + yEye * u[1] + zEye * u[2]);
    mf[0][2] = -lx;
    mf[1][2] = -ly;
    mf[2][2] = -lz;
    mf[3][2] = xEye * lx + yEye * ly + zEye * lz;
}

void guLookAt(Mtx *m, float xEye, float yEye, float zEye, float xAt, float yAt, float zAt, float xUp, float yUp,
              float zUp) {
    float mf[4][4], r[3], u[3];

    look_at(mf, r, u, xEye, yEye, zEye, xAt, yAt, zAt, xUp, yUp, zUp);
    guMtxF2L(mf, m);
}

/* Also the LookAt for reflection mapping: the view's right and up axes as the two
   "light" directions (signed bytes, 127 = 1) */
void guLookAtReflect(Mtx *m, LookAt *l, float xEye, float yEye, float zEye, float xAt, float yAt, float zAt,
                     float xUp, float yUp, float zUp) {
    float mf[4][4], r[3], u[3];
    int k;

    look_at(mf, r, u, xEye, yEye, zEye, xAt, yAt, zAt, xUp, yUp, zUp);
    guMtxF2L(mf, m);
    memset(l, 0, sizeof(*l));
    for (k = 0; k < 3; k++) {
        l->l[0].l.dir[k] = (signed char) (r[k] * 127.0f);
        l->l[1].l.dir[k] = (signed char) (u[k] * 127.0f);
    }
}
