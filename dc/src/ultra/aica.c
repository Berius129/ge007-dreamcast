/*
 * ge007-dreamcast: the N64 synthesizer's voices on the AICA's channels (see dc/PORTING.md,
 * "Sound"). Built unless DC_AUDIO_RSP is defined, which keeps the software mix
 * (dc/src/ultra/aspmain.c and the KOS stream in audio.c).
 *
 * The synthesizer runs as before: the players' callbacks, the parameter updates each voice's
 * envelope mixer gets, the voices' allocation. alAudioFrame (synthesizer.c's is renamed
 * alAudioFrameRsp by fixups.py) walks each voice's updates as env.c's alEnvmixerPull does,
 * with the same volume arithmetic, but instead of a command list for the RSP it makes timed
 * commands for the AICA's ARM7 (dc/aica/arm.c): start a sample, its pitch, its volume ramps,
 * stop. Nothing is mixed on the SH-4.
 *  - The samples: each wave is decoded (ADPCM, aspmain.c's decoder) to 16-bit PCM the first
 *    time it plays and kept in sound RAM, from AI_CACHE_START to AI_CACHE_END, allocated round the
 *    area as a ring: the waves in the way are dropped, unless a voice still uses them (or
 *    stopped less than a second ago).
 *  - The time: the game still sizes each audio frame by osAiGetLength. A frame's commands
 *    wait until the game gives its buffer to the AI (osAiSetNextBuffer, a frame later); the
 *    buffer is then queued after the last one in the AICA's time (its clock: ticks of 8
 *    samples at 22050 Hz), and each command is due at its sample's tick.
 *  - The reverb: the AICA's DSP, programmed from the effect's parameters (dsp_build).
 */
#include "dc_ultra.h"
#include "libultra/audio/synthInternals.h"

Acmd *alAudioFrameRsp(Acmd *cmdList, s32 *cmdLen, s16 *outBuf, s32 outLen);

#ifdef DC_AUDIO_RSP
Acmd *alAudioFrame(Acmd *cmdList, s32 *cmdLen, s16 *outBuf, s32 outLen) {
    return alAudioFrameRsp(cmdList, cmdLen, outBuf, outLen);
}
#else
#include <dc/spu.h>
#include <dc/g2bus.h>
#include <math.h>
#include "../../aica/aica_iface.h"
#include "aica_arm.h"

#define SPU 0xA0800000u    /* sound RAM, from the SH-4 */
#define SPUREG 0xA0700000u /* the AICA's registers, from the SH-4 */
#define UNITY_PITCH 0x8000
#ifndef MAX_RATIO
#define MAX_RATIO 1.99996f
#endif

void dc_adpcm_decode(const s16 *book, s32 entries, const u8 *in, s16 *out, s32 frames);

/* ---- Statistics (DC_AUDIO_LOG) ---- */
static u32 sMisses, sMissBytes, sMissUs, sCmds, sDropped, sUnder, sFailed;

/* ---- The commands of an audio frame, until the AI gets its buffer ---- */

typedef struct {
    u32 w[8]; /* as aica_iface.h; w[0] the synthesizer's sample time until queued */
} Cmd;

#define BATCH_CMDS 256
typedef struct {
    u32 key;   /* the frame's output buffer (physical) */
    u32 start; /* its first sample */
    u32 n;
    Cmd cmd[BATCH_CMDS];
} Batch;

static Batch sBatch[4];
static Batch *sCur;
static u32 sBatchAge[4], sAge;

static void emit(u32 t, u32 op, u32 v, u32 arg, u32 a, u32 b, u32 c, u32 d, u32 e) {
    Cmd *k;

    if (sCur == NULL || sCur->n >= BATCH_CMDS) {
        sDropped++;
        return;
    }
    k = &sCur->cmd[sCur->n++];
    k->w[0] = t, k->w[1] = op | v << 8 | arg << 16;
    k->w[2] = a, k->w[3] = b, k->w[4] = c, k->w[5] = d, k->w[6] = e, k->w[7] = 0;
}

/* ---- The sample cache ---- */

typedef struct {
    ALWaveTable *wave;
    u32 addr, size; /* in sound RAM; addr 0: not there */
    u32 loops;      /* loop start | loop end << 16 */
    s32 refs;       /* voices playing it */
    s32 lastUse;    /* the sample time of its last stop */
} Wave;

#define WAVES 1024 /* a power of two */
static Wave sWave[WAVES];
static u32 sNext = AI_CACHE_START;
static s16 sPcm[65536 + 64] __attribute__((aligned(32)));
static u8 sRaw[65536 / 16 * 9 + 64] __attribute__((aligned(32)));

static Wave *wave_slot(ALWaveTable *w) {
    u32 i = ((u32) w >> 2) * 2654435761u;
    u32 k;

    for (k = 0; k < WAVES; k++) {
        Wave *e = &sWave[(i + k) & (WAVES - 1)];

        if (e->wave == w) {
            return e;
        }
        if (e->wave == NULL) {
            e->wave = w;
            return e;
        }
    }
    return NULL;
}

static int busy(const Wave *e) {
    return e->refs > 0 || (s32) (alGlobals->drvr.curSamples - e->lastUse) < 22050;
}

/* Room for size bytes, the waves in the way dropped; 0 if every place is in use */
static u32 cache_alloc(u32 size) {
    int tries;

    for (tries = 0; tries < WAVES; tries++) {
        Wave *blocker = NULL;
        u32 k;

        if (sNext + size > AI_CACHE_END) {
            sNext = AI_CACHE_START;
        }
        for (k = 0; k < WAVES; k++) {
            Wave *e = &sWave[k];

            if (e->addr != 0 && e->addr < sNext + size && sNext < e->addr + e->size && busy(e)) {
                blocker = e;
                break;
            }
        }
        if (blocker == NULL) {
            const u32 at = sNext;

            for (k = 0; k < WAVES; k++) {
                Wave *e = &sWave[k];

                if (e->addr != 0 && e->addr < at + size && at < e->addr + e->size) {
                    e->addr = 0;
                }
            }
            sNext = at + size;
            return at;
        }
        sNext = blocker->addr + blocker->size;
    }
    return 0;
}

/* The wave in sound RAM, decoded and loaded the first time; NULL if it cannot be */
static Wave *wave_get(ALWaveTable *w) {
    Wave *e = wave_slot(w);
    u32 n, total, bytes, at;
    s32 lstart = -1, lend = 0;
    uint64_t t0;

    if (e == NULL) {
        return NULL;
    }
    if (e->addr != 0) {
        return e;
    }
    t0 = timer_us_gettime64();
    if (w->type == AL_ADPCM_WAVE) {
        const ALADPCMBook *book = w->waveInfo.adpcmWave.book;
        const ALADPCMloop *loop = w->waveInfo.adpcmWave.loop;
        u32 frames = (u32) w->len / 9;

        if (book == NULL) {
            return NULL;
        }
        if (frames > 65536 / 16 - 4) {
            frames = 65536 / 16 - 4;
        }
        dc_rom_read(sRaw, (u32) w->base, frames * 9);
        dc_adpcm_decode(book->book, book->order * book->npredictors * 8, sRaw, sPcm, (s32) frames);
        n = frames * 16;
        if (loop != NULL && loop->count != 0) {
            lstart = (s32) loop->start, lend = (s32) loop->end;
        }
    } else if (w->type == AL_RAW16_WAVE) {
        const ALRawLoop *loop = w->waveInfo.rawWave.loop;

        n = (u32) w->len / 2;
        if (n > 65536 - 64) {
            n = 65536 - 64;
        }
        dc_rom_read(sPcm, (u32) w->base, n * 2); /* made native by alBnkfNew */
        if (loop != NULL && loop->count != 0) {
            lstart = (s32) loop->start, lend = (s32) loop->end;
        }
    } else {
        return NULL;
    }
    if (lstart >= 0 && lend > lstart && (u32) lend <= n) {
        /* the loop's end is exclusive: after it, its start (the interpolation's neighbour) */
        sPcm[lend] = sPcm[lstart];
        e->loops = (u32) lstart | (u32) lend << 16;
        total = (u32) lend + 1;
    } else {
        /* played once: then a loop of silence, so the channel stays keyed on until stopped */
        if (n > 65535 - 32) {
            n = 65535 - 32;
        }
        memset(&sPcm[n], 0, 32 * sizeof(s16));
        e->loops = n | (n + 32) << 16;
        total = n + 32;
    }
    bytes = (total * 2 + 31) & ~31u;
    at = cache_alloc(bytes);
    if (at == 0) {
        sFailed++;
        return NULL;
    }
    spu_memload_sq(at, sPcm, bytes);
    e->addr = at, e->size = bytes;
    sMisses++;
    sMissBytes += bytes;
    sMissUs += (u32) (timer_us_gettime64() - t0);
    return e;
}

/* ---- The voices ---- */

static struct {
    Wave *wave;
    int unity;
} sVoice[AI_VOICES];

/* The AICA's pitch register for the resampler's ratio (input samples an output sample at
   22050 Hz): 22050 * ratio = 44100 * 2^OCT * (1024 + FNS) / 1024 */
static u32 pitch_reg(int v, f32 ratio) {
    f32 x;
    int oct = 0;
    s32 fns;

    if (sVoice[v].unity) {
        ratio = 1.0f;
    }
    /* as alResamplePull: clipped and quantized */
    if (ratio > MAX_RATIO) {
        ratio = MAX_RATIO;
    }
    ratio = (f32) (s32) (ratio * UNITY_PITCH) / UNITY_PITCH;
    x = ratio * 0.5f;
    if (x <= 0.0f) {
        return 8u << 11;
    }
    while (x >= 2.0f && oct < 7) {
        x *= 0.5f, oct++;
    }
    while (x < 1.0f && oct > -8) {
        x *= 2.0f, oct--;
    }
    fns = (s32) ((x - 1.0f) * 1024.0f + 0.5f);
    if (fns >= 1024) {
        if (oct < 7) {
            oct++, fns = 0;
        } else {
            fns = 1023;
        }
    }
    if (fns < 0) {
        fns = 0;
    }
    return ((u32) oct & 15) << 11 | (u32) fns;
}

static void voice_release(int v, s32 t) {
    if (sVoice[v].wave != NULL) {
        sVoice[v].wave->refs--;
        sVoice[v].wave->lastUse = t;
        sVoice[v].wave = NULL;
    }
}

static void voice_start(int v, s32 t, ALWaveTable *w, int unity, f32 pitch) {
    Wave *e = wave_get(w);

    voice_release(v, t);
    sVoice[v].unity = unity;
    if (e == NULL) {
        emit(t, AI_OP_STOP, v, 0, 0, 0, 0, 0, 0);
        return;
    }
    e->refs++;
    sVoice[v].wave = e;
    emit(t, AI_OP_START, v, pitch_reg(v, pitch), e->addr, e->loops, 1, 0, 0);
}

static void voice_stop(int v, s32 t) {
    voice_release(v, t);
    sVoice[v].unity = 0;
    emit(t, AI_OP_STOP, v, 0, 0, 0, 0, 0, 0);
}

/* ---- The envelope mixer (env.c), its updates turned into commands ---- */

#define EQPOWER_LENGTH 128
static const s16 eqpower[EQPOWER_LENGTH] = {
    32767, 32764, 32757, 32744, 32727, 32704, 32677, 32644, 32607, 32564, 32517, 32464, 32407, 32344, 32277,
    32205, 32127, 32045, 31958, 31866, 31770, 31668, 31561, 31450, 31334, 31213, 31087, 30957, 30822, 30682,
    30537, 30388, 30234, 30075, 29912, 29744, 29572, 29395, 29214, 29028, 28838, 28643, 28444, 28241, 28033,
    27821, 27605, 27385, 27160, 26931, 26698, 26461, 26220, 25975, 25726, 25473, 25216, 24956, 24691, 24423,
    24151, 23875, 23596, 23313, 23026, 22736, 22442, 22145, 21845, 21541, 21234, 20924, 20610, 20294, 19974,
    19651, 19325, 18997, 18665, 18331, 17993, 17653, 17310, 16965, 16617, 16266, 15913, 15558, 15200, 14840,
    14477, 14113, 13746, 13377, 13006, 12633, 12258, 11881, 11503, 11122, 10740, 10357, 9971,  9584,  9196,
    8806,  8415,  8023,  7630,  7235,  6839,  6442,  6044,  5646,  5246,  4845,  4444,  4042,  3640,  3237,
    2833,  2429,  2025,  1620,  1216,  810,   405,   0
};

static f32 getVol(f32 ivol, s32 samples, s16 ratem, u16 ratel) {
    f32 rate = ((f32) (ratem << 16) + (f32) ratel) / 65536.0;

    ivol += (rate * (f32) samples) * 0.125;
    return ivol;
}

static s16 getRate(f32 vol, f32 tgt, s32 count, u16 *ratel) {
    f32 tempf2;
    s16 s;

    if (count == 0) {
        if (tgt >= vol) {
            *ratel = 0xffff;
            return 0x7fff;
        }
        *ratel = 0;
        return -0x8000;
    }
    tempf2 = ((tgt - vol) / count) * 8.0;
    if (tempf2 < 0.0f) {
        tempf2 -= 1.0f;
    }
    s = (s16) tempf2;
    *ratel = (s16) (0xffff * (tempf2 - (f32) s));
    return (s16) tempf2;
}

/* ---- The sends: a voice's dry and wet amounts (Q15) as the channels' levels. The volumes
   are scaled by the larger (TL, the ARM's), the dry path by DISDL and the DSP's by IMXL (both
   in steps of 8 TL units, 3 dB) and the input bus ISEL, which the DSP program scales by
   0, 2, 4 or 6 TL units more: the wet amount to 2 units (0.75 dB) ---- */

static int sDspOn, sDspTried; /* the reverb's program is running; tried */

static u32 tl_units(s32 num, s32 den) {
    /* -16 log2(num / den), rounded */
    return (u32) (16.0f * log2f((f32) den / (f32) num) + 0.5f);
}

static void sends(s32 dry, s32 wet, u32 *level, u32 *sendsWord) {
    u32 disdl = 15, imxl = 0, isel = 0, m;

    if (!sDspOn) {
        wet = 0;
    }
    m = (u32) (dry > wet ? dry : wet);
    *level = m;
    if (m == 0) {
        *sendsWord = 0;
        return;
    }
    if (dry < (s32) m) {
        const u32 a = dry <= 0 ? 255 : (tl_units(dry, m) + 4) / 8;

        disdl = a > 14 ? 0 : 15 - a;
    }
    if (wet > 0) {
        u32 a = tl_units(wet, m), steps = a / 8, fine = (a % 8 + 1) / 2;

        if (fine == 4) {
            steps++, fine = 0;
        }
        if (steps <= 14) {
            imxl = 15 - steps, isel = fine;
        }
    }
    *sendsWord = disdl | imxl << 4 | isel << 8;
}

/* _pullSubFrame: count samples from t on. The volumes, once changed, as A_INIT sets them */
static void sub_frame(int v, ALEnvMixer *e, s32 t, s32 count) {
    if (count == 0 || !e->first) {
        return;
    }
    e->first = 0;
    e->ltgt = (e->volume * eqpower[e->pan]) >> 15;
    e->lratm = getRate(e->cvolL, e->ltgt, e->segEnd, &e->lratl);
    e->rtgt = (e->volume * eqpower[EQPOWER_LENGTH - e->pan - 1]) >> 15;
    e->rratm = getRate(e->cvolR, e->rtgt, e->segEnd, &e->rratl);
    {
        u32 level, sendsWord;

        sends(e->dryamt, e->wetamt, &level, &sendsWord);
        emit(t, AI_OP_VOL, v, 0, (u16) e->cvolL | (u32) (u16) e->cvolR << 16, (u16) e->ltgt | (u32) (u16) e->rtgt << 16,
             (u32) e->lratm << 16 | e->lratl, (u32) e->rratm << 16 | e->rratl, level);
        if (sCur != NULL && sCur->n > 0) {
            sCur->cmd[sCur->n - 1].w[7] = sendsWord;
        }
    }
}

/* alEnvmixerPull for outCount samples from sampleOffset */
static void env_pull(int v, ALEnvMixer *e, s32 outCount, s32 sampleOffset) {
    s32 lastOffset, thisOffset = sampleOffset, at = sampleOffset, samples, fVol;
    ALParam *thisParam;

    while (e->ctrlList != 0) {
        lastOffset = thisOffset;
        thisOffset = e->ctrlList->delta;
        samples = thisOffset - lastOffset;
        if (samples > outCount) {
            break;
        }
        switch (e->ctrlList->type) {
            case AL_FILTER_START_VOICE_ALT: {
                ALStartParamAlt *param = (ALStartParamAlt *) e->ctrlList;
                ALFilter *f = (ALFilter *) e;
                s32 tmp;

                if (param->unity) {
                    (*e->filter.setParam)(&e->filter, AL_FILTER_SET_UNITY_PITCH, 0);
                }
                (*e->filter.setParam)(&e->filter, AL_FILTER_SET_WAVETABLE, param->wave);
                (*e->filter.setParam)(&e->filter, AL_FILTER_START, 0);
                e->first = 1;
                e->delta = 0;
                e->segEnd = param->samples;
                tmp = ((s32) param->volume * (s32) param->volume) >> 15;
                e->volume = (s16) tmp;
                e->pan = param->pan;
                e->dryamt = eqpower[param->fxMix];
                e->wetamt = eqpower[EQPOWER_LENGTH - param->fxMix - 1];
                if (param->samples) {
                    e->cvolL = 1;
                    e->cvolR = 1;
                } else {
                    e->cvolL = (e->volume * eqpower[e->pan]) >> 15;
                    e->cvolR = (e->volume * eqpower[EQPOWER_LENGTH - e->pan - 1]) >> 15;
                }
                if (f->source) {
                    union {
                        f32 f;
                        s32 i;
                    } data;

                    data.f = param->pitch;
                    (*f->source->setParam)(f->source, AL_FILTER_SET_PITCH, (void *) data.i);
                }
                voice_start(v, thisOffset, param->wave, param->unity, param->pitch);
                break;
            }
            case AL_FILTER_SET_FXAMT:
            case AL_FILTER_SET_PAN:
            case AL_FILTER_SET_VOLUME:
                sub_frame(v, e, lastOffset, samples);
                e->delta += samples;
                if (e->delta >= e->segEnd) {
                    e->ltgt = (e->volume * eqpower[e->pan]) >> 15;
                    e->rtgt = (e->volume * eqpower[EQPOWER_LENGTH - e->pan - 1]) >> 15;
                    e->delta = e->segEnd;
                    e->cvolL = e->ltgt;
                    e->cvolR = e->rtgt;
                } else {
                    e->cvolL = getVol(e->cvolL, e->delta, e->lratm, e->lratl);
                    e->cvolR = getVol(e->cvolR, e->delta, e->rratm, e->rratl);
                }
                if (e->cvolL == 0) {
                    e->cvolL = 1;
                }
                if (e->cvolR == 0) {
                    e->cvolR = 1;
                }
                if (e->ctrlList->type == AL_FILTER_SET_PAN) {
                    e->pan = (s16) e->ctrlList->data.i;
                }
                if (e->ctrlList->type == AL_FILTER_SET_VOLUME) {
                    e->delta = 0;
                    fVol = e->ctrlList->data.i;
                    fVol = (fVol * fVol) >> 15;
                    e->volume = (s16) fVol;
                    e->segEnd = e->ctrlList->moredata.i;
                }
                if (e->ctrlList->type == AL_FILTER_SET_FXAMT) {
                    e->dryamt = eqpower[e->ctrlList->data.i];
                    e->wetamt = eqpower[EQPOWER_LENGTH - e->ctrlList->data.i - 1];
                }
                e->first = 1;
                break;
            case AL_FILTER_START_VOICE: {
                ALStartParam *p = (ALStartParam *) e->ctrlList;
                const ALResampler *r = (const ALResampler *) e->filter.source;

                if (p->unity) {
                    (*e->filter.setParam)(&e->filter, AL_FILTER_SET_UNITY_PITCH, 0);
                }
                (*e->filter.setParam)(&e->filter, AL_FILTER_SET_WAVETABLE, p->wave);
                (*e->filter.setParam)(&e->filter, AL_FILTER_START, 0);
                voice_start(v, thisOffset, p->wave, p->unity, r != NULL ? r->ratio : 1.0f);
                break;
            }
            case AL_FILTER_STOP_VOICE:
                sub_frame(v, e, lastOffset, samples);
                (*e->filter.setParam)(&e->filter, AL_FILTER_RESET, 0);
                voice_stop(v, thisOffset);
                break;
            case AL_FILTER_FREE_VOICE: {
                ALFreeParam *param = (ALFreeParam *) e->ctrlList;

                param->pvoice->offset = 0;
                _freePVoice(&alGlobals->drvr, (PVoice *) param->pvoice);
                break;
            }
            default:
                sub_frame(v, e, lastOffset, samples);
                e->delta += samples;
                (*e->filter.setParam)(&e->filter, e->ctrlList->type, (void *) e->ctrlList->data.i);
                if (e->ctrlList->type == AL_FILTER_SET_PITCH && sVoice[v].wave != NULL) {
                    emit(thisOffset, AI_OP_PITCH, v, pitch_reg(v, e->ctrlList->data.f), 0, 0, 0, 0, 0);
                }
                break;
        }
        at = thisOffset;
        outCount -= samples;
        thisParam = e->ctrlList;
        e->ctrlList = e->ctrlList->next;
        if (e->ctrlList == 0) {
            e->ctrlTail = 0;
        }
        __freeParam(thisParam);
    }
    if (e->motion == AL_PLAYING) {
        sub_frame(v, e, at, outCount);
        e->delta += outCount;
    }
    if (e->delta > e->segEnd) {
        e->delta = e->segEnd;
    }
}

/* ---- The reverb on the AICA's DSP ----
   Rare's effect (reverb.c's alFxPull, its sections from the game's parameters: audi.c's
   CUSTOM_FX_PARAMS_N) as a DSP program, built once. The RSP's version works on one delay
   line of 16-bit samples, 160 samples at a time: the aux bus's left and right (0.707 each) are
   written at the line's input, then each section in turn reads its input and output taps
   (x and z), makes y = z + ff * x, writes x + fb * y back at its input tap, low-passes y, writes
   it at its output tap and adds gain * y to the effect's output, which goes to both sides.
   With the taps the game uses, no section reads what a later one wrote less than a block
   before, so a sample at a time gives the same result. Here:
    - the DSP runs at 44100 Hz: the taps are twice as far, the low-pass filters' pole is the
      square root of the RSP's (the same time constant), the other coefficients the same;
    - the line is a ring in sound RAM (AI_RING), in the DSP's 16-bit float format;
    - all its reads are done first (the DSP reads memory only on odd steps, the value two
      steps later), what a section wrote earlier in the same sample is taken from TEMP;
    - only the last write of a sample to each tap is done;
    - the chorus section's modulation (a fraction of a sample, a period of 5 s: inaudible) is
      left out: its output tap is fixed;
    - its input is the sum of the four buses MIXS[0..3] the channels send to (ISEL: 0, 2, 4, 6
      TL units less, see sends()), times 0.707. Its output is EFREG[0], to both sides. */

#define DSP_REG(r) (SPUREG + 0x3000 + (r))
#define DSP_STEPS 128

typedef struct {
    u16 w[4];
    u16 coef;
} DspIns;

static DspIns sProg[DSP_STEPS];
static int sSteps, sDspFull;
static u16 sMadrs[64];
static int sMadrsN;
static int sPendTemp = -1, sPendMem = -1, sPendEf; /* stores of the last value, on the next step */

static u16 dsp_coef(f32 c) {
    s32 y = (s32) lrintf(c * 4096.0f);

    y = y > 4095 ? 4095 : y < -4096 ? -4096 : y;
    return (u16) (y << 3);
}

static int dsp_madrs(u32 off) {
    int i;

    for (i = 0; i < sMadrsN; i++) {
        if (sMadrs[i] == off) {
            return i;
        }
    }
    if (sMadrsN == 64) {
        sDspFull = 1;
        return 0;
    }
    sMadrs[sMadrsN] = (u16) off;
    return sMadrsN++;
}

static DspIns *dsp_new(void) {
    DspIns *in;

    if (sSteps >= DSP_STEPS) {
        sDspFull = 1;
        return &sProg[DSP_STEPS - 1];
    }
    in = &sProg[sSteps++];
    memset(in, 0, sizeof(*in));
    return in;
}

/* ACC stays: X * 0 + ACC (not all zero: the DSP's empty step is not a no-op) */
static DspIns *dsp_keep(void) {
    DspIns *in = dsp_new();

    in->w[1] = 1 << 13; /* YSEL 1: the coefficient, 0 */
    in->w[2] = 1;       /* BSEL: ACC */
    return in;
}

/* The pending stores of the last value (SHIFTED: the step before's ACC) go on this step */
static void dsp_stores(DspIns *in) {
    if (sPendTemp >= 0) {
        in->w[0] |= 1 << 8 | (u16) (sPendTemp << 1);
    }
    if (sPendMem >= 0) {
        in->w[2] |= 1 << 14; /* MWT */
        in->w[3] |= (u16) (dsp_madrs((u32) sPendMem) << 9);
    }
    if (sPendEf) {
        in->w[2] |= 1 << 12; /* EWT, EFREG[0] */
    }
    sPendTemp = sPendMem = -1;
    sPendEf = 0;
}

/* A step to come: if a store to memory waits, it must be odd (the steps between keep ACC) */
static DspIns *dsp_next(void) {
    DspIns *in;

    if (sPendMem >= 0 && (sSteps & 1) == 0) {
        dsp_keep();
    }
    in = dsp_new();
    dsp_stores(in);
    return in;
}

enum { OPD_TEMP, OPD_MEMS, OPD_MIXS };
typedef struct {
    int kind, idx;
} Opd;

#define B_ZERO 0
#define B_ACC 1

/* ACC = x * c + (0 or ACC) */
static void dsp_mac(Opd x, f32 c, int b) {
    DspIns *in;

    if (x.kind == OPD_TEMP && sPendTemp == x.idx) {
        dsp_next(); /* a step writes TEMP after reading it: the store first */
        if (b == B_ACC) {
            sDspFull = 1; /* ACC would be lost: not made by this builder */
        }
    }
    in = dsp_next();

    if (x.kind == OPD_TEMP) {
        in->w[0] |= (u16) (x.idx << 9); /* TRA */
    } else {
        in->w[1] |= 1 << 15 | (u16) ((x.kind == OPD_MEMS ? x.idx : 0x20 + x.idx) << 7); /* XSEL, IRA */
    }
    in->w[1] |= 1 << 13; /* YSEL 1 */
    in->w[2] |= b == B_ACC ? 1 : 2; /* BSEL or ZERO */
    in->coef = dsp_coef(c);
}

/* The value just made (in ACC) stored on the next step: to TEMP, the ring, EFREG[0] */
static void dsp_store(int temp, s32 memOff, int ef) {
    sPendTemp = temp, sPendMem = memOff, sPendEf = ef;
}

#define MAX_TAPS 32
static u32 sTapOff[MAX_TAPS];
static int sTapTemp[MAX_TAPS]; /* TEMP holding what this sample wrote there, or -1 */
static int sTapMems[MAX_TAPS]; /* MEMS holding what the ring held, or -1 */
static int sTaps;

static int tap(u32 off) {
    int i;

    for (i = 0; i < sTaps; i++) {
        if (sTapOff[i] == off) {
            return i;
        }
    }
    if (sTaps == MAX_TAPS) {
        sDspFull = 1;
        return 0;
    }
    sTapOff[sTaps] = off, sTapTemp[sTaps] = -1, sTapMems[sTaps] = -1;
    return sTaps++;
}

/* What a section reads at a tap: what this sample wrote there, else the ring's (read first) */
static Opd tap_read(int t) {
    Opd o;

    if (sTapTemp[t] >= 0) {
        o.kind = OPD_TEMP, o.idx = sTapTemp[t];
    } else {
        o.kind = OPD_MEMS, o.idx = sTapMems[t];
    }
    return o;
}

typedef struct {
    int in, out;    /* taps */
    f32 ff, fb, gain, lp;
    int hasLp, rs;
    int writeIn, writeOut; /* the sample's last writes to the taps */
} Sec;

static void dsp_build(const ALFx *fx) {
    Sec sec[8];
    int nsec = fx->section_count < 8 ? fx->section_count : 8;
    int i, k, nread = 0, temp = 0, inTap, nOut = 0;
    int outTemp[8];
    f32 outGain[8];
    int lastWriter[MAX_TAPS]; /* section writing each tap last: -1 the input */

    sSteps = sMadrsN = sTaps = 0;
    sDspFull = 0;
    sPendTemp = sPendMem = -1, sPendEf = 0;
    inTap = tap(0);
    for (k = 0; k < MAX_TAPS; k++) {
        lastWriter[k] = -2;
    }
    lastWriter[inTap] = -1;

    /* the sections, and which taps each reads from the ring (not written before it in the
       sample: the input's tap is) */
    for (i = 0; i < nsec; i++) {
        const ALDelay *d = &fx->delay[i];
        Sec *c = &sec[i];

        c->in = tap(d->input * 2), c->out = tap(d->output * 2);
        c->ff = d->ffcoef / 32768.0f, c->fb = d->fbcoef / 32768.0f, c->gain = d->gain / 32768.0f;
        c->hasLp = d->lp != NULL && d->rs == NULL;
        c->lp = c->hasLp ? sqrtf((f32) ((d->lp->fc * 16384) >> 15) / 16384.0f) : 0.0f;
        c->rs = d->rs != NULL;
        if (lastWriter[c->in] == -2 && sTapMems[c->in] < 0) {
            sTapMems[c->in] = nread++;
        }
        if (lastWriter[c->out] == -2 && sTapMems[c->out] < 0) {
            sTapMems[c->out] = nread++;
        }
        if (c->fb != 0.0f) {
            lastWriter[c->in] = i;
        }
        if (!c->rs) {
            lastWriter[c->out] = i;
        }
    }
    for (i = 0; i < nsec; i++) {
        sec[i].writeIn = sec[i].fb != 0.0f && lastWriter[sec[i].in] == i;
        sec[i].writeOut = !sec[i].rs && lastWriter[sec[i].out] == i;
    }

    /* the reads: MRD on odd steps, its value to MEMS by IWT two steps later */
    for (k = 0; k < sTaps; k++) {
        if (sTapMems[k] >= 0) {
            DspIns *in;

            if ((sSteps & 1) == 0) {
                dsp_keep();
            }
            in = dsp_keep();
            in->w[2] |= 1 << 13; /* MRD */
            in->w[3] |= (u16) (dsp_madrs(sTapOff[k]) << 9);
            if (sSteps >= 3 && (sProg[sSteps - 3].w[2] & (1 << 13))) {
                const int prev = (int) (sProg[sSteps - 3].w[3] >> 9) & 63;
                int t;

                for (t = 0; t < sTaps; t++) {
                    if (sTapMems[t] >= 0 && dsp_madrs(sTapOff[t]) == prev) {
                        in->w[1] |= 1 << 6 | (u16) (sTapMems[t] << 1); /* IWT */
                    }
                }
            }
        }
    }
    if (nread > 0) {
        /* the last read's IWT */
        const int prev = (int) (sProg[sSteps - 1].w[3] >> 9) & 63;
        DspIns *in;
        int t;

        dsp_keep();
        in = dsp_keep();
        for (t = 0; t < sTaps; t++) {
            if (sTapMems[t] >= 0 && dsp_madrs(sTapOff[t]) == prev) {
                in->w[1] |= 1 << 6 | (u16) (sTapMems[t] << 1);
            }
        }
    }

    /* the input: 0.707 x the buses */
    for (k = 0; k < 4; k++) {
        Opd m = { OPD_MIXS, k };

        dsp_mac(m, 0.70711f * exp2f(-(f32) k / 8.0f), k == 0 ? B_ZERO : B_ACC);
    }
    sTapTemp[inTap] = temp;
    dsp_store(temp++, lastWriter[inTap] == -1 ? 0 : -1, 0);

    for (i = 0; i < nsec; i++) {
        Sec *c = &sec[i];
        const Opd x = tap_read(c->in), z = tap_read(c->out);
        Opd y;
        int ty = temp++, yt;

        /* y = z + ff x */
        dsp_mac(z, 1.0f, B_ZERO);
        if (c->ff != 0.0f) {
            dsp_mac(x, c->ff, B_ACC);
        }
        dsp_store(ty, c->writeOut && !c->hasLp ? (s32) sTapOff[c->out] : -1, 0);
        y.kind = OPD_TEMP, y.idx = ty;
        if (c->fb != 0.0f) {
            /* x + fb y, at the input tap (y's store happens on the first of these steps) */
            const int tx = temp++;

            dsp_mac(x, 1.0f, B_ZERO);
            dsp_mac(y, c->fb, B_ACC);
            dsp_store(tx, c->writeIn ? (s32) sTapOff[c->in] : -1, 0);
            sTapTemp[c->in] = tx;
        } else if (c->hasLp) {
            dsp_next(); /* y stored before it is read */
            dsp_keep();
        }
        yt = ty;
        if (c->hasLp) {
            /* y = (1 - a) y + a y[-1]: the state in TEMP 48 + 2i, a sample later at 49 + 2i
               (TEMP's addresses move with the ring's counter) */
            const Opd prev = { OPD_TEMP, 49 + 2 * i };

            dsp_mac(y, 1.0f - c->lp, B_ZERO);
            dsp_mac(prev, c->lp, B_ACC);
            dsp_store(48 + 2 * i, c->writeOut ? (s32) sTapOff[c->out] : -1, 0);
            yt = 48 + 2 * i;
        }
        if (!c->rs) {
            sTapTemp[c->out] = yt;
        }
        if (c->gain != 0.0f && !c->rs) {
            outTemp[nOut] = yt, outGain[nOut++] = c->gain;
        }
    }
    /* the output, to EFREG[0] */
    if (nOut == 0) {
        dsp_next();
    }
    for (k = 0; k < nOut; k++) {
        Opd o = { OPD_TEMP, outTemp[k] };

        if (k == 0) {
            dsp_next(); /* the last section's stores, before its value is read */
            dsp_keep();
        }
        dsp_mac(o, outGain[k], k == 0 ? B_ZERO : B_ACC);
    }
    dsp_store(-1, -1, 1);
    dsp_next();
    if (temp >= 48) {
        sDspFull = 1;
    }
}

/* The program to the AICA, the ring cleared (0x6000: the float format's zero) */
static void dsp_setup(const ALFx *fx) {
    u32 ringWords = 8192, rbl = 0;
    int i;

    if (fx == NULL || fx->section_count == 0 || fx->delay == NULL) {
        return;
    }
    while (ringWords < fx->length * 2 + 2 && rbl < 2) {
        ringWords <<= 1, rbl++;
    }
    dsp_build(fx);
    if (sDspFull || fx->length * 2 + 2 > ringWords) {
        dc_log("ai: reverb not played: %d steps, %d addresses, length %u\n", sSteps, sMadrsN,
               (unsigned int) fx->length);
        return;
    }
    /* The ring first: the DSP runs whatever program it has as it is written, and until RBP and
       RBL are set its writes go to the ring's reset place, sound RAM's start (the ARM's code) */
    g2_write_32(SPUREG + 0x2804, (AI_RING / 2048) | rbl << 13);
    spu_memset_sq(AI_RING, 0x60006000, ringWords * 2);
    for (i = 0; i < 64; i++) {
        g2_write_32(DSP_REG(0x200 + 4 * i), i < sMadrsN ? sMadrs[i] : 0);
    }
    for (i = 0; i < DSP_STEPS; i++) {
        const DspIns *in = &sProg[i];
        int w;

        g2_write_32(DSP_REG(4 * i), i < sSteps ? in->coef : 0);
        for (w = 0; w < 4; w++) {
            g2_write_32(DSP_REG(0x400 + 4 * (i * 4 + w)), i < sSteps ? in->w[w] : 0);
        }
    }
    for (i = 0; i < 16; i++) {
        g2_write_32(SPUREG + 0x2000 + 4 * i, i == 0 ? 15 << 8 : 0); /* EFREG[0] at 0 dB, both sides */
    }
    sDspOn = 1;
#if DC_AUDIO_LOG
    for (i = 0; i < sSteps; i++) {
        dc_log("dsp %3d: %04x %04x %04x %04x coef %04x\n", i, sProg[i].w[0], sProg[i].w[1], sProg[i].w[2], sProg[i].w[3],
               sProg[i].coef);
    }
    for (i = 0; i < sMadrsN; i++) {
        dc_log("madrs %d: %u\n", i, sMadrs[i]);
    }
#endif
    dc_log("ai: reverb on the DSP: %d steps, %d addresses, ring %u words\n", sSteps, sMadrsN,
           (unsigned int) ringWords);
}

/* ---- The synthesizer's frame (synthesizer.c) ---- */

static s32 timeToSamplesNoRound(ALSynth *synth, s32 micros) {
    f32 tmp = ((f32) micros) * synth->outputRate / 1000000.0 + 0.5;

    return (s32) tmp;
}

static s32 nextSampleTime(ALSynth *drvr, ALPlayer **client) {
    ALMicroTime delta = 0x7fffffff;
    ALPlayer *cl;

    *client = 0;
    for (cl = drvr->head; cl != 0; cl = cl->next) {
        if ((cl->samplesLeft - drvr->curSamples) < delta) {
            *client = cl;
            delta = cl->samplesLeft - drvr->curSamples;
        }
    }
    return (*client)->samplesLeft;
}

static void batch_begin(s16 *outBuf, u32 start) {
    int i, pick = 0;

    for (i = 1; i < 4; i++) {
        if (sBatchAge[i] < sBatchAge[pick]) {
            pick = i;
        }
    }
    sCur = &sBatch[pick];
    sBatchAge[pick] = ++sAge;
    sCur->key = (u32) outBuf & 0x1FFFFFFF;
    sCur->start = start;
    sCur->n = 0;
}

Acmd *alAudioFrame(Acmd *cmdList, s32 *cmdLen, s16 *outBuf, s32 outLen) {
    ALSynth *drvr = &alGlobals->drvr;
    ALAuxBus *aux = &drvr->auxBus[0];
    ALPlayer *client;

    *cmdLen = 0;
    if (drvr->head == 0) {
        return cmdList;
    }
    for (drvr->paramSamples = nextSampleTime(drvr, &client); drvr->paramSamples - drvr->curSamples < outLen;
         drvr->paramSamples = nextSampleTime(drvr, &client)) {
        drvr->paramSamples &= ~0xf;
        client->samplesLeft += timeToSamplesNoRound(drvr, (*client->handler)(client));
    }
    drvr->paramSamples &= ~0xf;

    if (!sDspTried) {
        sDspTried = 1;
        dsp_setup(aux->fx[0].delay != NULL ? &aux->fx[0] : NULL);
    }
    batch_begin(outBuf, (u32) drvr->curSamples);
    /* in the RSP's chunks, as alAudioFrame pulls them: the envelope mixers clamp their
       segment's time at each chunk's end */
    while (outLen > 0) {
        const s32 nOut = outLen < drvr->maxOutSamples ? outLen : drvr->maxOutSamples;
        s32 i;

        for (i = 0; i < aux->sourceCount && i < AI_VOICES; i++) {
            env_pull(i, (ALEnvMixer *) aux->sources[i], nOut, drvr->curSamples);
        }
        outLen -= nOut;
        drvr->curSamples += nOut;
    }
    _collectPVoices(drvr);
    return cmdList;
}

/* ---- The AI: the frames' commands to the ARM, in the AICA's time ---- */

#define LEAD 128            /* samples: a frame queued at once starts this late */
#define TARGET_FRAMES 1024  /* samples kept queued beyond the buffer just given */

static int sStarted;
static u32 sHead;
static u32 sQEnd; /* where the queue ends, in samples at 22050 Hz of the AICA's clock */
static u32 sLastFrames;
static Cmd sOut[BATCH_CMDS] __attribute__((aligned(32)));

static u32 clock_samples(void) {
    return g2_read_32(SPU + AI_CLOCK) * 8;
}

static void start_arm(void) {
    int i;

    spu_disable();
    spu_memset_sq(0, 0, AI_CACHE_START);
    spu_memload_sq(0, aica_arm, sizeof(aica_arm));
    spu_enable();
    for (i = 0; i < 200 && g2_read_32(SPU + AI_READY) != AI_READY_MAGIC; i++) {
        thd_sleep(1);
    }
    dc_log("ai: AICA voices, ARM %s (%u bytes)\n", g2_read_32(SPU + AI_READY) == AI_READY_MAGIC ? "ready" : "NOT READY",
           (unsigned int) sizeof(aica_arm));
    sHead = 0;
    sStarted = 1;
}

/* The batch's commands, sorted by time (stably: a voice's in their order), to the ring */
static void queue(Batch *b, u32 base) {
    u32 i, j, n = b->n, tail, room, first;

    for (i = 0; i < n; i++) {
        const Cmd c = b->cmd[i];
        const s32 key = (s32) (c.w[0] - b->start);

        for (j = i; j > 0 && (s32) (sOut[j - 1].w[0] - b->start) > key; j--) {
            sOut[j] = sOut[j - 1];
        }
        sOut[j] = c;
    }
    for (i = 0; i < n; i++) {
        sOut[i].w[0] = (base + (sOut[i].w[0] - b->start)) >> 3;
    }
    tail = g2_read_32(SPU + AI_TAIL) & (AI_QN - 1);
    room = (tail - sHead - 1) & (AI_QN - 1);
    if (n > room) {
        sDropped += n - room;
        n = room;
    }
    first = AI_QN - sHead < n ? AI_QN - sHead : n;
    if (first > 0) {
        spu_memload_sq(AI_CMDS + sHead * AI_CMD_SIZE, sOut, first * AI_CMD_SIZE);
    }
    if (n > first) {
        spu_memload_sq(AI_CMDS, &sOut[first], (n - first) * AI_CMD_SIZE);
    }
    sHead = (sHead + n) & (AI_QN - 1);
    g2_fifo_wait();
    g2_write_32(SPU + AI_HEAD, sHead);
    sCmds += n;
    b->n = 0;
    b->key = 0;
}

s32 osAiSetFrequency(u32 frequency) {
    if (!sStarted) {
        start_arm();
    }
    return (s32) frequency;
}

s32 osAiSetNextBuffer(void *buf, u32 size) {
    const u32 frames = size / 4, key = (u32) buf & 0x1FFFFFFF, now = clock_samples();
    u32 base;
    int i;

    if (!sStarted) {
        start_arm();
    }
    if (sQEnd == 0 || (s32) (sQEnd - (now + LEAD)) < 0) {
        sUnder += sQEnd != 0;
        sQEnd = now + LEAD;
    }
    base = sQEnd;
    sQEnd += frames;
    sLastFrames = frames;
    for (i = 0; i < 4; i++) {
        if (sBatch[i].key == key && sBatch[i].n != 0) {
            queue(&sBatch[i], base);
        }
    }
#if DC_AUDIO_LOG
    {
        static u32 nbuf;

        if (++nbuf % 60 == 0) {
            dc_log("ai: %u cmds, misses %u (%u KB, %u us), failed %u, dropped %u, underruns %u, late %u, queued %d\n",
                   (unsigned int) sCmds, (unsigned int) sMisses, (unsigned int) (sMissBytes >> 10),
                   (unsigned int) sMissUs, (unsigned int) sFailed, (unsigned int) sDropped, (unsigned int) sUnder,
                   (unsigned int) g2_read_32(SPU + AI_LATE), (int) (sQEnd - now));
            sCmds = sMisses = sMissBytes = sMissUs = 0;
        }
    }
#endif
    return 0;
}

u32 osAiGetLength(void) {
    const s32 q = sStarted && sQEnd != 0 ? (s32) (sQEnd - clock_samples()) : 0;

    return q > (s32) (TARGET_FRAMES + sLastFrames) ? (u32) (q - TARGET_FRAMES - sLastFrames) * 4 : 0;
}

#endif /* DC_AUDIO_RSP */
