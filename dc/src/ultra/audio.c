/*
 * ge007-dreamcast: the N64 audio library (al*) the game calls, silent for now: the
 * synthesizer and sequence player do nothing and allocate no voices. The audio heap is real
 * (the game allocates from it), as are the linked-list helpers. Music and effects on the
 * AICA are phase 5.
 */
#include "dc_ultra.h"
#include <math.h>

ALGlobals *alGlobals;

void alHeapInit(ALHeap *hp, u8 *base, s32 len) {
    hp->base = base;
    hp->cur = base;
    hp->len = len;
    hp->count = 0;
    memset(base, 0, len);
}

/* num * size bytes, 16-aligned, from the heap; NULL when it is full */
void *alHeapDBAlloc(u8 *file, s32 line, ALHeap *hp, s32 num, s32 size) {
    const s32 bytes = (num * size + 15) & ~15;
    u8 *p = hp->cur;

    (void) file;
    (void) line;
    if (p + bytes > hp->base + hp->len) {
        dc_log("alHeapDBAlloc: %d bytes, heap full\n", (int) bytes);
        return NULL;
    }
    hp->cur += bytes;
    hp->count++;
    return p;
}

void alLink(ALLink *element, ALLink *after) {
    element->next = after->next;
    element->prev = after;
    if (after->next != NULL) {
        after->next->prev = element;
    }
    after->next = element;
}

void alUnlink(ALLink *element) {
    if (element->next != NULL) {
        element->next->prev = element->prev;
    }
    if (element->prev != NULL) {
        element->prev->next = element->next;
    }
}

f32 alCents2Ratio(s32 cents) {
    return powf(2.0f, (f32) cents / 1200.0f);
}

void alInit(ALGlobals *glob, ALSynConfig *c) {
    (void) c;
    alGlobals = glob;
}

void alClose(ALGlobals *glob) {
    (void) glob;
    alGlobals = NULL;
}

/* No commands: the RSP audio task gets an empty list */
Acmd *alAudioFrame(Acmd *cmdList, s32 *cmdLen, s16 *outBuf, s32 outLen) {
    (void) outBuf;
    (void) outLen;
    *cmdLen = 0;
    return cmdList;
}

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

/* Events never come due */
void alEvtqNew(ALEventQueue *evtq, ALEventListItem *items, s32 itemCount) {
    (void) items;
    (void) itemCount;
    memset(evtq, 0, sizeof(*evtq));
}

ALMicroTime alEvtqNextEvent(ALEventQueue *evtq, ALEvent *evt) {
    (void) evtq;
    (void) evt;
    return 0x7FFFFFFF;
}

void alEvtqPostEvent(ALEventQueue *evtq, ALEvent *evt, ALMicroTime delta) {
    (void) evtq;
    (void) evt;
    (void) delta;
}

void alSynAddPlayer(ALSynth *s, ALPlayer *client) {
    (void) s;
    (void) client;
}

s32 alSynAllocVoice(ALSynth *s, ALVoice *v, ALVoiceConfig *vc) {
    (void) s;
    (void) v;
    (void) vc;
    return 0; /* no voice */
}

void alSynFreeVoice(ALSynth *s, ALVoice *voice) {
    (void) s;
    (void) voice;
}

void alSynStartVoice(ALSynth *s, ALVoice *voice, ALWaveTable *w) {
    (void) s;
    (void) voice;
    (void) w;
}

void alSynStopVoice(ALSynth *s, ALVoice *voice) {
    (void) s;
    (void) voice;
}

void alSynSetVol(ALSynth *s, ALVoice *v, s16 vol, ALMicroTime delta) {
    (void) s;
    (void) v;
    (void) vol;
    (void) delta;
}

void alSynSetPitch(ALSynth *s, ALVoice *voice, f32 ratio) {
    (void) s;
    (void) voice;
    (void) ratio;
}

void alSynSetPan(ALSynth *s, ALVoice *voice, ALPan pan) {
    (void) s;
    (void) voice;
    (void) pan;
}

void alSynSetFXMix(ALSynth *s, ALVoice *voice, u8 fxmix) {
    (void) s;
    (void) voice;
    (void) fxmix;
}

void alCSeqNew(ALCSeq *seq, u8 *ptr) {
    (void) ptr;
    memset(seq, 0, sizeof(*seq));
}

void alSeqpSetBank(ALSeqPlayer *seqp, ALBank *b) {
    (void) seqp;
    (void) b;
}

void alCSPNew(ALCSPlayer *seqp, ALSeqpConfig *config) {
    (void) config;
    memset(seqp, 0, sizeof(*seqp));
}

void alCSPSetSeq(ALCSPlayer *seqp, ALCSeq *seq) {
    (void) seqp;
    (void) seq;
}

void alCSPPlay(ALCSPlayer *seqp) {
    (void) seqp;
}

void alCSPStop(ALCSPlayer *seqp) {
    (void) seqp;
}

s32 alCSPGetState(ALCSPlayer *seqp) {
    (void) seqp;
    return AL_STOPPED;
}

void alCSPSetVol(ALCSPlayer *seqp, s16 vol) {
    (void) seqp;
    (void) vol;
}

/* The AI: no output yet */
s32 osAiSetFrequency(u32 frequency) {
    return (s32) frequency;
}

s32 osAiSetNextBuffer(void *buf, u32 size) {
    (void) buf;
    (void) size;
    return 0;
}

u32 osAiGetLength(void) {
    return 0;
}
