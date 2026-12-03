/*
 * ge007-dreamcast: the game's own sinf and cosf (libultra's src/libultra/gu/sinf.c and cosf.c,
 * compiled with the game), in place of newlib's. Newlib's results differ in their last bits,
 * and the AI's decisions depend on them: guards acted a tick apart from a recorded demo,
 * whose random seed check then failed (the demo faded out at once).
 *
 * On the N64, "#pragma weak sinf = __sinf" names them; IDO's preprocessor does not pass that
 * pragma on, so the names are given here. __libm_qnan_f is libm_vals.s's quiet NaN.
 *
 * Their double constants (guint.h's du: two words) are written most significant word first;
 * the SH-4 keeps a double's least significant word first, so dc/tools/fixups.py swaps them
 * (without it every coefficient and pi were garbage: the intro's logos and cast broke).
 */
#include <stdint.h>

extern float __sinf(float x);
extern float __cosf(float x);

const union {
    uint32_t bits;
    float f;
} __libm_qnan_f = { 0x7F810000u };

float sinf(float x) {
    return __sinf(x);
}

float cosf(float x) {
    return __cosf(x);
}

float fsin(float x) {
    return __sinf(x);
}

float fcos(float x) {
    return __cosf(x);
}
