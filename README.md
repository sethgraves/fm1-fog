# Fog dub for the M-Vave FM-1 (working name)

Ambient dub in the vein of Vladislav Delay, Markus Guentner and Triola. A pentatonic chord soaked into tape noise and tape
echo, a half-sunk pulse. The chord keeps going by itself; you play it by riding its length, tone and echo, like a dub
engineer. It never rides the knobs for you.

Built on [fm1-base](https://github.com/charlesvestal/fm1-base) by Charles Vestal (vendored in `base/`). MPL-2.0.

The browser sketch (Fog Dub Sketch) is the reference for how it sounds and behaves: the engine (`app/dsp/fog.c`) is
its sound, figure for figure.

## Playing

| Keys | |
| --- | --- |
| F3 to B3 | pick the chord: the nearest note of the minor pentatonic, with a stab right away. The screen shows which chord each key gives |
| C4 and up | the glitch keys (Slow stutter loops the beat from the last chord on, at half speed), held to play, let go to snap back, and they stack (every octave): C Stutter, D Slow stutter, E Reverse, F Lossy, G Dropout, A Echo throw, B Filter dive, C# Slicer (each press the next of six patterns). Slow stutter, Lossy and Dropout sit before the echo, so the tails smear them; the rest act on the whole mix |

| Control | |
| --- | --- |
| K1 to K4 | LENGTH (short stab to longer swell), TONE (dark to bright), ECHO, HITS (how many extra stabs) |
| GLO held, K1 to K4 | SPACE (reverb), HISS (the tape-noise bed), TEMPO (90 to 128 bpm), WOBBLE (how fast every wobble moves) |
| LFO held, a knob | that knob's wobble depth instead of its value (LENGTH to HISS; 0 is still). Each wobbles out of step with the others |
| PRESET | voice: SAW (the sketch's), ORGAN (short and choppy), STRING (plucked). The next chord plays it |
| SELECT (the knob printed SELECT) | the pad under the stabs: a soft pad holding the chord, swelling into each new one (0 is off; LFO held: its wobble) |
| ALGORITHM | key (minor pentatonic on any root) |
| MASTER | volume |
| PLAY | the pattern on and off (the keys still play stabs, the echo rings on) |
| ARP | the sub kick on and off: a muffled thump on the beats (HALF-TIME: beats 1 and 3) while the pattern plays. GLO + PRESET: its level |
| SEQ | the next rhythm, from the next bar: OFFBEAT (the sketch's), PUSHED, DOTTED, TWO-HIT, HALF-TIME, 3 OVER 4 and 5 OVER 4 (the chord drifts across the bar, lining up again every 3 or 5 bars) |
| GLO held, SELECT | SWING: the off 16ths late, up to a triplet feel |
| SAVE | keeps everything as the power-on sound |
| HOME | for testing: the busiest moment's CPU since the last press, and any dropouts |

Echo throw (A) is instant overkill while held, like a Chase Bliss Thermae's left switch: in 5 ms the echo goes past the top of the ECHO knob into distortion, a touch louder than ECHO at full. Let go and it decays away.

ECHO is one knob for level and feedback. 0 to 50 brings it in, 50 to 85 longer tails, 85 to 100 the danger zone: the
loop passes unity and a drive climbs, so it spirals into distortion. Pull it under 85 and it settles back.

Power-on sound: A minor, 107 bpm, the sketch's knob settings.

## Building

On every push GitHub builds the firmware (`.github/workflows/fog.yml`, the shared FM-1 builder): the `.fwsc` is in
the run's "packages" artifact. Install it with M-Flasher.

On a computer, without an FM-1:

    python3 base/tools/build.py app --host
    app/build/host/fog_host app/tests/basic.txt build/run      # the panel test
    app/build/host/fog_host app/tests/demo.txt build/run       # a minute of riding it: build/run/demo.wav
    cc -O2 -DPLAT_HOST -I base/include -I app/dsp app/tests/fog_test.c -lm -o build/fog_test
    build/fog_test build                                       # the engine: reverb level, echo curve, bad values

## Roadmap

- v1 core (this): chord, pattern, tape echo, reverb, hiss and crackle, compressor; knobs, wobble, chord keys
- glitch keys before the echo: Slow stutter, Lossy, Dropout
- glitch keys after the echo: Stutter, Reverse, Slicer, Echo throw, Filter dive
- v2: internet radio from FM-1 RADIO as the fog bed
- to revisit: make it playable like JAZZBIENT, with pads played from the keys over the dub chord
