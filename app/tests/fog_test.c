/* SPDX-License-Identifier: MPL-2.0
 * The engine alone, on the computer: cc -DPLAT_HOST -I base/include -I app/dsp app/tests/fog_test.c -lm
 * Checks the reverb's level against the sketch's convolver, the echo curve (decays under 85, runs away over it,
 * never a bad value), and writes WAVs to listen to. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include "fog.c"
uint32_t plat_ticks24(void) { return 0; }

static int32_t buf[2 * 256];
static FILE *wav_open(const char *p)
{
    FILE *f = fopen(p, "wb");
    unsigned char h[44] = {0};
    fwrite(h, 1, 44, f);
    return f;
}
static void wav_close(FILE *f)
{
    long n = ftell(f) - 44;
    uint32_t v;
    uint16_t s;
    fseek(f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, f); v = (uint32_t)(n + 36); fwrite(&v, 4, 1, f);
    fwrite("WAVEfmt ", 1, 8, f); v = 16; fwrite(&v, 4, 1, f);
    s = 1; fwrite(&s, 2, 1, f); s = 2; fwrite(&s, 2, 1, f);
    v = 44100; fwrite(&v, 4, 1, f); v = 44100 * 4; fwrite(&v, 4, 1, f);
    s = 4; fwrite(&s, 2, 1, f); s = 16; fwrite(&s, 2, 1, f);
    fwrite("data", 1, 4, f); v = (uint32_t)n; fwrite(&v, 4, 1, f);
    fclose(f);
}
/* render seconds; returns the RMS; writes to f if given */
static double run(double secs, FILE *f, double *peak)
{
    long blocks = (long)(secs * 44100 / 256), b;
    double acc = 0;
    int i;
    for (b = 0; b < blocks; b++) {
        fd_render(buf, 256, 1.0f);
        for (i = 0; i < 512; i++) {
            double x = buf[i] / 8388000.0;
            int16_t s = (int16_t)(x * 32767);
            acc += x * x;
            if (peak && fabs(x) > *peak) *peak = fabs(x);
            if (f) fwrite(&s, 2, 1, f);
        }
    }
    return sqrt(acc / (blocks * 512.0));
}

int main(int argc, char **argv)
{
    int fails = 0, i;
    const char *dir = argc > 1 ? argv[1] : ".";
    char p[512];
    FILE *f;
    double pk;

    /* 1. the reverb's energy gain for white noise, against the sketch's normalized 5 s convolver (Chromium scales
     *    an impulse response to an RMS of 0.00125 a sample: an energy gain of sqrt(5 * 44100) * 0.00125 = 0.587) */
    {
        double in = 0, out = 0;
        int n;
        fd_init();
        for (n = 0; n < 44100 * 8; n++) {
            float x = rnds() * 0.3f, l, r;
            room(x, RV_FB, 1.0f - fm_exp2f(-6.2831853f * 1.442695f * 3600.0f / FD_SR), &l, &r);
            if (n > 44100 * 3) {
                in += x * x;
                out += l * l;
            }
        }
        printf("reverb energy gain %.3f (sketch 0.587): RV_OUT should be %.3f\n", sqrt(out / in),
               0.587 / sqrt(out / in));
    }
    /* the reverb's decay: an impulse, the level each second */
    {
        int n, s;
        float l, r, dmp = 1.0f - fm_exp2f(-6.2831853f * 1.442695f * 3600.0f / FD_SR);
        fd_init();
        memset(rv_buf, 0, sizeof rv_buf);
        memset(rv_lp, 0, sizeof rv_lp);
        printf("reverb tail, dB a second:");
        for (s = 0; s < 6; s++) {
            double e = 0;
            for (n = 0; n < 44100; n++) {
                room(s == 0 && n == 0 ? 1.0f : 0.0f, RV_FB, dmp, &l, &r);
                e += l * l;
            }
            printf(" %.1f", 10 * log10(e + 1e-30));
        }
        printf("\n");
    }

    /* 2. the power-on sound, 40 s */
    fd_init();
    fd_cfg.run = 1;
    snprintf(p, sizeof p, "%s/power_on.wav", dir);
    f = wav_open(p);
    pk = 0;
    printf("power-on: rms %.3f", run(40, f, &pk));
    printf(" peak %.3f, stabs %u, limited %u, bad %u, echo peak %.3f\n", pk, fd_stabs, fd_limited, fd_bad,
           fd_echo_peak);
    wav_close(f);
    if (fd_bad) fails++;

    /* 3. the echo's curve: one stab, the pattern stopped, ECHO at each setting: how long the tail rings */
    {
        static const float D[] = {25, 50, 70, 85, 92, 100};
        for (i = 0; i < 6; i++) {
            double r1, r2, r3;
            fd_init();
            memset(ebuf, 0, sizeof ebuf);
            fd_cfg.run = 0;
            fd_cfg.dub = D[i];
            fd_cfg.hiss = 0;
            fd_cfg.space = 0;
            run(0.3, 0, 0);
            fd_pick(0);
            run(1, 0, 0);
            r1 = run(1, 0, 0);
            run(2, 0, 0);
            r2 = run(1, 0, 0);
            run(6, 0, 0);
            r3 = run(1, 0, 0);
            printf("echo %3.0f: rms at 1 s %.4f, 4 s %.4f, 11 s %.4f %s\n", D[i], r1, r2, r3,
                   r3 > r1 * 0.5 ? "(sustains / runs away)" : "(decays)");
            /* the sketch's loop filters peak at 1.27 near 2 kHz, so its loop passes 1 there from ECHO 63: at and
             * under 50 a tail must die away; over 85 it must keep going */
            if (D[i] <= 50 && r3 > r1 * 0.5) fails++;
            if (D[i] >= 100 && r3 < 0.01) fails++;
        }
        fd_cfg.hiss = 40;
        fd_cfg.space = 45;
    }
    /* 4. the danger zone and back: ECHO 100 for 8 s with the pattern, then 70: it must decay, no bad values */
    fd_init();
    memset(ebuf, 0, sizeof ebuf);
    fd_cfg.run = 1;
    fd_cfg.dub = 100;
    snprintf(p, sizeof p, "%s/echo_spiral.wav", dir);
    f = wav_open(p);
    pk = 0;
    {
        double a, b;
        run(4, f, &pk);
        fd_cfg.dub = 62;
        run(4, f, &pk);
        float ep_in, ep_out;
        fd_cfg.dub = 100;
        run(4, f, &pk);
        fd_echo_peak = 0;
        a = run(4, f, &pk);
        ep_in = fd_echo_peak;
        fd_cfg.dub = 70;
        fd_cfg.run = 0;
        run(6, f, &pk);
        fd_echo_peak = 0;
        b = run(2, f, &pk);
        ep_out = fd_echo_peak;
        /* the leveler holds the level near power-on's, so the test is the loop itself: slammed into the saturator
         * (0.576) in the danger zone, off it once pulled back */
        printf("spiral: rms in it %.3f, after pulling back %.4f; the loop's peak in it %.3f, after %.3f; bad %u\n", a,
               b, ep_in, ep_out, fd_bad);
        if (ep_in < 0.55f || ep_out > 0.5f || fd_bad) fails++;
    }
    wav_close(f);
    /* 5. the glitches before the echo. Lossy held through silence (the sketch's jam), then through stabs; each held
     *    and let go; all three stacked; and they must let go cleanly */
    {
        double a, b;
        uint32_t bad0;
        fd_init();
        memset(ebuf, 0, sizeof ebuf);
        fd_cfg.run = 0;
        fd_cfg.hiss = 0;
        fd_cfg.dub = 40;
        run(1, 0, 0);
        bad0 = fd_bad;
        /* Slow stutter loops the beat from the last stab on: pressed long after it, still the chord */
        {
            double r;
            fd_cfg.run = 0;
            fd_pick(1);
            run(2, 0, 0);
            fd_fx(FX_SLOW, 1);
            run(0.2, 0, 0);
            r = run(2, 0, 0);
            fd_fx(FX_SLOW, 0);
            run(1, 0, 0);
            printf("slow stutter 2 s after a stab: rms %.4f\n", r);
            if (r < 0.005) fails++;
        }
        fd_fx(FX_LOSSY, 1);
        run(2, 0, 0);                    /* silence through Lossy */
        fd_pick(2);
        a = run(2, 0, 0);
        fd_fx(FX_LOSSY, 0);
        printf("lossy through silence then a stab: rms %.4f, bad %u\n", a, fd_bad - bad0);
        if (fd_bad != bad0 || a < 0.001) fails++;
        fd_cfg.run = 1;
        fd_cfg.hiss = 40;
        fd_cfg.dub = 62;
        snprintf(p, sizeof p, "%s/glitch_pre.wav", dir);
        f = wav_open(p);
        pk = 0;
        run(6, f, &pk);
        fd_fx(FX_SLOW, 1);
        run(4, f, &pk);
        fd_fx(FX_SLOW, 0);
        run(3, f, &pk);
        fd_fx(FX_LOSSY, 1);
        run(4, f, &pk);
        fd_fx(FX_LOSSY, 0);
        run(3, f, &pk);
        fd_fx(FX_DROP, 1);
        run(4, f, &pk);
        fd_fx(FX_DROP, 0);
        run(3, f, &pk);
        fd_fx(FX_SLOW, 1);
        fd_fx(FX_LOSSY, 1);
        fd_fx(FX_DROP, 1);
        b = run(5, f, &pk);
        fd_fx(FX_SLOW, 0);
        fd_fx(FX_LOSSY, 0);
        fd_fx(FX_DROP, 0);
        run(4, f, &pk);
        wav_close(f);
        printf("glitches: all three stacked rms %.3f, peak %.3f, bad %u\n", b, pk, fd_bad);
        if (fd_bad || b < 0.005) fails++;
        /* let go: nothing left on */
        if (ploop.on || l_cm > 0.0f || d_gate < 0.999f) {
            printf("a glitch stuck on\n");
            fails++;
        }
    }
    /* 6. the glitches after the echo. Filter dive: the top must go when held and come back; Slicer: gaps on the 16ths;
     *    Echo throw: louder but held by the leveler; every glitch at once; nothing stuck after */
    {
        double a, b, c2, top0, top1, top2;
        int pn;
        fd_init();
        memset(ebuf, 0, sizeof ebuf);
        fd_cfg.run = 1;
        fd_cfg.hiss = 40;
        fd_cfg.dub = 62;
        snprintf(p, sizeof p, "%s/glitch_post.wav", dir);
        f = wav_open(p);
        pk = 0;
        a = run(6, f, &pk);
        fd_fx(FX_STUTTER, 1);
        run(3, f, &pk);
        fd_fx(FX_STUTTER, 0);
        run(2, f, &pk);
        fd_fx(FX_REVERSE, 1);
        run(4, f, &pk);
        fd_fx(FX_REVERSE, 0);
        run(2, f, &pk);
        for (pn = 0; pn < 3; pn++) {     /* three presses: patterns 1, 2, 3 */
            fd_fx(FX_SLICER, 1);
            run(2.5, f, &pk);
            fd_fx(FX_SLICER, 0);
            run(0.5, f, &pk);
        }
        printf("slicer pattern now %d (want 2)\n", sl_idx);
        if (sl_idx != 2) fails++;
        run(2, f, &pk);
        fd_fx(FX_THROW, 1);
        b = run(4, f, &pk);
        fd_fx(FX_THROW, 0);
        run(3, f, &pk);
        printf("throw: rms %.3f against %.3f before\n", b, a);
        if (b < a * 1.2 || b > a * 2.5) fails++;   /* the throw: about ECHO's top, a touch over */
        top0 = 20 * log10(dv_hz);
        fd_fx(FX_DIVE, 1);
        run(3, f, &pk);                  /* (the sketch's glide: 0.4 s to 37 %, so about 3 s to the bottom) */
        top1 = 20 * log10(dv_hz);
        fd_fx(FX_DIVE, 0);
        run(3, f, &pk);
        top2 = 20 * log10(dv_hz);
        printf("dive: cutoff %.0f Hz, held %.0f Hz, 3 s after %.0f Hz\n", pow(10, top0 / 20), pow(10, top1 / 20),
               pow(10, top2 / 20));
        if (pow(10, top1 / 20) > 300 || pow(10, top2 / 20) < 15000) fails++;
        for (pn = 0; pn < FX_N; pn++)
            fd_fx(pn, 1);
        c2 = run(5, f, &pk);
        for (pn = 0; pn < FX_N; pn++)
            fd_fx(pn, 0);
        run(5, f, &pk);
        wav_close(f);
        printf("every glitch at once: rms %.3f, peak %.3f, bad %u\n", c2, pk, fd_bad);
        if (fd_bad) fails++;
        if (qloop.on || qlm > 0.0f || sl_g < 0.999f || ploop.on || l_cm > 0.0f || dv_hz < 15000.0f) {
            printf("a glitch stuck on\n");
            fails++;
        }
    }
    /* 7. the slicer's gate, read in blocks of 8 samples: closed for each 16th's last 45 %, less its 4 ms fade out (about
     *    37 % of the time, measured under 0.05) */
    {
        int closed = 0, total = 0, bl;
        fd_init();
        fd_cfg.run = 1; fd_cfg.dub = 0; fd_cfg.space = 0; fd_cfg.hiss = 0;
        sl_idx = -1;
        for (bl = 0; bl < 44100 / 8; bl++) fd_render(buf, 8, 1.0f);
        fd_fx(FX_SLICER, 1);
        for (bl = 0; bl < 2 * 44100 / 8; bl++) {
            fd_render(buf, 8, 1.0f);
            if (bl > 100) { total++; if (sl_g < 0.05f) closed++; }
        }
        fd_fx(FX_SLICER, 0);
        printf("slicer: closed %.1f %% of the time (want about 37)\n", 100.0 * closed / total);
        if (closed * 100 < total * 30 || closed * 100 > total * 45) fails++;
    }
    /* 8. every voice: stabs, keys, all the glitches, the danger zone: no bad values, a sound */
    {
        int vv;
        for (vv = 0; vv < FD_NVOICE; vv++) {
            double r;
            fd_init();
            memset(ebuf, 0, sizeof ebuf);
            fd_cfg.voice = (uint8_t)vv; fd_cfg.run = 1; fd_cfg.dub = 62; fd_cfg.hiss = 40; fd_cfg.space = 45;
            fd_cfg.decay = 100; fd_cfg.tone = 100; fd_cfg.busy = 100;
            r = run(4, 0, 0);
            for (int k3 = 0; k3 < 5; k3++) fd_pick(k3);
            fd_cfg.dub = 100;
            for (int k3 = 0; k3 < FX_N; k3++) fd_fx(k3, 1);
            run(3, 0, 0);
            for (int k3 = 0; k3 < FX_N; k3++) fd_fx(k3, 0);
            fd_cfg.decay = 0; fd_cfg.tone = 0; fd_cfg.dub = 62;
            run(3, 0, 0);
            printf("voice %d: rms %.3f, bad %u\n", vv, r, fd_bad);
            if (fd_bad || r < 0.02) fails++;
        }
        fd_cfg.voice = 0; fd_cfg.decay = 40; fd_cfg.tone = 38; fd_cfg.busy = 35;
    }
    /* 9. the rhythms: the chord's own hits (CHORD HITS 0) over 10 bars, where they land in the bar; and swing */
    {
        /* the chord's own hits in 160 steps; some extra hits fire now and then even at CHORD HITS 0 (as the sketch's
         * step 11), so up to that many more */
        static const int WANT[FD_NPAT] = {10, 10, 20, 20, 5, 13, 8}, MORE[FD_NPAT] = {6, 6, 0, 0, 4, 6, 5};
        int pp;
        for (pp = 0; pp < FD_NPAT; pp++) {
            uint32_t st0;
            fd_init();
            fd_cfg.pattern = (uint8_t)pp; fd_cfg.busy = 0; fd_cfg.swing = 0; fd_cfg.run = 1;
            st0 = fd_stabs;
            run(160.0 * 15.0 / fd_cfg.tempo + 0.04, 0, 0);
            printf("rhythm %-9s: %u chords in 10 bars (want %d)\n", fd_pat_name(pp), fd_stabs - st0, WANT[pp]);
            if ((int)(fd_stabs - st0) < WANT[pp] - 1 || (int)(fd_stabs - st0) > WANT[pp] + MORE[pp] + 1) fails++;
        }
        /* swing: PUSHED's chord is on an off 16th (step 2): at SWING 100 it starts a third of a 16th later */
        {
            double on[2];
            int sw;
            for (sw = 0; sw < 2; sw++) {
                long t = 0;
                int bl, k2, found = 0;
                fd_cfg.pattern = 1; fd_cfg.busy = 0; fd_cfg.dub = 0; fd_cfg.space = 0; fd_cfg.hiss = 0; fd_cfg.pad = 0;
                fd_cfg.decay = 0; fd_cfg.swing = sw ? 100.0f : 0.0f; fd_cfg.run = 0;
                fd_init();                       /* (after the settings: no crackle gliding out) */
                memset(ebuf, 0, sizeof ebuf);    /* and nothing left ringing from the tests before */
                memset(rv_buf, 0, sizeof rv_buf);
                memset(rv_lp, 0, sizeof rv_lp);
                memset(ap1, 0, sizeof ap1);
                memset(ap2, 0, sizeof ap2);
                memset(ap3, 0, sizeof ap3);
                memset(qring, 0, sizeof qring);
                fd_cfg.run = 1;
                for (bl = 0; bl < 2000 && !found; bl++) {
                    fd_render(buf, 8, 1.0f);
                    for (k2 = 0; k2 < 8; k2++, t++)
                        if (!found && abs(buf[2 * k2]) > 8388 * 5) { on[sw] = (double)t; found = 1; }
                }
            }
            {
                double sd = 15.0 / fd_cfg.tempo * 44100.0, late = (on[1] - on[0]) / sd;
                printf("swing 100: the off 16th %.2f of a 16th late (want 0.33; onsets %.0f, %.0f)\n", late, on[0], on[1]);
                if (late < 0.28 || late > 0.38) fails++;
            }
        }
        fd_cfg.pattern = 0; fd_cfg.swing = 0; fd_cfg.busy = 35; fd_cfg.decay = 40; fd_cfg.dub = 62; fd_cfg.space = 45;
        fd_cfg.hiss = 40;
    }
    /* 10. the kick: four a bar while the pattern plays (two in HALF-TIME), none stopped, and no bad values with
     *     everything at once */
    {
        int pp;
        for (pp = 0; pp < 2; pp++) {
            int kicks = 0, was = 0, bl;
            fd_cfg.kick = 80; fd_cfg.pattern = pp ? 4 : 0; fd_cfg.run = 0;
            fd_init();
            fd_cfg.run = 1;
            for (bl = 0; bl < (int)(4 * 16 * 15.0 / fd_cfg.tempo * 44100 / 256) - 2; bl++) {
                fd_render(buf, 256, 1.0f);
                if (kk.on && kk.ae > 0.9f && !was) kicks++;
                was = kk.on && kk.ae > 0.9f;
            }
            printf("kick: %d in 4 bars of %s (want %d)\n", kicks, fd_pat_name(fd_cfg.pattern), pp ? 8 : 16);
            if (kicks < (pp ? 7 : 15) || kicks > (pp ? 8 : 16)) fails++;
        }
        fd_cfg.run = 0;
        fd_init();
        run(2, 0, 0);
        printf("kick stopped: %s\n", kk.on ? "still on" : "quiet");
        if (kk.on) fails++;
        fd_cfg.run = 1; fd_cfg.pad = 100; fd_cfg.dub = 100; fd_cfg.kick = 100;
        for (pp = 0; pp < FX_N; pp++) fd_fx(pp, 1);
        run(4, 0, 0);
        for (pp = 0; pp < FX_N; pp++) fd_fx(pp, 0);
        printf("kick with everything: bad %u\n", fd_bad);
        if (fd_bad) fails++;
        fd_cfg.kick = 0; fd_cfg.pad = 0; fd_cfg.dub = 62; fd_cfg.pattern = 0;
    }
    printf(fails ? "FAILED %d\n" : "ok\n", fails);
    return fails != 0;
}
