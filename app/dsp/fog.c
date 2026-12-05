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

volatile fd_cfg_t fd_cfg = {40.0f, 38.0f, 62.0f, 35.0f, 45.0f, 40.0f, 107.0f, 57, 1};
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
 * By its bits, so no compiler setting can take the test away */
FDI int f_ok(float x)
{
    union {
        float f;
        uint32_t u;
    } b;
    b.f = x;
    return (b.u & 0x7F800000u) != 0x7F800000u && f_abs(x) < 8.0f;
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
enum { EV_PICK = 1, EV_NEXT };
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

/* ---------------------------------------------------------- the stabs --- */
/* the sketch's stab(): four notes, two saws each (-7 and +6 cents), one resonant low-pass (Q 3 dB) sweeping from
 * its top down to 18 % of it (not under 160 Hz) over the length, the level up to 0.16 in 6 ms and down to nothing at
 * the length + 50 ms. CHORD LENGTH 0..100: 0.12 .. 1.02 s; CHORD TONE: the top, 300 .. 4100 Hz */
#define NV 8
#define NOSC 8
typedef struct {
    float ph[NOSC], inc[NOSC];
    float env, ka, kd, top, lr;          /* lr: log2(end / top) */
    float len;                           /* samples */
    uint32_t wait, n_atk, n_dec, age, born;
    float g, dg;                         /* the filter this block: set by fd_render (the RAM code calls no flash) */
    svf_t f;
    uint8_t on;
} vc_t;
static vc_t vc[NV];
static uint32_t s_born;
static const uint8_t PENTA[5] = {0, 3, 5, 7, 10};

static void stab(uint32_t at, int degree, const fd_cfg_t *c)
{
    static const float DET[2] = {0.995965f, 1.003472f};   /* -7 and +6 cents */
    vc_t *v = 0;
    int i, k;
    float len = 0.12f + c->decay * 0.009f, t = c->tone * 0.01f, top, end;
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
        float f = mtof((float)(c->root + PENTA[idx % 5] + 12 * (idx / 5) - 12));
        for (i = 0; i < 2; i++) {
            v->inc[2 * k + i] = f * DET[i] / FD_SR;
            v->ph[2 * k + i] = 0.0f;     /* Web Audio's oscillators all start at the same phase */
        }
    }
    top = 300.0f + (t > 0.0f ? fm_powf(t, 1.6f) : 0.0f) * 3800.0f;
    end = fm_maxf(160.0f, top * 0.18f);
    v->top = top;
    v->lr = fm_log2f(end / top);
    v->len = len * FD_SR;
    v->env = 0.0001f;
    v->ka = ramp_k(0.0001f, 0.16f, 0.006f);
    v->n_atk = (uint32_t)(0.006f * FD_SR);
    v->kd = ramp_k(0.16f, 0.0001f, len + 0.044f);
    v->n_dec = (uint32_t)((len + 0.044f) * FD_SR);
    v->wait = at;
    v->age = 0;
    v->born = s_born++;
    v->f.a = v->f.b = 0.0f;
    v->on = 1;
    fd_stabs++;
}

static float vc_cut(const vc_t *v, uint32_t age)   /* the sweep: exponential from the top to its end, then held */
{
    float a = (float)age;
    if (a >= v->len)
        return v->top * fm_exp2f(v->lr);
    return v->top * fm_exp2f(v->lr * a / v->len);
}

FD_RAM void vc_run(vc_t *v, float *out, uint32_t n)
{
    uint32_t i = 0, j, m;
    float g, dg, lo, bp;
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
        float s = 0.0f;
        for (j = 0; j < NOSC; j++) {
            float p = v->ph[j], d = v->inc[j];
            s += p + p - 1.0f - blep(p, d);
            p += d;
            v->ph[j] = p >= 1.0f ? p - 1.0f : p;
        }
        svf(&v->f, s, g, K_3DB, &lo, &bp);
        g += dg;
        out[i] += lo * v->env;
        if (v->n_atk) {
            v->env *= v->ka;
            v->n_atk--;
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

static void step_at(uint32_t at, const fd_cfg_t *c)
{
    uint32_t s = c_step % 16u;
    float b = c->busy * 0.01f;
    if (s == 0 && (c_pending || (c_bar % 4u == 0 && c_bar > 0 && rndf() < 0.7f))) {
        static const uint8_t PICK[5] = {0, 3, 2, 4, 1};
        c_deg = PICK[rnd() % 5u];
        c_pending = 0;
    }
    if (s == 2 || (s == 10 && rndf() < 0.25f + b * 0.6f) || (s == 7 && rndf() < b * 0.35f)
        || (s == 14 && rndf() < b * 0.2f))
        stab(at, c_deg, c);
    fd_step = (uint8_t)s;
    c_step++;
    if (c_step % 16u == 0)
        c_bar++;
}

/* ----------------------------------------------------------- the render --- */
#define FD_MAXN 256u
#define LIM_T 0.89f                      /* the limiter: nothing past -1 dB */
#define MIX 0.63f                        /* the sketch's master gain at its Volume 70 (70 % x 0.9) */
static float b_ch[FD_MAXN];
static svf_t hs[2], cr[2];
static float g_eout, g_fb, g_drv, g_rv, g_hiss, g_crk;   /* glided (setTargetAtTime .08 s) */
static float cmp_env, cmp_g = 1.0f, lim_env, gain_now;
static struct {                          /* what the effects need, worked out once a block */
    float eout, s_eout, fb, s_fb, drv, s_drv, rv, s_rv, hiss, s_hiss, crk, s_crk;
    float ed_to, ed_k, cg, s_cg, gain;
    float g_hp, g_lp, g_bp, g_ch, damp;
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
        svf(&hs[0], rnds(), fx.g_bp, 2.0f, &lo, &bp);
        hl = bp * 2.0f * fx.hiss;
        svf(&hs[1], rnds(), fx.g_bp, 2.0f, &lo, &bp);
        hr = bp * 2.0f * fx.hiss;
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
        ein = x + (cl + cr_) * 0.7f;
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
        /* the reverb: the chord and the echo in */
        room((x + eo) * fx.rv, RV_FB, fx.damp, &wl, &wr);
        fx.rv += fx.s_rv;
        fx.hiss += fx.s_hiss;
        fx.crk += fx.s_crk;
        l = (x + eo + wl * RV_OUT + hl + cl) * MIX;
        r = (x + eo + wr * RV_OUT + hr + cr_) * MIX;
        if (!f_ok(l) || !f_ok(r)) {
            l = r = 0.0f;
            fx.bad++;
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
        c_next = 0.05f * FD_SR;
    }
    c_run = c.run;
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
    /* the faders, glided as the sketch's (.08 s) */
    glide(&g_eout, echo_level(d) * 1.1f, k08, n, &fx.eout, &fx.s_eout);
    glide(&g_fb, echo_fb(d), k08, n, &fx.fb, &fx.s_fb);
    glide(&g_drv, echo_drive(d), k08, n, &fx.drv, &fx.s_drv);
    glide(&g_rv, fm_clampf(c.space, 0.0f, 100.0f) * 0.007f, k08, n, &fx.rv, &fx.s_rv);
    glide(&g_hiss, hiss_gain(c.hiss), k08, n, &fx.hiss, &fx.s_hiss);
    glide(&g_crk, fm_clampf(c.hiss, 0.0f, 100.0f) * 0.005f, k08, n, &fx.crk, &fx.s_crk);
    fx.ed_to = step_len * 3.0f;          /* a dotted eighth */
    fx.ed_k = k08;
    fx.g_hp = tanw(260.0f);
    fx.g_lp = tanw(2600.0f);
    fx.g_bp = tanw(5200.0f);
    fx.g_ch = tanw(1200.0f);
    fx.damp = 1.0f - fm_exp2f(-6.2831853f * 1.442695f * 3600.0f / FD_SR);
    cg_to = comp_gain(cmp_env);
    fx.s_cg = (cg_to - cmp_g) / (float)n;
    fx.cg = cmp_g;
    cmp_g = cg_to;
    fx.gain = gain;
    fx.limited = 0;
    PLAT_FAR(fx_run)(lr, n);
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
