/*
 * ge007-dreamcast: what the N64 audio library needs from the port. The library itself is the
 * decomp's (libultra's synthesizer, sequence and event code, Rare's envelope mixer and
 * reverb), its RSP command lists run by dc/src/ultra/aspmain.c. Here:
 *  - alBnkfNew: the sound banks made native (libultra's bnkf.c only relocates);
 *  - the AI: the output buffers to the AICA.
 */
#include "dc_ultra.h"
#ifdef DC_AUDIO_RSP
#include <dc/sound/stream.h>
#endif

/* ---- Sound banks (.ctl): libultra's alBnkfNew turns the file's offsets into pointers; here
   it also makes the big-endian data native. Envelopes, key maps and the like can be shared
   between sounds, so every structure is converted once (a set of those already done). ---- */

#define SEEN_SLOTS 8192
static void *sSeen[SEEN_SLOTS];

/* TRUE if p was converted already; otherwise records it */
static int seen(void *p) {
    u32 h = ((u32) p >> 2) * 2654435761u;
    u32 i;

    for (i = 0; i < SEEN_SLOTS; i++) {
        void **slot = &sSeen[(h + i) % SEEN_SLOTS];

        if (*slot == p) {
            return 1;
        }
        if (*slot == NULL) {
            *slot = p;
            return 0;
        }
    }
    dc_log("alBnkfNew: too many structures\n");
    return 1;
}

static u16 sw16(u16 v) {
    return __builtin_bswap16(v);
}

static u32 sw32(u32 v) {
    return __builtin_bswap32(v);
}

/* A big-endian offset into the file, as a pointer (0 stays NULL) */
#define RELOC(field, base) ((field) = (void *) ((field) != NULL ? (u8 *) (base) + sw32((u32) (field)) : NULL))

static void fix_wavetable(ALWaveTable *w, ALBankFile *f, u8 *table) {
    if (w == NULL || seen(w)) {
        return;
    }
    /* The samples' offset is into the .tbl: a ROM address, as the game DMAs them */
    w->base = table + sw32((u32) w->base);
    w->len = (s32) sw32((u32) w->len);
    if (w->type == AL_ADPCM_WAVE) {
        ALADPCMloop *loop;
        ALADPCMBook *book;

        RELOC(w->waveInfo.adpcmWave.loop, f);
        RELOC(w->waveInfo.adpcmWave.book, f);
        loop = w->waveInfo.adpcmWave.loop;
        book = w->waveInfo.adpcmWave.book;
        if (loop != NULL && !seen(loop)) {
            int k;

            loop->start = sw32(loop->start);
            loop->end = sw32(loop->end);
            loop->count = sw32(loop->count);
            for (k = 0; k < 16; k++) {
                loop->state[k] = (s16) sw16((u16) loop->state[k]);
            }
        }
        if (book != NULL && !seen(book)) {
            s32 k, n;

            book->order = (s32) sw32((u32) book->order);
            book->npredictors = (s32) sw32((u32) book->npredictors);
            n = book->order * book->npredictors * 8;
            for (k = 0; k < n; k++) {
                book->book[k] = (s16) sw16((u16) book->book[k]);
            }
        }
    } else if (w->type == AL_RAW16_WAVE) {
        ALRawLoop *loop;

        dc_rom_swap16((u32) w->base, (u32) w->len); /* the samples, for the microcode */
        RELOC(w->waveInfo.rawWave.loop, f);
        loop = w->waveInfo.rawWave.loop;
        if (loop != NULL && !seen(loop)) {
            loop->start = sw32(loop->start);
            loop->end = sw32(loop->end);
            loop->count = sw32(loop->count);
        }
    }
    w->flags = 1; /* converted, as libultra marks it */
}

static void fix_sound(ALSound *s, ALBankFile *f, u8 *table) {
    if (s == NULL || seen(s)) {
        return;
    }
    RELOC(s->envelope, f);
    RELOC(s->keyMap, f); /* bytes only */
    RELOC(s->wavetable, f);
    if (s->envelope != NULL && !seen(s->envelope)) {
        s->envelope->attackTime = (ALMicroTime) sw32((u32) s->envelope->attackTime);
        s->envelope->decayTime = (ALMicroTime) sw32((u32) s->envelope->decayTime);
        s->envelope->releaseTime = (ALMicroTime) sw32((u32) s->envelope->releaseTime);
    }
    fix_wavetable(s->wavetable, f, table);
    s->flags = 1;
}

static void fix_instrument(ALInstrument *inst, ALBankFile *f, u8 *table) {
    s32 i;

    if (inst == NULL || seen(inst)) {
        return;
    }
    inst->bendRange = (s16) sw16((u16) inst->bendRange);
    inst->soundCount = (s16) sw16((u16) inst->soundCount);
    for (i = 0; i < inst->soundCount; i++) {
        RELOC(inst->soundArray[i], f);
        fix_sound(inst->soundArray[i], f, table);
    }
    inst->flags = 1;
}

void alBnkfNew(ALBankFile *f, u8 *table) {
    s32 b, i;

    if (seen(f)) {
        return;
    }
    f->revision = (s16) sw16((u16) f->revision);
    f->bankCount = (s16) sw16((u16) f->bankCount);
    for (b = 0; b < f->bankCount; b++) {
        ALBank *bank;

        RELOC(f->bankArray[b], f);
        bank = f->bankArray[b];
        if (bank == NULL || seen(bank)) {
            continue;
        }
        bank->instCount = (s16) sw16((u16) bank->instCount);
        bank->sampleRate = (s32) sw32((u32) bank->sampleRate);
        RELOC(bank->percussion, f);
        fix_instrument(bank->percussion, f, table);
        for (i = 0; i < bank->instCount; i++) {
            RELOC(bank->instArray[i], f);
            fix_instrument(bank->instArray[i], f, table);
        }
        bank->flags = 1;
    }
}


#ifdef DC_AUDIO_RSP /* otherwise the AICA plays the voices: dc/src/ultra/aica.c */
/* ---- The AI. The game sends a buffer of stereo s16 each audio frame (two fields: about 735
   samples at 22050 Hz) and sizes the next one by osAiGetLength, what is left to play before
   it (the N64's AI holds two buffers: the one playing and the next; audi.c keeps the one
   playing nearly done when it queues the next).
   The samples go to a ring buffer, which a KOS stream (an AICA channel per side) reads from
   a thread of its own. What is left to play is that ring plus what the AICA still holds of
   its own buffer (full after each read, then playing down): osAiGetLength reports what of
   it lies beyond TARGET_FRAMES and the buffer just given, so the game's buffers grow when
   the ring runs low and shrink when it fills. Past MAX_FRAMES buffered the oldest are
   dropped; with none, the stream gets silence. ---- */

#define RING_FRAMES 8192   /* stereo frames; a power of two */
#define TARGET_FRAMES 1536 /* kept queued: about 70 ms, the AICA's buffer on top */
#define MAX_FRAMES 4096
#define STREAM_FRAMES 1024 /* the AICA's buffer */

static s16 sRing[RING_FRAMES * 2] __attribute__((aligned(32)));
static volatile u32 sRingW, sRingR; /* frames written, read */
static s16 sOut[8192] __attribute__((aligned(32)));
static snd_stream_hnd_t sStream = SND_STREAM_INVALID;
static volatile int sStreamOn;
static volatile u64 sReadUs; /* when the stream last read */
static u32 sFreq = 22050;
static u32 sLastFrames; /* the last buffer's length */

static void *stream_data(snd_stream_hnd_t hnd, int bytes, int *got) {
    u32 frames = (u32) bytes / 4, avail, k;
    int old;

    (void) hnd;
    if (frames > sizeof(sOut) / 4) {
        frames = sizeof(sOut) / 4;
    }
    old = irq_disable();
    avail = sRingW - sRingR;
    if (avail > frames) {
        avail = frames;
    }
    for (k = 0; k < avail; k++) {
        const u32 at = ((sRingR + k) & (RING_FRAMES - 1)) * 2;

        sOut[2 * k] = sRing[at];
        sOut[2 * k + 1] = sRing[at + 1];
    }
    sRingR += avail;
    sReadUs = timer_us_gettime64();
    irq_restore(old);
    memset(&sOut[2 * avail], 0, (frames - avail) * 4);
    *got = (int) frames * 4;
    return sOut;
}

static void *stream_thread(void *arg) {
    (void) arg;
    for (;;) {
        if (sStreamOn) {
            snd_stream_poll(sStream);
        }
        thd_sleep(5);
    }
    return NULL;
}

/* Frames queued to play: the ring, and what the AICA has left of its buffer */
static u32 queued(void) {
    const u64 now = timer_us_gettime64();
    const u32 played = (u32) ((now - sReadUs) * sFreq / 1000000u);

    return (sRingW - sRingR) + (sStreamOn && played < STREAM_FRAMES ? STREAM_FRAMES - played : 0);
}

s32 osAiSetFrequency(u32 frequency) {
    if (sStream == SND_STREAM_INVALID) {
        kthread_attr_t attr;

        snd_stream_init();
        sStream = snd_stream_alloc(stream_data, STREAM_FRAMES * 2);
        memset(&attr, 0, sizeof(attr));
        attr.create_detached = true;
        attr.stack_size = 8 * 1024;
        attr.prio = PRIO_DEFAULT - 3; /* above the game's threads and the VI's */
        attr.label = "ai";
        thd_create_ex(&attr, stream_thread, NULL);
        dc_log("ai: %u Hz, stream %d\n", (unsigned int) frequency, (int) sStream);
    }
    sFreq = frequency;
    return (s32) frequency;
}

s32 osAiSetNextBuffer(void *buf, u32 size) {
    const u32 frames = size / 4;
    const s16 *in = buf;
    u32 k, w;
    int old;

#if DC_AUDIO_LOG
    {
        /* debug: the output's peak, every 30 buffers (a second) */
        static u32 nbuf, peak, clipped, total;

        for (k = 0; k < frames * 2; k++) {
            const u32 a = (u32) (in[k] < 0 ? -in[k] : in[k]);

            peak = a > peak ? a : peak;
            clipped += a >= 32767;
        }
        total += frames;
        if (++nbuf % 30 == 0) {
            static u64 last;
            const u64 now = timer_us_gettime64();

            dc_log("ai: %u frames, peak %u, clipped %u, buffered %u, %u ms\n", (unsigned int) total,
                   (unsigned int) peak, (unsigned int) clipped, (unsigned int) queued(),
                   (unsigned int) ((now - last) / 1000));
            last = now;
            peak = clipped = total = 0;
        }
    }
#endif
    w = sRingW;
    for (k = 0; k < frames; k++) {
        const u32 at = ((w + k) & (RING_FRAMES - 1)) * 2;

        sRing[at] = in[2 * k];
        sRing[at + 1] = in[2 * k + 1];
    }
    old = irq_disable();
    sRingW = w + frames;
    if (sRingW - sRingR > MAX_FRAMES) {
        sRingR = sRingW - MAX_FRAMES;
    }
    irq_restore(old);
    sLastFrames = frames;
    if (!sStreamOn && sStream != SND_STREAM_INVALID && sRingW - sRingR >= TARGET_FRAMES) {
        snd_stream_start(sStream, sFreq, 1);
        sStreamOn = 1;
    }
    return 0;
}

u32 osAiGetLength(void) {
    const u32 q = queued();

    return q > TARGET_FRAMES + sLastFrames ? (q - TARGET_FRAMES - sLastFrames) * 4 : 0;
}
#endif /* DC_AUDIO_RSP */
