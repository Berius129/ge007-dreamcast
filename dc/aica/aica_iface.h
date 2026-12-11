/*
 * ge007-dreamcast: what the SH-4 (dc/src/ultra/aica.c) and the AICA's ARM7 (dc/aica/arm.c)
 * share in sound RAM. Offsets are the ARM's addresses (the SH-4 adds 0xA0800000).
 *
 * The clock counts ticks of 16 samples at 44100 Hz (8 at the synthesizer's 22050 Hz: one step
 * of the N64 envelope mixer's volume ramps). The SH-4 queues commands, each due at a tick, in
 * a ring; the ARM runs each once the clock reaches it, in the ring's order.
 */
#ifndef AICA_IFACE_H
#define AICA_IFACE_H

#define AI_SHARED 0x10000        /* the block below */
#define AI_CLOCK (AI_SHARED + 0x00)
#define AI_HEAD (AI_SHARED + 0x04) /* written by the SH-4: the next command it will write */
#define AI_TAIL (AI_SHARED + 0x08) /* written by the ARM: the next command it will run */
#define AI_READY (AI_SHARED + 0x0C)
#define AI_LATE (AI_SHARED + 0x10)  /* commands run more than a tick late */
#define AI_CMDS (AI_SHARED + 0x40)
#define AI_QN 1024                /* commands in the ring; a power of two */
#define AI_CMD_SIZE 32
#define AI_CACHE_START 0x20000    /* samples from here to the reverb's ring */
#define AI_CACHE_END 0x1F0000
#define AI_RING 0x1F0000          /* the DSP's ring buffer (the reverb's delay line): 64 KB */
#define AI_READY_MAGIC 0x41494341 /* "AICA" */

#define AI_VOICES 24 /* voice v plays on channels 2v (left) and 2v + 1 (right) */

/* A command: 8 words. w[0] its tick, w[1] op | voice << 8 | arg << 16 */
#define AI_OP_START 1 /* arg: pitch (OCT << 11 | FNS); w[2] address of 16-bit samples,
                         w[3] loop start | loop end << 16 (samples), w[4] loops (0/1) */
#define AI_OP_STOP 2
#define AI_OP_PITCH 3 /* arg: pitch */
#define AI_OP_VOL 4   /* w[2] volume left | right << 16 (Q15), w[3] targets alike, w[4] w[5]
                         rates left, right (16.16 a tick), w[6] the level the volumes are
                         scaled by (Q15: the larger of the dry and the wet amounts), w[7] the
                         sends: DISDL | IMXL << 4 | ISEL << 8 */

#endif
