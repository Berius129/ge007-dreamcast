/*
 * ge007-dreamcast: the AICA's ARM7 program. The N64 synthesizer's voices play on the AICA's
 * own channels: the SH-4 (dc/src/ultra/aica.c) decodes each sample to 16-bit PCM in sound RAM
 * and queues timed commands (aica_iface.h); here they are run when due, and the volumes ramp
 * as the N64 envelope mixer's do (a linear step every 8 samples at 22050 Hz, clamped at the
 * target).
 *
 * A voice is two channels panned hard left and right, each with its own level (TL), so that
 * the N64's equal-power pan and its separate left and right ramps are kept exactly.
 *
 * Each channel also sends to the DSP (the reverb, which the SH-4 programs): IMXL and ISEL,
 * with the direct level DISDL, set by each volume command.
 *
 * Built by dc/aica/build.sh (clang for the ARM7TDMI, no libc).
 */
#include "aica_iface.h"
#include "tl_tables.h"

typedef unsigned int u32;
typedef int s32;

#define REG(r) (*(volatile u32 *) (0x800000 + (r)))
#define CH(c, r) (*(volatile u32 *) (0x800000 + (c) * 0x80 + (r)))
#define SH(a) (*(volatile u32 *) (a))

#define KYONEX 0x8000
#define KYONB 0x4000
#define LPOFF_Q 0x24 /* low-pass filter off (as KOS's driver) */

/* Vectors at 0; the FIQ handler from 0x1C (the FIQ vector) on. Timer A raises a FIQ every 16
   samples (TACTL 4: a count every 16; reloaded to 255 each time, the prescaler's phase kept):
   the clock. Bus requests wait as KOS's driver does. */
__asm__(".section .vectors,\"ax\"\n"
        "    b start\n"
        "    b hang\n"
        "    b hang\n"
        "    b hang\n"
        "    b hang\n"
        "    b hang\n"
        "    b hang\n"
        "fiq:\n"
        "    ldr r8, =0x802d00\n"
        "    ldr r9, [r8]\n"
        "    and r9, r9, #7\n"
        "    cmp r9, #2\n"
        "    beq fiq_timer\n"
        "    cmp r9, #5\n"
        "    bne fiq_done\n"
        "    ldr r8, =0x802808\n"
        "1:  ldr r9, [r8]\n"
        "    tst r9, #0x100\n"
        "    bne 1b\n"
        "    b fiq_done\n"
        "fiq_timer:\n"
        "    mov r8, #0x10000\n" /* AI_CLOCK */
        "    ldr r9, [r8]\n"
        "    add r9, r9, #1\n"
        "    str r9, [r8]\n"
        "    ldr r8, =0x802890\n"
        "    ldr r9, =0x4ff\n"
        "    str r9, [r8]\n"
        "    mov r9, #0x40\n"
        "    str r9, [r8, #0x14]\n" /* SCIRE: timer A acknowledged */
        "fiq_done:\n"
        "    ldr r8, =0x802d04\n"
        "    mov r9, #1\n"
        "    str r9, [r8]\n"
        "    str r9, [r8]\n"
        "    str r9, [r8]\n"
        "    str r9, [r8]\n"
        "    subs pc, r14, #4\n"
        "    .ltorg\n"
        "start:\n"
        "    mov sp, #0xf000\n"
        "    bl arm_main\n"
        "hang:\n"
        "    b hang\n"
        ".text\n");

typedef struct {
    s32 vol[2], target[2], rate[2]; /* 16.16, as the RSP's envelope mixer */
    s32 dry;
    u32 tl[2]; /* last written */
    s32 ramping;
} Voice;

static Voice sVoice[AI_VOICES];

static u32 tl_of(s32 g) {
    if (g <= 0) {
        return 255;
    }
    if (g > 32767) {
        g = 32767;
    }
    return g < 256 ? tl_lo[g] : tl_hi[g >> 3];
}

/* The two channels' levels from the voice's volumes */
static void levels(int v) {
    Voice *vc = &sVoice[v];
    int k;

    for (k = 0; k < 2; k++) {
        const u32 tl = tl_of(((vc->vol[k] >> 16) * vc->dry) >> 15);

        if (tl != vc->tl[k]) {
            vc->tl[k] = tl;
            CH(2 * v + k, 0x28) = (tl << 8) | LPOFF_Q;
        }
    }
}

/* n steps of the ramps */
static void ramp(u32 n) {
    int v, k;

    if (n > 64) {
        n = 64;
    }
    for (v = 0; v < AI_VOICES; v++) {
        Voice *vc = &sVoice[v];
        u32 i;

        if (!vc->ramping) {
            continue;
        }
        for (i = 0; i < n; i++) {
            vc->ramping = 0;
            for (k = 0; k < 2; k++) {
                const s32 to = vc->target[k], r = vc->rate[k];
                s32 x = vc->vol[k];

                if (x == to || r == 0) {
                    continue;
                }
                /* the volumes are not negative: the differences fit */
                if (r > 0) {
                    x = to - x <= r ? to : x + r;
                } else {
                    x = to - x >= r ? to : x + r;
                }
                vc->vol[k] = x;
                vc->ramping |= x != to;
            }
            if (!vc->ramping) {
                break;
            }
        }
        levels(v);
    }
}

static void key_off(int v) {
    CH(2 * v, 0) = CH(2 * v, 0) & ~(KYONB | KYONEX);
    CH(2 * v + 1, 0) = CH(2 * v + 1, 0) & ~(KYONB | KYONEX);
    CH(2 * v, 0) = CH(2 * v, 0) | KYONEX;
}

static void start(int v, u32 pitch, u32 sa, u32 loops, u32 loop) {
    const u32 mode = (loop ? 0x200 : 0) | ((sa >> 16) & 0x7F); /* 16-bit PCM */
    int k;

    key_off(v); /* KEY_ON restarts only a channel in release */
    for (k = 0; k < 2; k++) {
        const int c = 2 * v + k;

        CH(c, 0) = mode;
        CH(c, 0x04) = sa & 0xFFFF;
        CH(c, 0x08) = loops & 0xFFFF;
        CH(c, 0x0C) = loops >> 16;
        CH(c, 0x10) = 0x1F; /* attack at once, no decay */
        CH(c, 0x14) = 0x1F; /* release at once */
        CH(c, 0x18) = pitch;
        CH(c, 0x1C) = 0; /* no LFO */
        CH(c, 0x20) = 0; /* no DSP send until the volumes come */
        CH(c, 0x24) = 0xF00 | (k == 0 ? 0x1F : 0x0F); /* DISDL 0 dB, hard left / right */
        CH(c, 0x28) = (sVoice[v].tl[k] << 8) | LPOFF_Q;
    }
    CH(2 * v + 1, 0) = mode | KYONB;
    CH(2 * v, 0) = mode | KYONB | KYONEX; /* both at once */
}

static void run(volatile u32 *c) {
    const u32 op = c[1] & 0xFF, v = (c[1] >> 8) & 0xFF, arg = c[1] >> 16;
    Voice *vc;

    if (v >= AI_VOICES) {
        return;
    }
    vc = &sVoice[v];
    switch (op) {
        case AI_OP_START:
            vc->vol[0] = vc->vol[1] = 0;
            vc->target[0] = vc->target[1] = 0;
            vc->ramping = 0;
            vc->tl[0] = vc->tl[1] = 255;
            start(v, arg, c[2], c[3], c[4]);
            break;
        case AI_OP_STOP:
            key_off(v);
            vc->ramping = 0;
            break;
        case AI_OP_PITCH:
            CH(2 * v, 0x18) = arg;
            CH(2 * v + 1, 0x18) = arg;
            break;
        case AI_OP_VOL: {
            const u32 vols = c[2], targets = c[3];

            vc->vol[0] = (s32) (vols & 0xFFFF) << 16;
            vc->vol[1] = (s32) (vols >> 16) << 16;
            vc->target[0] = (s32) (targets & 0xFFFF) << 16;
            vc->target[1] = (s32) (targets >> 16) << 16;
            vc->rate[0] = (s32) c[4];
            vc->rate[1] = (s32) c[5];
            vc->dry = (s32) c[6];
            vc->ramping = 1;
            {
                const u32 sends = c[7], disdl = sends & 15, imxl = (sends >> 4) & 15, isel = (sends >> 8) & 15;

                CH(2 * v, 0x24) = disdl << 8 | 0x1F;
                CH(2 * v + 1, 0x24) = disdl << 8 | 0x0F;
                CH(2 * v, 0x20) = imxl << 4 | isel;
                CH(2 * v + 1, 0x20) = imxl << 4 | isel;
            }
            levels(v);
            break;
        }
        default:
            break;
    }
}

static void init(void) {
    int c, r;

    REG(0x289C) = 0; /* SCIEB, MCIEB: everything masked */
    REG(0x28B4) = 0;
    REG(0x28A4) = 0x7FF; /* SCIRE, MCIRE: pending ones acknowledged */
    REG(0x28BC) = 0x7FF;
    REG(0x28A8) = 0x18; /* SCILV0-2: timer A is FIQ level 2, as KOS's driver */
    REG(0x28AC) = 0x50;
    REG(0x28B0) = 0x08;
    REG(0x2800) = 0;
    for (c = 0; c < 64; c++) {
        CH(c, 0) = KYONEX;
        for (r = 4; r < 0x80; r += 4) {
            CH(c, r) = 0;
        }
        CH(c, 0x14) = 0x1F;
        CH(c, 0x28) = (255 << 8) | LPOFF_Q;
    }
    for (c = 0; c < AI_VOICES; c++) {
        sVoice[c].tl[0] = sVoice[c].tl[1] = 255;
    }
    REG(0x2800) = 0x0F;  /* master volume */
    REG(0x2890) = 0x4FF; /* timer A: TACTL 4, 255 */
    REG(0x289C) = 0x40;  /* timer A's interrupt on */
    __asm__ volatile("mrs r0, cpsr\n\t"
                     "orr r0, r0, #0x80\n\t" /* IRQ off */
                     "bic r0, r0, #0x40\n\t" /* FIQ on */
                     "msr cpsr_c, r0" ::: "r0");
}

void arm_main(void) {
    u32 last;

    init();
    last = SH(AI_CLOCK);
    SH(AI_READY) = AI_READY_MAGIC;
    for (;;) {
        const u32 now = SH(AI_CLOCK);
        const u32 head = SH(AI_HEAD);
        u32 tail = SH(AI_TAIL);

        while (tail != head) {
            volatile u32 *c = (volatile u32 *) (AI_CMDS + tail * AI_CMD_SIZE);
            const s32 due = (s32) (c[0] - now);

            if (due > 0) {
                break;
            }
            if (due < -1) {
                SH(AI_LATE) = SH(AI_LATE) + 1;
            }
            run(c);
            tail = (tail + 1) & (AI_QN - 1);
            SH(AI_TAIL) = tail;
        }
        if (now != last) {
            ramp(now - last);
            last = now;
        }
    }
}
