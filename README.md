# NIMB-VIBE

Pocket-sized no-input mixing board for **Vibe FM**. Four true-stereo feedback
strips (**4 channels, each with 4 effect slots** — 16 inserts total, 104 effects
to choose from — plus a **4×4 monitor matrix** routing every finished strip to
the left/right mix), endless feedback — built for harsh noise and drone. A
native Vibe FM port of [NIMB-101](https://github.com/Tower0fSilence/NIMB-101)
for the M-VAVE FM-1, rewritten for the bigger host: stereo everywhere, and each
channel doubles as an FX board.

![MIX page](docs/img/mix.png) ![FX page](docs/img/fx.png) ![LOOP page](docs/img/loop.png)

## The FX-board behaviour

Each of the four channels watches its own audio input:

- **Input present** (per-channel source select: stereo sum, L only, R only, or
  off): the channel stops looping and shapes the input through its four
  inserts, EQ, gain and pan — a stereo FX board.
- **No input**: the channel feeds back its own 32 kHz Q15 loop, exactly like
  NIMB-101 on the FM-1 (at its higher strip rate). The board noise, the
  inserts and the loop are the instrument.

The changeover crossfades (a short hold covers gaps in the input), so plugging
a guitar, synth or tape loop into a singing channel morphs it into a processor
and back. On the MIX page every strip shows **FX IN** or **FEEDBACK** live.

Inputs come from the host: IN 1/IN 2 on the VIBE hardware (linked as one stereo
pair), or the DAW track's input in the VIBE FM plugin / browser.

## Effects

The full FM-1 catalogue (NONE + 101 stompbox-inspired effects — drive,
distortion, fuzz, reverb, delay, time modulation, pitch/FQ modulation,
dynamics, filters) at 32 kHz strip rate with true-stereo insert chains, plus
two Vibe-native slots appended to the catalogue:

- **GRANREV** — granular reverberation: sine-windowed grains lifted from a
  recirculating buffer at random ages, slight per-grain detune, varispeed pitch.
- **MODFLT** — LFO-modulated resonant filter (LP/BP/HP), tap-tempo scaled.

Vibrato, shimmer reverb, reverse delay and wah are in the catalogue as the
VB-2, RV-6 SHIMMER, DD-5 REVERSE / RV-7 REVERSE and Cry Baby / Mu-Tron / AW-2
slots.

[`docs/EFFECT_RESEARCH.md`](docs/EFFECT_RESEARCH.md) is the deep-research
record behind the catalogue: for every slot, the original hardware's topology
and control laws, its signature quirks, an audit of our current DSP against
them, and a ranked upgrade path toward more faithful reproductions.

## Controls (Vibe FM layout)

House layout: six colour keys right of ENTER are the pages.

| Key | Page | Encoders 1–4 |
|---|---|---|
| K1 | MIX | channel gain / out / pan / EQ (bank 2: mid/high/loop/input) |
| K2 | FX | effect (catalogue order) / family jump / slot / mode; F2 or OCT± opens param banks A/B |
| K3 | LOOP | loop length / drift depth / drift rate / drift mode — drone controls, F1 freezes the loop |
| K4 | OUT | 4×4 monitor matrix row (sends only, never feedback) |
| K5 | USER | 4 preset slots — F1 load, F2 save, F3 blank factory, F5 demo patch |
| K6 | GLOBAL | master / tempo / unit noise / 2× clipping |

- **A** selects the channel (preset slot on USER), **B** the insert slot.
- **PLAY / ENTER** = tap tempo (0.01–20 Hz, announced in Hz). A host clock
  (DAW/MIDI) sets the tempo when present.
- **STOP** = panic mute, **REC** = save state now. The host's save request
  (DAW project save, shutdown) writes the full settings too.
- **Pads**: 1–4 select channel, 5–8 mute, 9–12 strike, 13–16 insert slot.
  **Keys/notes** strike the selected channel. **HOME** shows what every
  control does on the open page; **RETURN** goes back to MIX. Touch works on
  the tab row, strips, slots and matrix rows; DATA + ENTER (FOCUS) reaches
  every encoder and soft key from one knob.

## Parameters & storage

72 DAW parameters (master, tempo, drift, per-channel gain/out/pan/EQ/loop/
input, the matrix, and the `mix_<n>_level/pan/mute/solo` + `mix_select`
mixer convention) with Editor groups. Settings keep the NIM4 228-byte format
and live in the host store (`state.nim4`, `preset1..4.nim4`).

First boot (no saved state) loads a demo patch — one insert per strip with the
loops singing — so the board plays at once. USER → FACTORY restores the blank
FM-1 desk.

## Building

Needs the VIBE FM SDK and Zig 0.13.0:

```sh
sh tools/build.sh <this folder>          # -> build/nimb-vibe.wasm + .zip
node tools/vibe-check.mjs build/nimb-vibe.wasm --manifest <this folder>/firmware.json
python3 tools/emulator.py                # play it in the browser
```

Drop `nimb-vibe.zip` onto the VIBE FM VST window to install in a DAW.

## Layout of this repo

- `main.c` — Vibe glue: two-flow settings ring, pages, events, input handling.
- `engine.c` / `engine.h` — the NIMB DSP engine (strips at 32 kHz, inserted
  into the host rate by a fixed-point resampler; true-stereo insert state).
- `fastmath.h`, `plat.h`, `freestanding/string.h` — platform shims.
- `firmware.json`, `icon.png` — the firmware card.

Licence: MPL-2.0 (firmware.json). "Built with the VIBE FM SDK."
