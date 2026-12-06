/* SPDX-License-Identifier: MPL-2.0
 * Copyright (C) 2026 Seth Graves; built on fm1-base by Charles Vestal */
/* AMBI-DUB for the FM-1: the app. The browser sketch (Fog Dub Sketch) is the reference for every choice here.
 *
 * The chord keeps going on its own; you play it by riding its length, tone and echo, like a dub engineer.
 *   F3 .. B3         pick the chord: the nearest note of the minor pentatonic, with a stab now
 *   C4 and up        the glitch keys, held: C Stutter, D Slow stutter, E Reverse, F Lossy, G Dropout, A Echo throw,
 *                    B Filter dive, C# Slicer (every octave; each Slicer press the next of six patterns)
 *
 *   K1 LENGTH  K2 TONE  K3 ECHO  K4 HITS;  GLO held: K1 SPACE  K2 HISS  K3 TEMPO  K4 WOBBLE (its speed)
 *   LFO held + a knob: that knob's wobble depth instead of its value (0: still)
 *   ARP the sub kick on / off (GLO + PRESET its level)
 *   PRESET voice: SAW (the sketch's), ORGAN, STRING;  GLO + SELECT swing;  SELECT (the knob printed SELECT) the pad under the stabs (0: off; LFO held: its wobble)
 *   ALGORITHM key  MASTER volume  PLAY the pattern on / off  SEQ the next rhythm (from the next bar)  SAVE power-on sound
 *   HOME (for testing): the busiest moment's CPU since the last press, and any dropouts
 *
 * The keys: their analog readings at the stock depth, counted at the first reading past it, and a key back down
 * within 50 ms of letting go is the same press (a bounce): JAZZBIENT's, found with KEYTEST on the FM-1.
 * Part of the unity build (device/unity.c, host/plat_host.c), after lib/touch.c. */
#include "fastmath.h"
#include "fog.h"

/* ------------------------------------------------------------ the knobs --- */
enum { P_LEN, P_TONE, P_ECHO, P_HITS, P_SPACE, P_HISS, P_TEMPO, P_WSPEED, P_PAD, P_SWING, P_KICK, NP };
#define NWOB 6                           /* LENGTH .. HISS can wobble, and PAD */
static int wob_ok(int p) { return p < NWOB || p == P_PAD; }
static const char *const P_NAME[NP] = {"LENGTH", "TONE", "ECHO", "HITS", "SPACE", "HISS", "TEMPO", "WOBBLE", "PAD", "SWING", "KICK"};
static const uint8_t P_MIN[NP] = {0, 0, 0, 0, 0, 0, 90, 1, 0, 0, 0}, P_MAX[NP] = {100, 100, 100, 100, 100, 100, 128, 100, 100, 100, 100};
static const uint8_t P_STEP[NP] = {2, 2, 2, 2, 2, 2, 1, 2, 2, 2, 2};
static const uint8_t LAYER[2][4] = {{P_LEN, P_TONE, P_ECHO, P_HITS}, {P_SPACE, P_HISS, P_TEMPO, P_WSPEED}};

/* the voices on PRESET (fog.c says what each is) */
#define NVOICE 3                         /* (the pad voice became the pad layer, on SELECT) */
static const uint8_t VOICE[NVOICE] = {FD_V_SAW, FD_V_ORGAN, FD_V_PLUCK};
static const char *const V_NAME[NVOICE] = {"SAW", "ORGAN", "STRING"};

/* -------------------------------------------------------------- settings --- */
#define SET_MAGIC 0x46444234u            /* "FDB4" (FDB1..3, before the kick, the rhythms and the pad: read, carried over) */
typedef struct {
    uint32_t magic;
    uint8_t key;                         /* 0..11, C..B */
    uint8_t run;                         /* the pattern on at power-on */
    uint8_t v[NP];
    uint8_t wob[NP];                     /* 0..100 (the ones wob_ok says) */
    uint8_t voice;                       /* 0..NVOICE-1 */
    uint8_t pattern;                     /* the rhythm, 0..FD_NPAT-1 */
    uint8_t kick;                        /* the kick on (ARP) */
    uint8_t rsv[1];
} settings_t;
typedef struct {                         /* FDB3's */
    uint32_t magic;
    uint8_t key, run, v[10], wob[10], voice, pattern, rsv[2];
} settings3_t;
typedef struct {                         /* FDB2's */
    uint32_t magic;
    uint8_t key, run, v[9], wob[9], voice, rsv[3];
} settings2_t;
typedef struct {                         /* FDB1's */
    uint32_t magic;
    uint8_t key, run, v[8], wob[6], voice, rsv[3];
} settings1_t;
static settings_t set;
static uint8_t set_dirty;
static float live[NP];                   /* the values with their wobble, as the engine hears them */

static void settings_defaults(void)
{
    static const uint8_t D[NP] = {40, 38, 62, 35, 45, 40, 107, 20, 40, 0, 50};   /* the sketch's, at 107 bpm; the pad under */
    int i;
    set.magic = SET_MAGIC;
    set.key = 9;                         /* A minor, the sketch's first */
    set.run = 1;
    for (i = 0; i < NP; i++)
        set.v[i] = D[i];
    for (i = 0; i < NP; i++)
        set.wob[i] = 0;
    set.voice = 0;
    set.pattern = 0;
    set.kick = 0;
}

static int settings_ok(void)
{
    int i;
    if (set.magic != SET_MAGIC || set.key > 11 || set.run > 1 || set.voice >= NVOICE || set.pattern >= FD_NPAT || set.kick > 1)
        return 0;
    for (i = 0; i < NP; i++)
        if (set.v[i] < P_MIN[i] || set.v[i] > P_MAX[i])
            return 0;
    for (i = 0; i < NP; i++)
        if (set.wob[i] > 100 || (set.wob[i] && !wob_ok(i)))
            return 0;
    return 1;
}

/* the key's root, as the sketch's (A 57, B-flat 58, C 60 .. G 67): A and up sit under C */
static int root_of(int key) { return key >= 9 ? 48 + key : 60 + key; }
static const char *const NN[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
static const uint8_t PENTA[5] = {0, 3, 5, 7, 10};
static void text_cat(char *d, const char *s)
{
    while (*d)
        d++;
    while (*s)
        *d++ = *s++;
    *d = 0;
}

static void cfg_push(void)               /* the values (with wobble) to the engine */
{
    fd_cfg.decay = live[P_LEN];
    fd_cfg.tone = live[P_TONE];
    fd_cfg.dub = live[P_ECHO];
    fd_cfg.busy = live[P_HITS];
    fd_cfg.space = live[P_SPACE];
    fd_cfg.hiss = live[P_HISS];
    fd_cfg.tempo = (float)set.v[P_TEMPO];
    fd_cfg.root = (uint8_t)root_of(set.key);
    fd_cfg.run = set.run;
    fd_cfg.voice = VOICE[set.voice];
    fd_cfg.pad = live[P_PAD];
    fd_cfg.swing = (float)set.v[P_SWING];
    fd_cfg.pattern = set.pattern;
    fd_cfg.kick = set.kick ? (float)set.v[P_KICK] : 0.0f;
}

/* the wobble: one shared LFO, each knob riding it by its own depth, each a little out of step (the sketch's) */
static float wob_ph;
static uint32_t wob_ms;
static void wobble(void)
{
    uint32_t now = plat_ms(), i;
    float dt = (float)(now - wob_ms) * 0.001f, s = (float)set.v[P_WSPEED] * 0.01f;
    wob_ms = now;
    if (dt > 0.2f)
        dt = 0.2f;
    wob_ph += dt * (0.02f + s * s * 1.2f) * 6.2831853f;
    if (wob_ph > 6.2831853f * 64.0f)
        wob_ph -= 6.2831853f * 64.0f;
    for (i = 0; i < NP; i++) {
        float v = (float)set.v[i];
        if (wob_ok((int)i) && set.wob[i])
            v = fm_clampf(v + (float)set.wob[i] * 0.5f * fm_sinf(wob_ph + (float)i * 1.7f), (float)P_MIN[i],
                          (float)P_MAX[i]);
        live[i] = v;
    }
    cfg_push();
}

/* the engine in the audio interrupt. MASTER comes already squared (APP_GAIN's default) */
void app_render(int32_t *lr, uint32_t n, uint32_t master_q12)
{
    fd_render(lr, n, (float)master_q12 * (1.2f / 4096.0f));
}
void app_overload(void) { fd_shed(); }
void app_panic(void) { fd_panic(); }

void app_init(void)
{
    {
        static union {
            settings_t s4;
            settings3_t s3;
            settings2_t s2;
            settings1_t s1;
        } b;
        int got = plat_store_load(OBJ_SETTINGS, &b, sizeof b), i;
        if (got == (int)sizeof(settings_t) && b.s4.magic == SET_MAGIC) {
            set = b.s4;
        } else if (got == (int)sizeof(settings3_t) && b.s3.magic == 0x46444233u) {
            settings_defaults();         /* FDB3: everything carried over, the kick off */
            set.key = b.s3.key;
            set.run = b.s3.run;
            for (i = 0; i < 10; i++) {
                set.v[i] = b.s3.v[i];
                set.wob[i] = b.s3.wob[i];
            }
            set.voice = b.s3.voice < NVOICE ? b.s3.voice : 0;
            set.pattern = b.s3.pattern < FD_NPAT ? b.s3.pattern : 0;
        } else if (got == (int)sizeof(settings2_t) && b.s2.magic == 0x46444232u) {
            settings_defaults();         /* FDB2: everything carried over, the offbeat and no swing */
            set.key = b.s2.key;
            set.run = b.s2.run;
            for (i = 0; i < 9; i++) {
                set.v[i] = b.s2.v[i];
                set.wob[i] = b.s2.wob[i];
            }
            set.voice = b.s2.voice < NVOICE ? b.s2.voice : 0;
        } else if (got == (int)sizeof(settings1_t) && b.s1.magic == 0x46444231u) {
            settings_defaults();         /* FDB1: everything carried over, the pad at its default */
            set.key = b.s1.key;
            set.run = b.s1.run;
            for (i = 0; i < 8; i++)
                set.v[i] = b.s1.v[i];
            for (i = 0; i < NWOB; i++)
                set.wob[i] = b.s1.wob[i];
            set.voice = b.s1.voice < NVOICE ? b.s1.voice : 0;   /* (the pad voice is gone) */
        }
        if (!settings_ok())
            settings_defaults();
    }
    wob_ms = plat_ms();
    wobble();
    fd_init();
}

/* --------------------------------------------------------------------- UI --- */
static struct {
    char msg[2][28];
    uint32_t msg_until;
    uint32_t held, btn;                  /* keys down (after the bounce filter); buttons held */
    uint32_t pend_off[NKEYS];            /* a sensed key let go then, not yet passed on (0: none) */
    uint8_t glo, lfo, redraw, redraw_keys, redraw_strip;
    uint32_t xruns_at, kick_ms, kicks_seen;
} ui;

static void int_text(int32_t v, char *b)
{
    char t[12];
    int n = 0;
    uint32_t u = (uint32_t)(v < 0 ? -v : v);
    do
        t[n++] = (char)('0' + u % 10u);
    while ((u /= 10u) && n < 11);
    if (v < 0)
        *b++ = '-';
    while (n)
        *b++ = t[--n];
    *b = 0;
}

void app_say(const char *a, const char *b)
{
    uint32_t i;
    char t[64];
    for (i = 0; i < 27u && a && a[i]; i++)
        ui.msg[0][i] = a[i];
    ui.msg[0][i] = 0;
    for (i = 0; i < 27u && b && b[i]; i++)
        ui.msg[1][i] = b[i];
    ui.msg[1][i] = 0;
    ui.msg_until = plat_ms() + 2000u;
    ui.redraw = 1;
    if (ann_on()) {
        t[0] = 0;
        text_cat(t, ui.msg[0]);
        if (ui.msg[1][0]) {
            text_cat(t, " ");
            text_cat(t, ui.msg[1]);
        }
        ann_say(t, 0, ANN_NOW);
    }
}

static void speak(void)
{
    char t[64], n[12];
    if (ann_on() && ann_where()) {
        t[0] = 0;
        text_cat(t, NN[set.key]);
        text_cat(t, " minor. Chord ");
        int_text(fd_degree + 1, n);
        text_cat(t, n);
        ann_say(t, 0, ANN_NOW);
    }
    ann_tick(plat_ms());
}

/* a chord key (F3 .. B3) to the degree it picks: the nearest note of the scale, the lower on a tie (the sketch's) */
static int key_degree(int note)
{
    int rel = ((note - root_of(set.key)) % 12 + 12) % 12, best = 0, bd = 99, i;
    for (i = 0; i < 5; i++) {
        int d = rel > PENTA[i] ? rel - PENTA[i] : PENTA[i] - rel;
        if (12 - d < d)
            d = 12 - d;
        if (d < bd) {
            bd = d;
            best = i;
        }
    }
    return best;
}

/* middle C and up: the glitch keys, by note in every octave (the sketch's): the white keys C D E F G A B Stutter,
 * Slow stutter, Reverse, Lossy, Dropout, Echo throw, Filter dive; C# Slicer. Held to play, let go to snap back */
static const int8_t GLITCH[12] = {FX_STUTTER, FX_SLICER, FX_SLOW, -1, FX_REVERSE, FX_LOSSY, -1, FX_DROP, -1, FX_THROW, -1,
                                  FX_DIVE};
static const char *const FX_NAME[FX_N] = {"STUTTER", "SLOW STUTTER", "REVERSE", "LOSSY", "DROPOUT", "ECHO THROW",
                                          "FILTER DIVE", "SLICER"};
static const uint8_t FX_READY[FX_N] = {1, 1, 1, 1, 1, 1, 1, 1};
static uint8_t fx_held[FX_N];            /* how many of its keys are down */
static uint8_t sl_shown = 5;             /* the slicer's pattern, as the engine counts it (the first press: 1) */

static void key_down(uint32_t k)
{
    int n = 53 + (int)k;
    if (n < 60) {                        /* below middle C: the chord */
        fd_pick(key_degree(n));
        ui.redraw = ui.redraw_keys = 1;
        return;
    }
    {
        int fx = GLITCH[n % 12];
        if (fx < 0)
            return;
        if (fx_held[fx]++ == 0) {
            fd_fx(fx, 1);
            if (fx == FX_SLICER)
                sl_shown = (uint8_t)((sl_shown + 1u) % 6u);
        }
        if (fx == FX_SLICER) {
            char t[12] = "PATTERN ";
            t[8] = (char)('1' + sl_shown);
            t[9] = 0;
            app_say(FX_NAME[fx], t);
        } else {
            app_say(FX_NAME[fx], FX_READY[fx] ? "" : "NEXT BUILD");
        }
    }
}
static void key_up(uint32_t k)
{
    int n = 53 + (int)k, fx;
    if (n < 60 || (fx = GLITCH[n % 12]) < 0)
        return;
    if (fx_held[fx] && --fx_held[fx] == 0)
        fd_fx(fx, 0);
}

static void knob_turn(int p, int32_t d)
{
    char t[32];                          /* "LENGTH WOBBLE" and the like (12 overran: the crash with LFO held) */
    if (ui.lfo) {                        /* LFO held: the knob's wobble depth */
        if (!wob_ok(p)) {
            app_say(P_NAME[p], "NO WOBBLE");
            return;
        }
        {
            int32_t w = clamp((int32_t)set.wob[p] + 2 * d, 0, 100);
            if (w != set.wob[p]) {
                set.wob[p] = (uint8_t)w;
                set_dirty = 1;
            }
            t[0] = 0;
            text_cat(t, P_NAME[p]);
            text_cat(t, " WOBBLE");
            {
                char v[8];
                int_text(w, v);
                app_say(t, v);
            }
        }
        return;
    }
    {
        int32_t v = clamp((int32_t)set.v[p] + (int32_t)P_STEP[p] * d, P_MIN[p], P_MAX[p]);
        if (v != set.v[p]) {
            set.v[p] = (uint8_t)v;
            set_dirty = 1;
        }
        int_text(v, t);
        if (p == P_TEMPO)
            text_cat(t, " BPM");
        else if (p == P_ECHO && v > 85)
            text_cat(t, " DANGER");
        app_say(P_NAME[p], t);
    }
}

static void input(void)
{
    uint32_t k, btn = plat_buttons(), now = plat_ms(), raw;
    sense_ev_t e;
    int32_t d;
    while (sense_take(&e)) {             /* the 20 sensed keys */
        k = e.key;
        if (k >= NKEYS)
            continue;
        if (e.type == EV_ON) {
            if (ui.pend_off[k]) {        /* back down within 50 ms: a bounce, the same press */
                ui.pend_off[k] = 0;
            } else if (!(ui.held >> k & 1u)) {
                ui.held |= 1u << k;
                key_down(k);
            }
        } else if (e.type == EV_OFF && (ui.held >> k & 1u)) {
            ui.pend_off[k] = now ? now : 1u;
        }
    }
    for (k = 0; k < NKEYS; k++)
        if (ui.pend_off[k] && now - ui.pend_off[k] >= 50u) {
            ui.pend_off[k] = 0;
            ui.held &= ~(1u << k);
            key_up(k);
        }
    raw = plat_keys();                   /* the top row: on / off only */
    for (k = 0; k < NKEYS; k++) {
        uint32_t bit = 1u << k;
        if (sense_is_analog(k))
            continue;
        if ((raw & bit) && !(ui.held & bit)) {
            ui.held |= bit;
            key_down(k);
        } else if (!(raw & bit) && (ui.held & bit)) {
            ui.held &= ~bit;
            key_up(k);
        }
    }
    /* buttons */
    ui.glo = (uint8_t)((btn >> B_GLO) & 1u);
    ui.lfo = (uint8_t)((btn >> B_LFO) & 1u);
    for (k = 0; k < NB; k++) {
        uint32_t bit = 1u << k;
        if (!(btn & bit) || (ui.btn & bit))
            continue;
        switch (k) {
        case B_PLAY:                     /* the pattern on and off (keys still play stabs) */
            set.run = (uint8_t)!set.run;
            set_dirty = 1;
            cfg_push();
            app_say(set.run ? "PLAYING" : "STOPPED", "");
            ui.redraw_strip = 1;
            break;
        case B_ARP:                      /* the sub kick on and off */
            set.kick = (uint8_t)!set.kick;
            set_dirty = 1;
            cfg_push();
            app_say(set.kick ? "KICK ON" : "KICK OFF", "");
            break;
        case B_SEQ:                      /* the next rhythm, from the next bar */
            set.pattern = (uint8_t)((set.pattern + 1u) % FD_NPAT);
            set_dirty = 1;
            cfg_push();
            app_say(fd_pat_name(set.pattern), set.run ? "FROM THE NEXT BAR" : "");
            ui.redraw_strip = 1;
            break;
        case B_HOME: {                   /* the meter, for testing: the busiest block since the last press */
            char a[32], b[32], v[12];
            a[0] = b[0] = 0;
            text_cat(a, "CPU PEAK ");
            int_text((int32_t)(fd_busy_us * 100u / 5805u), v);
            text_cat(a, v);
            text_cat(a, "%");
            text_cat(b, "DROPOUTS ");
            int_text((int32_t)(plat_xruns() - ui.xruns_at), v);
            text_cat(b, v);
            text_cat(b, " KICKS ");
            int_text((int32_t)fd_kicks, v);
            text_cat(b, v);
            ui.xruns_at = plat_xruns();
            fd_prof_reset();
            app_say(a, b);
            break;
        }
        case B_SAVE:
            if (plat_store_save(OBJ_SETTINGS, &set, sizeof set) == 0) {
                set_dirty = 0;
                app_say("SAVED", "POWER-ON SOUND");
            } else {
                app_say("SAVE", "FAILED");
            }
            break;
        default:
            break;
        }
        ui.redraw = 1;
    }
    if (btn != ui.btn)
        ui.redraw = 1;
    ui.btn = btn;
    /* the encoders */
    if ((d = plat_enc(EN_SELECT)) != 0)   /* the pad under the stabs (LFO held: its wobble); GLO held: SWING */
        knob_turn(ui.glo ? P_SWING : P_PAD, d);
    if (ui.glo && (d = plat_enc(EN_PRESET)) != 0) {   /* GLO held: the kick's level */
        knob_turn(P_KICK, d);
        cfg_push();
        d = 0;
    }
    if ((d = plat_enc(EN_PRESET)) != 0) {   /* the voice: the next chord plays it */
        set.voice = (uint8_t)(((int32_t)set.voice + d % NVOICE + NVOICE) % NVOICE);
        set_dirty = 1;
        cfg_push();
        app_say("VOICE", V_NAME[set.voice]);
    }
    if ((d = plat_enc(EN_ALGO)) != 0) {
        set.key = (uint8_t)(((int32_t)set.key + d % 12 + 12) % 12);
        set_dirty = 1;
        cfg_push();
        app_say("KEY", NN[set.key]);
        ui.redraw_keys = 1;
    }
    for (k = 0; k < 4; k++)
        if ((d = plat_enc((int)(EN_K1 + k))) != 0)
            knob_turn(LAYER[ui.glo][k], d);
    /* the lights: the keys that pick the chord sounding, the held keys; PLAY while the pattern runs, GLO and LFO
     * while held, SAVE when there's something to save */
    {
        uint32_t keys = ui.held, b;
        for (k = 0; k < 7; k++)
            if (key_degree(53 + (int)k) == fd_degree)
                keys |= 1u << k;
        b = (set.run ? 1u << B_PLAY : 0u) | (set.kick ? 1u << B_ARP : 0u) | (ui.glo ? 1u << B_GLO : 0u) | (ui.lfo ? 1u << B_LFO : 0u)
            | (set_dirty ? 1u << B_SAVE : 0u);
        plat_glow(1);
        plat_leds(b, keys);
    }
}

void app_input_only(void) { input(); }

/* -------------------------------------------------------------- the screen --- */
#define C_FACC RGB(134, 199, 188)         /* sea glass (the sketch's accent) */
#define C_FINK RGB(213, 223, 226)
#define C_FDIM RGB(125, 143, 151)
#define C_FNIGHT RGB(14, 20, 24)
#define C_FPANEL RGB(21, 29, 34)
#define C_FLINE RGB(36, 49, 58)
#define C_FHOT RGB(255, 96, 72)           /* ECHO in the danger zone */

static void chord_text(int deg, char *t)   /* the chord's four notes, low to high */
{
    int k;
    t[0] = 0;
    for (k = 0; k < 4; k++) {
        int idx = deg + 2 * k, n = root_of(set.key) + PENTA[idx % 5] + 12 * (idx / 5);
        if (k)
            text_cat(t, "  ");
        text_cat(t, NN[n % 12]);
    }
}

static void draw_top(void)
{
    char t[64], n[12];
    uint32_t now = plat_ms(), k;
    /* the header: the key and the tempo */
    cv_begin(240, 30, C_FPANEL);
    cv_text(8, 7, &FONT_B, "AMBI-DUB", C_FINK);
    if (set.kick)                        /* the kick: a dot, bright for a moment on each one */
        cv_rect(100, 11, 8, 8, plat_ms() - ui.kick_ms < 120u ? C_FACC : C_FLINE);
    t[0] = 0;
    text_cat(t, NN[set.key]);
    text_cat(t, " MINOR  ");
    int_text(set.v[P_TEMPO], n);
    text_cat(t, n);
    cv_text(232 - text_w(&FONT_B, t), 7, &FONT_B, t, C_FDIM);
    cv_blit(0, 0);
    /* the chord, big */
    cv_begin(240, 96, C_FNIGHT);
    chord_text(fd_degree, t);
    {
        const felucca_font_t *f = text_w(&FONT_L, t) <= 224 ? &FONT_L : &FONT_M;
        cv_text((240 - text_w(f, t)) / 2, 14, f, t, C_FACC);
    }
    t[0] = 0;
    text_cat(t, "CHORD ");
    int_text(fd_degree + 1, n);
    text_cat(t, n);
    text_cat(t, "  ");
    text_cat(t, V_NAME[set.voice]);
    text_cat(t, "  ");
    text_cat(t, fd_pat_name(set.pattern));
    text_cat(t, set.run ? "" : "  STOPPED");
    cv_text((240 - text_w(&FONT_XS, t)) / 2, 54, &FONT_XS, t, C_FDIM);
    if (now < ui.msg_until) {            /* a message: what just changed */
        cv_rect(8, 74, 224, 20, C_FLINE);
        t[0] = 0;
        text_cat(t, ui.msg[0]);
        if (ui.msg[1][0]) {
            text_cat(t, "  ");
            text_cat(t, ui.msg[1]);
        }
        cv_text((240 - text_w(&FONT_XS, t)) / 2, 76, &FONT_XS, t, C_FINK);
    }
    cv_blit(0, 30);
    /* the knobs: the layer GLO says; with LFO held, their wobble depths. A tick where the knob really is */
    cv_begin(240, 30, C_FNIGHT);
    for (k = 0; k < 4; k++) {
        int p = LAYER[ui.glo][k];
        int32_t kx = 8 + (int32_t)k * 58, w;
        uint16_t c = ui.glo ? C_FINK : C_FACC;
        if (p == P_ECHO && set.v[p] > 85)
            c = C_FHOT;
        cv_text(kx, 0, &FONT_XS, P_NAME[p], ui.lfo ? C_FACC : C_FDIM);
        cv_rect(kx, 18, 50, 4, C_FLINE);
        if (ui.lfo) {
            w = wob_ok(p) ? set.wob[p] / 2 : 0;
            cv_rect(kx, 18, w, 4, C_FINK);
        } else {
            w = (int32_t)(((int32_t)set.v[p] - P_MIN[p]) * 50 / (P_MAX[p] - P_MIN[p]));
            cv_rect(kx, 18, w, 4, c);
            if (wob_ok(p) && set.wob[p])
                cv_rect(kx + (int32_t)(live[p] * 0.49f), 15, 2, 10, C_FINK);
        }
    }
    cv_blit(0, 148);
}

static void draw_strip(void)             /* this bar's 16 steps in the rhythm: the chord bright, the extra hits dim */
{
    uint32_t i, cur = fd_step;
    int p = set.run ? fd_pat : set.pattern;
    uint32_t b0 = set.run ? fd_pat_bar0 : 0u;
    cv_begin(240, 22, C_FNIGHT);
    for (i = 0; i < 16; i++) {
        int32_t x = 8 + (int32_t)i * 14;
        int k = fd_pat_kind(p, (int)(b0 + i));
        uint16_t c = k == 2 ? C_FDIM : k == 1 ? C_FLINE : C_FPANEL;
        if (set.run && i == cur)
            c = k == 2 ? C_FACC : C_FINK;
        cv_rect(x, 6, 12, 10, c);
    }
    cv_blit(0, 126);
}

static void draw_keys(void)              /* F3 .. B3: the chord each picks */
{
    uint32_t i;
    cv_begin(240, 58, C_FNIGHT);
    for (i = 0; i < 7; i++) {
        int n = 53 + (int)i, deg = key_degree(n), on = deg == fd_degree;
        int32_t x = 4 + (int32_t)i * 33;
        char d[4];
        cv_rect(x, 4, 31, 50, on ? C_FACC : C_FPANEL);
        cv_text(x + (31 - text_w(&FONT_XS, NN[n % 12])) / 2, 10, &FONT_XS, NN[n % 12], on ? C_FNIGHT : C_FDIM);
        int_text(deg + 1, d);
        cv_text(x + (31 - text_w(&FONT_B, d)) / 2, 30, &FONT_B, d, on ? C_FNIGHT : C_FINK);
    }
    cv_blit(0, 182);
}

void app_ui_init(void)
{
    touch_on(1);
    sn_cfg.wait = 0;                     /* the keys as KEYTEST found them (see the top) */
    sn_cfg.drive = 0;
    lcd_fill(0, 0, 240, 240, C_FNIGHT);
    ui.redraw = ui.redraw_keys = ui.redraw_strip = 1;
}

void app_frame(void)
{
    static uint32_t last_msg, last_deg = 99, last_step = 99, last_glo, last_lfo, last_wob;
    uint32_t now = plat_ms();
    input();
    wobble();
    speak();
    if (fd_degree != last_deg) {
        last_deg = fd_degree;
        ui.redraw = ui.redraw_keys = 1;
    }
    if (fd_kicks != ui.kicks_seen) {      /* a kick: the dot lights */
        ui.kicks_seen = fd_kicks;
        ui.kick_ms = now;
        ui.redraw = 1;
    }
    if (set.kick && now - ui.kick_ms >= 120u && now - ui.kick_ms < 240u)
        ui.redraw = 1;                   /* (and goes out) */
    if (fd_step != last_step) {
        last_step = fd_step;
        ui.redraw_strip = 1;
    }
    if (ui.glo != last_glo || ui.lfo != last_lfo) {
        last_glo = ui.glo;
        last_lfo = ui.lfo;
        ui.redraw = 1;
    }
    if (now - last_wob > 100u) {         /* the wobble's ticks move */
        int i;
        last_wob = now;
        for (i = 0; i < NP; i++)
            if (set.wob[i])
                ui.redraw = 1;
    }
    if (ui.msg_until != last_msg && now >= ui.msg_until) {
        last_msg = ui.msg_until;
        ui.redraw = 1;
    }
    if (ui.redraw) {
        ui.redraw = 0;
        draw_top();
    }
    if (ui.redraw_strip) {
        ui.redraw_strip = 0;
        draw_strip();
    }
    if (ui.redraw_keys) {
        ui.redraw_keys = 0;
        draw_keys();
    }
}

#ifdef PLAT_HOST
int app_expect(const char *what, int *got)
{
    if (!strcmp(what, "deg"))
        *got = fd_degree;
    else if (!strcmp(what, "key"))
        *got = set.key;
    else if (!strcmp(what, "run"))
        *got = set.run;
    else if (!strcmp(what, "echo"))
        *got = set.v[P_ECHO];
    else if (!strcmp(what, "tempo"))
        *got = set.v[P_TEMPO];
    else if (!strcmp(what, "hiss"))
        *got = set.v[P_HISS];
    else if (!strcmp(what, "wob_hiss"))
        *got = set.wob[P_HISS];
    else if (!strcmp(what, "space"))
        *got = set.v[P_SPACE];
    else if (!strcmp(what, "wob_tone"))
        *got = set.wob[P_TONE];
    else if (!strcmp(what, "dirty"))
        *got = set_dirty;
    else if (!strcmp(what, "stabs"))
        *got = (int)fd_stabs;
    else if (!strcmp(what, "bad"))
        *got = (int)fd_bad;
    else if (!strcmp(what, "limited"))
        *got = (int)fd_limited;
    else if (!strcmp(what, "pad"))
        *got = set.v[P_PAD];
    else if (!strcmp(what, "wob_pad"))
        *got = set.wob[P_PAD];
    else if (!strcmp(what, "kick"))
        *got = set.kick;
    else if (!strcmp(what, "kick_level"))
        *got = set.v[P_KICK];
    else if (!strcmp(what, "pattern"))
        *got = set.pattern;
    else if (!strcmp(what, "swing"))
        *got = set.v[P_SWING];
    else if (!strcmp(what, "voice"))
        *got = set.voice;
    else if (!strcmp(what, "slicer"))
        *got = sl_shown;
    else if (!strcmp(what, "fx_slow"))
        *got = fx_held[FX_SLOW];
    else if (!strcmp(what, "voices"))
        *got = fd_voices;
    else
        return 0;
    return 1;
}
#endif
