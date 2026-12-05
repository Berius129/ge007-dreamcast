/*
 * ge007-dreamcast: the RSP's audio microcode on the SH-4. The audio task's command list (the
 * Acmd words libultra's synthesizer builds with abi.h's macros, ABI 1) is run here, over a
 * DMEM of our own:
 *  - DMEM addresses are the commands' own (synthInternals.h's AL_DECODER_IN and the rest);
 *    samples in it are native s16, the ADPCM bytes in it as they came from ROM;
 *  - DRAM addresses are osVirtualToPhysical's (the address itself here) or K0_TO_PHYS's (the
 *    physical address: 0x0C000000 + offset in RAM);
 *  - the states the microcode keeps in DRAM between frames (ADPCM, resampler, envelope mixer,
 *    pole filter) are only ever read back here, in a layout of our own, except the ADPCM
 *    loop state, which the CPU copies from the bank (converted to native by alBnkfNew).
 * GoldenEye's envelope mixer is Rare's: linear ramps (env.c's _getRate: a 16.16 step per 8
 * samples), not libultra's exponential ones. The resampler interpolates with a cubic
 * (Catmull-Rom, a table of 256 phases computed at start) instead of the microcode's table.
 */
#include "dc_ultra.h"

/* The loops here are the audio's whole cost: unrolled */
#pragma GCC optimize("O3", "unroll-loops")

#define A_SPNOOP 0
#define A_ADPCM 1
#define A_CLEARBUFF 2
#define A_ENVMIXER 3
#define A_LOADBUFF 4
#define A_RESAMPLE 5
#define A_SAVEBUFF 6
#define A_SEGMENT 7
#define A_SETBUFF 8
#define A_SETVOL 9
#define A_DMEMMOVE 10
#define A_LOADADPCM 11
#define A_MIXER 12
#define A_INTERLEAVE 13
#define A_POLEF 14
#define A_SETLOOP 15

#define F_INIT 0x01
#define F_LOOP 0x02
#define F_LEFT 0x02
#define F_VOL 0x04
#define F_AUX 0x08

#define DMEM_MASK 0xFFF
/* room past 4 KB for a buffer that starts near the end */
static u8 sDmem[0x2000] __attribute__((aligned(32)));

static struct {
    u16 in, out, count;                /* SETBUFF */
    u16 dryRight, wetLeft, wetRight;   /* SETBUFF with A_AUX: the envelope mixer's other outputs */
    s16 vol[2], target[2], dry, wet;   /* SETVOL: [0] left, [1] right */
    s32 rate[2];
    u32 loop;                          /* SETLOOP: the ADPCM loop state */
    u32 segments[16];
    s16 book[512];                     /* LOADADPCM: ADPCM codebook, or the pole filter's */
} A;

static inline u8 *d8(u32 addr) {
    return &sDmem[addr & DMEM_MASK];
}

static inline s16 *d16(u32 addr) {
    return (s16 *) &sDmem[addr & DMEM_MASK & ~1u];
}

static inline s16 sat16(s32 v) {
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (s16) v;
}

static void *dram(u32 addr) {
    static u8 sink[1024] __attribute__((aligned(32)));
    static int warned;

    if (addr >= 0x80000000u) {
        return (void *) addr; /* osVirtualToPhysical's: the address itself */
    }
    if (addr >= 0x0C000000u && addr < 0x10000000u) {
        return (void *) (addr | 0x80000000u); /* K0_TO_PHYS's */
    }
    if (A.segments[(addr >> 24) & 15] != 0) {
        return dram(A.segments[(addr >> 24) & 15] + (addr & 0xFFFFFF));
    }
    if (!warned) {
        warned = 1;
        dc_log("aspmain: DRAM address %08x\n", (unsigned int) addr);
    }
    memset(sink, 0, sizeof(sink));
    return sink;
}

/* ADPCM: 9-byte frames (a header: scale and predictor; 16 4-bit residuals) to 16 samples, each
   predicted from the two before it with the codebook's order-2 coefficients. The 16 samples
   before the first frame (the state: zero, the loop's or the last call's) come out first:
   load.c skips them (ADPCMFSIZE << 1) */
static __attribute__((noinline)) void adpcm(u32 flags, u32 state_addr) {
    s16 *st = dram(state_addr);
    s16 *out = d16(A.out);
    const u8 *in = d8(A.in);
    s32 count = A.count;
    s16 p1, p2;

    if (flags & F_INIT) {
        memset(out, 0, 32);
    } else {
        memcpy(out, (flags & F_LOOP) ? dram(A.loop) : st, 32);
    }
    p2 = out[14], p1 = out[15];
    out += 16;
    while (count > 0) {
        const u8 head = *in++;
        const int shift = head >> 4;
        const s16 *older = &A.book[(head & 15) * 16], *newer = older + 8;
        int half, j, k;

        for (half = 0; half < 2; half++) {
            s32 x[8];

            for (j = 0; j < 8; j += 2) {
                const u8 b = *in++;

                x[j] = (s32) ((s8) b >> 4) << shift;
                x[j + 1] = (s32) ((s8) (b << 4) >> 4) << shift;
            }
            for (j = 0; j < 8; j++) {
                s32 acc = older[j] * p2 + newer[j] * p1 + (x[j] << 11);

                for (k = 0; k < j; k++) {
                    acc += newer[j - k - 1] * x[k];
                }
                out[j] = sat16(acc >> 11);
            }
            p2 = out[6], p1 = out[7];
            out += 8;
        }
        count -= 32;
    }
    memcpy(st, out - 16, 32);
}

/* The resampler: output samples at pitch (1.15) steps through the input, after the 4 input
   samples kept from the last call. State: those 4, then the position's fraction */
typedef struct {
    s16 hist[4];
    u32 frac; /* 0.16 */
} ResState;

#define PHASES 256
static s16 sCubic[PHASES][4]; /* 2.14 */

static void cubic_init(void) {
    int k;

    for (k = 0; k < PHASES; k++) {
        const float t = (float) k / PHASES, t2 = t * t, t3 = t2 * t;
        const float c[4] = { 0.5f * (-t3 + 2.0f * t2 - t), 0.5f * (3.0f * t3 - 5.0f * t2 + 2.0f),
                             0.5f * (-3.0f * t3 + 4.0f * t2 + t), 0.5f * (t3 - t2) };
        int j;

        for (j = 0; j < 4; j++) {
            sCubic[k][j] = (s16) (c[j] * 16384.0f + (c[j] < 0.0f ? -0.5f : 0.5f));
        }
    }
}

static __attribute__((noinline)) void resample(u32 flags, u32 pitch, u32 state_addr) {
    ResState *st = dram(state_addr);
    const s16 *in = d16(A.in);
    s16 *out = d16(A.out);
    const s32 n = A.count >> 1;
    const u32 step = pitch << 1; /* 0.16 */
    u32 pos;
    s32 need, i;
    static s16 buf[4 + 2 * 0x800];

    if (flags & F_INIT) {
        memset(buf, 0, 8);
        pos = 0;
    } else {
        memcpy(buf, st->hist, 8);
        pos = st->frac & 0xFFFF;
    }
    need = (s32) ((pos + (u32) n * step) >> 16) + 4;
    if (need > (s32) (sizeof(buf) / 2)) {
        need = sizeof(buf) / 2;
    }
    if (need > 4) {
        memcpy(buf + 4, in, (need - 4) * 2); /* the output may overlap the input */
    }
    for (i = 0; i < n; i++) {
        const s16 *s = &buf[pos >> 16];
        const s16 *c = sCubic[(pos >> 8) & (PHASES - 1)];

        out[i] = sat16((s[0] * c[0] + s[1] * c[1] + s[2] * c[2] + s[3] * c[3]) >> 14);
        pos += step;
    }
    memcpy(st->hist, &buf[pos >> 16], 8);
    st->frac = pos & 0xFFFF;
}

/* Rare's envelope mixer: each side's volume steps linearly towards its target (rate: 16.16
   per 8 samples), the sample scaled by it into the dry (main) outputs and, with A_AUX, the
   wet (effects) ones */
typedef struct {
    s32 vol[2], target[2], rate[2];
    s16 dry, wet;
} EnvState;

/* One output of the envelope mixer: out += in * gain (1.15), saturated */
static inline void mix_into(s16 *out, const s16 *in, s32 gain, s32 n) {
    s32 j;

    for (j = 0; j < n; j++) {
        out[j] = sat16(out[j] + ((in[j] * gain) >> 15));
    }
}

static __attribute__((noinline)) void envmixer(u32 flags, u32 state_addr) {
    EnvState *st = dram(state_addr);
    const s16 *in = d16(A.in);
    s16 *dl = d16(A.out), *dr = d16(A.dryRight), *wl = d16(A.wetLeft), *wr = d16(A.wetRight);
    const s32 n = A.count >> 1;
    const int aux = (flags & F_AUX) != 0;
    s32 vol[2], target[2], rate[2], dry, wet, i, k;

    if (flags & F_INIT) {
        for (k = 0; k < 2; k++) {
            st->vol[k] = (s32) A.vol[k] << 16;
            st->target[k] = (s32) A.target[k] << 16;
            st->rate[k] = A.rate[k];
        }
        st->dry = A.dry, st->wet = A.wet;
    }
    for (k = 0; k < 2; k++) {
        vol[k] = st->vol[k], target[k] = st->target[k], rate[k] = st->rate[k];
    }
    dry = st->dry, wet = st->wet;
    /* 8 samples at a time, as the microcode: the volumes step once a block, the four gains
       (volume * dry or wet amount) are worked out once, and the outputs they leave
       unchanged are skipped (no effects send, a side panned away, silence) */
    for (i = 0; i < n; i += 8) {
        const s32 m = n - i < 8 ? n - i : 8;
        s32 gl, gr;

        for (k = 0; k < 2; k++) {
            /* in 64 bits: a rate of 0x7FFFFFFF (env.c's "at once") would overflow */
            const int64_t v = (int64_t) vol[k] + rate[k];

            vol[k] = (rate[k] > 0 && v > target[k]) || (rate[k] < 0 && v < target[k]) ? target[k] : (s32) v;
        }
        gl = vol[0] >> 16, gr = vol[1] >> 16;
        if (dry != 0) {
            if (gl != 0) {
                mix_into(dl + i, in + i, (gl * dry) >> 15, m);
            }
            if (gr != 0) {
                mix_into(dr + i, in + i, (gr * dry) >> 15, m);
            }
        }
        if (aux && wet != 0) {
            if (gl != 0) {
                mix_into(wl + i, in + i, (gl * wet) >> 15, m);
            }
            if (gr != 0) {
                mix_into(wr + i, in + i, (gr * wet) >> 15, m);
            }
        }
    }
    st->vol[0] = vol[0], st->vol[1] = vol[1];
}

/* The pole filter (the reverb's low-pass): y = (gain * x + a1 * y[-1] + a2 * y[-2]) >> 14, a1 and
   a2 the first coefficients of the table's two halves (drvrNew.c's init_lpfilter writes the
   powers of a1 there, for the microcode's 8 samples at a time) */
static __attribute__((noinline)) void polef(u32 flags, s16 gain, u32 state_addr) {
    s16 *st = dram(state_addr);
    const s16 *in = d16(A.in);
    s16 *out = d16(A.out);
    const s32 n = A.count >> 1;
    const s32 a1 = A.book[8], a2 = A.book[0];
    s32 y1, y2, i;

    if (flags & F_INIT) {
        y1 = y2 = 0;
    } else {
        y2 = st[0], y1 = st[1];
    }
    for (i = 0; i < n; i++) {
        const s32 y = sat16((gain * in[i] + a1 * y1 + a2 * y2) >> 14);

        out[i] = (s16) y;
        y2 = y1, y1 = y;
    }
    st[0] = (s16) y2, st[1] = (s16) y1;
}

static __attribute__((noinline)) void mixer(s16 gain, u32 from, u32 to) {
    const s16 *in = d16(from);
    s16 *out = d16(to);
    const s32 n = A.count >> 1;
    s32 i;

    for (i = 0; i < n; i++) {
        out[i] = sat16(out[i] + ((in[i] * gain) >> 15));
    }
}

static __attribute__((noinline)) void interleave(u32 left, u32 right) {
    const s16 *l = d16(left), *r = d16(right);
    s16 *out = d16(A.out);
    const s32 n = A.count >> 1;
    s32 i;

    for (i = 0; i < n; i++) {
        out[2 * i] = l[i];
        out[2 * i + 1] = r[i];
    }
}

void dc_audio_run_task(OSTask *task) {
    const u32 *w = (const u32 *) task->t.data_ptr;
    const u32 n = task->t.data_size / 8;
    u32 i;
    static int ready;

    if (!ready) {
        cubic_init();
        ready = 1;
    }
    for (i = 0; i < n; i++, w += 2) {
        const u32 w0 = w[0], w1 = w[1];
        const u32 flags = (w0 >> 16) & 0xFF;

        switch (w0 >> 24) {
            case A_SPNOOP:
                break;
            case A_ADPCM:
                adpcm(flags, w1);
                break;
            case A_CLEARBUFF:
                memset(d8(w0 & 0xFFFF), 0, ((w1 & 0xFFFF) + 15) & ~15u);
                break;
            case A_ENVMIXER:
                envmixer(flags, w1);
                break;
            case A_LOADBUFF:
                memcpy(d8(A.in), dram(w1), (A.count + 7) & ~7u);
                break;
            case A_RESAMPLE:
                resample(flags, w0 & 0xFFFF, w1);
                break;
            case A_SAVEBUFF:
                memcpy(dram(w1), d8(A.out), (A.count + 7) & ~7u);
                break;
            case A_SEGMENT:
                A.segments[(w1 >> 24) & 15] = w1 & 0xFFFFFF;
                break;
            case A_SETBUFF:
                if (flags & F_AUX) {
                    A.dryRight = w0 & 0xFFFF, A.wetLeft = w1 >> 16, A.wetRight = w1 & 0xFFFF;
                } else {
                    A.in = w0 & 0xFFFF, A.out = w1 >> 16, A.count = w1 & 0xFFFF;
                }
                break;
            case A_SETVOL:
                if (flags & F_AUX) {
                    A.dry = (s16) w0, A.wet = (s16) w1;
                } else {
                    const int lr = (flags & F_LEFT) ? 0 : 1;

                    if (flags & F_VOL) {
                        A.vol[lr] = (s16) w0;
                    } else {
                        A.target[lr] = (s16) w0, A.rate[lr] = (s32) w1;
                    }
                }
                break;
            case A_DMEMMOVE:
                memmove(d8(w1 >> 16), d8(w0 & 0xFFFF), ((w1 & 0xFFFF) + 15) & ~15u);
                break;
            case A_LOADADPCM: {
                u32 bytes = w0 & 0xFFFFFF;

                if (bytes > sizeof(A.book)) {
                    bytes = sizeof(A.book);
                }
                memcpy(A.book, dram(w1), bytes);
                break;
            }
            case A_MIXER:
                mixer((s16) w0, w1 >> 16, w1 & 0xFFFF);
                break;
            case A_INTERLEAVE:
                interleave(w1 >> 16, w1 & 0xFFFF);
                break;
            case A_POLEF:
                polef(flags, (s16) w0, w1);
                break;
            case A_SETLOOP:
                A.loop = w1;
                break;
            default: {
                static int warned;

                if (!warned) {
                    warned = 1;
                    dc_log("aspmain: command %08x %08x\n", (unsigned int) w0, (unsigned int) w1);
                }
                break;
            }
        }
    }
}
