/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026 Seth Graves; built on fm1-base by Charles Vestal */
/* The fog dub engine: the browser sketch's sound (Fog Dub Sketch, index.html), ported to the FM-1.
 *
 * A minor pentatonic chord (four notes, every other scale note, two detuned saws each) through a resonant low-pass
 * with a quick sweep and a short envelope, on a 16-step pattern (always step 3, the offbeat; now and then steps 11, 8
 * and 15), changing chord every few bars by itself. Into a tape echo (dotted eighth, wow and flutter, darker each
 * pass, a saturator at unity gain; past 85 on ECHO the loop gain goes over 1 and a drive climbs: it spirals into
 * distortion), a long reverb, a hiss bed and a sparse crackle that also feeds the echo, then a compressor.
 *
 * Threads: fd_render() runs in the audio interrupt and reads fd_cfg once a block; the main loop writes fd_cfg and
 * sends keys through a queue. Float only, no libm (fastmath.h). */
#pragma once
#include <stdint.h>

#define FD_SR 44100.0f

typedef struct {
    float decay, tone, dub, busy, space, hiss;   /* 0..100, the sketch's faders (wobble already applied) */
    float tempo;                         /* bpm, 90..128 */
    uint8_t root;                        /* the key's MIDI note (A 57 .. G# 68, as the sketch's) */
    uint8_t run;                         /* the pattern playing */
    uint8_t voice;                       /* FD_V_* */
    float pad;                           /* the pad under the stabs, 0..100 (0: off) */
    uint8_t pattern;                     /* the rhythm, 0..FD_NPAT-1 (from the next bar) */
    float swing;                         /* 0..100: the off 16ths up to a third of a 16th late */
    float kick;                          /* the sub kick's level, 0..100 (0: off) */
    uint8_t fog;                         /* the bed under it all: FD_FOG_* (HISS sets its level) */
} fd_cfg_t;
enum { FD_FOG_HISS, FD_FOG_TAPE, FD_FOG_VINYL, FD_FOG_WIND, FD_FOG_HAZE, FD_NFOG };
#define FD_NPAT 7
const char *fd_pat_name(int p);
int fd_pat_len(int p);
int fd_pat_kind(int p, int pos);         /* 2: the chord, 1: an extra hit, 0: nothing */
extern volatile uint8_t fd_pat;          /* the rhythm playing */
extern volatile uint32_t fd_kicks;       /* kicks started */
extern volatile uint32_t fd_pat_bar0;    /* its step at this bar's start */
enum { FD_V_SAW, FD_V_ORGAN, FD_V_PLUCK, FD_V_PAD, FD_V_NOISE, FD_NVOICE };   /* (STRING is the pluck) */

extern volatile fd_cfg_t fd_cfg;

void fd_init(void);
void fd_render(int32_t *lr, uint32_t n, float gain);   /* n stereo frames, 24-bit; gain: MASTER */
void fd_panic(void);
void fd_shed(void);                      /* too much at once: the oldest stabs stop */

/* from the main loop */
void fd_pick(int degree);                /* a key: that chord now, with a stab */
void fd_next(void);                      /* the next chord from the next bar */
/* the glitch keys, held: before the echo Slow stutter, Lossy, Dropout; after it (next) the rest */
enum { FX_STUTTER, FX_SLOW, FX_REVERSE, FX_LOSSY, FX_DROP, FX_THROW, FX_DIVE, FX_SLICER, FX_N };
void fd_fx(int fx, int on);

/* for the screen and the tests */
extern volatile uint8_t fd_degree;       /* the chord, 0..4 */
extern volatile uint8_t fd_step;         /* the pattern's step, 0..15 */
extern volatile uint32_t fd_stabs;       /* stabs played */
extern volatile uint8_t fd_voices;
extern volatile float fd_peak;           /* the output's peak since last read */
extern volatile float fd_echo_peak;      /* the echo loop's peak since last read */
extern volatile uint32_t fd_limited, fd_bad;   /* blocks the limiter worked in; bad values caught */
extern volatile uint32_t fd_busy_us;     /* the busiest block since fd_prof_reset, microseconds (budget 5805) */
void fd_prof_reset(void);
