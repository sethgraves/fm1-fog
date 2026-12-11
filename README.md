# AMBI-DUB

Ambient dub for the M-Vave FM-1, in the vein of Vladislav Delay, Markus Guentner and Triola. A minor pentatonic
chord soaked into tape echo and tape noise, with a half-sunk pulse underneath.

You play it like a dub engineer. The chord keeps going on its own, and you ride its length, tone and echo. Push the
echo past 85 and it spirals into distortion; pull it back and it settles. Nothing rides the knobs for you, but each
knob can wobble on its own if you ask it to. It sounds good straight from power-on.

![AMBI-DUB on the FM-1](app/docs/img/screen-playing.png)

## Install

1. Download `ambi-dub-1.0.fwsc` from the [v1.0 release](https://github.com/sethgraves/fm1-fog/releases/tag/v1.0).
2. Install it with M-Flasher, the same way as any other FM-1 firmware.

It replaces whatever firmware is on your FM-1. To go back, install the other firmware the same way.

## Playing

The four main knobs are the instrument. Everything else is set and forget, or there when you want it.

| Main knobs | |
| --- | --- |
| K1 LENGTH | short stab to longer swell |
| K2 TONE | dark to bright |
| K3 ECHO | one knob for level and feedback. 0 to 50 brings it in, 50 to 85 longer tails, 85 to 100 the danger zone: it spirals into distortion. Pull it under 85 and it settles |
| K4 HITS | how many extra stabs around the main chord |

| Keys | |
| --- | --- |
| F3 to B3 | pick the chord, with a stab right away. The screen shows which chord each key gives |
| Middle C and up | the glitch keys: hold to play, let go to snap back. They stack, and work in every octave |

| Glitch key | |
| --- | --- |
| C | Stutter: repeats the last 16th |
| D | Slow stutter: the last chord's beat at half speed, an octave down |
| E | Reverse: the last beat backwards |
| F | Lossy: a starved low-bitrate stream |
| G | Dropout: soft, ragged gaps |
| A | Echo throw: instant overkill, everything into the echo past its top |
| B | Filter dive: sweeps down while held, opens back up over about 2 seconds |
| C# | Slicer: chops the mix in 16ths on the tempo; each press moves to the next of six patterns |

Slow stutter, Lossy and Dropout sit before the echo, so its tails smear them. The rest act on the whole mix.

| Other controls | |
| --- | --- |
| PRESET | the voice: SAW, ORGAN (short and choppy) or STRING (plucked). The next chord plays it |
| SELECT | the pad: a soft pad holding the chord under the stabs, swelling into each new one. 0 is off |
| SEQ | the rhythm, from the next bar: OFFBEAT, PUSHED, DOTTED, TWO-HIT, HALF-TIME, 3 OVER 4 and 5 OVER 4. The last two drift across the bar and line up again every 3 or 5 bars |
| ARP | the sub kick on and off: a muffled thump on the beats while the pattern plays (beats 1 and 3 in HALF-TIME). The dot by the name flashes with it |
| ALGORITHM | the key (minor pentatonic on any root) |
| PLAY | the pattern on and off. The chord keys still play, and the echo rings on |
| MASTER | volume |
| SAVE | keeps everything as the power-on sound |
| HOME | a meter for testing: the busiest moment's CPU, dropouts and kicks |

| With GLO held | |
| --- | --- |
| K1 | SPACE: the reverb |
| K2 | HISS: the tape-noise bed |
| K3 | TEMPO: 90 to 128 bpm |
| K4 | WOBBLE: how fast every wobble moves |
| SELECT | SWING: the off 16ths late, up to a triplet feel |
| PRESET | the kick's level |

**Wobble:** hold LFO and turn a knob to set how much that knob wobbles on its own, instead of its value. It works on
LENGTH, TONE, ECHO and HITS, on SPACE and HISS (LFO and GLO held), and on the pad (LFO held, SELECT). 0 is still.
Each wobbles a little out of step with the others. A small tick on each knob's bar shows where it has drifted to.

Power-on sound: A minor, 107 bpm, the saw, OFFBEAT, the pad at 40, the kick off.

## Feedback

- **Quick reactions, sounds, recordings:** the AMBI-DUB thread in the M-Vave FM-1 Facebook group.
- **Bugs and detailed notes:** [open an issue here](https://github.com/sethgraves/fm1-fog/issues/new/choose) (a free
  GitHub account is needed). There's a form for each.

Clicks, glitches or dropouts: press HOME and note what it shows.

## For developers

Built on [fm1-base](https://github.com/charlesvestal/fm1-base) by Charles Vestal and felucca-bsp, from Felucca by Leo
Kuroshita (Hugelton Instruments). Its sound was sketched in a browser first (the "Fog Dub" sketch, which is where the
`fog` in the file names comes from) and ported figure for figure.

- `app/`: the firmware (`python3 base/tools/build.py app`, or `--host` for the simulator)
- `app/dsp/fog.c`: the sound engine
- `base/`: fm1-base, vendored

Tests, run on every build:

    python3 base/tools/build.py app --host
    app/build/host/ambi-dub_host app/tests/basic.txt build/run      # the panel
    cc -O2 -DPLAT_HOST -I base/include -I app/dsp app/tests/fog_test.c -lm -o build/fog_test
    build/fog_test build                                            # the engine

Every push builds a development package (the run's "packages" artifact). A tag `vX.Y` builds, signs and publishes a
release (`.github/workflows/release.yml`, notes in `.github/release-notes.md`).

MPL-2.0, as fm1-base.
