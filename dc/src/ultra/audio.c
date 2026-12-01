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

void alBnkfNew(ALBankFile *f, u8 *table) {
    (void) f;
    (void) table;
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
