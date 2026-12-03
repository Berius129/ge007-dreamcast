/*
 * ge007-dreamcast: sinf and cosf as the game has them.
 *
 * The game links its own sinf and cosf (src/game/math_sincos.s, hand-written MIPS): single
 * precision throughout, a polynomial for |x| < 1.5, and a reduction by n*pi (n = x/pi rounded
 * to nearest, ties to even, as round.w.s does) for |x| < 2^28; 0 beyond. cosf(x) adds pi/2 in
 * single precision and falls into sinf. They are strong symbols, so on the N64 every call
 * reaches them, libultra's own (guRotate, guPerspective...) included; libultra's double
 * precision __sinf/__cosf are reached only as fsin/fcos.
 *
 * The AI depends on the last bits: with libultra's __cosf in their place a guard's path around
 * an obstacle (chraction.c's sub_GAME_7F03130C) came out one ulp off, his patrol drifted, and
 * a recorded demo's random seed check failed some 200 blocks later.
 *
 * The operations below are the assembly's, one by one, each rounded to single precision: no
 * fused multiply-add (fp-contract off), nothing kept wider.
 *
 * __libm_qnan_f is libm_vals.s's quiet NaN (libultra's __sinf/__cosf return it for a NaN).
 * Their double constants (guint.h's du: two words) are written most significant word first;
 * the SH-4 keeps a double's least significant word first, so dc/tools/fixups.py swaps them.
 */
#pragma GCC optimize("fp-contract=off")

#include <stdint.h>
#include <string.h>

extern float __sinf(float x);
extern float __cosf(float x);

const union {
    uint32_t bits;
    float f;
} __libm_qnan_f = { 0x7F810000u };

static float from_bits(uint32_t u) {
    float f;

    memcpy(&f, &u, 4);
    return f;
}

/* round.w.s in the default mode: to nearest, ties to even (|v| < 2^27 here) */
static int32_t round_even(float v) {
    int32_t n = (int32_t) v;               /* toward zero */
    const float frac = v - (float) n;      /* exact */

    if (frac > 0.5f || (frac == 0.5f && (n & 1))) {
        n++;
    } else if (frac < -0.5f || (frac == -0.5f && (n & 1))) {
        n--;
    }
    return n;
}

/* the polynomial: x + x*xsq*(C1 + xsq*(C2 + xsq*(C3 + xsq*C4))), in the assembly's order */
static float poly(float x) {
    const float xsq = x * x;
    float p;

    p = from_bits(0x362EDEF8) * xsq;  /* 2.6057805e-6 */
    p = from_bits(0xB94FB7FF) + p;    /* -1.9809602e-4 */
    p = p * xsq;
    p = from_bits(0x3C08876A) + p;    /* 8.3330665e-3 */
    p = p * xsq;
    p = from_bits(0xBE2AAAA6) + p;    /* -0.1666666 */
    p = p * xsq;
    p = p * x;
    return p + x;
}

float sinf(float x) {
    uint32_t ix;
    int32_t xpt;

    memcpy(&ix, &x, 4);
    xpt = ((int32_t) ix >> 22) & 0x1FF;    /* exponent and one bit of mantissa */

    if (xpt < 0xFF) {
        /* |x| < 1.5 */
        if (xpt < 0xE6) {
            return x;
        }
        return poly(x);
    }
    if (xpt < 0x136) {
        /* |x| < 2^28: x - n*pi, pi in two parts */
        const int32_t n = round_even(from_bits(0x3EA2F983) * x);  /* 1/pi */
        const float dn = (float) n;
        float r;

        x = x - from_bits(0x40490FDB) * dn;  /* pi */
        x = x - from_bits(0x330885A3) * dn;  /* pi's remainder */
        r = poly(x);
        return (n & 1) ? -r : r;
    }
    return 0.0f;
}

float cosf(float x) {
    return sinf(x + from_bits(0x3FC90FDA));  /* pi/2 */
}

/* libultra's own names for its double precision versions */
float fsin(float x) {
    return __sinf(x);
}

float fcos(float x) {
    return __cosf(x);
}
