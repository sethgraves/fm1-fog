/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026 Seth Graves; built on fm1-base by Charles Vestal */
/* The fog dub engine (fog.h). Figures in seconds, hertz and levels are the browser sketch's, so the two sound alike;
 * the room is JAZZBIENT's (fm1-jazz app/dsp/jazz.c, from MELLO's), stretched toward the sketch's 5 s reverb. */
#include "fog.h"
#include "fastmath.h"
#include "plat.h"                        /* PLAT_RAM_CODE, PLAT_FAR */

#if defined PLAT_HOST
#define FD_POOL
#else
#define FD_POOL __attribute__((section(".pool")))
#endif

volatile fd_cfg_t fd_cfg = {40.0f, 38.0f, 62.0f, 35.0f, 45.0f, 40.0f, 107.0f, 57, 1, 0, 0.0f, 0, 0.0f, 0.0f, 0};
volatile uint8_t fd_degree, fd_step, fd_voices;
volatile uint32_t fd_stabs, fd_limited, fd_bad, fd_busy_us;
volatile float fd_peak, fd_echo_peak;
static volatile uint8_t prof_reset;
void fd_prof_reset(void) { prof_reset = 1; }

/* ------------------------------------------------------------- helpers --- */
/* What the RAM code (below) uses is always inlined and calls nothing in the flash (plat.h PLAT_RAM_CODE) */
#define FDI static inline __attribute__((always_inline))
#define FD_RAM static PLAT_RAM_CODE __attribute__((noinline))
FDI float f_abs(float x) { return x < 0.0f ? -x : x; }
FDI float f_max(float a, float b) { return a > b ? a : b; }
FDI float f_clamp(float x, float lo, float hi) { return x < lo ? lo : x > hi ? hi : x; }
/* a real number, and not a runaway one: the sketch's guard (a silent frame in Lossy once jammed the whole echo).
 * By its bits, so no compiler setting can take the test away. 64: far past any real level (8 caught loud, valid
 * mixes: every glitch held with Filter dive's resonance) */
FDI int f_ok(float x)
{
    union {
        float f;
        uint32_t u;
    } b;
    b.f = x;
    return (b.u & 0x7F800000u) != 0x7F800000u && f_abs(x) < 64.0f;
}
static uint32_t rng = 0x2545F491u;
FDI uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
}
/* tanh on [-1.6, 1.6] (the saturator's range), a 7/6 Pade: within 1e-5 there, and in the RAM code with no calls */
FDI float f_tanh(float x)
{
    float z = x * x;
    return x * (135135.0f + z * (17325.0f + z * (378.0f + z))) / (135135.0f + z * (62370.0f + z * (3150.0f + z * 28.0f)));
}
FDI float rndf(void) { return (float)(rnd() >> 8) * (1.0f / 16777216.0f); }   /* 0..1 */
FDI float rnds(void) { return rndf() * 2.0f - 1.0f; }                         /* -1..1 */
FDI float wrap1(float p) { return p >= 1.0f ? p - 1.0f : p; }
/* a cheap sine of a phase in [0, 1) (a corrected parabola): for wow and flutter */
FDI float psin01(float ph)
{
    float x = ph < 0.5f ? ph : ph - 1.0f, y = 8.0f * x - 16.0f * x * f_abs(x);
    return y * (0.775f + 0.225f * f_abs(y));
}
static float mtof(float m) { return 440.0f * fm_exp2f((m - 69.0f) * (1.0f / 12.0f)); }
/* the per-sample factor of an exponential ramp from a to b over s seconds (Web Audio's exponentialRampToValueAtTime) */
static float ramp_k(float a, float b, float s) { return fm_exp2f(fm_log2f(b / a) / (fm_maxf(s, 0.001f) * FD_SR)); }
/* the per-sample step toward a target with time constant s (setTargetAtTime) */
static float tau_k(float s) { return 1.0f - fm_exp2f(-1.442695f / (fm_maxf(s, 0.001f) * FD_SR)); }
static float tanw(float hz)
{
    float w = 3.1415927f * fm_clampf(hz, 10.0f, 18000.0f) / FD_SR;
    return fm_sinf(w) / fm_cosf(w);
}
FDI float blep(float t, float dt)        /* polyBLEP: a saw's step, rounded */
{
    if (t < dt) {
        t /= dt;
        return t + t - t * t - 1.0f;
    }
    if (t > 1.0f - dt) {
        t = (t - 1.0f) / dt;
        return t * t + t + t + 1.0f;
    }
    return 0.0f;
}
/* a state-variable filter (Simper's): g = tan(pi fc / sr), k = 1/Q; low and band out (high = x - k band - low).
 * Web Audio's low- and high-pass Q is in dB: its default 1 is k 0.891, the chord's 3 is k 0.707; band-pass Q is plain */
typedef struct { float a, b; } svf_t;
FDI void svf(svf_t *s, float x, float g, float k, float *lo, float *bp)
{
    float a1 = 1.0f / (1.0f + g * (g + k)), v3 = x - s->b, v1 = a1 * s->a + g * a1 * v3, v2 = s->b + g * v1;
    s->a = 2.0f * v1 - s->a;
    s->b = 2.0f * v2 - s->b;
    *lo = v2;
    *bp = v1;
}
#define K_1DB 0.891f
#define K_3DB 0.7071f

/* ---------------------------------------------------------- the queue --- */
enum { EV_PICK = 1, EV_NEXT, EV_FX };
typedef struct { uint8_t type, deg; } ev_t;
#define NQ 16u
static ev_t q[NQ];
static volatile uint32_t q_w, q_r;
static void q_put(uint8_t type, uint8_t deg)
{
    if (q_w - q_r >= NQ)
        return;
    q[q_w % NQ].type = type;
    q[q_w % NQ].deg = deg;
    q_w++;
}
void fd_pick(int degree) { q_put(EV_PICK, (uint8_t)(degree < 0 ? 0 : degree > 4 ? 4 : degree)); }
void fd_next(void) { q_put(EV_NEXT, 0); }
void fd_fx(int fx, int on)
{
    if (fx >= 0 && fx < FX_N)
        q_put(EV_FX, (uint8_t)(fx | (on ? 0x80 : 0)));
}

/* ---------------------------------------------------------- the stabs --- */
/* the sketch's stab(): four notes, two saws each (-7 and +6 cents), one resonant low-pass (Q 3 dB) sweeping from
 * its top down to 18 % of it (not under 160 Hz) over the length, the level up to 0.16 in 6 ms and down to nothing at
 * the length + 50 ms. CHORD LENGTH 0..100: 0.12 .. 1.02 s; CHORD TONE: the top, 300 .. 4100 Hz */
#define FD_MAXN 256u                      /* a block, at most */
#define NV 8
#define NOSC 8
#define KSN 448u                         /* a plucked string's line: the lowest note, A2 at 110 Hz, is 401 samples */
typedef struct {
    float ph[NOSC], inc[NOSC];
    float env, ka, kd, top, lr;          /* lr: log2(end / top) */
    float len;                           /* samples */
    uint32_t wait, n_atk, n_hold, n_dec, age, born;
    float g, dg;                         /* the filter this block: set by fd_render (the RAM code calls no flash) */
    float gain, k;                       /* the voice's level; its filter's damping (1/Q) */
    float kd_[4], kg[4], kz[4];          /* plucked: the delay (samples), the loss a pass, the last sample */
    uint32_t kp;
    svf_t f, nf[4];
    uint8_t on, type;
} vc_t;
static vc_t vc[NV];
static int16_t ks_buf[NV][4][KSN] FD_POOL;
static uint32_t s_born;
static int32_t p_stab_at = -1;           /* this block: where a stab starts (the last one), -1: none (Slow stutter) */
static int32_t p_stab_wait = -1;         /* samples to the last stab's start (it can be past this block: swing) */
static const uint8_t PENTA[5] = {0, 3, 5, 7, 10};

/* The voices. The same four notes and the same knobs in each: LENGTH how long it sounds, TONE how bright.
 *   SAW     the sketch's: two detuned saws a note, a resonant low-pass sweeping down
 *   ORGAN   a square a note and a sine an octave up, softly keyed (8 ms), short and choppy, a plain low-pass
 *   STRING  a plucked string a note (Karplus-Strong): LENGTH how long it rings; TONE the pluck's brightness and the
 *           saw's low-pass, sweeping down (it was too bright with TONE all the way down)
 *   PAD     two detuned triangles a note, a slow swell (LENGTH: the swell), a gentle low-pass
 *   NOISE   noise through four narrow band-passes at the notes: a chord heard through static */
static const float V_GAIN[FD_NVOICE] = {1.0f, 0.29f, 3.2f, 0.39f, 0.60f};   /* level-matched to the saw */

static void stab(uint32_t at, int degree, const fd_cfg_t *c)
{
    static const float DET[2] = {0.995965f, 1.003472f};   /* -7 and +6 cents */
    vc_t *v = 0;
    int i, k, ty = c->voice < FD_NVOICE ? c->voice : 0;
    float len = 0.12f + c->decay * 0.009f, t = c->tone * 0.01f, top, end, a, h, r, f4[4];
    for (i = 0; i < NV; i++)             /* a free voice, or the oldest */
        if (!vc[i].on) {
            v = &vc[i];
            break;
        }
    if (!v) {
        v = &vc[0];
        for (i = 1; i < NV; i++)
            if ((int32_t)(vc[i].born - v->born) < 0)
                v = &vc[i];
    }
    for (k = 0; k < 4; k++) {            /* every other note of the scale: degrees n, n+2, n+4, n+6 */
        int idx = degree + 2 * k;
        f4[k] = mtof((float)(c->root + PENTA[idx % 5] + 12 * (idx / 5) - 12));
        for (i = 0; i < 2; i++) {
            v->inc[2 * k + i] = f4[k] * DET[i] / FD_SR;
            v->ph[2 * k + i] = 0.0f;     /* Web Audio's oscillators all start at the same phase */
        }
    }
    top = 300.0f + (t > 0.0f ? fm_powf(t, 1.6f) : 0.0f) * 3800.0f;
    end = fm_maxf(160.0f, top * 0.18f);
    a = 0.006f;                          /* the envelope: up in a, held h, down over r */
    h = 0.0f;
    r = len + 0.044f;
    v->k = K_3DB;
    switch (ty) {
    case FD_V_ORGAN:
        top = 500.0f + t * t * 5000.0f;
        end = top;
        v->k = 1.2f;
        a = 0.008f;
        h = len * 0.22f;                 /* (held 60 % it ran long: past LENGTH 14 a steady pad) */
        r = len * 0.3f + 0.02f;
        break;
    case FD_V_PLUCK: {
        float lp = 0.04f + t * 0.6f, z = 0.0f, t60 = len * 2.2f + 0.2f;   /* (softer: too bright)*/
        for (k = 0; k < 4; k++) {
            float d = FD_SR / f4[k] - 0.5f;
            if (d > (float)KSN - 3.0f)
                d = (float)KSN - 3.0f;
            v->kd_[k] = d;
            v->kg[k] = fm_exp2f(-9.9658f * (FD_SR / f4[k]) / (t60 * FD_SR));   /* -60 dB over t60 */
            v->kz[k] = 0.0f;
            for (i = 0; i < (int)KSN; i++) {   /* the pluck: a burst of noise, as bright as TONE */
                z += (rnds() - z) * lp;
                ks_buf[v - vc][k][i] = (int16_t)(z * 0.9f * 16384.0f);
            }
        }
        v->kp = 0;
        a = 0.001f;
        h = t60;
        r = 0.08f;
        break;
    }
    case FD_V_PAD:
        for (k = 0; k < 4; k++) {        /* wider: -11 and +10 cents */
            v->inc[2 * k] = f4[k] * 0.993667f / FD_SR;
            v->inc[2 * k + 1] = f4[k] * 1.005793f / FD_SR;
        }
        end = top * 0.7f;
        v->k = 1.0f;
        a = len * 0.45f + 0.03f;
        h = len * 0.2f;
        r = len * 0.8f + 0.2f;
        break;
    case FD_V_NOISE:
        for (k = 0; k < 4; k++) {
            v->inc[k] = tanw(f4[k]);     /* (the band-passes' coefficients) */
            v->nf[k].a = v->nf[k].b = 0.0f;
        }
        top *= 1.5f;
        v->k = 1.0f;
        break;
    default:
        break;
    }
    v->type = (uint8_t)ty;
    v->gain = V_GAIN[ty];
    v->top = top;
    v->lr = fm_log2f(end / top);
    v->len = len * FD_SR;
    v->env = 0.0001f;
    v->ka = ramp_k(0.0001f, 0.16f, a);
    v->n_atk = (uint32_t)(a * FD_SR);
    v->n_hold = (uint32_t)(h * FD_SR);
    v->kd = ramp_k(0.16f, 0.0001f, r);
    v->n_dec = (uint32_t)(r * FD_SR);
    v->wait = at;
    v->age = 0;
    v->born = s_born++;
    v->f.a = v->f.b = 0.0f;
    v->on = 1;
    fd_stabs++;
    p_stab_wait = (int32_t)at;           /* Slow stutter's memory starts again there */
}

static float vc_cut(const vc_t *v, uint32_t age)   /* the sweep: exponential from the top to its end, then held */
{
    float a = (float)age;
    if (a >= v->len)
        return v->top * fm_exp2f(v->lr);
    return v->top * fm_exp2f(v->lr * a / v->len);
}

/* one sample of the voice's oscillators, before its filter */
FDI float vc_osc(vc_t *v, int16_t (*ks)[KSN])
{
    float s = 0.0f;
    uint32_t j;
    switch (v->type) {
    case FD_V_SAW:
    default:
        for (j = 0; j < NOSC; j++) {
            float p = v->ph[j], d = v->inc[j];
            s += p + p - 1.0f - blep(p, d);
            p += d;
            v->ph[j] = p >= 1.0f ? p - 1.0f : p;
        }
        return s;
    case FD_V_ORGAN:                     /* a square (two saws half a cycle apart) and a sine an octave up */
        for (j = 0; j < 8; j += 2) {
            float p = v->ph[j], d = v->inc[j], q = p + 0.5f, o;
            q = q >= 1.0f ? q - 1.0f : q;
            o = p + p;
            o = o >= 1.0f ? o - 1.0f : o;
            s += (p + p - blep(p, d)) - (q + q - blep(q, d)) + 0.6f * psin01(o);
            p += d;
            v->ph[j] = p >= 1.0f ? p - 1.0f : p;
        }
        return s * 1.2f;
    case FD_V_PLUCK:                     /* four strings: the line, read a fraction late, averaged, a little lost */
        for (j = 0; j < 4; j++) {
            float d = v->kd_[j], fr, x0, x1, x, y;
            uint32_t di = (uint32_t)d, i0, i1;
            fr = d - (float)di;
            i0 = (v->kp + KSN - di) % KSN;
            i1 = (i0 + KSN - 1u) % KSN;
            x0 = (float)ks[j][i0];
            x1 = (float)ks[j][i1];
            x = x0 + (x1 - x0) * fr;
            y = 0.5f * (x + v->kz[j]) * v->kg[j];
            v->kz[j] = x;
            ks[j][v->kp] = (int16_t)f_clamp(y, -32000.0f, 32000.0f);
            s += y * (1.0f / 16384.0f);
        }
        v->kp = (v->kp + 1u) % KSN;
        return s * 1.6f;
    case FD_V_PAD:                       /* triangles, from the saws' phases (low enough to need no rounding) */
        for (j = 0; j < NOSC; j++) {
            float p = v->ph[j], tri = p < 0.5f ? 4.0f * p - 1.0f : 3.0f - 4.0f * p;
            s += tri;
            p += v->inc[j];
            v->ph[j] = p >= 1.0f ? p - 1.0f : p;
        }
        return s * 1.5f;
    case FD_V_NOISE: {                   /* one noise, four narrow band-passes (Q 30) */
        float n = rnds() * 3.0f, lo, bp;
        for (j = 0; j < 4; j++) {
            svf(&v->nf[j], n, v->inc[j], 0.033f, &lo, &bp);
            s += bp;
        }
        return s * 2.0f;
    }
    }
}

FD_RAM void vc_run(vc_t *v, float *out, uint32_t n)
{
    uint32_t i = 0, m;
    float g, dg, lo, bp, y;
    int16_t (*ks)[KSN] = ks_buf[v - vc];
    if (v->wait >= n) {
        v->wait -= n;
        return;
    }
    i = v->wait;
    v->wait = 0;
    m = n - i;
    g = v->g;
    dg = v->dg;
    for (; i < n; i++) {
        float s = vc_osc(v, ks);
        switch (v->type) {
        default:
            svf(&v->f, s, g, v->k, &lo, &bp);
            y = lo;
            break;
        }
        g += dg;
        out[i] += y * v->env * v->gain;
        if (v->n_atk) {
            v->env *= v->ka;
            v->n_atk--;
        } else if (v->n_hold) {
            v->n_hold--;
        } else if (v->n_dec) {
            v->env *= v->kd;
            v->n_dec--;
        } else {
            v->on = 0;
            break;
        }
    }
    v->age += m;
}

/* ------------------------------------------------------------ the pad --- */
/* A soft pad under the stabs, holding the chord: two detuned triangles a note (-11 and +10 cents) through a dark
 * low-pass (1.6 kHz). A new chord (or key) swells in over about 1.5 s while the old one fades over about 2. Into the
 * mix and the reverb, not the echo (it would only thicken the tails). PAD sets its level (0: off) */
typedef struct {
    float ph[8], inc[8], env, to;
    svf_t f;
    uint8_t on;
} pad_t;
#define PAD_GAIN 0.15f                   /* PAD at 100: about as loud as the rest of the mix */
static pad_t pads[2];
static int pad_cur = -1;
static uint8_t pad_deg = 255, pad_root;
static float b_pad[FD_MAXN], g_pad;
static uint32_t pad_rng = 12345u;       /* its own: the pattern's dice stay as they were */

static void pad_follow(uint8_t deg, uint8_t root)   /* the chord changed: the new one in, the old one out */
{
    pad_t *p;
    int k;
    if (deg == pad_deg && root == pad_root)
        return;
    pad_deg = deg;
    pad_root = root;
    if (pad_cur >= 0)
        pads[pad_cur].to = 0.0f;
    pad_cur = pad_cur == 0 ? 1 : 0;
    p = &pads[pad_cur];
    for (k = 0; k < 4; k++) {
        int idx = deg + 2 * k;
        float f = mtof((float)(root + PENTA[idx % 5] + 12 * (idx / 5) - 12));
        p->inc[2 * k] = f * 0.993667f / FD_SR;
        p->inc[2 * k + 1] = f * 1.005793f / FD_SR;
        p->ph[2 * k] = (float)((pad_rng = pad_rng * 1664525u + 1013904223u) >> 8) * (1.0f / 16777216.0f);
        p->ph[2 * k + 1] = (float)((pad_rng = pad_rng * 1664525u + 1013904223u) >> 8) * (1.0f / 16777216.0f);
    }
    if (!p->on) {
        p->env = 0.0f;
        p->f.a = p->f.b = 0.0f;
    }
    p->to = 1.0f;
    p->on = 1;
}

static void pad_run(uint32_t n, float level)   /* into b_pad */
{
    const float ka = 1.0f - fm_exp2f(-1.442695f / (0.5f * FD_SR)), kr = 1.0f - fm_exp2f(-1.442695f / (0.7f * FD_SR));
    float g = tanw(1600.0f), lo, bp;
    uint32_t i, j;
    int s;
    for (i = 0; i < n; i++)
        b_pad[i] = 0.0f;
    if (level <= 0.0f && !pads[0].on && !pads[1].on)
        return;
    for (s = 0; s < 2; s++) {
        pad_t *p = &pads[s];
        if (!p->on)
            continue;
        for (i = 0; i < n; i++) {
            float x = 0.0f;
            for (j = 0; j < 8; j++) {
                float ph = p->ph[j];
                x += ph < 0.5f ? 4.0f * ph - 1.0f : 3.0f - 4.0f * ph;
                ph += p->inc[j];
                p->ph[j] = ph >= 1.0f ? ph - 1.0f : ph;
            }
            svf(&p->f, x, g, 1.0f, &lo, &bp);
            p->env += (p->to - p->env) * (p->to > p->env ? ka : kr);
            b_pad[i] += lo * p->env;
        }
        if (p->to == 0.0f && p->env < 0.0005f)
            p->on = 0;
    }
    for (i = 0; i < n; i++) {
        float t = (float)i / (float)n;
        b_pad[i] *= g_pad + (level - g_pad) * t;
    }
    g_pad = level;
}

/* ----------------------------------------------------------- the kick --- */
/* A sub kick, half sunk: a sine falling from 140 to 52 Hz (30 ms), gone in about a second (0.28 s to 37 %), rounded
 * over (its 3rd harmonic: heard on small speakers, where the bare sine wasn't), a soft click (2 ms of noise) on top,
 * all through a low-pass at 500 Hz. On the beats while the pattern plays (HALF-TIME:
 * beats 1 and 3). Dry into the mix, a little into the reverb, not the echo */
#define KICK_GAIN 1.4f                   /* KICK at 100 (tests) */
static struct {
    uint32_t wait;
    float ph, pe, ae, ce, kp, ka, kc;
    svf_t f;
    uint8_t on;
} kk;
static float b_kick[FD_MAXN];
static uint8_t kick_due;                 /* a kick at kick_at this block */
static uint32_t kick_at;

volatile uint32_t fd_kicks;              /* kicks started (the screen, HOME) */
static void kick_start(uint32_t at)
{
    fd_kicks++;
    kk.wait = at;
    kk.ph = 0.0f;
    kk.pe = 1.0f;
    kk.ae = 1.0f;
    kk.ce = 1.0f;
    kk.kp = fm_exp2f(-1.442695f / (0.03f * FD_SR));
    kk.ka = fm_exp2f(-1.442695f / (0.28f * FD_SR));
    kk.kc = fm_exp2f(-1.442695f / (0.002f * FD_SR));
    kk.on = 1;
}

static void kick_run(uint32_t n, float level)   /* into b_kick */
{
    float g = tanw(500.0f), lo, bp;
    uint32_t i;
    for (i = 0; i < n; i++)
        b_kick[i] = 0.0f;
    if (!kk.on)
        return;
    for (i = 0; i < n; i++) {
        float f, x;
        if (kk.wait) {
            kk.wait--;
            continue;
        }
        f = 52.0f + 88.0f * kk.pe;
        kk.ph += f / FD_SR;
        if (kk.ph >= 1.0f)
            kk.ph -= 1.0f;
        x = psin01(kk.ph);
        x = (x * 1.4f - 0.37f * x * x * x * 2.744f) * kk.ae + rnds() * 0.3f * kk.ce;   /* rounded over: (1.4 x) - (1.4 x)^3 / 3 shape */
        svf(&kk.f, x, g, 0.9f, &lo, &bp);
        b_kick[i] = lo * level;
        kk.pe *= kk.kp;
        kk.ae *= kk.ka;
        kk.ce *= kk.kc;
    }
    if (kk.ae < 0.0005f)
        kk.on = 0;
}

/* ------------------------------------------------------------ the echo --- */
/* The sketch's tape echo: a dotted eighth, the loop through a high-pass (260 Hz) and a low-pass (2.6 kHz), a drive,
 * then a saturator (tanh(1.6 x) / 1.6 on [-1, 1]: unity gain for small signals, so the repeats don't grow on their
 * own), then the feedback. Wow (0.5 Hz, 2.2 ms) and flutter (6.3 Hz, 0.25 ms) on the time.
 * ECHO, one knob: 0..50 brings it in (level 0..1, feedback 0.30..0.70); 50..85 longer tails (feedback to 0.95);
 * 85..100 the danger zone: feedback past 1 (to 1.10) and the drive up to 5 x, so it spirals into distortion. Back under
 * 85 it decays away. This curve was tuned in the sketch: keep it. */
#define EN 32768u                        /* 0.74 s: a dotted eighth at 90 bpm is 0.5 s */
#define ES 8192.0f                       /* 16-bit, room to +-4 */
static int16_t ebuf[EN] FD_POOL;
static uint32_t ew;
static float ed = 0.0f, wow_ph, flt_ph;
static svf_t ehp, elp;

/* the hiss's level: squared, so it fades in from nothing and breathes with the wobble; at the default 40 it sits
 * 6 dB under the sketch's (too much on the FM-1), at 100 a little over the sketch's top */
static const float FOG_K[FD_NFOG] = {1.0f, 1.8f, 1.2f, 2.9f, 0.3f};   /* the beds level-matched to the hiss */
static float hiss_gain(float h)
{
    h = fm_clampf(h, 0.0f, 100.0f) * 0.01f;
    return h * h * 0.044f;
}
static float echo_level(float x) { return fm_minf(1.0f, x / 50.0f); }
static float echo_fb(float x)
{
    return x <= 50.0f ? 0.3f + x / 50.0f * 0.4f : x <= 85.0f ? 0.7f + (x - 50.0f) / 35.0f * 0.25f
                                                             : 0.95f + (x - 85.0f) / 15.0f * 0.15f;
}
static float echo_drive(float x)
{
    float t;
    if (x <= 85.0f)
        return 1.0f;
    t = (x - 85.0f) / 15.0f;
    return 1.0f + t * fm_sqrtf(t) * 4.0f;   /* t ^ 1.5 */
}

/* ------------------------------------------------------------ the room --- */
/* four delay lines mixed by a Hadamard matrix (an FDN), float (16-bit cut the long tail short), three diffusers in front (JAZZBIENT's), tuned toward
 * the sketch's reverb: a 5 s tail of dark noise, about 4 s to silence */
#define RV_FB 0.96f
#define RV_OUT 0.67f                     /* the sketch's convolver level (tests/fog_test.c measures it) */
static const uint16_t RV_LEN[4] = {1693, 2029, 2459, 2879};
static float rv_buf[1693 + 2029 + 2459 + 2879] FD_POOL;
static float *rv_line[4];
static uint32_t rv_pos[4];
static float rv_lp[4], ap1[142], ap2[379], ap3[557];
static uint32_t ap1_p, ap2_p, ap3_p;

FDI float allpass(float *b, uint32_t len, uint32_t *p, float x, float g)
{
    float d = b[*p], y = d - g * x;
    b[*p] = x + g * y;
    if (++*p >= len)
        *p = 0;
    return y;
}

FDI void room(float in, float fb, float damp, float *l, float *r)
{
    float o[4], m[4];
    int i;
    in = allpass(ap1, 142, &ap1_p, in, 0.6f);
    in = allpass(ap2, 379, &ap2_p, in, 0.6f);
    in = allpass(ap3, 557, &ap3_p, in, 0.5f);
    for (i = 0; i < 4; i++)
        o[i] = rv_line[i][rv_pos[i]];
    m[0] = 0.5f * (o[0] + o[1] + o[2] + o[3]);
    m[1] = 0.5f * (o[0] - o[1] + o[2] - o[3]);
    m[2] = 0.5f * (o[0] + o[1] - o[2] - o[3]);
    m[3] = 0.5f * (o[0] - o[1] - o[2] + o[3]);
    for (i = 0; i < 4; i++) {
        float v;
        rv_lp[i] += (m[i] * fb - rv_lp[i]) * damp;
        v = f_clamp(rv_lp[i] + in * 0.5f, -1.9f, 1.9f);
        rv_line[i][rv_pos[i]] = v;
        if (++rv_pos[i] >= RV_LEN[i])
            rv_pos[i] = 0;
    }
    *l = o[0] + 0.6f * o[2];
    *r = o[1] + 0.6f * o[3];
}

/* ----------------------------------------------------------- the clock --- */
/* the sketch's tick(): 16 steps a bar. On step 1 of every fourth bar, 7 in 10 times, a new chord (any of the five);
 * a stab always on step 3 (the offbeat), on step 11 25 % of the time plus up to 60 % more with CHORD HITS, on step 8
 * up to 35 %, on step 15 up to 20 % */
static float c_next;                     /* samples from the block's start to the next step */
static uint32_t c_step, c_bar;
static uint8_t c_run, c_pending, c_deg;

/* The rhythms (SEQ): where in its cycle each puts the chord (always) and the extra hits (now and then: base + CHORD
 * HITS x per). OFFBEAT is the sketch's. The last two run 12 and 20 steps against the 16-step bar: the chord drifts
 * across the bar and lines up again every 3 or 5 bars. A new rhythm starts at the next bar */
typedef struct {
    uint8_t step, main;
    float base, per;
} hit_t;
typedef struct {
    const char *name;
    uint8_t len, n;
    hit_t hit[4];
} pat_t;
static const pat_t PAT[FD_NPAT] = {
    {"OFFBEAT", 16, 4, {{2, 1, 0, 0}, {10, 0, 0.25f, 0.6f}, {7, 0, 0, 0.35f}, {14, 0, 0, 0.2f}}},
    {"PUSHED", 16, 4, {{1, 1, 0, 0}, {9, 0, 0.25f, 0.5f}, {6, 0, 0, 0.35f}, {13, 0, 0, 0.2f}}},
    {"DOTTED", 16, 4, {{2, 1, 0, 0}, {8, 1, 0, 0}, {14, 0, 0, 0.4f}, {11, 0, 0, 0.3f}}},
    {"TWO-HIT", 16, 4, {{3, 1, 0, 0}, {6, 1, 0, 0}, {11, 0, 0, 0.35f}, {14, 0, 0, 0.3f}}},
    {"HALF-TIME", 32, 4, {{8, 1, 0, 0}, {22, 0, 0.2f, 0.5f}, {27, 0, 0, 0.3f}, {13, 0, 0, 0.2f}}},
    {"3 OVER 4", 12, 3, {{2, 1, 0, 0}, {8, 0, 0.2f, 0.5f}, {5, 0, 0, 0.25f}}},
    {"5 OVER 4", 20, 4, {{2, 1, 0, 0}, {13, 0, 0.2f, 0.5f}, {8, 0, 0, 0.3f}, {17, 0, 0, 0.2f}}},
};
#define FD_PAT_HALF 4                    /* HALF-TIME (the kick: beats 1 and 3) */
static uint8_t c_pat;                    /* the rhythm playing */
static uint32_t c_pstep;                 /* the step in its cycle */
volatile uint8_t fd_pat;
volatile uint32_t fd_pat_bar0;           /* its step at the bar's start (for the screen) */
const char *fd_pat_name(int p) { return PAT[p < 0 || p >= FD_NPAT ? 0 : p].name; }
int fd_pat_len(int p) { return PAT[p < 0 || p >= FD_NPAT ? 0 : p].len; }
int fd_pat_kind(int p, int pos)          /* 2: the chord, 1: an extra hit, 0: nothing */
{
    const pat_t *t = &PAT[p < 0 || p >= FD_NPAT ? 0 : p];
    int i;
    pos %= t->len;
    for (i = 0; i < t->n; i++)
        if (t->hit[i].step == pos)
            return t->hit[i].main ? 2 : 1;
    return 0;
}

static void step_at(uint32_t at, const fd_cfg_t *c)
{
    uint32_t s = c_step % 16u, pos;
    float b = c->busy * 0.01f;
    const pat_t *t;
    int i;
    if (s == 0) {
        uint8_t want = c->pattern < FD_NPAT ? c->pattern : 0;
        if (want != c_pat) {             /* a new rhythm, from its start */
            c_pat = want;
            c_pstep = 0;
        }
        fd_pat = c_pat;
        fd_pat_bar0 = c_pstep;
        if (c_pending || (c_bar % 4u == 0 && c_bar > 0 && rndf() < 0.7f)) {
            static const uint8_t PICK[5] = {0, 3, 2, 4, 1};
            c_deg = PICK[rnd() % 5u];
            c_pending = 0;
        }
    }
    if ((s & 3u) == 0 && (c_pat != FD_PAT_HALF || (s & 7u) == 0)) {   /* the kick, on the beats */
        kick_due = 1;
        kick_at = at;
    }
    t = &PAT[c_pat];
    pos = c_pstep % t->len;
    for (i = 0; i < t->n; i++)
        if (t->hit[i].step == pos) {
            if (t->hit[i].main || rndf() < t->hit[i].base + b * t->hit[i].per) {
                /* swing: the off 16ths late, up to a third of a 16th (SWING 100: a triplet feel) */
                uint32_t late = (c_step & 1u) ? (uint32_t)(fm_clampf(c->swing, 0.0f, 100.0f) * 0.0033f
                                                             * 15.0f / fm_clampf(c->tempo, 60.0f, 200.0f) * FD_SR)
                                              : 0u;
                stab(at + late, c_deg, c);
            }
            break;
        }
    fd_step = (uint8_t)s;
    c_step++;
    c_pstep++;
    if (c_step % 16u == 0)
        c_bar++;
}


/* ------------------------------------------------- the glitches, before the echo --- */
/* The sketch's first glitch unit (Glitch with loop ['slow'], drop, lossy; release 0.6 s). It sits on the chord before
 * the echo and the reverb, so the tails smear what it does. Each fades in while its key is held and back out when
 * let go, and they stack.
 *   Slow stutter: a beat at half speed (an octave down, twice as long), soft 3000-sample fades. The beat from the last
 *                 stab on, not the last beat before the press as the sketch's: the pattern plays one stab a bar, so
 *                 the beat before a press was most often a fading tail or silence, a dark rumble at half speed
 *   Lossy: a starved low-bitrate stream. A 512-point FFT every 256 samples: the quiet bins dropped (under 7 % of the
 *          loudest), everything over about 4.2 kHz dropped, what's left quantized (steps of 14 % of the loudest),
 *          12 % of bins dropped at random; then a light bit crush (steps of 1/20). Not added static
 *   Dropout: soft, ragged gaps in time, an eighth at a time (45 % of them nearly silent) */
static uint8_t gfx[FX_N];                /* the effects held (fd_fx) */
#define PN 32768u                        /* the loops' memory: a beat at 90 bpm is 29400 samples */
#define PS 8192.0f
static int16_t pring[PN] FD_POOL;        /* the dry chord from the last stab on (up to 0.74 s) */
static uint32_t pw;                      /* how much of it is recorded */
static struct {
    uint32_t len, start, fade;
    float pos, rate;
    uint8_t on;                          /* a loop picked (it plays until its fade is out) */
} ploop;
static uint8_t ploop_on;                 /* its key held */
static float plm;                        /* the loop's fade, 0..1 */

#define FN 512u
#define HOP 256u
static float l_hist[FN] FD_POOL, l_acc[2u * FN] FD_POOL, l_re[FN] FD_POOL, l_im[FN] FD_POOL;
static float l_win[FN] FD_POOL, l_cos[FN / 2u] FD_POOL, l_sin[FN / 2u] FD_POOL;
static uint32_t l_fi, l_cnt, l_ap, l_cut;
static float l_cm;                       /* Lossy's fade */
static float d_gate = 1.0f, d_gt = 1.0f; /* Dropout */
static int32_t d_gn;

static void lossy_init(void)
{
    uint32_t k;
    for (k = 0; k < FN; k++)             /* the square root of a Hann window: analysis and synthesis */
        l_win[k] = fm_sqrtf(0.5f - 0.5f * fm_cosf(6.2831853f * (float)k / (float)FN));
    for (k = 0; k < FN / 2u; k++) {
        l_cos[k] = fm_cosf(6.2831853f * (float)k / (float)FN);
        l_sin[k] = fm_sinf(6.2831853f * (float)k / (float)FN);
    }
    l_cut = (uint32_t)(4200.0f / (FD_SR / (float)FN));
}

static void fft(float *re, float *im, int inv)   /* radix 2, in place; the inverse scaled by 1/N */
{
    uint32_t i, j = 0, len, k, b;
    for (i = 1; i < FN; i++) {
        for (b = FN >> 1; j & b; b >>= 1)
            j ^= b;
        j ^= b;
        if (i < j) {
            float t = re[i];
            re[i] = re[j];
            re[j] = t;
            t = im[i];
            im[i] = im[j];
            im[j] = t;
        }
    }
    for (len = 2; len <= FN; len <<= 1) {
        uint32_t half = len >> 1, st = FN / len;
        for (i = 0; i < FN; i += len)
            for (k = 0; k < half; k++) {
                float wr = l_cos[k * st], wi = inv ? l_sin[k * st] : -l_sin[k * st];
                uint32_t a = i + k, c = a + half;
                float vr = re[c] * wr - im[c] * wi, vi = re[c] * wi + im[c] * wr;
                re[c] = re[a] - vr;
                im[c] = im[a] - vi;
                re[a] += vr;
                im[a] += vi;
            }
    }
    if (inv)
        for (i = 0; i < FN; i++) {
            re[i] *= 1.0f / (float)FN;
            im[i] *= 1.0f / (float)FN;
        }
}

static void lossy_frame(void)
{
    uint32_t k, half = FN / 2u;
    float mx = 0.0f, step;
    for (k = 0; k < FN; k++) {
        l_re[k] = l_hist[(l_fi + k) % FN] * l_win[k];
        l_im[k] = 0.0f;
    }
    fft(l_re, l_im, 0);
    for (k = 0; k <= half; k++) {
        float m = l_re[k] * l_re[k] + l_im[k] * l_im[k];
        if (m > mx)
            mx = m;
    }
    mx = fm_sqrtf(mx);
    if (!(mx >= 1e-7f))                  /* a silent frame (or a bad one): nothing added. (The sketch's jam) */
        return;
    step = mx * 0.14f;
    for (k = 0; k <= half; k++) {
        float m = fm_sqrtf(l_re[k] * l_re[k] + l_im[k] * l_im[k]);
        if (k > l_cut || m < mx * 0.07f || rndf() < 0.12f) {
            l_re[k] = l_im[k] = 0.0f;
        } else {
            float qm = (float)(int32_t)(m / step + 0.5f) * step, q;
            if (qm < step)
                qm = step;
            q = qm / (m > 0.0f ? m : 1.0f);
            l_re[k] *= q;
            l_im[k] *= q;
        }
        if (k > 0 && k < half) {
            l_re[FN - k] = l_re[k];
            l_im[FN - k] = -l_im[k];
        }
    }
    fft(l_re, l_im, 1);
    for (k = 0; k < FN; k++)
        l_acc[(l_ap + k) % (2u * FN)] += l_re[k] * l_win[k];
}

static void ploop_pick(float sd)         /* Slow stutter pressed or let go */
{
    if (gfx[FX_SLOW]) {
        uint32_t len = (uint32_t)(sd * 4.0f);
        if (len > PN - 8u)
            len = PN - 8u;
        ploop.len = len;
        ploop.start = 0;                 /* from the last stab (its beat still recording if it was just now) */
        ploop.pos = 0.0f;
        ploop.rate = 0.5f;
        ploop.fade = 3000u;
        ploop.on = 1;
    }
    ploop_on = gfx[FX_SLOW];
}

/* on the dry chord, in place. sd: a 16th in samples */
static void pre_run(float *x, uint32_t n, float sd)
{
    const float fin = 1.0f / (0.03f * FD_SR), fout = 1.0f / (0.6f * FD_SR);
    const float c_in = 1.0f / (0.05f * FD_SR), c_out = 1.0f / (0.2f * FD_SR), gk = 1.0f / (0.02f * FD_SR);
    int32_t seg = (int32_t)(sd * 2.0f);
    uint32_t i;
    if (!ploop.on && !gfx[FX_LOSSY] && l_cm <= 0.0f && !gfx[FX_DROP] && d_gate >= 0.9999f) {
        for (i = 0; i < n; i++) {        /* nothing playing: keep the memories filled */
            if ((int32_t)i == p_stab_at)
                pw = 0;
            if (pw < PN)
                pring[pw++] = (int16_t)(f_clamp(x[i], -3.99f, 3.99f) * PS);
            l_hist[l_fi] = x[i];
            l_fi = (l_fi + 1u) % FN;
            l_acc[l_ap] = 0.0f;
            l_ap = (l_ap + 1u) % (2u * FN);
        }
        return;
    }
    for (i = 0; i < n; i++) {
        float v = x[i], lt;
        if (!f_ok(v))
            v = 0.0f;
        /* the memory: from each stab on, but a playing loop's beat is kept (still recorded to its end: the half-speed
         * reading never catches up with it) */
        if ((int32_t)i == p_stab_at && !ploop.on)
            pw = 0;
        if (pw < PN && (!ploop.on || pw < ploop.len))
            pring[pw++] = (int16_t)(f_clamp(v, -3.99f, 3.99f) * PS);
        /* Slow stutter */
        lt = ploop_on ? 1.0f : 0.0f;
        plm += lt > plm ? fm_minf(fin, lt - plm) : -fm_minf(fout, plm - lt);
        if (ploop.on && plm > 0.0f) {
            float p = ploop.pos, w, a, b, f, r;
            uint32_t ip = (uint32_t)p, ia;
            w = fm_minf(1.0f, fm_minf(p / (float)ploop.fade, ((float)ploop.len - p) / (float)ploop.fade));
            f = p - (float)ip;
            ia = (ploop.start + ip) & (PN - 1u);
            a = (float)pring[ia];
            b = (float)pring[(ia + 1u) & (PN - 1u)];
            r = (a + (b - a) * f) * (1.0f / PS);
            v = v * (1.0f - plm) + r * w * plm;
            ploop.pos += ploop.rate;
            if (ploop.pos >= (float)ploop.len)
                ploop.pos -= (float)ploop.len;
        } else if (!ploop_on) {
            ploop.on = 0;
        }
        /* Lossy */
        lt = gfx[FX_LOSSY] ? 1.0f : 0.0f;
        l_cm += lt > l_cm ? fm_minf(c_in, lt - l_cm) : -fm_minf(c_out, l_cm - lt);
        l_hist[l_fi] = v;
        l_fi = (l_fi + 1u) % FN;
        if (l_cm > 0.0f) {
            float wl;
            if (++l_cnt >= HOP) {
                l_cnt = 0;
                lossy_frame();
            }
            wl = (float)(int32_t)(l_acc[l_ap] * 20.0f + (l_acc[l_ap] >= 0.0f ? 0.5f : -0.5f)) * 0.05f;
            v = v * (1.0f - l_cm) + wl * 1.25f * l_cm;
        }
        l_acc[l_ap] = 0.0f;
        l_ap = (l_ap + 1u) % (2u * FN);
        /* Dropout */
        if (gfx[FX_DROP]) {
            if (d_gn-- <= 0) {
                d_gn = seg;
                d_gt = rndf() < 0.55f ? 1.0f : 0.05f;
            }
        } else {
            d_gt = 1.0f;
        }
        d_gate += (d_gt - d_gate) * gk;
        v *= d_gate;
        if (!f_ok(v)) {                  /* never a bad value into the echo */
            v = 0.0f;
            fd_bad++;
        }
        x[i] = v;
    }
}

/* -------------------------------------------------- the glitches, after the echo --- */
/* The sketch's second glitch unit (Glitch with loop ['reverse', 'stutter'], slicer; release 0.12 s) on the whole mix,
 * after the echo and the reverb, before the compressor; and Filter dive before it (the sketch's master low-pass).
 *   Stutter: the last 16th, again and again (360-sample fades)
 *   Reverse: the last beat, backwards (480-sample fades). Held with Stutter, Reverse wins
 *   Slicer: an SP-404 style chop, straight 16ths locked to the tempo: each 16th open for its first 55 %, at the level
 *           its pattern says; each press the next of six patterns
 *   Echo throw (in the echo, fd_render): instant overkill while held, the Thermae's left switch
 *   Filter dive: a resonant low-pass (Q 4 dB) down to 170 Hz while held (0.4 s), back up slowly (1.1 s, about 2 s
 *                to open) */
#define QN 32768u                        /* a beat at 90 bpm, stereo */
static int16_t qring[2][QN] FD_POOL;
static uint32_t qw;
static struct {
    uint32_t len, start, fade;
    float pos;
    uint8_t on, rev;
} qloop;
static uint8_t qloop_on;
static float qlm;
static const float SL[6][16] = {
    {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
    {1, .5f, 1, .5f, 1, .5f, 1, .5f, 1, .5f, 1, .5f, 1, .5f, 1, .5f},
    {1, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0, 1, 1, 1, 0},
    {1, 1, 0, 1, 1, 0, 1, 1, 0, 1, 1, 0, 1, 1, 1, 1},
    {1, .4f, .7f, 1, .4f, .7f, 1, .4f, .7f, 1, .4f, .7f, 1, .6f, 1, .6f},
    {1, 1, 1, 1, 1, 1, 0, 0, 1, 1, 1, 1, 1, 0, 1, 0}};
static int sl_idx = -1;
static float sl_rem, sl_g = 1.0f;        /* the slicer's clock: samples to its next 16th; and its gate */
static uint32_t sl_st;                   /* the 16th playing now */
static float dv_hz = 20000.0f;           /* Filter dive's cutoff, glided */
static svf_t dv[2];

static void qloop_pick(float sd)         /* Stutter or Reverse pressed or let go */
{
    uint32_t len = 0;
    uint8_t rev = 0;
    if (gfx[FX_REVERSE]) {
        len = (uint32_t)(sd * 4.0f);
        rev = 1;
    } else if (gfx[FX_STUTTER]) {
        len = (uint32_t)sd;
    }
    if (len) {
        if (len > QN - 8u)
            len = QN - 8u;
        qloop.len = len;
        qloop.start = (qw - len) & (QN - 1u);
        qloop.pos = 0.0f;
        qloop.rev = rev;
        qloop.fade = rev ? 480u : 360u;
        qloop.on = 1;
    }
    qloop_on = len != 0;
}

/* ----------------------------------------------------------- the render --- */
#define LIM_T 0.89f                      /* the limiter: nothing past -1 dB */
#define MIX 0.63f                        /* the sketch's master gain at its Volume 70 (70 % x 0.9) */
static float b_ch[FD_MAXN];
static svf_t hs[2], cr[2], rum[2], fz[2][4];
static float fog_t1, fog_t2;             /* the beds' slow movements (phases, 0..1) */
static float g_eout, g_fb, g_drv, g_rv, g_hiss, g_crk, g_ein = 1.0f;   /* glided (setTargetAtTime .08 s) */
static float cmp_env, cmp_g = 1.0f, lim_env, gain_now;
/* the echo's leveler: on what comes out of the echo only (not inside its loop, so it still spirals and distorts as
 * tuned), its level averaged over 100 ms and held near where the echo sits at the power-on setting. Over that it
 * comes down 6 : 1 (the danger zone was 12 dB louder than power-on; now about 4). Down in 20 ms, back up in 300 */
#define EL_T_DB (-17.0f)                 /* where it starts: the echo's output level, in dB (tests/fog_test.c) */
#define EL_RATIO 6.0f
static float el_env, el_g = 1.0f;
static struct {                          /* what the effects need, worked out once a block */
    float eout, s_eout, fb, s_fb, drv, s_drv, rv, s_rv, hiss, s_hiss, crk, s_crk;
    float ed_to, ed_k, cg, s_cg, gain, eg, s_eg, ein, s_ein;
    float dg, s_dg, sd, sl_rem;          /* dive's filter; a 16th; the slicer's clock at the block's start */
    uint32_t sl_st;
    uint8_t slicer;
    float g_hp, g_lp, g_bp, g_ch, damp, g_rum, g_fz[4], fog_amp;
    uint8_t fogt;
    float pk, epk;
    uint32_t bad;
    int limited;
} fx;

void fd_init(void)
{
    int i;
    for (i = 0; i < NV; i++)
        vc[i].on = 0;
    rv_line[0] = rv_buf;
    for (i = 1; i < 4; i++)
        rv_line[i] = rv_line[i - 1] + RV_LEN[i - 1];
    for (i = 0; i < (int)EN; i++)
        ebuf[i] = 0;
    /* everything else from silence (at power-on it all is; this makes a second start the same) */
    for (i = 0; i < (int)(sizeof rv_buf / sizeof rv_buf[0]); i++)
        rv_buf[i] = 0.0f;
    for (i = 0; i < 4; i++)
        rv_lp[i] = 0.0f;
    for (i = 0; i < 142; i++)
        ap1[i] = 0.0f;
    for (i = 0; i < 379; i++)
        ap2[i] = 0.0f;
    for (i = 0; i < 557; i++)
        ap3[i] = 0.0f;
    for (i = 0; i < 2; i++) {
        dv[i].a = dv[i].b = hs[i].a = hs[i].b = cr[i].a = cr[i].b = 0.0f;
        pads[i].on = 0;
        pads[i].env = 0.0f;
    }
    ehp.a = ehp.b = elp.a = elp.b = 0.0f;
    pad_cur = -1;
    pad_deg = 255;
    g_pad = 0.0f;
    ploop.on = qloop.on = ploop_on = qloop_on = 0;
    plm = qlm = l_cm = 0.0f;
    d_gate = d_gt = sl_g = 1.0f;
    dv_hz = 20000.0f;
    cmp_env = lim_env = el_env = 0.0f;
    cmp_g = el_g = g_ein = 1.0f;
    for (i = 0; i < FX_N; i++)
        gfx[i] = 0;
    kk.on = 0;
    kk.f.a = kk.f.b = 0.0f;
    kick_due = 0;
    lossy_init();
    ed = 3.0f * 15.0f / fm_clampf(fd_cfg.tempo, 60.0f, 200.0f) * FD_SR;
    g_eout = echo_level(fd_cfg.dub) * 1.1f;
    g_fb = echo_fb(fd_cfg.dub);
    g_drv = echo_drive(fd_cfg.dub);
    g_rv = fd_cfg.space * 0.007f;
    g_hiss = hiss_gain(fd_cfg.hiss);
    g_crk = fd_cfg.hiss * 0.005f;
    c_next = 0.05f * FD_SR;
    c_run = 0;
}

void fd_panic(void) { gain_now = 0.0f; }

void fd_shed(void)                       /* the two oldest stabs stop */
{
    int n, i;
    for (n = 0; n < 2; n++) {
        int pick = -1;
        for (i = 0; i < NV; i++)
            if (vc[i].on && (pick < 0 || (int32_t)(vc[i].born - vc[pick].born) < 0))
                pick = i;
        if (pick < 0)
            break;
        vc[pick].on = 0;
    }
}

/* the compressor's curve, the sketch's DynamicsCompressor: -16 dB, 3 : 1, a 30 dB knee, its own make-up gain */
static float comp_gain(float env)
{
    float x = 6.0206f * fm_log2f(fm_maxf(env, 1e-6f)), d;
    const float T = -16.0f, W = 30.0f, S = 1.0f / 3.0f - 1.0f;
    if (x <= T)
        d = 0.0f;
    else if (x < T + W)
        d = S * (x - T) * (x - T) / (2.0f * W);
    else
        d = S * W * 0.5f + S * (x - T - W);
    return fm_db2lin(d + 1.7f);
}

FD_RAM void fx_run(int32_t *lr, uint32_t n)
{
    uint32_t i;
    float pk = 0.0f, epk = 0.0f, lo, bp, gain_to = fx.gain;
    for (i = 0; i < n; i++) {
        float x = b_ch[i], l, r, hl, hr, cl, cr_, ein, y, eo, wl, wr, m;
        if (!f_ok(x)) {
            x = 0.0f;
            fx.bad++;
        }
        /* hiss: white noise through a band-pass at 5.2 kHz (Q 0.5); crackle: a rare click (one in about 1100
         * samples, most of them soft) through a high-pass at 1.2 kHz. HISS AND CRACKLE sets both */
        switch (fx.fogt) {               /* the bed (fd_cfg.fog: FD_FOG_*) */
        case FD_FOG_HISS:
        default:
            svf(&hs[0], rnds(), fx.g_bp, 2.0f, &lo, &bp);
            hl = bp * 2.0f * fx.hiss;
            svf(&hs[1], rnds(), fx.g_bp, 2.0f, &lo, &bp);
            hr = bp * 2.0f * fx.hiss;
            break;
        case FD_FOG_TAPE:                /* darker, breathing */
            svf(&hs[0], rnds(), fx.g_bp, K_1DB, &hl, &bp);
            svf(&hs[1], rnds(), fx.g_bp, K_1DB, &hr, &bp);
            hl *= fx.hiss * fx.fog_amp;
            hr *= fx.hiss * fx.fog_amp;
            break;
        case FD_FOG_VINYL: {             /* a dark surface and a low rumble */
            float rl, rr;
            svf(&hs[0], rnds(), fx.g_bp, K_1DB, &hl, &bp);
            svf(&hs[1], rnds(), fx.g_bp, K_1DB, &hr, &bp);
            svf(&rum[0], rnds(), fx.g_rum, 0.7f, &rl, &bp);
            svf(&rum[1], rnds(), fx.g_rum, 0.7f, &rr, &bp);
            hl = (hl + rl * 6.0f) * fx.hiss;
            hr = (hr + rr * 6.0f) * fx.hiss;
            break;
        }
        case FD_FOG_WIND:                /* a band drifting, swelling */
            svf(&hs[0], rnds(), fx.g_bp, 0.5f, &lo, &hl);
            svf(&hs[1], rnds(), fx.g_bp, 0.5f, &lo, &hr);
            hl *= fx.hiss * fx.fog_amp;
            hr *= fx.hiss * fx.fog_amp;
            break;
        case FD_FOG_HAZE: {              /* the chord's notes an octave up, in noise */
            int q2;
            float nl = rnds(), nr = rnds();
            hl = hr = 0.0f;
            for (q2 = 0; q2 < 4; q2++) {
                svf(&fz[0][q2], nl, fx.g_fz[q2], 0.02f, &lo, &bp);
                hl += bp;
                svf(&fz[1][q2], nr, fx.g_fz[q2], 0.02f, &lo, &bp);
                hr += bp;
            }
            hl *= fx.hiss;
            hr *= fx.hiss;
            break;
        }
        }
        {
            uint32_t a = rnd(), b = rnd();
            float ca = a < 3865471u ? rnds() * (rndf() < 0.1f ? 1.0f : 0.35f) : 0.0f;
            float cb = b < 3865471u ? rnds() * (rndf() < 0.1f ? 1.0f : 0.35f) : 0.0f;
            svf(&cr[0], ca, fx.g_ch, K_1DB, &lo, &bp);
            cl = (ca - K_1DB * bp - lo) * fx.crk;
            svf(&cr[1], cb, fx.g_ch, K_1DB, &lo, &bp);
            cr_ = (cb - K_1DB * bp - lo) * fx.crk;
        }
        /* the echo: the chord and the crackle in */
        ein = (x + (cl + cr_) * 0.7f) * fx.ein;
        fx.ein += fx.s_ein;
        if (!f_ok(ein)) {
            ein = 0.0f;
            fx.bad++;
        }
        {
            float d, p, f, a, b, h;
            int32_t k;
            ed += (fx.ed_to - ed) * fx.ed_k;
            wow_ph = wrap1(wow_ph + 0.5f / FD_SR);
            flt_ph = wrap1(flt_ph + 6.3f / FD_SR);
            d = ed + 0.0022f * FD_SR * psin01(wow_ph) + 0.00025f * FD_SR * psin01(flt_ph);
            p = (float)ew - f_clamp(d, 128.0f, (float)EN - 4.0f);
            if (p < 0.0f)
                p += (float)EN;
            k = (int32_t)p;
            f = p - (float)k;
            a = (float)ebuf[(uint32_t)k & (EN - 1u)];
            b = (float)ebuf[(uint32_t)(k + 1) & (EN - 1u)];
            y = (a + (b - a) * f) * (1.0f / ES);
            svf(&ehp, y, fx.g_hp, K_1DB, &lo, &bp);
            h = y - K_1DB * bp - lo;
            svf(&elp, h, fx.g_lp, K_1DB, &y, &bp);
            y *= fx.drv;
            y = f_clamp(y, -1.0f, 1.0f);
            y = f_tanh(1.6f * y) * 0.625f;
            if (!f_ok(y)) {              /* a bad value in the loop: the loop starts clean */
                y = 0.0f;
                ehp.a = ehp.b = elp.a = elp.b = 0.0f;
                fx.bad++;
            }
            ebuf[ew] = (int16_t)(f_clamp(ein + y * fx.fb, -3.99f, 3.99f) * ES);
            ew = (ew + 1u) & (EN - 1u);
            epk = f_abs(y) > epk ? f_abs(y) : epk;
            fx.fb += fx.s_fb;
            fx.drv += fx.s_drv;
        }
        eo = y * fx.eout;
        fx.eout += fx.s_eout;
        el_env += (eo * eo - el_env) * 0.000227f;   /* 100 ms */
        eo *= fx.eg;
        fx.eg += fx.s_eg;
        /* the reverb: the chord and the echo in */
        room((x + eo + b_pad[i] + b_kick[i] * 0.15f) * fx.rv, RV_FB, fx.damp, &wl, &wr);
        fx.rv += fx.s_rv;
        fx.hiss += fx.s_hiss;
        fx.crk += fx.s_crk;
        l = (x + eo + b_pad[i] + b_kick[i] + wl * RV_OUT + hl + cl) * MIX;
        r = (x + eo + b_pad[i] + b_kick[i] + wr * RV_OUT + hr + cr_) * MIX;
        if (!f_ok(l) || !f_ok(r)) {
            l = r = 0.0f;
            fx.bad++;
        }
        /* Filter dive (open, it passes all but a little bump near 18 kHz) */
        svf(&dv[0], l, fx.dg, 0.631f, &l, &lo);
        svf(&dv[1], r, fx.dg, 0.631f, &r, &lo);
        fx.dg += fx.s_dg;
        /* Stutter and Reverse: the mix's memory stops while a loop plays */
        if (!qloop.on) {
            qring[0][qw] = (int16_t)(f_clamp(l, -3.99f, 3.99f) * 8192.0f);
            qring[1][qw] = (int16_t)(f_clamp(r, -3.99f, 3.99f) * 8192.0f);
            qw = (qw + 1u) & (QN - 1u);
        }
        {
            float lt = qloop_on ? 1.0f : 0.0f, fi = 1.0f / (0.03f * FD_SR), fo = 1.0f / (0.12f * FD_SR);
            qlm += lt > qlm ? (lt - qlm < fi ? lt - qlm : fi) : -(qlm - lt < fo ? qlm - lt : fo);
            if (qloop.on && qlm > 0.0f) {
                uint32_t ip = (uint32_t)qloop.pos, ia;
                float p = qloop.rev ? (float)(qloop.len - 1u - ip) : (float)ip, w = (float)ip / (float)qloop.fade,
                      w2 = (float)(qloop.len - ip) / (float)qloop.fade;
                w = w < w2 ? w : w2;
                w = w < 1.0f ? w : 1.0f;
                ia = (qloop.start + (uint32_t)p) & (QN - 1u);
                l = l * (1.0f - qlm) + (float)qring[0][ia] * (1.0f / 8192.0f) * w * qlm;
                r = r * (1.0f - qlm) + (float)qring[1][ia] * (1.0f / 8192.0f) * w * qlm;
                qloop.pos += 1.0f;
                if (qloop.pos >= (float)qloop.len)
                    qloop.pos -= (float)qloop.len;
            } else if (!qloop_on) {
                qloop.on = 0;
            }
        }
        /* Slicer: its clock always runs (with the pattern's when it plays) */
        {
            float tg = 1.0f, ph;
            fx.sl_rem -= 1.0f;
            if (fx.sl_rem <= 0.0f) {
                fx.sl_rem += fx.sd;
                fx.sl_st++;
            }
            ph = 1.0f - fx.sl_rem / fx.sd;
            if (fx.slicer && sl_idx >= 0) {
                tg = SL[sl_idx][fx.sl_st & 15u];
                if (ph > 0.55f)
                    tg = 0.0f;
            }
            sl_g += (tg - sl_g) * (tg < sl_g ? 1.0f / (0.004f * FD_SR) : 1.0f / (0.002f * FD_SR));
            l *= sl_g;
            r *= sl_g;
        }
        if (!f_ok(l) || !f_ok(r)) {
            l = r = 0.0f;
            fx.bad++;
            dv[0].a = dv[0].b = dv[1].a = dv[1].b = 0.0f;
        }
        /* the compressor: 3 ms on, 250 ms off; its gain worked out once a block, glided across it */
        m = f_max(f_abs(l), f_abs(r));
        cmp_env += (m - cmp_env) * (m > cmp_env ? 0.0075f : 0.0000907f);
        l *= fx.cg;
        r *= fx.cg;
        fx.cg += fx.s_cg;
        /* MASTER, then the limiter */
        gain_now += (gain_to - gain_now) * 0.004f;
        l *= gain_now;
        r *= gain_now;
        m = f_max(f_abs(l), f_abs(r));
        lim_env = m > lim_env ? m : lim_env + (m - lim_env) * 0.00009f;
        if (lim_env > LIM_T) {
            float g = LIM_T / lim_env;
            l *= g;
            r *= g;
            fx.limited = 1;
        }
        m = f_max(f_abs(l), f_abs(r));
        pk = m > pk ? m : pk;
        lr[2 * i] = (int32_t)(f_clamp(l, -1.0f, 1.0f) * 8388000.0f);
        lr[2 * i + 1] = (int32_t)(f_clamp(r, -1.0f, 1.0f) * 8388000.0f);
    }
    fx.pk = pk;
    fx.epk = epk;
}

/* a value glided toward its target over the block (setTargetAtTime): the start in *now, the step a sample in *step */
static void glide(float *g, float to, float k, uint32_t n, float *now, float *step)
{
    float e = *g + (to - *g) * fm_minf(k * (float)n, 1.0f);
    *now = *g;
    *step = (e - *g) / (float)n;
    *g = e;
}

void fd_render(int32_t *lr, uint32_t n, float gain)
{
    const fd_cfg_t c = fd_cfg;
    uint32_t i, k, t0 = plat_ticks24();
    float k08, step_len, d, cg_to;
    int nv = 0;
    if (n > FD_MAXN) {                   /* (the platform's blocks are APP_BLOCK, 256) */
        fd_render(lr, FD_MAXN, gain);
        fd_render(lr + 2u * FD_MAXN, n - FD_MAXN, gain);
        return;
    }
    if (n == 0)
        return;
    k08 = tau_k(0.08f);
    step_len = 15.0f / fm_clampf(c.tempo, 60.0f, 200.0f) * FD_SR;   /* a 16th */
    d = fm_clampf(c.dub, 0.0f, 100.0f);
    /* the keys */
    while (q_r != q_w) {
        const ev_t *e = &q[q_r % NQ];
        if (e->type == EV_PICK) {
            c_deg = e->deg;
            stab(0, c_deg, &c);
        } else if (e->type == EV_FX) {
            int fx = e->deg & 0x7F;
            gfx[fx] = (uint8_t)(e->deg >> 7);
            if (fx == FX_SLOW)
                ploop_pick(step_len);
            if (fx == FX_STUTTER || fx == FX_REVERSE)
                qloop_pick(step_len);
            if (fx == FX_SLICER && gfx[fx])
                sl_idx = (sl_idx + 1) % 6;
        } else if (e->type == EV_NEXT) {
            if (c_run)
                c_pending = 1;
            else
                c_deg = (uint8_t)((c_deg + 1u) % 5u);
        }
        q_r++;
    }
    /* the pattern: from step 1 when it starts */
    if (c.run && !c_run) {
        c_step = c_bar = 0;
        c_pstep = 0;
        c_next = 0.05f * FD_SR;
    }
    c_run = c.run;
    if (c_run) {                         /* the slicer's clock: the pattern's while it plays (c_step: the next) */
        sl_rem = c_next;
        sl_st = c_step - 1u;
    }
    fx.sl_rem = sl_rem;
    fx.sl_st = sl_st;
    for (i = 0; i < n; i++)
        b_ch[i] = 0.0f;
    if (c_run) {
        while (c_next < (float)n) {
            step_at((uint32_t)(c_next < 0.0f ? 0.0f : c_next), &c);
            c_next += step_len;
        }
        c_next -= (float)n;
    }
    fd_degree = c_deg;
    for (k = 0; k < NV; k++)
        if (vc[k].on) {
            vc_t *v = &vc[k];
            uint32_t m = v->wait >= n ? 0u : n - v->wait;
            if (m) {                     /* the sweep across the part of the block it sounds in */
                v->g = tanw(vc_cut(v, v->age));
                v->dg = (tanw(vc_cut(v, v->age + m)) - v->g) / (float)m;
            }
            PLAT_FAR(vc_run)(v, b_ch, n);
        }
    for (i = 0; i < n; i++) {            /* a soft ceiling on the chord: untouched up to 2, never past 4 (eight bright
                                          * stabs at once) */
        float x = b_ch[i], ax = f_abs(x);
        if (ax > 2.0f) {
            float y = 4.0f - 4.0f / (ax);   /* 2 at 2, 4 at infinity, slope 1 at 2 */
            b_ch[i] = x < 0.0f ? -y : y;
        }
    }
    if (p_stab_wait >= 0) {              /* the last stab's start: in this block, or later */
        if (p_stab_wait < (int32_t)n) {
            p_stab_at = p_stab_wait;
            p_stab_wait = -1;
        } else {
            p_stab_wait -= (int32_t)n;
        }
    }
    pre_run(b_ch, n, step_len);
    p_stab_at = -1;
    /* the faders, glided as the sketch's (.08 s) */
    {   /* Echo throw: instant overkill (Chase Bliss Thermae's left switch held, Death By Audio style): in 5 ms the loop
         * past where ECHO's top takes it (feedback 1.15, the drive 6 x), 2 x in, out at 0.5, the leveler 1.5 dB
         * more room and quicker: about ECHO's top, a touch over (it was 4 dB louder: too loud). Let go, it eases back (.08 s) and the tail decays as ECHO says */
        float lv = echo_level(d), fb = echo_fb(d), dr = echo_drive(d), k = k08;
        if (gfx[FX_THROW]) {
            lv = 0.5f;                   /* (lower than the knob's 1: the overkill is in the drive; the leveler
                                          * can't catch the first instant, so the level starts where it settles) */
            fb = fm_maxf(fb, 1.15f);
            dr = 6.0f;
            k = tau_k(0.005f);
        }
        glide(&g_eout, lv * 1.1f, k, n, &fx.eout, &fx.s_eout);
        glide(&g_fb, fb, k, n, &fx.fb, &fx.s_fb);
        glide(&g_ein, gfx[FX_THROW] ? 2.0f : 1.0f, k, n, &fx.ein, &fx.s_ein);
        glide(&g_drv, dr, k, n, &fx.drv, &fx.s_drv);
    }
    {                                    /* Filter dive: 170 Hz in 0.4 s held, 20 kHz in 1.1 s let go */
        float to = gfx[FX_DIVE] ? 170.0f : 20000.0f, k = tau_k(gfx[FX_DIVE] ? 0.4f : 1.1f), h0 = dv_hz;
        dv_hz += (to - dv_hz) * fm_minf(k * (float)n, 1.0f);
        fx.dg = tanw(h0);
        fx.s_dg = (tanw(dv_hz) - fx.dg) / (float)n;
    }
    fx.sd = step_len;
    fx.slicer = gfx[FX_SLICER];
    glide(&g_rv, fm_clampf(c.space, 0.0f, 100.0f) * 0.007f, k08, n, &fx.rv, &fx.s_rv);
    glide(&g_hiss, hiss_gain(c.hiss) * FOG_K[c.fog < FD_NFOG ? c.fog : 0], k08, n, &fx.hiss, &fx.s_hiss);
    glide(&g_crk, fm_clampf(c.hiss, 0.0f, 100.0f) * 0.005f, k08, n, &fx.crk, &fx.s_crk);
    fx.ed_to = step_len * 3.0f;          /* a dotted eighth */
    fx.ed_k = k08;
    fx.g_hp = tanw(260.0f);
    fx.g_lp = tanw(2600.0f);
    {                                    /* the bed: its filters and slow movement this block */
        float a1, a2;
        fog_t1 = wrap1(fog_t1 + (float)n * 0.13f / FD_SR);
        fog_t2 = wrap1(fog_t2 + (float)n * 0.047f / FD_SR);
        a1 = psin01(fog_t1);
        a2 = psin01(fog_t2);
        fx.fogt = c.fog < FD_NFOG ? c.fog : 0;
        fx.fog_amp = 1.0f;
        switch (fx.fogt) {
        case FD_FOG_TAPE:
            fx.g_bp = tanw(3000.0f);
            fx.fog_amp = 0.8f + 0.2f * a1;
            break;
        case FD_FOG_VINYL:
            fx.g_bp = tanw(1500.0f);
            fx.g_rum = tanw(60.0f);
            break;
        case FD_FOG_WIND:
            fx.g_bp = tanw(300.0f * fm_exp2f(1.0f + a1 + 0.5f * a2));   /* about 300 .. 2400 Hz */
            fx.fog_amp = 0.55f + 0.45f * a2;
            break;
        case FD_FOG_HAZE: {
            int k4;
            for (k4 = 0; k4 < 4; k4++) {
                int idx = c_deg + 2 * k4;
                fx.g_fz[k4] = tanw(mtof((float)(c.root + PENTA[idx % 5] + 12 * (idx / 5))));
            }
            break;
        }
        default:
            fx.g_bp = tanw(5200.0f);
            break;
        }
    }
    fx.g_ch = tanw(1200.0f);
    fx.damp = 1.0f - fm_exp2f(-6.2831853f * 1.442695f * 3600.0f / FD_SR);
    {                                    /* the echo's leveler (above) */
        float x = 3.0103f * fm_log2f(fm_maxf(el_env, 1e-9f)), to = 1.0f, k;
        float t = EL_T_DB + (gfx[FX_THROW] ? 1.5f : 0.0f);   /* Echo throw: a little more room */
        if (x > t)
            to = fm_db2lin((1.0f / EL_RATIO - 1.0f) * (x - t));
        k = fm_minf(1.0f, (float)n / ((to < el_g ? (gfx[FX_THROW] ? 0.004f : 0.02f) : 0.3f) * FD_SR));
        fx.eg = el_g;
        el_g += (to - el_g) * k;
        fx.s_eg = (el_g - fx.eg) / (float)n;
    }
    cg_to = comp_gain(cmp_env);
    fx.s_cg = (cg_to - cmp_g) / (float)n;
    fx.cg = cmp_g;
    cmp_g = cg_to;
    fx.gain = gain;
    fx.limited = 0;
    if (kick_due) {
        kick_due = 0;
        if (c.kick > 0.0f)
            kick_start(kick_at);
    }
    {
        float kl = fm_clampf(c.kick, 0.0f, 100.0f) * 0.01f;
        kick_run(n, kl * KICK_GAIN);
    }
    pad_follow(c_deg, c.root);
    {
        float pl = fm_clampf(c.pad, 0.0f, 100.0f) * 0.01f;   /* even, not squared: squared, 30 was lost under the fog */
        pad_run(n, pl * PAD_GAIN);
    }
    PLAT_FAR(fx_run)(lr, n);
    sl_rem = fx.sl_rem;                  /* (stopped, it runs on by itself) */
    sl_st = fx.sl_st;
    if (fx.bad) {
        fd_bad += fx.bad;
        fx.bad = 0;
    }
    for (k = 0; k < NV; k++)
        nv += vc[k].on;
    fd_voices = (uint8_t)nv;
    if (fx.pk > fd_peak)
        fd_peak = fx.pk;
    if (fx.epk > fd_echo_peak)
        fd_echo_peak = fx.epk;
    fd_limited += (uint32_t)fx.limited;
    {
        uint32_t us = (plat_ticks24() - t0) / PLAT_TICKS_PER_US;
        if (prof_reset) {
            prof_reset = 0;
            fd_busy_us = 0;
        }
        if (us > fd_busy_us)
            fd_busy_us = us;
    }
}
