# NIMB-Vibe effect fidelity research

Deep research record for every slot in the NIMB-Vibe catalogue (104 slots:
`NONE` plus 101 effects inherited from NIMB-101 and two Vibe-native slots,
GRANREV and MODFLT). For each effect this document records:

- **Original** — what the hardware/unit actually is: topology, signal chain,
  devices, and signature behaviour.
- **Controls** — the real panel controls and their laws (ranges, tapers,
 and switches).
- **Quirks** — the behaviour that makes the unit recognisable beyond its
  headline effect.
- **Our DSP now** — an audit of the current implementation in `engine.c`
  against the original, with line references.
- **Upgrade path** — concrete, ranked DSP changes that would make the
  reproduction more loyal to the original.

## Method and evidence

Sources are manufacturer manuals, service notes and schematics where
published, plus reputable circuit analyses (Electrosmash, Geofex/R.G. Keen,
Bench/schematic archives, Ovnilab, Aion FX build documentation, CCRMA
literature). Per-effect source URLs are collected at the end of each family
part. Where a manufacturer publishes no internals (Boss digital modes,
Line 6 M13 models, most reverb algorithms), the section says so explicitly
and separates documented behaviour from inference. Cents and time-constant
figures are computed from the stated laws, not measured on hardware, and
are labelled as such where they appear.

Every part of the catalogue was audited against `engine.c` as written.
Several findings are outright correctness bugs — dead knobs, inverted laws,
thresholds in the wrong units — and are flagged as such rather than as
taste. Those come first in the consolidated roadmap (section 8).

## How to read this document

Section 1 collects the shared-engine facts that apply across whole families
(read this first; the per-effect sections assume it). Section 2 is the
catalogue index. Sections 3–7 are the five family research parts, kept
close to the researchers' wording so the evidence trail stays intact.
Section 8 is the consolidated, prioritised fidelity roadmap. Settings
format and panel layouts are unaffected by everything proposed here: all
upgrades are DSP-internal unless a section says otherwise. Inside the
family parts (sections 3–7), cross-references like "§0" or "§5" keep the
numbering of the individual research pass they came from.

One naming correction up front: catalogue slot **RM102 is the Moog
MF-102 Ring Modulator** (Moog Music, 1998), not a Boss product — its panel
(FREQUENCY, RATE, LFO AMOUNT, MIX, DRIVE, SQUARE-SINE, LO-HI) matches the
Moog unit exactly. The DSP target was always the Moog; only the attribution
needed fixing.

---

## 1. Shared engine facts (apply catalogue-wide)

### 1.1 Signal scale: envelope laws are authored in the wrong units

`mod_process()` is fed Q15-scale floats (loop taps read int16 storage
directly; the external input is scaled by 32767). Typical insert input is
hundreds to thousands of units; even the always-on loop hiss seed is ≈ ±8.
Four envelope-driven families were authored as if `x ∈ [-1, 1]`:

| Family | Threshold/knee | Consequence today |
|---|---|---|
| `MF_COMP` (CS3) | knee 0.05 | gain reduction is a near-constant `1/(1+depth)` — Sustain mostly sets a fixed cut |
| `MF_GATE` (NS2RED) | ≤ 0.022 | always true, even on hiss alone — **the gate can never close** |
| `MF_SWELL` (SG1) | ≤ 0.0043 | open ≈ 1 always — Sens is inert, swell never starts from silence |
| `MF_WATER` (SWATER) | wet term `lp·hp` in Q15 units | quadratic in amplitude; at `lp=1000` the wet term is ~500× dry before loop limiting |

Fix: normalise envelopes (divide by 32768) or retune every knee/threshold
into Q15 units (knees ~10²–10³, NS-2 threshold ~30–4000, SG-1 threshold
~10²–10³). A few lines each; changes four effects from broken-law to
plausible-law. This is the single highest-impact correctness fix in the
catalogue.

### 1.2 One reverb topology for 36 slots

Every reverb except GRANREV runs the same `MF_REVERB` voice: predelay tap
(some modes) → 2 blend-back input allpasses → 4 parallel combs in a shared
2822-sample Q15 bank → 2 output allpasses → per-mode post patch. Modes
differ by comb lengths, feedback/damping voicing and the post patch.
Documented consequences (detail in section 4):

- **Tone/Damping/Liveliness is mostly loudness.** Per-comb damping `b[i]`
  is computed but only `c[0]` reaches audio (a shared one-pole); per-comb
  filtering is a fixed ~102 Hz one-pole for all modes, and Tone's main
  audible effect is the output gain `0.75 + 0.50·tone`. Tail darkening
  over time is not tied to the knob at all.
- **Mix law is a crossfade** (`x + mix·(y−x)`, dry attenuated as wet rises).
  RV-6, Hall of Fame 2, Fender '63, True Spring and RV-7 are send-law on
  hardware (dry unity + wet gain); Context and Verbzilla do crossfade.
  Ours is wrong-law for the first group — and in the no-input loop, Mix
  currently also steers loop excitation level there.
- **The bank caps four knob families.** 2822 samples = 88.2 ms total,
  shared by combs, predelay (774 samples) and the RV7REV reverse window.
  Hall of Fame 2 predelay tops out at 2.54 ms (real: 27/78 ms switch,
  to 300 ms), Context DELAY at ~6 ms (real 0–150 ms class), Verbzilla TIME
  at ~11 ms, and the RV7REV reverse window at 5.8 ms (real behaviour is
  seconds-class swell). These knobs cannot be made truthful without a
  larger or reallocated reverb bank (e.g. a dedicated long-bank kind for
  RV7REV and predelay-only lines at reduced rate).
- **No early reflections; low diffusion order; identical L/R combs.**
  Room/hall/tile identity and stereo width are correspondingly weak.
  MOD-mode reads step in integer samples without interpolation.
- **Envelope patches run 10–100× too fast.** Gated release τ ≈ 17 ms,
  ducking attack/release τ ≈ 0.3/8–39 ms — they ride individual transients
  instead of the phrase-rate sustain-then-cut / swell behaviour of the
  originals.
- **Dead knobs:** Verbzilla TRAILS and TrueSpring LEVEL are stored but
  never read in `MF_REVERB`. Context `rate=0.35` likewise has no consumer.
- Tap-tempo scaling is applied to predelay/reverse lengths, which none of
  those pedals tempo-syncs.

### 1.3 One modulated-delay voice for chorus/flanger/vibrato

CE-1, CE-2, CE-5, DEM, BF-3, VB-2 and the Line 6 time models share one
`MF_DELAY` voice. Documented consequences (detail in section 5):

- **Universal crossfade wet law** — wrong almost everywhere: VB-2 and
  CE-1-vibrato must be wet-only, DM-2/CE-5/DD-8 E.LEVEL is additive
  against unity dry, DD-5 must never kill dry.
- **Centres and swings are 2–7× too wide.** Ours run 14–22 ms bases with
  ±5–8 ms swings (≈ ±180–330 cents by the triangle-slope law
  `deviation ≈ 1200·log2(1 ± 4·A·f/1000)`) vs. real CE-1 1.3–4.1 ms /
  ±1.4 ms, CE-2/CE-5 ~6 ms, VB ~4 ms centres.
- **L/R modulation is phase-identical** (same per-slot phase seed both
  sides): stereo width, BF-3 GATE/PAN panning, Dimension opposite sweep,
  Tri-Chorus routing and rotary counter-rotation are all impossible
  today, however the knobs are labelled. The per-side state to fix this
  already exists; only phase/gain laws are missing.
- Fixed 1-pole wet LP instead of clock-tracking BBD bandwidth; feedback
  always additive with no in-loop filtering; linear-interpolation reads
  (moving HF loss) instead of BBD clock loss.
- **Knob laws are linear everywhere** (`u=(p+127)/254`, rates `0.1+9.9·u`).
  Real rate/depth pots are log/converse tapers — most modulation ranges
  are spent below audibility, then jump.

### 1.4 Two phaser paths and a shared LFO vocabulary

- `PHASE` (Phase 90) uses the dirt-path `phase_process`; everything else
  phaser-shaped uses `MF_PHASER`, with different mix/feedback/sweep laws
  for no hardware reason. Unify.
- **RES is not feedback** in `MF_PHASER`: it scales allpass coefficients
  (silently retuning every notch) plus a one-sample output tap. Hardware
  resonance is signal feedback around the stage chain.
- **Depth conflates sweep width and wet mix.** On nearly every real
  phaser here, DEPTH/INTENSITY moves sweep width while mix stays at the
  designed ratio (usually full notches). Ours makes DEPTH=0 shallow *and*
  mostly dry.
- Coefficient updates are decimated with one-pole smoothing — a zipper
  guard, but it quantises slow sweep motion and is not a component lag.
- **Tap tempo is over-applied:** every `.tap=1` slot is BPM-scaled,
  including Phase 90/45/100, Small Stone, PH-2, PN-2, TR-2, AW-2 and the
  Uni-Vibes, none of which tap-sync on hardware. PH-3, SL-2, Line 6 models
  and MODFLT legitimately do.
- No device non-linearity anywhere in the cluster (no FET/OTA soft-clip,
  no photocell lag, no inductor saturation). In a feedback loop this
  matters more than on guitar: the insert is the resonator, so its
  saturation/loss decides which comb teeth survive.
- Per-sample `expf`/`exp2f` in the wah/autowah/MODFLT paths — acceptable
  today, to cache/decimate if those become 2-pole filters.

### 1.5 One memoryless clipper family for 18 drive slots

- **No in-loop (feedback-path) filtering.** TS808/RAT/DS-1/Muff/Dist+/250
  put their gentlest RC networks *inside* the feedback loop around the
  clipping element, so gain-vs-frequency and clipping-vs-frequency
  interact. Ours are pre/post one-poles around a memoryless tanh —
  qualitatively similar "frequency-selective clipping", quantitatively
  wrong cleanup and intermodulation.
- **One tanh curve for everything:** Ge diode (0.3 V), Si diode (0.7 V),
  MOSFET threshold, transistor saturation, opamp rails. Needs per-device
  exponential/piecewise curves (Shockley-style with Vf, series-R
  softening, asymmetry).
- **Drive law is 8:1 for every pedal** (`gain·2^((u−0.5)·3)`, 18 dB total)
  vs. hardware ranges of 12–2305× (RAT), 12–118× (TS808), 1.5–213×
  (Dist+/250). Level makeup is coupled to drive on every pedal; honest
  laws need makeup moved to the loop regulator, or stacks will
  whistle-lock (several current configs already halve mid lifts for
  exactly this reason — that coupling must be preserved consciously).
- **2× oversampling at a 32 kHz strip rate** (linear interpolation +
  sparse 9-tap FIR) aliases fuzz/octave/square edges back into the loop
  band. ADAA or 4× polyphase in `clip_run` is the highest-leverage engine
  upgrade for the fuzz cluster.
- No slew-rate limiting (LM308 0.3 V/µs in the RAT, 741 0.5 V/µs in
  Dist+/250 and the op-amp Muff), no input-impedance interaction
  (Rangemaster ≈12 kΩ, Fuzz Face, Muff ≈39 kΩ — matters as prior-stage
  loading in a loop), no Ge temperature/bias specimen offset.
- Two fixed post allpasses (`MODEL_PHASE`) detune loop teeth intentionally;
  they are also, in places, standing in for real coupling-phase effects.
- `FX_INFO.mid` is defined but never read — dead data (see drive part).

### 1.6 Rate, storage and memory ceilings

- Strips run at 32 kHz: Nyquist is 16 kHz, and every "samples at 44.1 kHz"
  length in the catalogue is scaled by 320/441. Several laws are
  double-scaled (DM-2 heard range is 14.5–217.7 ms, not 20–300 ms;
  chorus bases likewise). Moving the strips to 48 kHz on this host is
  mechanically possible (most constants derive from `NIMB_SRATE`) and
  removes a class of scaling bugs and the 16 kHz ceiling at once.
- All delay storage is Q15 with dither: long reverb tails recirculate
  quantisation noise and grit/cut early — audible on Cave/Church-class
  modes. Float banks would fix this but halve bank counts in the pool;
  a hybrid (float for reverb, Q15 elsewhere) fits the Vibe pool budget.
- The 2822-sample mod bank (88.2 ms) caps DD5REV blocks at 1.5–23 ms vs.
  the original's up-to-2000 ms reverse repeats, and forces
  clear-on-length-change behaviour in the DD-8 glitch voice.
- Coefficients and LFO phases are shared between sides catalogue-wide
  (1.3/1.4): stereo originals whose sides genuinely differ (CE-5, Dimension,
  Tri-Chorus, rotary horn/drum split, PN-2 pan, stereo phasers) currently
  render dual-mono.

---

## 2. Catalogue index

Position is the PRESET-step order (1 = NONE). "Hardware" is the unit each
slot models; native slots say so.

| # | Slot | Hardware |
|---|---|---|
| 0 | NONE | — (empty slot) |
| 1 | CLEAN | MXR M133 Micro Amp |
| 2 | TREBLE | Dallas Rangemaster |
| 3 | SCREAM | Ibanez TS808 Tube Screamer |
| 4 | PONY | Klon Centaur |
| 5 | RODENT | ProCo RAT2 |
| 6 | DS1 | Boss DS-1 |
| 7 | DIST+ | MXR M104 Distortion+ |
| 8 | OD250 | DOD Overdrive Preamp 250 |
| 9 | OCD | Fulltone OCD v2 |
| 10 | HM1 | Boss HM-2W (Standard) |
| 11 | METAL | Boss MT-2 Metal Zone |
| 12 | PUFF | Big Muff Pi Triangle/V1 (transistor) |
| 13 | FF | Arbiter Fuzz Face (germanium) |
| 14 | PHASE | MXR Phase 90 |
| 15 | DLY1 | Boss DM-2-style BBD delay |
| 16 | PERC | Interfax Harmonic Percolator HP-1 |
| 17 | OPUFF | Big Muff Pi op-amp V5 |
| 18 | OCTFUZZ | fOXX Tone Machine |
| 19 | GOLD | EarthQuaker Acapulco Gold |
| 20 | RV6HALL | Boss RV-6 — Hall |
| 21 | RV6PLATE | Boss RV-6 — Plate |
| 22 | RV6ROOM | Boss RV-6 — Room |
| 23 | RV6SPRING | Boss RV-6 — Spring |
| 24 | RV6MOD | Boss RV-6 — Modulate |
| 25 | RV6DELAY | Boss RV-6 — Delay |
| 26 | RV6SHIMMER | Boss RV-6 — Shimmer |
| 27 | RV6DYN | Boss RV-6 — Dynamic |
| 28 | HOF2ROOM | TC Hall of Fame 2 — Room |
| 29 | HOF2HALL | TC Hall of Fame 2 — Hall |
| 30 | HOF2SPRING | TC Hall of Fame 2 — Spring |
| 31 | HOF2PLATE | TC Hall of Fame 2 — Plate |
| 32 | HOF2CHURCH | TC Hall of Fame 2 — Church |
| 33 | HOF2MOD | TC Hall of Fame 2 — Mod |
| 34 | HOF2LOFI | TC Hall of Fame 2 — LoFi |
| 35 | CTXROOM | Red Panda Context — Room |
| 36 | CTXHALL | Red Panda Context — Hall |
| 37 | CTXCATH | Red Panda Context — Cathedral |
| 38 | CTXGATED | Red Panda Context — Gated |
| 39 | CTXPLATE | Red Panda Context — Plate |
| 40 | CTXDELAY | Red Panda Context — Delay |
| 41 | VZ63SPRING | Line 6 Verbzilla — '63 Spring |
| 42 | VZSPRING | Line 6 Verbzilla — Spring |
| 43 | VZPLATE | Line 6 Verbzilla — Plate |
| 44 | VZROOM | Line 6 Verbzilla — Room |
| 45 | VZCHAMBER | Line 6 Verbzilla — Chamber |
| 46 | VZHALL | Line 6 Verbzilla — Hall |
| 47 | VZDUCKING | Line 6 Verbzilla — Ducking |
| 48 | VZOCTO | Line 6 Verbzilla — Octo |
| 49 | VZCAVE | Line 6 Verbzilla — Cave |
| 50 | VZTILE | Line 6 Verbzilla — Tile |
| 51 | VZECHO | Line 6 Verbzilla — Echo |
| 52 | PH3_4 | Boss PH-3 — 4-stage |
| 53 | PH3_8 | Boss PH-3 — 8-stage |
| 54 | PH3_10 | Boss PH-3 — 10-stage |
| 55 | PH3_12 | Boss PH-3 — 12-stage |
| 56 | PH3_FALL | Boss PH-3 — Fall |
| 57 | PH3_RISE | Boss PH-3 — Rise |
| 58 | PH3_STEP | Boss PH-3 — Step |
| 59 | BF3_STD | Boss BF-3 — Standard |
| 60 | BF3_ULTRA | Boss BF-3 — Ultra |
| 61 | BF3_GATEPAN | Boss BF-3 — Gate/Pan |
| 62 | L6_BARBER | Line 6 M13 — Barber Pole |
| 63 | L6_PATTREM | Line 6 M13 — Pattern Tremolo |
| 64 | L6_TRICHR | Line 6 M13 — Tri-Chorus |
| 65 | L6_RING | Line 6 M13 — Ring Modulator |
| 66 | L6_FREQSH | Line 6 M13 — Frequency Shifter |
| 67 | L6_ROTDUM | Line 6 M13 — Rotary Drum |
| 68 | L6_ROTHRN | Line 6 M13 — Rotary Horn |
| 69 | L6_DIM | Line 6 M13 — Dimension |
| 70 | RM102 | Moog MF-102 Ring Modulator |
| 71 | RMRR | Fairfield Circuitry Randy's Revenge |
| 72 | CS3 | Boss CS-3 Compression Sustainer |
| 73 | GCB95 | Dunlop Cry Baby GCB-95 |
| 74 | CE2 | Boss CE-2 Chorus |
| 75 | DEM | Electro-Harmonix Electric Mistress |
| 76 | UV1 | Uni-Vibe (UV-1) |
| 77 | JHW3 | Uni-Vibe-style (JHW3) |
| 78 | OC2 | Boss OC-2 Octave |
| 79 | NS2RED | Boss NS-2 Noise Suppressor (Reduction) |
| 80 | FENDER63 | Fender '63 Reverb / 6G15 spring unit |
| 81 | CE5 | Boss CE-5 Chorus Ensemble |
| 82 | PH45 | MXR Phase 45 |
| 83 | PH100 | MXR Phase 100 |
| 84 | PN2 | Boss PN-2 Pan/Tremolo |
| 85 | TR2 | Boss TR-2 Tremolo |
| 86 | VB2STD | Boss VB-2 Vibrato |
| 87 | VB2CUS | Boss VB-2W Custom Vibrato |
| 88 | TSPRSHORT | True Spring — Short |
| 89 | TSPRLONG | True Spring — Long |
| 90 | DD8GLT | Boss DD-8 — GLT (glitch) mode |
| 91 | SL2SLICER | Boss SL-2 Slicer |
| 92 | SG1SLOWGEAR | Boss SG-1 Slow Gear |
| 93 | SWATER | Fairfield Circuitry Shallow Water |
| 94 | MUTRON3 | Musitronics Mu-Tron III |
| 95 | AW2 | Boss AW-2 Auto Wah |
| 96 | SMALLSTONE | Electro-Harmonix Small Stone |
| 97 | PH2 | Boss PH-2 Super Phaser |
| 98 | CE1 | Boss CE-1 Chorus Ensemble |
| 99 | DD5REV | Boss DD-5 — Mode 6 Reverse |
| 100 | RV7REV | DigiTech HardWire RV-7 — Reverse |
| 101 | BLUEBOX | MXR M103 Blue Box |
| 102 | GRANREV | NIMB-Vibe native — granular reverb |
| 103 | MODFLT | NIMB-Vibe native — LFO resonant filter |

---


---

## 3. Drive, boost, distortion and fuzz

MXR M133 through MXR Blue Box: the analogue dirt catalogue (drive slots among IDs 1–25, plus 109).
### 1. CLEAN — MXR M133 Micro Amp

**Original.** Single TL061 (later TL071-family) non-inverting opamp stage.
Gain = `(1 + 56k/(R5+2.7k)) * (10k/(470+10k))` ≈ 1.0–20.6× (0 to +26.2 dB).
Input 0.1 µF / 10 MΩ bias (fc ≈0.15 Hz), feedback 47 pF across 56 k (≈60 kHz),
ground-leg 4.7 µF with pot+2.7 k (fc 0.06–12.5 Hz depending on gain), output
15 µF/10 k (≈1 Hz). Zin ≈6.8 MΩ, Zout ≈539 Ω. *No clipping diodes* — the
"un-distorted redesign" of the Distortion+; saturation is the opamp hitting
9 V rails, which a humbucker at max gain easily does. Hardwired bypass on
originals (no LED/power jack), buffered/true-bypass on reissues.
**Controls.** One GAIN knob: 500 kΩ **reverse-log** potentiometer in the
ground leg. Almost all gain change happens in the first ≈50 kΩ of rotation —
that is the entire reason for the reverse taper.
**Quirks.** Flat boost; headroom is the only character. TL061 chosen for
battery life (slower/noisier than TL071). Level-dependent rail soft-clipping
only at hot input + high gain.
Sources: https://www.jimdunlop.com/content/manuals/M133.pdf ·
https://electrosmash.mas-effects.com/mxr-microamp.html

**Our DSP now.** `TOPO_CLEAN`, `gain=1.2`, `lp=9000` (unused in the CLEAN path —
`tone_a=1`), default softclip. `level_p` is never set (0), so net gain is
`drive/(1+0.1·drive)`: ≈0.40× at min, ≈2.5× (+8 dB) at max (default p0=48 →
≈2.6×). The knob can *cut* below unity, never reaches +26 dB, and the tanh
soft-clips over the whole range instead of staying linear to the rails.

**Upgrade path (ranked).**
1. Resistance-law gain: map `u0` through a reverse-log law to gain 1→20.6×,
   unity at min, no drive-coupled makeup (level_p fixed 0 → pass makeup 0 for
   this ID or special-case level = 1).
2. Replace default softclip with a rail limiter: linear to ≈0.85 FS, soft knee
   above (reuse the TOPO_HARD shoulder with lim≈0.95) — keeps "clean" honest.
3. Optional TL061 slew limit (small; mostly inaudible at 32 kHz strip rate).

### 2. TREBLE — Dallas Rangemaster

**Original.** One PNP germanium transistor (Mullard OC44; OC71 etc. in clones),
common-emitter, positive-ground, direct on terminal strip. 5 nF input cap;
base bias divider 470 k/68 k; 3.9 kΩ emitter resistor bypassed by 47 µF;
**collector load is the volume pot itself** (Welwyn 10 kΩ, sometimes 20 kΩ,
audio taper); 10 nF output cap. Gain ≈ gm·Rc ≈ up to 80× (38 dB) at max pot.
Input HP fc ≈2.6 kHz (5 nF × ≈12 kΩ Zin); Zin only ≈10–12 kΩ, Zout = Rc
(0–10 kΩ, varies with knob). No diodes — clipping is transistor
saturation/cutoff, biased deliberately off-centre (Vc ≈ +2 V from 9 V, Vb≈8 V)
for asymmetric soft clipping. DC sits across the volume pot (scratchy).
**Controls.** Single volume/boost pot (our "BOOST SET"): it is the collector
load, so turning it up raises gain *and* changes output impedance/loading of
the next stage; there is no separate gain knob.
**Quirks.** Very low Zin loads the pickup (resonant peak pulled down) — must
be first in chain; with a buffer driving it, it sounds thin/bright. Strong
guitar-volume cleanup (input level drops Q1 out of saturation). Ge hFE
(75–100) and leakage make bias — hence clip symmetry — unit- and
temperature-dependent; original is battery-only (positive ground shorts a
daisy-chain supply).
Sources: https://electrosmash.mas-effects.com/dallas-rangemaster.html ·
http://www.geofex.com/article_folders/rangemaster/drm.htm ·
https://www.vintageguitar.com/20424/the-dallas-rangemaster/

**Our DSP now.** `TOPO_TREBLE`: pre-HP 2600 Hz (correct), `lp_a=1`, symmetric
default softclip. But `drive_u` is left at 0.5 (drive = 1.5× constant) and the
knob drives only `level_p = p[0]` (±12.7 dB through the shared makeup). So the
knob changes loudness, not the amount/type of clipping inside this insert —
the defining behaviour of the pedal is missing. No bias asymmetry, no Zin
loading, no Ge soft knee.

**Upgrade path (ranked).**
1. Make the pot the collector load: `drive_u = u0` mapped log → gain 1→≈60×
   with *level fixed* (remove level makeup for this ID), so saturation depth
   follows the knob as on hardware.
2. Ge asymmetric transfer: biased softclip with separate +/− knees (bias
   ≈ the present 0.15-style offset, but exponent <1 for a softer Ge shoulder);
   current code has bias=0 for TREBLE.
3. Zin interaction (cheap version): extra input treble-loss pole whose fc
   assumes a ≈12 kΩ load against a modelled pickup source — or at minimum a
   fixed ≈4–6 kHz LP that only applies with this insert first. Full version:
   track a simple source-Z state per strip.
4. Optional very slow bias drift (Ge temperature) — small OU on the bias,
   depth ≪ loop-regulator authority.

### 3. SCREAM — Ibanez TS808 Tube Screamer

**Original.** Input emitter-follower buffer (2SC1815, Zin ≈446 kΩ), JFET
toggle bypass (buffers always in path), JRC4558 dual opamp. Clipping amp:
non-inverting, gain `1+(51k+500k pot)/4.7k` = 12–118× (21–41 dB); two Si
diodes (1N914/MA150 family) **in the feedback loop** clip the output−input
difference at ≈0.6–1 V, so clean signal always rides under the clipped part.
Feedback ground leg 4.7 k/0.047 µF = **720 Hz HP** (bass gets less gain and
less clipping); 51 pF across diodes = LP fc 61 kHz (min gain) → 5.6 kHz (max
gain). Then passive LP 1 k/0.22 µF = 723 Hz *before* the tone stage; active
tone opamp with 20 kΩ **G-taper** pot between −/+ inputs and 220 Ω+0.22 µF to
ground (bass end → extra LP, treble end → active HP ≈3.2 kHz, i.e. a
bandpass/second-order LP overall); 100 kΩ log volume shunt; output emitter
follower (Zout ≈1.2 kΩ).
**Controls.** OVERDRIVE 500 kΩ log, TONE 20 kΩ G-taper, LEVEL 100 kΩ.
**Quirks.** Frequency-selective distortion; the 720 Hz in-loop HP phase-bends
the waveform into the famous asymmetric "shark" shape; cleanup with guitar
volume is graceful because the diode loop preserves the input waveform;
stacks into amps/other pedals predictably. Opamp choice (4558 vs clones)
is mostly slew/phase-inversion lore, minor vs topology.
Sources: https://electrosmash.com/posts/tube-screamer-analysis ·
http://geofex.com/article_folders/tstech/tsxtech.htm

**Our DSP now.** `TOPO_SOFT` (single biased tanh, bias 0.10), pre-HP lowered
to 350 Hz (comment: 720 Hz locked stacks onto one tooth), post LP 4500 Hz,
highshelf 3200 Hz −12…+12 dB. Missing: the 723 Hz pre-tone LP interacting
with the active tone, the 51 pF gain-dependent LP, feedback-diode behaviour
(clean-under-clip), and real gain range (drive 2.2× × 8:1 = 0.78–6.2× into a
full-scale tanh vs 12–118× into a ≈0.7 V difference clipper). The HP-before-
clipper is a decent first-order stand-in for frequency-selective gain.

**Upgrade path (ranked).**
1. Feedback-diode clipper (shared infrastructure, see §0.1): implement
   `y = x + D(gain·x − x)` where D is a soft diode-difference limiter with the
   720 Hz HP *inside* the difference path and a drive-dependent LP
   (51 pF law). This one change fixes SCREAM, PONY (partly), RAT HF and
   Muff/OPUFF FB clipping character.
2. Gain law 12→118× via pot resistance; volume knob as pure post shunt
   (remove drive-coupled makeup for this topology).
3. Tone: fixed 723 Hz LP → active shelf at 3.2 kHz with G-taper law
   (compress shelf throw around noon instead of linear −12…+12).
4. Restore HP toward 600–720 Hz once (1) lands; keep the loop-lock guard as a
   clamp on stacked-insert HP product, not a permanent detune.

### 4. PONY — Klon Centaur (original)

**Original.** TL072 opamps. Charge pump (MAX1044/TC1044) makes +18 V/−9 V
(27 V total) for the summing/output opamps — high slew/headroom where it
matters; first sections run on 9 V. Input TL072 buffer (1 MΩ). Gain stage:
non-inverting TL072, ≈40 dB peak gain centred ≈1 kHz (C7/C8 with R11/R12
make a bandpass-ish gain shape), followed by **1N34A Ge diodes back-to-back
to ground** (Vf≈0.35 V) via ≈1 kΩ series R — hard clip to ground, *not*
feedback diodes. Two clean feedforward paths are summed with the clipped
path: FF1 = lowpassed clean (fc≈106 Hz, lows only); FF2 = clean path through
the **second gang of the dual gain pot, wired opposite** — as gain rises,
FF2 falls, keeping tonal balance. Summing amp (large gain) has R20/C13 LP
≈495 Hz in its feedback accentuating the mid hump. Tone: active high-shelf
at 408 Hz, ≈+18 dB / −8 dB extremes, unity below. Output 10 kΩ shunt volume.
Buffered (non-true) bypass; ≈1 dB clean/effected bleed via anti-pop network.
**Controls.** GAIN (dual-gang, log), TREBLE (10 kΩ), OUTPUT (10 kΩ).
**Quirks.** Clean blend is always present — even at max gain the lows are
clean; "transparent" = FF paths + phase interplay ("shark teeth" waveform at
the summing node). Ge diode specimen variance is *the* documented variable
(Finnegan). TL072 phase inversion on negative-rail hit is rare thanks to 18 V.
Sources: https://electrosmash.mas-effects.com/klon-centaur-analysis.html ·
https://bench.swellamps.com/overdrive-klon-1994

**Our DSP now.** `TOPO_SOFT`, HP 400 Hz, LP 7000 Hz, shelf at 408 Hz but only
−4…+4 dB, and a **constant** clean blend `y·0.25 + x·0.75` (full-band raw
input, equal at all gain settings). Bias 0.05 on a tanh (soft) instead of Ge
hard-to-ground. Drive 1.8× × 8:1 vs ≈100× peak on hardware. The dual-gang
gain↔clean inversely-linked law and the 106 Hz FF1 filter are absent; the
blended raw input also re-injects the pre-HP bass that the real FF networks
shape separately.

**Upgrade path (ranked).**
1. Three-path summing model: (a) clipped path — bandpass pre-shape ≈1 kHz
   peak → Ge diode-to-ground exponential clip (Vf≈0.35 normalised, series-R
   softening); (b) FF1 clean LP 106 Hz at fixed level; (c) FF2 clean level =
   (1 − drive_u)·k. Mix ratios from Electrosmash/Swellamps values.
2. Tone shelf throw restore toward +18/−8 dB at 408 Hz (asymmetric law,
   unity below shelf); keep a loop-safety clamp.
3. Summing-amp slew/headroom: effectively "no extra clipping after the sum"
   — i.e. do not add another tanh stage; ensure post-sum LP 495 Hz-ish
   colour is inside the summing feedback, modelled as a peaking pre-LP.

### 5. RODENT — ProCo RAT2

**Original.** LM308 non-inverting amp, gain `1+100k pot/(47Ω∥560Ω)` =
1–2305× (0–67 dB), 100 kΩ audio DISTORTION pot in feedback. Ground leg is
**two parallel RC branches: 47 Ω/2.2 µF (1539 Hz) and 560 Ω/4.7 µF (60 Hz)**
— a two-pole HP shaping gain-vs-frequency inside the loop. 100 pF across the
feedback resistor (fc ≈16 kHz at max R), 1 nF input shunt. **LM308 slew rate
0.3 V/µs + 30 pF compensation** — gain-bandwidth collapses at high gain/high
frequency; HF is slew-limited before clipping. Then Si 1N914 diodes to ground
(±≈0.6 V) via ≈1 kΩ. Tone: passive 1-pole LP, 3.3 nF with (100 kΩ FILTER pot
+ 1.5 kΩ), fc 475 Hz–32 kHz. JFET source-follower output buffer isolates
tone from the 100 kΩ audio VOLUME. Zin ≈494 kΩ.
**Controls.** DISTORTION / FILTER / VOLUME, all 100 kΩ audio.
**Quirks.** The slow LM308 is half the sound: attack smear and HF loss that
grows with gain; near-clean boost at low DIST; tone at max gives "shark fin"
from the opamp→diode coupling cap; Turbo (LED) and You Dirty (Ge) variants
differ only in the diode pair.
Sources: https://electrosmash.mas-effects.com/proco-rat.html ·
https://cushychicken.github.io/ltspice-proco-rat

**Our DSP now.** `TOPO_HARD` (tanh shoulder, lim 0.90, bias 0.06), HP 60 Hz
pre (1-pole — the 1539 Hz pole is missing pre-clip; a post-HP 500 Hz was
added in `dirt_config`, comment notes it was lowered from 1539 Hz to avoid
starving loop teeth), LP 7200 post, tone LP `475·exp2(tone·6.1)` capped
16 kHz (good match to the real 475 Hz–32 kHz law), +2 dB peak @1 kHz (halved).
Drive 3.6× × 8:1 into the shoulder vs 1–2305× on hardware. No slew limit.

**Upgrade path (ranked).**
1. LM308 slew limiter before the diode clip: per-oversample-sample clamp
   `|Δy| ≤ SR·dt` with SR normalised (≈0.3 V/µs against a full-scale
   calibration constant); store as one state in `nimb_dirt_state_t`.
2. Two-pole in-loop HP (1539 Hz + 60 Hz) in the feedback-difference path
   (item §3.1 above); remove/retune the post-HP 500 accordingly.
3. Si diode-to-ground exponential clip (±0.6 V, series-R softening) instead
   of the symmetric tanh shoulder; widen gain law toward resistance-law
   1→≈500× (loop makeup will absorb the level; slew+HPs tame HF).

### 6. DS1 — Boss DS-1 (DS1-A)

**Original.** Emitter-follower input buffer (470 kΩ). **Transistor booster**
Q2 common-emitter with shunt feedback (470 k feedback, 22 Ω emitter):
≈56× (35 dB) fixed gain — a+bias such that 200 mVpp in ≈9 Vpp out, i.e. this
stage *already asymmetrically soft-clips* before the opamp; a diode at the
opamp input (D8) is protection only. Opamp stage (TA7136 → BA728N →
M5223AL → NJM2904L by era): non-inverting gain 1–22.3× (0–26.5 dB), 100 kΩ
DIST pot in feedback, ground-leg HP 72 Hz at max gain → 3 Hz at min
(0.47 µF × (4.7 k + pot)), 100 pF feedback HF cap. **Si diodes (1S1588/
1S2473 ≈1N4148) back-to-back to AC ground** via 2.2 kΩ with 0.01 µF across
the diodes (7.2 kHz LP when diodes off; conductance-dependent when on) —
hard clip ±0.7 V. Tone: passive Muff-style blend — LP 234 Hz and HP 1063 Hz
paths mixed by 100 kΩ TONE pot (−12 dB overall, ≈−20 dB notch @500 Hz at
noon); LEVEL 100 kΩ; emitter-follower output. JFET bypass keeps buffers live.
**Controls.** DIST / TONE / LEVEL, all 100 kΩ B (linear-ish).
**Quirks.** Always somewhat distorted (fixed 35 dB pre-gain); DIST knob's
useful range is compressed by the booster saturation; tone noon scoop is
never flat; later opamp lots are fizzier (slew/phase behaviour).
Sources: https://electrosmash.mas-effects.com/boss-ds1-analysis.html ·
https://bench.swellamps.com/distortion-boosted-1994

**Our DSP now.** `TOPO_HARD`, HP `72·exp2(−4.6·drive_u)` (direction matches:
72 Hz at max gain region end — verify orientation against §8 note),
LP 7200, `blend=1` two-path tone with LP 320 Hz / HP 500 Hz — **but `g->mix`
is never set for DS1**, so the blend is permanently 50/50; the TONE knob
instead moves a −12 dB notch biquad at ≈500 Hz. Corners (320/500) differ
from hardware (234/1063), the fixed transistor booster stage is absent
(single hard clip instead of asymmetric-soft → hard cascade), and drive is
3.2× × 8:1.

**Upgrade path (ranked).**
1. Add the fixed Q2 pre-stage: asymmetric soft saturator (bias-offset tanh,
   rail ≈9 V-normalised) at ≈35 dB before the opamp gain/clip. This is the
   single biggest DS1 fidelity item.
2. Tone law fix: `mix = tone_u` (log-pot law), corners 234/1063 Hz, delete
   the notch biquad for this ID (the blend creates the noon notch itself).
3. Diode-cap interaction: make the post-clip LP fc conductance-dependent
   (fc falls as |y| approaches clip) — cheap approximation of C10-behaviour.
4. HP-in-ground-leg law tied to gain resistance (72 Hz ↔ 3 Hz).

### 7. DISTP — MXR M104 Distortion+

**Original.** LM741 non-inverting amp, gain `1+1M/(4.7k+1M pot)` =
1.5–213× (3.5–46.5 dB), DISTORTION pot in the ground leg: HP fc =
3 Hz (min gain) → **720 Hz (max gain)** via 47 nF × (4.7 k + pot). Input
10 nF (≈23 Hz), 1 nF RF shunt. **Ge 1N270 diodes to ground** (Vf 0.3–0.45 V)
via 10 kΩ series R with 1 nF across the diodes (LP 15.9 kHz). OUTPUT 10 kΩ
shunt. 741 slew 0.5 V/µs. No tone control. (Distortion+'s clipping starts
within the first few percent of pot travel for a humbucker.)
**Controls.** OUTPUT (panel first), DISTORTION — our FXPN order is correct.
**Quirks.** Low Ge threshold = early, soft compression; bass rolloff *grows*
with gain; 741 slew HF loss grows with gain.
Sources: https://electrosmash.mas-effects.com/mxr-distortion-plus-analysis.html ·
https://guitarpcb.com/mxr-distortion-analysis/

**Our DSP now.** Shares the OD250 case: `TOPO_SOFT` biased tanh (bias 0.08),
`hp = 720·exp2(−5.6·drive_u)`, LP 15900 (correct for the 1 nF/10 k), +4 dB
peak @1500 Hz. **The HP law is inverted vs hardware**: at max `drive_u` ours
gives ≈15 Hz, hardware gives 720 Hz (ours: 720 Hz at *min* drive). Soft tanh
instead of Ge-to-ground hard clip.

**Upgrade path (ranked).**
1. Fix HP law: fc rises with gain (3 Hz → 720 Hz) — one-line change,
   high impact on stack behaviour.
2. Ge diode-to-ground exponential (Vf≈0.35, strong series-R softening).
3. 741 slew limiter (shared with OD250/RAT infrastructure).
4. Widen gain toward 213× resistance law.

### 8. OD250 — DOD Overdrive Preamp 250

**Original.** Same one-opamp family as Distortion+ (741), gain pot 1 MΩ in
the ground leg with 47 nF (HP 3 Hz min-gain → 720 Hz max-gain), output
LEVEL pot. Clipping pair to ground: most units Si 1N4001/1N4003 (Vf≈0.7 V,
symmetric); some traced units are **asymmetric** (two diodes in series on
one side, one on the other — clear LTspice asymmetry in the Gaussmarkov
analysis); interim '78 grey variant differs again. Version variance is real
and documented — a faithful model should pick the common Si-symmetric
voicing and optionally expose asymmetry.
**Controls.** GAIN (1 MΩ, panel first), LEVEL.
**Quirks.** Si threshold = more clean headroom than Dist+ for the same
topology; bass rolloff grows with gain; asymmetric units add even harmonics.
Sources: https://generalguitargadgets.com/effects-projects/distortion/dod-overdrive-250/ ·
https://freestompboxes.org/museum/gaussmarkov.net/tools/software/ltspice/ltspice-analysis-and-the-dod-overdrive-250/ ·
https://diystompboxes.com/smfforum?topic=81462.0 (grey-250 teardown thread)

**Our DSP now.** Same `TOPO_SOFT` path as DISTP: HP 720·exp2(−5.6·u) (same
inverted law), LP 8200, +1 dB peak @1500 Hz, bias 0.04, drive 2.8×.

**Upgrade path (ranked).**
1. Same HP-law fix as DISTP (§7.1).
2. Si diode-to-ground exponential (Vf≈0.65); add a *fixed* mild asymmetry
   (threshold ratio ≈1.3:1 negative:positive) to represent the common
   traced-unit behaviour — parameter, not a knob.
3. 741 slew limiter (shared).

### 9. OCD — Fulltone OCD v2

**Original (v2, 2017).** Discrete JFET input stage (2N5457, class-A flavour,
≈1 MΩ in) replacing the v1 opamp buffer. Opamp gain stage with DRIVE pot;
**HP/LP toggle** switches the gain-stage ground-leg network — HP = tighter
bottom/more mid-peak, LP = fuller bottom (the toggle also shifts where
clipping onset interacts with bass). Clipping: **pair of 2N7000 MOSFETs used
as diodes to a floating Vref** (not to ground) — a slow, threshold-based knee
determined by Vth, with the MOSFET body diode in parallel; in v1.4+ (and the
separate GE version) a **1N34A germanium diode in series with one MOSFET leg**
widens/asymmetrises the clip on that side. Then a fixed-gain stage, a simple
passive/active tone LP, VOLUME, and (new in v2) an output buffer with
selectable true/enhanced bypass.
**Controls.** DRIVE / TONE / VOLUME + HP/LP mini-toggle (our p3 ≤0 = HP).
**Quirks.** MOSFET knee is slower than a diode's — compression builds
gradually, pick attack survives; floating Vref means clip is referenced to
the signal's own bias point (excellent cleanup/low-end behaviour); Vth
mismatch + optional Ge leg = mild even-order asymmetry.
Sources: https://www.zikinf.com/manuels/fulltone-ocd-manuel-utilisateur-de-la-ocd-v2-en-64441.pdf ·
https://musicradar.com/how-to/the-fx-files-fulltone-ocd ·
https://analogisnotdead.com/article34/circuit-analysis-fulltone-s-ocd

**Our DSP now.** The best-special-cased single-stage in the catalogue:
TOPO_HARD with an OCD branch — `softclip(s·1.8 + bias·16000) − soft_bias`,
hard-limited at lim=1.0. HP/LP: HP mode 300 Hz/6000 Hz, LP mode 120 Hz/
4000 Hz. Tone shelf 2800 Hz, −12…0 dB (never boosts); +2 dB peak @1 kHz
(eq2, halved). Drive 2.6×. Missing: separate JFET/opamp pre-saturation stage
(our softclip merges pre-gain saturation and MOSFET clip into one curve),
asymmetric thresholds (both sides use the same softclip + offset), and the
fixed second gain stage after the clipper.

**Upgrade path (ranked).**
1. Split into two stages: (a) opamp/JFET soft saturation (tanh, moderate),
   (b) MOSFET clipper: piecewise-exponential with Vth-like knee, **different
   +/− thresholds** (encode the Ge-leg asymmetry as exponent/threshold
   difference, not just DC offset).
2. HP/LP into the gain-leg RC (fc and gain law move together), keep current
   corners as starting values.
3. Tone: passive LP law (fc sweep) instead of a shelf capped at 0 dB.

### 10. HM1 — Boss HM-2W (Standard mode)

**Original (HM-2, 1983; HM-2W Standard = same circuit, lower noise, more
level).** FET input buffer; two transistor gain stages; opamp stage with
**lopsided Si diodes in its feedback** (soft clip); a **series-diode "coring"
pair** that blocks signals below ≈300 mV (primitive noise gate — below
threshold the distortion collapses, which is why low-level passages clean
up abruptly); Si diodes to ground (hard clip). Active resonant EQ ("COLOR
MIX"): **L ≈87 Hz** resonant branch (gyrator, ≈2.2 H simulated), **H drives
two resonant branches ≈958 Hz and ≈1278 Hz simultaneously** — hence the
"chainsaw" mid peak when H is dimed; LEVEL after. All-controls-maxed is the
signature sound. HM-2W **Custom mode**: more drive-stage gain, more
fundamental, tweaked EQ, louder.
**Controls.** DIST / COLOR MIX H / LEVEL / COLOR MIX L (+ S/C mode switch on
the HM-2W — **our panel has no mode control for HM1**).
**Quirks.** Coring deadzone; resonant (not shelving) EQ — peaks persist at
any knob setting, they just change polarity/depth; noon is *not* flat.
Sources: https://www.boss.info/global/products/hm-2w/ ·
https://bench.swellamps.com/distortion-eq-1983 ·
https://davidrossmusicalinstruments.com/boss-hm-2-circuit-analysis ·
https://manuals.plus/asin/B098DLPFSF.pdf

**Our DSP now.** `TOPO_HARD` lim 0.85, HP 180 Hz (config overrides FX_INFO
200), LP 4200, post-HP 700±200 Hz swept by COLOR MIX H, **low shelf 100 Hz
+5…+15 dB** (L knob, u3) and **high shelf 3500 Hz +5…+18 dB** (H knob, u1):
both knobs only ever boost, noon = +10/+11.5 dB. No resonant peaks, no
coring, no S/C mode, no transistor pre-stages. Drive 4.2×.

**Upgrade path (ranked).**
1. Resonant EQ: L = peaking 87 Hz (Q≈1.5–2, ±15 dB centred at noon),
   H = two simultaneous peaks ≈950 Hz + ≈1280 Hz under one knob.
   (Use `dirt_eq` + `dirt_tone2` — hardware needs exactly two biquads here.)
2. Soft coring deadzone after the hard clip: `y *= smoothstep(|y|/thr)`
   with thr small (≈0.05 FS) and a soft knee — in a feedback loop keep it
   gentle so the seed tone cannot die entirely.
3. Pre-stages: transistor soft asymmetry → lopsided FB-diode soft clip →
   hard-to-ground clip (three-stage cascade, cf. DS1 fix).
4. Add S/C as stored switch p[4] (Custom: +drive, fundamental EQ tilt);
   default Standard to match the HM1 name.

### 11. METAL — Boss MT-2 Metal Zone

**Original (Electric Druid teardown).** FET buffer (1 MΩ). **Pre-distortion
gyrator bandpass ≈1 kHz** (transistor gyrator in opamp 3b feedback; up to
≈+36 dB at peak in theory, transistor-limited in practice) + divider LP
≈340 Hz. Gain opamp 3a: **×2–×252**, 47 pF feedback cap; opamp rails clip
first (≈8 Vpp), then **Si diodes to ground ±0.6 V via 2.2 kΩ** — a genuine
two-stage clip. Post LP (max −10 dB). **Post-distortion double gyrator**:
peaks ≈4898 Hz (Q2.2) and ≈105 Hz (Q14.6 nominal, transistor-limited) —
fixed mid scoop. High/Low differential cut/boost stage: ±20 dB (High =
shelf; Low = opamp gyrator 105 Hz Q3.1). **Sweepable mid: Wien bridge**,
±15 dB, constant-Q, MID FREQ dual-gang reverse-log 240 Hz–4.7 kHz (boost) /
6.3 kHz (cut). Unity inverting stage, emitter-follower output.
**Controls.** DIST / LEVEL / HIGH / MIDDLE / BASS / MID FREQ (stacked dual pot).
**Quirks.** The fixed pre/post gyrators *are* the sound — "all about frequency
response" (Druid); EQ knobs at noon are not flat (fixed scoop remains);
two-stage clipping; mid-freq law is strongly non-linear (reverse log).
Sources: https://electricdruid.net/boss-mt-2-metal-zone-pedal-analysis ·
https://www.boss.info/us/support/by_product/mt-2/owners_manuals/26593012-c730-4211-aa3a-acab249527c2/

**Our DSP now.** `TOPO_HARD` lim 0.85, HP 300 pre, LP 5000, post-HP 900,
parallel 180 Hz 1-pole bass shelf (`tone_a` + `mix=(u4−0.5)·1.7`), mid peak
200 Hz·exp2(u5·4.64) = 200–5000 Hz ±15 dB with biquad Q=0.8, high shelf
4500 Hz ±15 dB. Ranges for MID/HIGH are right; Q is too broad (hardware
Wien Q is higher and constant), BASS is a shelf where hardware is a 105 Hz
gyrator peak, and both fixed gyrator stages (pre ≈1 kHz boost, post
105 Hz/4.9 kHz scoop) are missing — HP 300 pre is a crude stand-in for the
pre-peak.

**Upgrade path (ranked).**
1. Fixed pre-distortion peak ≈1 kHz, Q≈1–1.5, ≈+8…+12 dB (loop-safe version
   of the +36 dB theoretical peak) before the clipper.
2. Fixed post-distortion scoop: peaking/notch pair ≈105 Hz (high-Q-ish,
   depth-limited) + ≈4.9 kHz peak, applied before the user EQ.
3. BASS → peaking 105 Hz Q≈2–3, ±15…20 dB (replace 1-pole shelf trick).
4. MID: raise Q to ≈1.4 constant, keep 240 Hz–5 kHz law, reverse-log taper.
5. Double clip: opamp-rail soft clip then diode exponential (shared infra).

### 12. PUFF — Big Muff Pi Triangle / V1 (transistor)

**Original (V1 Triangle ≈ V3 analysis extrapolates).** Four Si NPN stages
(BC239/2N5088 family), all common-emitter with shunt (collector→base)
feedback resistors and Miller caps (470 pF → fc ≈1.2 kHz/stage). Input
booster ≈17–20 dB (Vc ≈7 V — slightly asymmetric), sets Zin (39 kΩ input R
dominates — low, loads pickups). **SUSTAIN (100 kΩ linear) is a divider
feeding the two clipping stages**, which have the same topology plus
**Si diode pairs (1N914) in collector-base feedback via 1 µF caps**: clip is
on the collector−base *difference* at ≈±0.6 V. Per clipping stage:
HP poles 55/94 Hz, LP poles 1.78/1.17 kHz — narrowband (60 dB/dec outside
the passband over the cascade) = the sustain/compression signature. Passive
tone: LP+HP blend, 100 kΩ linear TONE pot, notch ≈1 kHz (−6.5 dB at notch,
−7 dB overall at noon; never flat). Output CE stage +13 dB recovery,
VOLUME 100 kΩ. Triangle details: larger input/clip coupling caps and
12 kΩ clip input resistors in some runs = more bass/less crunch than V3.
**Controls.** SUSTAIN / TONE / VOLUME, all 100 kΩ linear.
**Quirks.** Sustain pot changes *clipping depth*, not gain (log-ish feel via
divider into fixed-gain stages); tone noon scoop; input booster distorts
loud signals even at min sustain; very low Zin tonesucks in front of long
cables (compensated by design brightness elsewhere).
Sources: https://electrosmash.mas-effects.com/big-muff-pi-analysis.html ·
https://www.bigmuffpage.com/Big_Muff_Pi_versions_schematics_part1.html ·
https://guitarscience.net/papers/bigmuff.pdf

**Our DSP now.** `TOPO_FUZZ` (biased softclip → softclip×2, bias 0.05),
LP 3000 post (1-pole), tone = blend of raw and LP(700 Hz·exp2(tone·2.2),
cap 3200) with `mix = 0.35+0.30·tone_u`, plus a −8…−14 dB notch biquad @1 kHz
at *all* settings. FX_INFO hp=60 is never applied in the FUZZ path. Missing:
input booster stage, per-stage narrowband poles (55 Hz/1.2 kHz ×3),
divider-law sustain, true LP/HP tone blend (ours: mix and fc both move with
the knob; hardware: mix only, corners fixed). Notch at extremes is wrong
(hardware extremes are pure LP or pure HP).

**Upgrade path (ranked).**
1. Per-stage bandpass structure in `clip_stage` FUZZ: booster soft stage →
   sustain divider (drive law) → clip stage 1 (FB-diode difference model,
   HP≈60 Hz/LP≈1.5 kHz inside) → clip stage 2 (same, HP≈90 Hz/LP≈1.2 kHz).
   Even a Wiener–Hammerstein version (filter→clip→filter→clip) is a large
   step over one tanh×2.
2. Tone: fixed-corner LP/HP blend, `mix = tone_u` (linear pot), remove the
   notch biquad for this ID.
3. Triangle voicing: widen stage-1 HP/caps slightly vs V3 (documented
   variant difference) — a config constant, not a new ID.

### 13. FF — Arbiter Fuzz Face (germanium)

**Original.** Two PNP germanium transistors (NKT275/OC71 Mullard; hFE
≈70–100, µA leakage) in positive-ground CE stages joined by a **100 kΩ
collector(Q2)→base(Q1) feedback resistor that sets bias, gain and Zin
simultaneously**. Q1 emitter degeneration is the **FUZZ pot (≈1 kΩ)**;
Q2 collector load is the **VOLUME pot (≈5 kΩ)** — so volume loading changes
gain/tone, not just level. Input cap ≈0.02–0.047 µF into a low, fuzz-dependent
Zin (a few kΩ–tens of kΩ). No clipping diodes: both transistors saturate/
cut off; Miller capacitance of slow Ge devices gives a soft HF rolloff
(others add 470 pF–1 nF explicitly). Silicon (BC108/BC183, post-'68) version:
brighter, stable, needs different resistor values for the same bias.
**Controls.** FUZZ / VOLUME only.
**Quirks.** Cleanup with guitar volume is legendary and *fast* (Q1 leaves
saturation); pickup loading interaction is strong (low Zin + volume pot on
guitar = tone control becomes fuzz control); Ge leakage doubles ≈every
8–10 °C — hot units go gated/oscillatory, cold units clean up; dying battery
(= lower rail) = splat/fart; RF oscillation with long cables.
Sources: https://fuzzcentral.ssguitar.com/fuzzface.php ·
https://guitarpcb.com/fuzz-face-analysis/ ·
https://bench.swellamps.com/fuzz-ge-2t-1966/

**Our DSP now.** Reuses `TOPO_FUZZ` wholesale (same double-tanh as PUFF!):
bias 0.15, LP 9000, post-HP 31 Hz, `tone_a=1` so the FUZZ-path tone blend is
neutral. hp=14 in FX_INFO is unused pre-clip. Distinguishing features vs
PUFF are only LP/bias numbers. No Miller LP, no feedback-loop
gain/bias/Zin coupling (FUZZ pot = generic drive law), volume = generic
level, no saturation-asymmetry beyond the tanh bias.

**Upgrade path (ranked).**
1. Dedicated 2-stage saturation model: stage saturators with bias points
   (asymmetric knees), interstage coupling HP, Miller LP *inside* the
   feedback gain law (fc falls as FUZZ rises), FUZZ pot controlling Q1
   degeneration = drive **and** pre-HP fc shift together.
2. Ge knee exponent (soft, low-Vt exponential saturator) vs Si variant —
   param, default Ge.
3. VOLUME as collector load: small LP (with output cap into next-stage Zin)
   shrinking as volume falls.
4. Optional slow bias wander (±few % over minutes, thermal) — keep depth
   tiny in a feedback loop; a fixed specimen bias offset is safer.

### 14. PERC — Interfax Harmonic Percolator HP-1

**Original.** Complementary pair sharing one current path: Q1 Ge PNP
(2N404A, hFE≈70) collector feeds 20 kΩ R2, which is also the *only* DC path
for Q2 Si NPN (2N3565/2N3904, hFE≈240–300) — joined, bypassed (47 µF)
emitters sit at the shared-current node. Collector-base bias resistors
220 kΩ (Q1), 750 kΩ (Q2). Input 47 nF + 100 pF RF trim; 1 nF treble trim at
Q1 collector (≈8 kHz with R2). **HARMONICS = 100 kΩ audio input volume**
(pre-fuzz, acts like guitar volume). Output coupling 100 nF into
**lopsided Ge diodes to ground: negative = bare 1N60/1N695 (≈0.3 V, hard),
positive = 1N60 via 4.7 kΩ (soft)**; BALANCE 50 kΩ audio output pot also
loads the diodes. Four documented variants (component spreads traced).
**Controls.** HARMONICS (pre-gain) / BALANCE (post level+load) only.
**Quirks.** Violent intermodulation/splat at high HARMONICS; strong even
harmonics from diode asymmetry; cleanup via HARMONICS-down = guitar-volume
behaviour; bass notes gate/choke at extremes; Q1 Ge temperature drift.
Sources: https://bench.swellamps.com/fuzz-ge-si-1975 ·
https://aionfx.com/app/files/docs/particle_documentation.pdf ·
https://reverb.com/news/the-curious-cult-of-the-harmonic-percolator

**Our DSP now.** Dedicated `TOPO_PERC`: biased softclip → `s·1.7 +
0.22·s²/32768` → softclip. The quadratic term is a thoughtful even-harmonic
generator, but clip *thresholds* remain near-symmetric (offset only), the
diode asymmetry (hard −0.3 V vs soft +0.3 V via series R) and the
shared-current gain compression are absent, pre-clip treble trims are
absent (post LP 9000 only), and the tone-blend code is inert (`tone_a=1`).
HARMONICS drives the generic drive law (≈correct role), BALANCE = level.

**Upgrade path (ranked).**
1. Replace/augment the quadratic with true asymmetric Ge diode-to-ground
   clipping after two soft transistor stages (shared diode infra §0.3):
   negative threshold hard/low, positive softened by series-R conductance.
   Keep a small quadratic term only if measurements need it.
2. Pre-clip treble pole ≈8 kHz before Q2 (1 nF×20 kΩ) + input 100 pF trim.
3. Shared-current compression: mild envelope-dependent gain reduction in
   stage 2 (constant-current node) — small, slow, optional.

### 15. OPUFF — Electro-Harmonix Op-Amp Big Muff Pi V5

**Original (V5, late-'70s; 2017/2021 reissue same panel).** Opamp analogue of
the transistor Muff: input opamp stage, **two opamp clipping stages with Si
diode pairs in feedback** (sustain divider between/beside them; feedback
caps ≈150 pF/470 kΩ → HF pole ≈2.25 kHz/stage — tighter/brighter than the
transistor version), passive Muff-style tone blend, output opamp stage.
Coupling caps smaller than transistor V3 → tighter bottom, mid-forward.
V5 sustain/tone pots are 10 kΩ linear (Kitrae) vs 100 kΩ on transistor units.
**TONE SW**: removes the tone network entirely; original units jump ≈+6–7 dB
in bypass mode; the reissue adds makeup so volume is preserved (EHX manual).
Reissue opamps (modern duals) vs original 741-family: slew/phase behaviour
differs audibly at HF extremes.
**Controls.** SUSTAIN / TONE / VOLUME / TONE SW (toggle). Our p[3]>0 = SW on
(tone removed) — matches EHX wording.
**Quirks.** Smoother, less splatty than PUFF; tone-bypass level jump
(original); mid-forward even at noon (no deep scoop like transistor Muff).
Sources: https://ehx.com/products/op-amp-big-muff-pi ·
https://ehx.com/wp-content/uploads/2021/01/op-amp-big-muff-pi-manual.pdf ·
http://www.kitrae.net/music/big_muff_op_amp_history.html

**Our DSP now.** `TOPO_FUZZOP`: three cascaded biased softclips
(×1, ×1.65, ×1.45), LP 1200 post, tone-active path = LP(500·exp2(tone·2.4))
blended with HP-55-derived "hi" by `0.35·mix` — i.e. a sub-bass tilt, not a
Muff LP/HP blend; tone-bypass correctly passes through (`tone_a=1, mix=0`)
which naturally reproduces the original's bypass level jump. Plus a fixed
−0.85 allpass. No per-stage FB-diode structure, no sustain-divider law
(merged into generic drive), tone corners don't match the blend model.

**Upgrade path (ranked).**
1. Two FB-diode opamp clip stages with per-stage LP ≈2–2.5 kHz inside the
   clip (shared infra), sustain as divider law.
2. Proper tone blend (fixed LP/HP corners, mix=tone_u) for SW-off; keep
   SW-on = true bypass of the network (current behaviour) — optionally add
   the reissue makeup as a config constant if the catalogue wants the
   reissue voicing.
3. 741-style slew limit on the clip stages (shared infra) for the original
   voicing; skip for reissue voicing.

### 16. OCTFUZZ — fOXX Tone Machine

**Original.** Q1 boost → Q2 phase splitter (collector and base outputs in
opposite phase) → **pair of Ge diodes passing each side's negative half to
one summing node** (full-wave rectification = octave-up), summed through a
100 kΩ-ish node; with OCTAVE switch off, signal is Q2-collector only through
one Ge diode (half-wave, inverted). Q3 gain stage clipped by two more Ge
diodes; Muff-like passive tone (labelled TONE; some builds/our panel call it
MELLOW-BRITE); Q4 output boost. All 2N5088/2N3565-class Si NPN in most
units; rectifier/clip diodes are Ge (temperature-sensitive Vf).
**Controls.** VOLUME 50 kB / SUSTAIN 50 kB / TONE 50 kB / OCTAVE SPST
switch (our FXPN spells it "OCTIVE" — panel-name bug worth fixing).
**Quirks.** Octave is a *rectified fuzz*, not clean pitch: strongest on
neck pickup/lower strings, amplitude-dependent (quiet = octave vanishes),
chords intermodulate into mush; diode Vf temperature drift shifts tracking;
switch-off still half-wave-clips one side (asymmetric fuzz character).
Sources: https://bench.swellamps.com/fuzz-octave-diode-1971 ·
https://generalguitargadgets.com/effects-projects/octave/foxx-tone-machine/

**Our DSP now.** `TOPO_OCTFUZZ` = FUZZ double-softclip, *then* ideal
full-wave `|y|` minus a slow DC tracker (0.001), HP 60 Hz, LP swept by
MELLOW-BRITE (600·exp2(t·3.4) ≤6.5 kHz), blend `y·(1−0.8·mix) +
oct·1.28·mix`, mix=0.8 when switch on. Rectification happens **after** the
final fuzz+LP, whereas hardware rectifies *before* the final gain/clip
stages — so our octave stays clean-ish and uncompressed while the real one
is fuzzed by Q3/diodes/tone. Ideal `abs()` has no Ge deadzone; switch-off
loses the half-wave asymmetry entirely.

**Upgrade path (ranked).**
1. Restructure: splitter (±x) → soft Ge rectifiers with deadzone
   (≈0.25 normalised, one-sided conduction) → sum → final clip stage(s) →
   tone LP. Switch-off: single rectifier path (half-wave).
2. Balance trim between the two rectifier legs (splitter imbalance = the
   real unit's octave purity knob-that-isn't).
3. Keep MELLOW-BRITE as post-clip LP law (current fc law is plausible).

### 17. GOLD — EarthQuaker Acapulco Gold

**Original.** Two **LM386 power-amp ICs cascaded**, each wired for maximum
gain (×200 class; gain pins strapped with cap), input coupling network,
second LM386 output AC-coupled to the VOLUME pot. No clipping diodes, no
tone controls — distortion is LM386 output saturation + supply/current
compression at 9 V (the chip is a 700 mW-class audio power amp idling as a
pedal; draw ≈18 mA). EQD specs: Zin 50 kΩ (low!), Zout <10 kΩ, true bypass
(relay, V2). Modelled on a cranked Sunn Model T power section.
**Controls.** VOLUME only — *"Want less gain? Turn down your guitar's
volume knob"* (EQD). Our single-knob panel is correct; drive is fixed.
**Quirks.** Extremely loud (fixed ≈×200·×200 potential gain until rails);
cleanup is purely input-level-driven (in our loop: upstream insert/level
state); bass-heavy, spank at low input; virtual-rail sag under sustained
low notes (supply node droops → clip threshold falls → compression).
Sources: https://www.earthquakerdevices.com/acapulco-gold ·
https://www.ti.com/lit/ds/symlink/lm386.pdf ·
https://www.diystompboxes.com/smfforum/index.php?topic=120842.0

**Our DSP now.** Dedicated `TOPO_GOLD`: softclip×2.2 → softclip×1.7+bias,
×0.90; LP 500 Hz post; then a sag envelope (attack 0.0101, release 0.00025
@32 kHz ≈3 ms/125 ms) reducing gain by up to `0.35·mix·env/(6400+env)` with
mix=0.5 default ⇒ max ≈17% (≈1.6 dB); final LP 1800 Hz. Fixed drive 5.5× is
correct in spirit; VOLUME = level ±12.7 dB. FX_INFO hp=90 is **not applied**
in the GOLD path (clip runs on raw input). Sag depth is timid vs a real
starving LM386 rail.

**Upgrade path (ranked).**
1. Rail-sag model proper: virtual rail `Vrail = V0 − k·env`; clip threshold
   of both LM386 stages follows Vrail (compression + threshold fall), gain
   reduction up to ≈6 dB. Reuse the existing env state.
2. Apply the intended pre-HP ≈90 Hz (first-order) before stage 1.
3. Stage saturation: LM386-style output clip (hard-ish knee at rail,
   current-limit softness below it) instead of two generic tanh stages;
   keep interstage bass pole.
4. Re-examine LP 500 Hz: hardware darkness is mostly interstage coupling +
   LM386 bandwidth; 500 Hz 1-pole post may double-darken — A/B against
   recordings if a reference clip is available.

### 18. BLUEBOX — MXR M103 Blue Box

**Original (1979; Dunlop reissue).** Fixed-gain opamp fuzz core (no gain
knob — drive is fixed in the circuit) hard-clips the signal; a CMOS
inverter/Schmitt section (4049-family) squares it; **CD4013 dual D
flip-flop wired as two cascaded toggles: stage 1 ÷2, stage 2 ÷4 — the stock
output taps stage 2 (two octaves down)**; the famous mod taps stage 1 (÷2).
Sub-square amplitude is envelope-gated by a transistor network from the
fuzz level; output treble cap (reissue C11 10 nF ≈3.2 kHz with blend load).
BLEND 50 kΩ log pot mixes fuzz vs sub; VOLUME afterwards.
**Controls.** BLEND / VOLUME only. (Manual/reviews: clockwise BLEND =
*more fuzz* — our `mix = 1−sqrt(u0)` sub-share inversion with log law is
correct and documented in-code.)
**Quirks.** Tracking is amplitude- and waveform-dependent: needs a loud,
square-ish input; fails/jumps on chords, high notes, soft playing; sub
level follows envelope (quiet passages lose the octave); fuzz harmonics can
double-trigger without sufficient hysteresis; stacked units divide per pass.
Sources: https://www.jimdunlop.com/content/manuals/M103.pdf ·
https://www.freestompboxes.org/viewtopic.php?t=2538 ·
https://parasitstudio.com/resources/cmosworkshop/

**Our DSP now.** `TOPO_BLUEBOX` with a genuinely modelled divider
(engine.c:3234–3273): envelope follower, Schmitt with hysteresis
`h = 0.25·env`, arm on `y<−h`, fire on `y>+h`; stage-1 bit in `tone_hp`,
stage-2 flips `oct_bp` on alternate clocks ⇒ ÷4; square = `oct_bp·env`,
LP 6500, blend `y·(1−mix)+sq·1.25·mix`, output LP 3200. Fixed drive_u=0.62
(≈3.35× into softclip×1.7). Weaknesses: hysteresis *scales with env*, so the
divider triggers at any level (hardware thresholds are absolute — quiet
input loses tracking; ours never does); env-gating is instantaneous
multiply; comparator watches the fuzz after LP 7200; square edges are
generated at strip rate with only 2× clipper oversampling (the LP helps);
FX_INFO hp=55 unused pre-clip.

**Upgrade path (ranked).**
1. Absolute Schmitt thresholds (normalised FS constants, e.g. arm −0.10 /
   fire +0.10 with hysteresis band) instead of env-relative — restores
   level-dependent tracking failure, the pedal's defining flaw.
2. Generate/evaluate the divider at the clipper oversample rate (interpolate
   fuzz input 2–4× for edge timing), keep ÷4 logic identical.
3. Harder fuzz core (fixed drive, stronger clip exponent) + apply pre-HP;
   soften sub with the existing 6.5 kHz LP (keep).
4. Envelope gating: separate attack/release on the sub amplitude (existing
   env follower rates are a good start; add a release pole on sq amplitude).

---

---

## 4. Reverb

Boss RV-6, Hall of Fame 2, Context, Verbzilla, spring hardware and the native granular slot (IDs 26–57, 87, 95–96, 108, 110).
### 1. Boss RV-6 — HALL / PLATE / ROOM / SPRING / MOD / DELAY / SHIMMER / DYN

Sources: Boss product page <https://www.boss.info/us/products/rv-6/>;
owner's manual PDF <https://static.roland.com/assets/media/pdf/RV-6_eng01_W.pdf>;
Guitar.com review (mode behaviour) <https://guitar.com/reviews/boss-rv-6-reverb-review>.

#### Original

- **Topology**: proprietary Boss digital algorithmic reverb (no published
  internal topology; modelled behaviour is a dense Schroeder/FDN-class engine
  with per-mode early-reflection patterns, diffusion and damping). Stereo in/
  stereo out (or mono in → stereo out); dry path from INPUT-A is analogue and
  unmolested; INPUT-B gives wet-only out (manual). Effect tail continues after
  bypass ("The reverb sound remains even when you turn off the effect").
- **Modes** (manual verbatim): HALL "clear and spacious"; PLATE "metallic…
  extended high-frequency range"; ROOM "warm"; SPRING "spring reverb built into
  a guitar amp"; MODULATE = modulated hall; +DELAY = reverb + delay;
  SHIMMER = "sparkling high-frequency… spacious overtones"; DYNAMIC =
  "automatically sets the depth of the effect according to your performance".
  Review detail: MOD is chorus-on-hall, subtle, fixed amount; DYN also has
  *slightly more modulation than MOD* plus the dynamics behaviour; +DELAY
  **re-purposes the TONE knob as delay feedback** ("minimal treble filtering
  on the repeats"); SHIMMER is "reverb with an added octave effect", tamed by
  pulling TONE back.
- **Shimmer method** (class-standard, and consistent with TC's documented
  version): octave pitch-shift *inside the feedback loop* — each recirculation
  returns +12 semitones, so energy cascades f → 2f → 4f… and dies into dense
  diffusion. Not a parallel octave-up copy.

#### Controls / laws

- **TIME**: decay length, clockwise longer. Boss publishes no seconds range;
  the knob is the only decay law (no separate size control — room size and
  decay are fused per mode, as on most Boss verbs).
- **TONE**: tail brightness — clockwise brighter. Functionally a damping/
  HF-loss control in the feedback path (darkens progressively over the tail),
  **except in +DELAY mode where it is delay feedback** (review evidence above).
- **E.LEVEL**: wet level only; dry stays unity (send law). Expression pedal
  (EV-30 etc.) controls effect depth — not modelled anywhere in our engine;
  acceptable omission, note only.
- No pre-delay knob (fixed per-mode internal pre-delay/ER pattern).

#### Quirks

- DYN: wet depth retreats when playing hard/loud, swells back in gaps —
  sidechain gain on the wet path with phrase-rate envelope (attack in the
  tens-of-ms class, release a few hundred ms), *plus* a little tail modulation.
  It is a dynamics processor on the send, not an expander on dry.
- SHIMMER: octave cascade needs HF headroom; TONE-down is the documented way
  to make it textural rather than piercing.
- +DELAY: discrete repeats mixed under the hall tail; TONE=feedback means
  "darkening the tail" intuition fails in this mode.

#### Our DSP now

`engine.c:979-986` (names/params correct: TIME/TONE/E.LEVEL), combs
`:1445-1460`, config `:1715-1718` (`extra=0.94+0.055·u0`, `mix=u2`).
- HALL/PLATE/ROOM/SPRING differ only in comb census + input-diffusion blend
  (`d1`: springs 0.85, plate 0.55, room 0.20 — `:1768-1784`). Sensible
  ordering, but with no ER stage and only 2+2 allpasses the four modes are
  closer than the real ones; PLATE in particular should be *brighter and more
  metallic with faster HF decay* (real plate: HF RT <1 s at 10 kHz regardless
  of damper — see §9), ours is just shorter combs.
- SPRING: comb lengths 281/307/337/367 (@44.1k → 6.4–8.4 ms one-way). Real amp
  tanks are **33–41 ms one-way per spring** with dispersive chirp (see §5).
  Ours is a bright short comb bank with heavy input smear — reads as
  "splashy" but has no drip, no chirp, no dwell nonlinearity.
- MOD: `d[2]=6` samples integer-stepped read at fixed 0.5 Hz triangle. Real
  MOD is a smooth, subtle chorus on the tail. Ours will step-audible.
- DELAY: staircase feedback combs (`fb` 0.976/0.962/0.940/0.920, `:1456`).
  No discrete tap, no tempo relationship, and TONE still (weakly) means
  damping — the real mode's TONE=feedback law is inverted vs. ours.
- SHIMMER: `y += 0.32·(|y|−DC)` rectifier fold (`:2410-2416`). This adds
  even-harmonic distortion that *tracks* the tail waveform; it cannot create
  the +12/+24 cascade, has no pitch memory, and at high TIME it just gets
  gritty. Largest single-mode fidelity gap in the RV-6 set.
- DYN: wet gain `1 − 0.70·env/(0.02+env)`, env attack τ≈0.26 ms / release
  τ≈7.8 ms (`:2420-2423`). Real DYN ducks over phrases; ours pumps per
  transient (release two orders too fast). Also DYN has **no tail modulation**
  in ours (`d[2]=0`), where the real mode is modulated.
- Mix law: E.LEVEL crossfades dry down (`:2438`) — wrong for Boss (send law).

#### Upgrade path (ranked)

1. SHIMMER: replace rectifier fold with a feedback pitch-shift: one modulated
   read of the summed tail (or of comb feedback) at 2× playback with
   crossfaded windowed reads (standard granular pitch shift, ~2048-sample
   window @32k needs bank — reuse predelay region), fed back into comb inputs
   at a mode-fixed gain, low-cut at ~200 Hz in the pitch path. Even a
   1-voice version will read unmistakably as shimmer cascade.
2. DYN: slow the envelope (attack coeff for τ≈30–80 ms, release τ≈200–400 ms),
   drive it from a smoothed |x| (already), scale by TONE-independent fixed
   depth, and add `d[2]≈3` tail modulation.
3. DELAY: implement one discrete feedback tap (e.g. ~3× comb-0 length, or a
   fixed musical subdivision) ahead of the hall combs; wire TONE→tap feedback
   in this mode only (keep TONE=damping elsewhere). Document the exception in
   the param name? No — keep panel name TONE, change law internally.
4. MOD: interpolated reads + sine-ish LFO at ~0.3–0.6 Hz, L/R phase offset.
5. SPRING: see §5 spring upgrade (dispersive lines) — applies to all spring
   modes catalogue-wide; RV6SPRING is the amp-tank (short) flavour.
6. Send-law mix for RV-6 family (see global #2).

---

### 2. TC Electronic Hall of Fame 2 — ROOM / HALL / SPRING / PLATE / CHURCH / MOD / LOFI

Sources: product page <https://tcelectronic.com/en/products/0709-AFS>;
manual PDF
<https://cdn-media.empowertribe.com/b19fd7e4e74e4e829dad9b0d93686943/hall-of-fame-2-reverb-manual-rev-4.pdf>;
TonePrint pages (Dark Hall: max reverb 12 s, pre-delay 27 ms short / 78 ms long)
<https://tcelectronic.com/toneprints/toneprint-specific-artist/hall-of-fame-reverb-tc-electronic-dark-hall>;
retailer copy (Church MASH → max 20 s decay; max pre-delay raised to 300 ms)
<http://melodiamusik.com/product/tc-electronic-hall-of-fame-2-reverb>.

#### Original

- **Topology**: TC's algorithmic engine (TonePrint-editable). Documented
  behaviours that constrain the topology: SHIM (not in our catalogue set as a
  slot — HOF2's selector includes SHIM alongside our seven) "pitch shifts the
  reverb up an octave **through each feedback loop**" (manual) — i.e. in-loop
  pitch feedback, exactly the class method in §1. MOD = hall + selectable
  modulation on the tail ("different modulation effects", noticeable/live).
  CHURCH = "highly diffuse, large" with hard-surface character. LOFI =
  deliberately degraded ("down and dirty", opposite of discrete studio types).
- **Controls (manual §4.4)**: DECAY (max length depends on type; TonePrint
  evidence: 12 s max class, Church MASH to 20 s), TONE dark↔crisp, LEVEL =
  wet level with **dry always unity** (explicit in manual), PRE-DELAY =
  **mini-toggle switch** Short/Long (not a knob; TonePrint editor can set
  actual ms values, doc'd examples 27/78 ms, product copy claims up to
  300 ms), type selector, MASH pressure footswitch (continuous expression,
  10 kg to full; default assignments per type, editor-reassignable).
- Our catalogue maps PRE-DELAY switch → 4th knob (continuous). That is a
  defensible UI adaptation for a knob-driven engine, but the *law* should be
  switch-like (two dwells) or at least reach real ms values.

#### Quirks

- LOFI: the degradation is in the algorithm (bandwidth reduction, coarse
  diffusion, pitch instability) — not merely a dark EQ. TC's own TonePrint
  ecosystem treats LoFi as a "sloppy/warbling" space.
- CHURCH: maximal diffusion + long decay; Hall is "clean/subtle" by contrast.
- MASH on Church defaults to decay (to 20 s) — expressive RT beyond knob max.

#### Our DSP now

Params `DECAY/TONE/LEVEL/PRE-DELAY` (`:988-994`), combs `:1461-1473`,
config `:1719-1722` (`extra=0.93+0.067·u0`; predelay `16+96·u3` → 0.36–2.54 ms).
- ROOM/HALL/SPRING/PLATE/MOD: comb-census differences only (+ diffusion
  voicing). CHURCH shares HALL's exact comb case (`:1463-1465`) with only
  output-AP coeff −0.74 vs −0.68 — Church≈Hall in ours, the real pair differ
  strongly in diffusion/ER character.
- MOD: same stepped ±6-sample read issue as RV6MOD.
- LOFI: heavy loop damping (`damp=0.82` ×4) **plus** a fixed output one-pole
  at coeff 0.08 ≈ **407 Hz** (`:2406-2409`, `:1472-1473`). Result is a very
  dark, muffled tail — directionally right, but it's a static lowpass, not
  lo-fi degradation: no bandwidth-dependent aliasing, no sample-rate
  reduction, no pitch wobble beyond the ±4-sample stepped read. At TONE=max
  ours stays ~400 Hz-capped on output while the real pedal brightens.
- PRE-DELAY: works (injected `:2359-2371`) but 0.36–2.54 ms vs. real
  switch values in the tens of ms (27/78 ms doc'd). The knob is effectively
  a subtle early-tap control.
- LEVEL law: crossfade (`:2438`) vs. real send law (dry unity always).
- RT ceiling: even at max DECAY+CHURCH/CATH-class combs, theoretical RT
  ≈5–8 s before HF loss; real Church reaches 20 s under MASH (knob max lower,
  type-dependent). Ours cannot approach either.

#### Upgrade path (ranked)

1. PRE-DELAY: extend bank (global #3) and use a **log law 0–150 ms** (or
   0/27/78 ms detents to honour the switch; continuous is friendlier and
   TonePrint already allows arbitrary ms). This single change makes HOF2
   modes feel like the real pedal in a mix.
2. LOFI: replace fixed 407 Hz output LP with (a) loop damping tied to
   (1−TONE) with a bandwidth floor ~1.2 kHz at centre, (b) mild decimation of
   the wet path (hold-and-repeat at ~8–11 kHz effective, only on wet output,
   not in-loop, to avoid comb retuning), (c) slow random pitch wobble on
   reads (±0.5 %, smooth). Keep it *in the tail*, dry untouched.
3. CHURCH vs HALL: give Church longer combs + stronger/more output diffusion
   (extra AP stages are free) + denser ER pattern; keep Hall cleaner/shorter.
4. Send-law LEVEL.
5. MOD interpolated reads (global #6).

---

### 3. Red Panda Context (V1) — ROOM / HALL / CATHEDRAL / GATED / PLATE / DELAY

Sources: product page <https://redpandalab.com/products/context>;
Context 2 manual (predelay 0–150 ms etc.; V2 predates our V1 pin — see note)
<https://redpandalab.com/content/docs/Context%202%20Owners%20Manual.pdf>
(mirror: <https://manuals.plus/m/eb0a928b0a5f806da6618781866ad863f19b0b78ce1db81b3ac62a0d05333e37.pdf>);
Tonebox Context (V1) page <https://tonebox.com/pedal/red-panda-context>;
V1 instructions via search extract
<https://redpandalab.com/content/context_instructions.pdf>.

Note on evidence: our catalogue pins **Context V1** panel
(BLEND/DELAY/DECAY/DAMPING, `:996-1003`). V1's DELAY knob is pre-delay; the
0–150 ms figure is documented for V2 (with a V2 changelog note that maximum
predelay was *increased to* 150 ms, so V1's ceiling was lower — unpublished in
fetched sources). Either way it is tens-of-ms class, vs. our 0.18–6.17 ms.

#### Original

- **Topology**: Red Panda's own algorithmic engine "inspired by 1980s rack
  mount reverbs" (Midiverb/Quadraverb/PCM70 class per Tonebox/GuitarPlayer).
  V1 is mono-in/TRS-"stereo"-out era hardware; the engine character is dense
  rack-style diffusion with strong damping control. (V2 adds: separate
  delay section in every mode, HI/LO damping, MOD, dynamics duck/expand —
  **deliberately not in our pin**, correctly noted at `:996-997`.)
- **Modes** (V1 manual extracts): ROOM immediate/in-your-face; HALL open,
  slower response than Room; CATHEDRAL "extremely live and bright"; GATED
  "gated reverb with nonlinear decay… add more reverb while keeping
  transparency and space between notes"; PLATE metal plate; DELAY reverb
  mixed into "a beautiful set of repeats" (in V1, DELAY is a mode, not the
  V2 always-on delay section).

#### Controls / laws (V1)

- **BLEND**: wet/dry mix, to 100 % wet (crossfade law — ours matches).
- **DELAY**: pre-delay (see note above; V2: 0–150 ms).
- **DECAY**: reverb time, "very tight to massive" (review phrasing).
- **DAMPING**: high-frequency damping of the tail (single knob in V1;
  V2 splits HI/LO). Progressive darkening law, like other pedals' Tone but
  stronger/more musical range.
- In GATED mode the decay is **nonlinear**: the tail sustains then cuts —
  DECAY sets the gate length/shape, not just loop gain. This is the AMS
  NonLin2 class behaviour (see §9).

#### Quirks

- Gated: tail persists a set time *after* the input stops, then ends abruptly
  (shaped cutoff), independent of how long you played. Drum-room character.
- Cathedral: bright + long with slow build — high HF retention at long RT,
  the opposite trade-off to most halls.

#### Our DSP now

Params, config `mix=u0`, predelay `8+264·u1`, `extra=0.90+0.098·u2`,
`tone=1−u3` (DAMPING inverted — correct polarity), `:1723-1727`; combs
`:1474-1485`.
- ROOM/HALL/CATHEDRAL/PLATE: census-only differences. CATHEDRAL has the
  longest combs + `damp0=0.08` (bright-ish) — directionally right, but its
  "live/bright at long RT" needs weak HF loss *in the loop*, which our fixed
  102 Hz `q` filter prevents (all modes' HF decays fast; see global #1).
- GATED: wet gain follows input presence with fixed threshold |x|>0.005,
  attack τ≈0.10 ms, release τ≈17 ms, immediate partial cutoff
  (`:2425-2428`). This is a **noise gate on the wet tail**, not nonlinear
  gated reverb: after you stop playing, the tail dies in ~50 ms regardless of
  DECAY, and during playing the tail is simply held open. DECAY knob changes
  only comb feedback. Real behaviour (sustain-then-cut, DECAY=gate length)
  is inverted in spirit.
- DELAY mode: staircase-feedback combs (`fb` 0.970/0.930/0.850/0.700). No
  discrete repeat time; DELAY knob remains pre-delay (plausible for V1 mode),
  but repeats are smeared into the tail rather than distinct.
- DAMPING law: same weak shared-LP path as Tone everywhere (`tone=1−u3`
  only moves `b[0]` and output gain). On Context this knob is a headline
  control — ours barely darkens the tail progressively.
- `rate=0.35` dead (see §0).

#### Upgrade path (ranked)

1. GATED → true nonlinear decay: envelope-held gain stage on the wet *output*
   with (a) fast open on input > threshold, (b) hold = DECAY-mapped time
   (e.g. 80 ms–1.5 s), (c) shaped release: plateau then exp cut to −60 dB in
   ~30–80 ms. Threshold should be relative (env > −30 dBFS class), not fixed
   0.005. This is ~20 lines and transforms the mode.
2. DAMPING → real per-comb loop LP coefficient from knob (global #1), with
   Cathedral getting a brighter default curve than Hall.
3. DELAY mode → discrete tap(s) into the reverb (V2 does exactly this:
   "delay feedback signal is also fed into the reverb"); at minimum one
   tapped repeat at a fixed subdivision ahead of the combs.
4. Pre-delay range via bank growth (global #3).

---

### 4. Line 6 Verbzilla — '63 SPRING / SPRING / PLATE / ROOM / CHAMBER / HALL / DUCKING / OCTO / CAVE / TILE / ECHO

Sources: Line 6 M5/M9/M13 FX Parameters (Rev B) — same algorithms, documented
mode-by-mode — <https://line6.com/data/6/0a060b316ac34f0593fabe278/application/pdf/M13/M9/M5%20FX%20Parameters%20-%20English%20(%20Rev%20B%20).pdf>;
pedal manual (zzounds-hosted PDF, 403 to fetcher but indexed)
<https://cf3.zzounds.com/media/ToneCoreVerbzillaEnglish-ddd8950f6f579281a9cee102b79d73fb.pdf>;
EffectsBay summary <https://www.effectsbay.com/2010/08/line-6-tonecore-verbzilla-reverb/>.

#### Original

- **Topology**: Line 6 "studio-grade" algorithmic models, stereo. The
  M-series documentation (same algorithms, knob-for-knob mapping
  Decay/Pre-Delay/Tone/Mix) describes each mode:
  - **'63 Spring**: "based on a 1963 brown self-contained spring reverb head
    unit. Best known for great surf guitar tone" — i.e. the Fender 6G15 class
    tank (§5), drippy/twangy.
  - **Spring**: "based on a studio spring reverb" — smoother, less drippy.
  - **Plate**: thin metal sheet in a box; damper = decay adjust.
  - **Room**: classic echo chamber; "mainly early reflections".
  - **Chamber**: elongated ambient space (hallway/stairwell/shaft), lost of decay.
  - **Hall**: concert hall/large open space, strong tail.
  - **Ducking**: "built using a Hall model but with a ducking effect — volume
    of your reverb is ducked while you're playing, increases when you pause".
  - **Octo**: "lush ambient space, dense harmonic decay" — Line 6's
    shimmer-class mode (harmonic/octave content in the decay; effective with
    volume swells per Line 6).
  - **Cave**: Line 6 original, "surreal cavernous echo chamber, definitely deep".
  - **Tile**: tiled room (bathroom/shower) "clearer/brighter discreet
    [discrete] early reflections".
  - **Echo**: Line 6 original, "lush echo with reverb, distinct repeats as it decays".
- **Controls (pedal)**: MIX (dry/wet; M-series note: at 100 % wet-only —
  crossfade law), DECAY, TIME (= pre-delay; M-series knob 2 is literally
  "Pre-Delay", displayed e.g. "110 ms" in the manual's screenshots), TONE,
  TRAILS switch (processing continues in bypass; tail decays naturally).

#### Quirks

- DUCKING is *the* signature Verbzilla mode (the one players cite): sidechain
  ducking with phrase-level timing, Hall-based.
- TILE's identity is discrete bright ERs; ECHO's is discrete repeats *plus*
  reverb; CAVE's is extreme depth/length. These three modes are defined by
  structure (taps), not comb census.
- '63 SPRING vs SPRING distinction is tank character (drippy outboard vs.
  smoother studio), i.e. dispersion/drip emphasis.

#### Our DSP now

Params `MIX/DECAY/TIME/TONE/TRAILS` (`:1005-1015`); combs `:1486-1506`;
config `:1728-1732` (`mix=u0`, `extra=0.90+0.099·u1`, predelay `8+480·u2` →
0.18–11.07 ms, `tone=u3`, `drive=TRAILS switch`).
- '63 SPRING and SPRING share the **identical comb case** (`:1486-1488`);
  they differ only in diffusion voicing (`d0/d1` −0.45/0.65 vs −0.25/0.85,
  `:1768-1774`). Plausible ordering, but neither has drip/chirp (all springs).
- PLATE/ROOM/CHAMBER/HALL: census differences only. ROOM should be
  ER-dominated (Line 6 says so) — ours has no ERs at all, so ROOM is just
  "short combs".
- DUCKING: wet ducking patch with attack τ≈0.62 ms / release τ≈39 ms, fixed
  70 % depth (`:2417-2424`). Directionally correct, timescale ~10× too fast:
  real ducking swells over phrase gaps (100 ms+). Ours pumps audibly on
  sustained playing.
- OCTO: rectifier fold at 0.16 (`:2415`) **plus** ±3-sample stepped tail
  modulation (`d[2]=3`, `:1791-1792`). The modulation is likely wrong for
  Octo (adds wobble the real mode doesn't feature) and the fold cannot make
  harmonic cascade (see SHIMMER, §1).
- CAVE: longest census (`fb` 0.995…0.992, `damp0=0.06`) — longest theoretical
  RT in the catalogue, good; but fixed 102 Hz loop LP caps HF life, so Cave
  goes dark-muddy before it goes deep.
- TILE: `damp0=0.62` on comb 0 only + weak output diffusion. No discrete ER
  taps — the defining feature is absent.
- ECHO: staircase `fb` (0.966/0.924/0.860/0.760). Repeats are smeared
  comb-recirculation, not distinct taps.
- **TRAILS knob is dead** (§0): `drive` never read for VZ modes; bypass is
  always hard cut (true bypass at `:4283`). On the real pedal TRAILS=on is
  the default expectation for these long modes.
- TIME predelay 0.18–11 ms vs. real pre-delay (M-series display class
  ~110 ms). Bank-limited.

#### Upgrade path (ranked)

1. Wire TRAILS: reuse the `rv7_tail()` pattern (bypass continues wet-only
   recirculation at `mix` until decay) gated by the switch. Cheap, obvious,
   user-visible.
2. DUCKING envelope: attack τ≈20–50 ms, release τ≈150–300 ms, depth ~60–80 %;
   keep Hall census. (Same fix as RV6DYN §1 — share constants.)
3. TILE + ROOM: ER tap stage (global #4) with bright discrete taps at
   ~5/11/19/31/47 ms class; TILE = brighter + sparser, ROOM = chamber-like
   dense-early.
4. ECHO: one or two discrete feedback taps ahead of combs (distinct repeats),
   decay staircase applied to taps, not combs.
5. OCTO: sharing the §1 shimmer pitch-feedback engine at lower gain; remove
   `d[2]` modulation for OCTO.
6. Predelay range (global #3).

---

### 5. Fender '63 Reverb / 6G15 (F6G15) + spring physics (applies to all SPRING modes)

Sources: Fender '63 Reverb manual (PR263 reissue, component-identical to 6G15)
<https://www.fmicassets.com/Damroot/Original/10001/OM_leg_gtramp_63_Fender_Reverb.pdf>;
Guitar World "Classic gear: Fender Reverb"
<https://guitarworld.com/features/classic-gear-fender-reverb>;
Accutronics tank specs (CE Distribution)
<https://cedist.com/tech-articles/spring-reverb-tanks-explained-and-compared>;
Parker & Välimäki, "Spring Reverberation: A Physical Perspective" (DAFx-09)
<https://dafx.de/paper-archive/2009/papers/paper_84.pdf>;
Faust/STANFORD spring library notes (honest limitation: no chirp modelled)
<https://ccrma.stanford.edu/~jos/josg/docs/springfx.html>.

#### Original (hardware/ algorithm)

- **Tank**: outboard unit with a long-decay **2-spring (Type 4)** tank,
  typically Accutronics/Gibbs **4AB3** family (A = insulated input, B = grounded
  output…, 3 = long decay, C = vertical mount; input ≈8 Ω, output ≈2250 Ω).
  Accutronics published data: Type-4 springs have one-way delays **33 ms
  (short spring) and 41 ms (long spring)**; decay-time code 3 = **long,
  2.75–4.0 s**. (Type 9 three-spring tanks: 33/37/41 ms.) The two springs are
  driven in parallel from one input transducer and summed at the output
  transducer — the 33-vs-41 ms spacing is what makes the early splash sound
  like discrete chirped drips rather than a smooth smear.
- **Electronics** (6G15): 12AX7 driver/recovery + 6K6 (reissue 6V6) tank driver
  tube pushing the 8 Ω input coil hard; recovery amp from the 2.25 kΩ output
  coil. The tank itself is a **dispersive waveguide**: helical-spring bending
  waves travel at frequency-dependent speed, so every reflection/end-response
  is a chirp lasting tens of ms — the "boing/drip" (Parker & Välimäki). End
  reflections repeat every 2×one-way (66–82 ms spacing per spring) with
  decreasing amplitude and increasing chirp smear. Transducers band-limit
  roughly to the low-hundreds Hz – ~5 kHz class, with resonances.
- **Controls** (manual verbatim):
  - **DWELL**: "amount of signal sent to the reverb pan" — tank *input drive
    level*. Low (2–4): "much like a guitar played into a large room"; above 4:
    "more springy/twangy". High dwell overdrives the driver tube and slams the
    springs — more splash, faster apparent build, grit on transients.
  - **MIXER**: wet/dry percentage at output; fully CCW = dry only (unity);
    send law (dry stays).
  - **TONE**: wet-only treble (capacitor in recovery path to mixer).
- **Quirks**: crash/burst when the cabinet is kicked (mechanical impulse →
  tank ringing independent of input); drip = sparse chirped early reflections
  from the mismatched springs; dwell saturation = transient splash/grit;
  long bright-ish tail that darkens slowly (spring HF loss is gentler than
  room air absorption at first, then transducer-limited).

#### Our DSP now

`F6G15` params DWELL/MIXER/TONE (`:1052`), combs 241/263/293/319 (→5.5–7.2 ms
one-way — **5–6× shorter than a real tank spring**), config
`extra=0.90+0.099·u0` (DWELL→loop feedback), `mix=u1`, `tone=u2`
(`:1746-1748`); voicing `d0=-0.25, d1=0.85` (shared with other springs).
- DWELL law is wrong in kind: ours raises *feedback* (longer ring); real
  dwell raises *drive into the tank* (louder/thicker/more saturated splash at
  roughly fixed decay, with decay-code fixed by the tank). At low dwell ours
  shortens the tail; real low-dwell keeps decay but whispers.
- No dispersion (all-pass combs are non-dispersive): no chirp, no boing.
- No drip structure: 4 parallel combs ≠ 2 springs at 33/41 ms.
- No saturation path: `feed` enters combs linearly; Q15 quantiser adds grit
  but at the wrong place/level.
- Mixer law: crossfade vs. real dry-unity send.

#### Upgrade path (springs catalogue-wide — implement once, reuse 6×)

See also §1/§4. Concrete, bank-feasible design at 32 kHz:

1. **Two dispersive spring lines** at 33/41 ms (1056/1312 samples — fits if
   the spring family gets its own bank allocation; this alone justifies a
   larger/profile bank for spring kinds). Dispersion via a short allpass/
   fractional-delay chirp filter in each loop (Parker & Välimäki spectral
   delay filter, or an 8–16 tap one-pole allpass chain tuned so HF group
   delay < LF group delay by ~30–50 % across 200 Hz–4 kHz). Even a crude
   4-stage version reads instantly as "spring".
2. **DWELL → input gain + soft saturation** before the spring lines
   (tanh-ish waveshape already in engine), MIXER → send law, TONE → loop LP
   (global #1) with a brighter default curve than halls.
3. **Drip**: the 33/41 ms mismatch + dispersion gives drip for free; add a
   slight per-spring gain difference and end-reflection loss shelf.
4. Crash: no knob on real unit — skip (engine has injection events; a tank
   "kick" burst on inject would be a delightful native touch, optional).
5. Faust-library style alternative (8 lines × 9–50 ms + Hadamard mixing with
   tension parameter) if bank allows — smoother, less drippy; the Parker
   2-spring model above is closer to Fender/amp tanks.

For HOF2SPRING/RV6SPRING (amp tanks) use shorter decay code (medium
1.75–3.0 s) and less dwell range; for VZ63SPRING/F6G15/TANK-class use long
code. TrueSpring SHORT/LONG (§6) map to short/medium vs long codes.

---

### 6. True Spring SHORT / LONG (Source Audio SA247)

Sources: manual PDF
<https://cdn.shopify.com/s/files/1/0938/1593/0953/files/true_spring_user_manual_compressed.pdf>;
product page <https://sourceaudio.net/pages/true_spring>.

#### Original

- **Engines**: SHORT = Fender Twin/Deluxe amp tanks ("taut, quick decay,
  smooth trails"); LONG = "livelier vintage combo tanks, noticeable drip,
  highly animated trails"; TANK (third engine, **not in our catalogue** —
  we deleted TSPRTANK, ID 97) = 6G15-class outboard two-spring, most dramatic
  drip. Stereo in/out.
- **Controls**: MIX (dry/reverb ratio), LEVEL (overall output; unity at
  12 o'clock, ≈+6 dB max — a *level* knob, affects dry+wet), DWELL (dry level
  hitting the tank; up = "more overdriven and animated"), TONE (wet HF
  damping). Effect toggle selects engine (our slot split is correct).
- **Tremolo** (secondary functions, three types): OPTO (photocell, default
  pairing; smooth, slight harmonic grit), HARMONIC (brownface '59–'63 bass/
  treble alternation — two out-of-phase gain/filter paths, phaser-ish),
  BIAS (tube-bias modulation into saturation, mild overdrive breathing).
  Depth/Rate via secondary knob functions. Tremolo in this pedal is a
  full wet+dry-path effect in normal use (amp-style), mono/stereo per routing.

#### Our DSP now

Params MIX/LEVEL/DWELL/TONE/TREM DEPTH/TREM RATE/TREM TYPE (`:1060-1061`,
defaults depth −127 = off — correct default), combs SHORT 151–241
(3.4–5.5 ms) / LONG 311–431 (7.1–9.8 ms), config `:1749-1754`
(`drive=u1` LEVEL, `extra` DWELL→feedback, `rate=0.1+9.9·u5`,
shape: 0=triangle, 1=rise/saw, 2=4-step). Process: wet-only gain tremolo
`1 − depth·(0.5−0.5·lfo)` (`:2430-2436`); voicing `d0=-0.45, d1=0.70`.
- **LEVEL is dead** (`drive` unread for this family, §0).
- DWELL→feedback (wrong law, same as §5; real = tank drive/saturation).
- Tremolo: single gain LFO on wet only; real tremolo is largely dry-path too,
  and the three types differ in *waveform + timbre* (opto soft-clip,
  harmonic = complementary LP/HP gains, bias = saturation-linked). Our
  triangle/rise/step mapping does not correspond to OPTO/HARMONIC/BIAS.
- SHORT vs LONG comb census is fine as a first cut; neither has drip/chirp.

#### Upgrade path

1. Wire LEVEL as post-mix output gain (unity at centre, +6 dB max) — 2 lines.
2. DWELL → input drive + saturation (with §5 spring engine).
3. Tremolo: apply to output (post-mix) by default; map TYPE: 0=OPTO (sine-ish
   soft law), 1=HARMONIC (dual one-pole LP/HP cross-gain, cheap version:
   tremolo + slight phasey filter sweep), 2=BIAS (gain LFO + soft-clip
   amount tied to depth). Keep rate law 0.1–9.9 Hz (plausible; Source Audio
   doesn't publish Hz in fetched text — keep, flag unverified).
4. Consider re-adding TANK as SHORT/LONG variant? Out of scope (ID retired);
   note LONG≈tank-lite is the closest available.

---

### 7. DigiTech HardWire RV-7 — REVERSE (RV7REV)

Sources: owner's manual PDF
<https://media.rockboard.de/Artikell_PDF/Manual_PDF/Digitech/RV-7_Manual_5024339-B_original.pdf>;
type list: ROOM/PLATE/**REVERSE — "Reverb in reverse; quietly crescendos to
full volume"**/MODULATED/GATED/HALL/SPRING, "genuine Lexicon reverbs", true
stereo. Controls: LEVEL (reverb level), LIVELINESS (HF response in reverb),
DECAY (fade-out length), TYPE, hidden TAILS switch under footswitch
(tails on = buffered bypass keeps tail; off = true hardwire cut).

#### Original (reverse mechanism)

Real-time reverse reverb (Lexicon-style) cannot place a tail *before* an
unknown future transient without latency. Pedal implementations buffer a
chunk of input, then play it **backwards into the reverb engine** while
recording the next chunk; the reverb's decaying tail, reversed, becomes a
**swell that crescendos into the (already-played) transient's position** —
audibly: sound swells up backwards and crests just after each note, then the
reverb rings out in the normal direction mixed underneath. Swell length
scales with DECAY; the perceived "reverse" duration is seconds-class
(buffer + tail), not milliseconds. LIVELINESS is the loop HF damping law
(global Tone law). The exact RV-7 buffer length is unpublished; treat
"hundreds of ms to ~1–2 s swell at high DECAY" as the class behaviour.

#### Our DSP now

Params LEVEL/LIVELINESS/DECAY/TAILS (`:1091-1092`, defaults 72/48/64/0),
3 combs (337/389/443, `damp=0.08`) + 4th slice as reverse buffer
(`:1513-1518`), config `:1733-1745` (`extra` feedback from DECAY; window
`n=(32+224·u2)·320/441` clamp ≤186 samples = **5.8 ms max**), process
`:2317-2358`: two alternating half-windows, 16-sample crossfade,
`feed = 0.25·x + 0.75·rev`, envelope gain
`0.35+0.65·env/(0.02+env)` (attack τ≈1.25 ms, release τ≈39 ms).
Bypass tails via `rv7_tail()` (`:4439-4454`): combs recirculate raw
(`a[i]·damp`, no `q/lp` path, no input diffusion) — tail pitch/decay differs
from the engaged path.
- **Window is 200–400× too short**: 1–5.8 ms reverse chunks re-pitched/
  smeared by 3 short combs cannot swell; result is a thickened early
  reflection with a gain envelope, not reverse reverb. DECAY conflates
  window size *and* comb feedback (single knob, both — acceptable law, but
  window must go to hundreds of ms).
- The 0.25·x direct feed into combs is a reasonable "normal reverb underlay"
  (real units do mix some forward path), keep concept, rebalance.
- Envelope "swell" is post-hoc gain on feed; with a real buffer the swell
  shape emerges from reversed tails — envelope stage can then be removed or
  kept as 10 % shaping.
- LIVELINESS = same weak Tone path (loudness + shared LP). Wrong-ish.
- TAILS switch *is* wired (carry flag `:3770-3771`, tail path `:4280`) —
  the only catalogue reverb with working trails besides (dead) Verbzilla.
  But tail-timbre mismatch (above) is audible on bypass.

#### Upgrade path

1. **Bank**: reverse needs a real buffer — minimum ~0.5 s @32 kHz = 16000
   samples. This does not fit the shared 2822-sample bank; RV7REV needs a
   dedicated larger allocation (pool already supports per-kind blocks —
   DD-8 GLT has its own kind 3) or a decimated buffer (reverse playback at
   16 kHz effective halves it; tails forgiving). Window law: DECAY →
   window 100 ms–1200 ms (log), feedback from DECAY too (keep).
2. Playback: reversed chunk → combs (existing) + light forward feed
   (0.15–0.3). Crossfade 5–10 ms at chunk joins.
3. Make `rv7_tail()` run the *same* comb update (q/lp) with `feed=0` so
   bypass tail matches engaged timbre.
4. LIVELINESS → loop LP law (global #1).

Priority: this is the highest "wrong effect entirely" gap after shimmer.
With current 5.8 ms window, RV7REV does not do the thing on the tin.

---

### 8. Granular reverb — GRANREV (native) vs Clouds/MicroClouds, GR-1, LIGHT, modular practice

Sources: Mutable Clouds manual <https://mutable-instruments.net/modules/clouds/manual/>;
Tasty Chips GR-1 manual (grain size 5–5000 ms, spray/pan-spray, scan ±2×,
128 grains/voice, single global window per part)
<https://tastychips.nl/downloads/GR-1/UserManual/User-manual-GR-1-v2.8.i.pdf>;
Gamechanger LIGHT manual (IR sensor pairs along real springs; Gate knob =
dynamics: left gated, centre neutral, right ducked-proportional)
<https://gamechangeraudio.com/wp-content/uploads/2021/11/LIGHT_Pedal_manual_ONLINE_MOBILE_JAN2021.pdf>.

#### Original techniques

- **Clouds** (the reference "granular reverb" practice): continuous buffer
  (up to 8 s at low quality, ~1 s class at high quality) → **40–60 concurrent
  grains**, each from POSITION (where in buffer), SIZE, PITCH (±2 octaves,
  12 o'clock = 1:1), DENSITY (CCW constant-rate overlap → CW random sowing;
  higher = more overlap). TEXTURE morphs grain envelope boxcar→triangle→Hann,
  and past 2 o'clock enables a **diffuser allpass network** ("reverb without
  tail") on the grain bus. BLEND knob multiplexes dry/wet, stereo spread
  (random per-grain pan), **feedback** and **reverb amount**. FREEZE stops
  recording and reroutes output through delays/allpasses so feedback builds
  in "extra recording space" — explicitly described as very reverb-like.
  Honeymoon tip from manual: very dense clouds need random modulation of
  pitch or position or they become a resonant comb.
- **GR-1**: sample-based granular synth; up to 128 grains/voice, grain size
  5 ms–5 s, **spray** (start-position randomisation), **pan spray**, scan
  −2×…+2× (reverse motion), direction, per-part global window. For reverb
  use: sustained/input-fed buffer + long grains + spray = diffuse cloud tail.
- **LIGHT pedal** (analogue, for calibration of "granular/sensor" thinking):
  multiple IR pickups at different spring positions = simultaneous "taps"
  along one dispersive medium with different timbre/decay; SWEEP mode scrolls
  sensor pairs (position scanning ≈ grain POSITION modulation); GATE knob is
  a *proportional dynamics* law (ducking amount ∝ playing dynamics, gate
  amount ∝ playing) — a good model for both DYN/GATED upgrades (§1/§3).
- **Modular granular-reverb practice** (synthesis of the above): freeze/feed
  a looped buffer of the instrument, grains at 0.5×/0.25× or reverse for
  wash, high overlap (density) + random position spray for diffusion,
  post-allpass diffuser for smear, feedback layering to grow tail, random
  pan spray for width. Tail time is governed by feedback + grain recycling,
  not comb RT.

#### Our DSP now

`GRANREV` SIZE/SPREAD/PITCH/LEVEL/DAMP (`:1106-1108`, defaults
32/48/0/80/32), `MF_GRAN` config `:1683-1698` (grain 64+1700·u² samples =
2–55 ms; spread age 300+2300·u = 9.4–81 ms; pitch `2^((u−0.5)·4)` = 0.25–4×;
wet LP `op1_a(500+14500·u)`; fixed feedback `extra=0.35`), process
`:2482-2519`: **one grain at a time per side**, sine window, random age,
per-grain pitch jitter ±6 %, wet low-passed then fed back
`x + 0.35·lp` into the same 2822-sample buffer; no overlap (grains are
back-to-back sequential, each ending exactly as the next starts), no density
control, no freeze, no reverse grains, no per-grain pan (sides independent
by design, which does decorrelate).
Strengths: correct ±2-octave pitch law matching Clouds; genuine feedback
recirculation (tail really is grains recirculating, per the `:1101-1105`
note); per-side randomness.
Gaps vs. practice: single-voice sequential grains → audible amplitude
modulation/choppiness at short sizes and a thin, sputtery cloud at long
sizes (real clouds overlap 40–60×); 88 ms buffer caps spray/age (Clouds:
seconds); no diffuser stage (Clouds' TEXTURE past 2 o'clock is *the*
reverb-smear trick); no freeze; feedback fixed at 0.35 (LEVEL only scales
audibility, tail length not controllable); grain repetition comb effect when
pitch jitter/spray low (manual's warning applies — ours has jitter, good,
but no position *scan*).

#### Upgrade path (ranked, all within MF_GRAN — no new topology family needed)

1. **Polyphony**: 4–8 grain voices per side, round-robin spawn at a density
   derived from SIZE (overlap factor = voices × duty). Sine windows already
   correct. This is the single transformational fix; CPU is trivial at
   32 kHz (8 voices × fractional read).
2. **Density/spray separation**: SPREAD → per-grain age randomisation
   (keep), add spawn-interval jitter (random ±50 %) so grains don't
   phase-lock (Clouds DENSITY random mode).
3. **Diffuser**: one or two allpasses on wet bus before feedback (reuse
   `ap1_run`, coeff ~−0.5), amount tied to DAMP knob end or fixed.
4. **Feedback from LEVEL-adjacent law**: unfix `extra` (0.15–0.75) mapped
   from SIZE end or LEVEL high end — needs care: currently LEVEL=wet share.
   Cheapest: feedback = 0.2 + 0.5·u_SIZE (bigger grains recycle longer) —
   document in code, not panel (panel laws must stay SIZE/SPREAD/PITCH/
   LEVEL/DAMP).
5. **Reverse grains**: PITCH <0.85× plays backward from grain end (GR-1
   direction; trivial in reader, big wash win).
6. Buffer: if reverb kinds get a larger bank (global #3), GRANREV benefits
   most — spray to ~0.5–1 s transforms it. Even at 88 ms, 8-voice overlap
   fixes most complaints.

---

### 9. Cross-cutting references for upgrades (techniques, not pedals)

- **FDN reverbs** (Gerzon; Stautner & Puckette 1982; Jot): 4–8 delay lines
  (20–80 ms, mutually prime-ish) cross-coupled by a unitary/Hadamard feedback
  matrix, per-line damping filters with gains set from target RT60
  (`g = 10^(−3·T/RT)`), sparse early-reflection taps, output diffusion.
  This is the textbook upgrade from parallel combs and removes comb
  colouration. History/overview:
  <https://ccrma.stanford.edu/~jos/pasp/History_FDNs_Artificial_Reverberation.html>;
  design notes <https://ccrma.stanford.edu/~orchi/Documents/FDN_WASPAA_2019.pdf>.
- **Freeverb class** (minimum viable step from ours): 8 combs + 4 allpasses
  per channel, per-comb one-pole damping from one knob, stereo length
  offset. Our core is a 4+2 reduction of this with the damping knob
  disconnected (see §0) — reconnecting damping + adding 2 combs/stages gets
  most of the win without FDN rewrite.
- **Plate algorithms** (Dattorro plate): plate-like dense metallic tail needs
  frequency-dependent decay (HF dies <1 s class at 10 kHz on a real EMT 140,
  1×2 m × 0.5 mm steel, damper pad sets RT ~1–5 s):
  Valhalla plate physics <https://valhalladsp.com/2015/11/08/the-physics-and-psychophysics-of-plates/>;
  EMT modal data <https://mdphys.org/PDF/icaPLA_2016.pdf>.
- **Shimmer** (in-loop pitch feedback): each recirculation +12 st → f·2ⁿ
  cascade; feedback-path low-cut ~200–400 Hz keeps lows grounded; diffuse
  delay lines (Valhalla) = allpass-diffusion chains in loop:
  <https://tonalux.org/blog/shimmer-reverb-pitch-shift-feedback-harmonic-series>;
  TC manual statement (§2) is the pedal-exact version.
- **Gated reverb**: AMS RMX16 NonLin2 = shaped nonlinear decay (sustain
  plateau → abrupt cut), not a noise gate after a normal reverb:
  <https://en.wikipedia.org/wiki/Gated_reverb>;
  iZotope explainer <https://izotope.com/en/learn/gated-reverb>.
- **Ducking**: sidechain gain (on wet send or reverb input) with phrase-rate
  envelope; LIGHT pedal's proportional-dynamics Gate knob (§8) is a clean
  pedal-scale law to copy.
- **Reverse realtime**: buffer → reverse-play into reverb → next chunk
  (§7); printed (offline) reverse needs pre-target latency — pedal class
  accepts chunked approximation:
  <https://www.musehub.com/learn/reverse-reverb-and-reverse-cymbal>.

---

---

## 5. Delay, chorus, flanger, vibrato and rotary

DM-2 BBD, DD-8/DD-5 reverse behaviour, the Boss chorus/vibrato/flanger units and the Line 6 time models (IDs 21, 80, 81, 88, 93–94, 98, 106–107, plus BF-3 65–67, L6 70/73–75).
### Boss DM-2-style analogue BBD delay — `DLY` (`NIMB_FX_DLY`, "DLY1")

#### Original

- **BBD:** Matsushita MN3005 (early) / MN3205 (late), **4096 stages**, clock
  driver MN3101/MN3102. The MN3205 is the low-current part: slightly noisier,
  less distortion (0.8% vs 1% quoted). Three PCB revisions (ET5214-510/-510A/-510B)
  with small component differences; service procedure is common to all.
- **Companding:** NE570N compandor around the BBD (compress before, expand after —
  dbx-style), plus a µPC4558C dual op-amp for input/output. RC filters around the
  BBD provide the usual pre-emphasis / reconstruction shaping and clock-ripple
  suppression. Exact corner frequencies vary by revision and are not safely
  quotable from one schematic scan; the architecture (compand + RC + twin-output
  clock cancellation) is the stable fact.
- **Clock law:** `t_delay = N / (2·f_clock)`, N = 4096. The service notes trim
  the longest setting to T = 146 µs = **6.8 kHz → 300 ms** (`VR3` at REPEAT RATE
  minimum). That pins the other end: 20 ms → **102.4 kHz**. Three factory trims
  matter sonically: clock (VR3), BBD bias for minimum distortion (VR1, set with
  0 dBm 200 Hz regardless of rate), and clock-leakage cancellation (VR2, trimming
  the two BBD outputs against each other until clock feedthrough minimises).
- **Topology summary:** single 4096-stage BBD, NE570 companding, fixed RC
  conditioning, regeneration (INTENSITY) fed back *inside* the compander loop
  area, wet level (ECHO) added to an always-present dry path.

Sources:
- Hobby-hour DM-2 schematic/spec page (parts, revisions, THD): https://www.hobby-hour.com/electronics/s/dm2-delay.php
- DM-2 Service Notes (clock trim 146 µs/6.8 kHz, bias/clock-cancel trims): https://manuals.plus/m/a5857b84879179dd0abce591b90261ee889e93c1c329e8d9c990986913f74ad3
- BBD arithmetic / MN3005 endpoints: https://tonalux.org/blog/bbd-delay-analog-bucket-brigade-clock-noise and ElectroSmash MN3007/BBD overview: https://electrosmash.mas-effects.com/mn3007-bucket-brigade-devices.html

#### Controls

- **REPEAT RATE** — BBD clock rate, hence delay time **20–300 ms**. The knob is a
  clock control: heard time follows ~1/f_clock, not a linear sample count.
- **INTENSITY** — regeneration/feedback into the BBD input. Self-oscillation is
  reachable and is a known, trim-sensitive behaviour ("adjust so it oscillates"
  is part of normal set-up folklore; an untuned unit may refuse to oscillate).
- **ECHO** (our panel: ECHO VOLUME) — wet/effect level added to unity dry.
  There is no dry-kill and no blend crossfade.
- Tap tempo does not exist on the original (our `.tap = 1` is a Vibe addition).

#### Quirks

- **Bandwidth collapses with clock.** The BBD is a sampled system at f_clock;
  usable audio tracks roughly f_clock/2. At 300 ms (6.8 kHz clock) that is
  ~3.4 kHz — the famous dark, distant repeats. At 20 ms (102 kHz) the same
  pedal is comparatively bright and articulate. Any fixed-LP emulation is
  correct at exactly one knob position.
- **Clock whine/leakage** becomes audible at long settings if VR2 is off;
  even trimmed units carry a faint clock signature under programme.
- **Compander pumping/noise modulation:** quiet repeat tails breathe against
  the NE570 gain cells; hiss is signal-modulated, not constant.
- **Bias-dependent distortion:** off-centre bias (VR1) thins/distorts the wet
  path at all rates — a fixed "analogue grit" a clean digital model lacks.
- MN3205 supply is marginal by design (5 V part run near its 9 V ceiling on
  ACA power), reinforcing unit-to-unit variation.

#### Our DSP now

`delay_len` / `delay_config` / `delay_process` (`engine.c:494-548`), true-stereo
via two `fx[side]` instances, 9600-sample banks at 32 kHz (300 ms), pool-capped.

- **Heard range is 14.5–217.7 ms, not 20–300 ms.** `delay_len` computes
  `(640 + u)·320/441` samples (`engine.c:498-499`): u = 0…8960 gives
  464…6966 samples at 32 kHz. The 44.1→32 kHz scaling is applied to numbers that
  were already sample counts at the strip rate, double-counting the conversion.
  (Recomputed and verified numerically.)
- **Linear time law.** Length is linear in knob value; the original is a clock
  (resistance) law, roughly reciprocal. Mid-knob repeats land far from where a
  player expects them.
- **Fixed bandwidth:** one-pole LP at a fixed **3400 Hz** (`va_dly_lp`,
  `engine.c:170,518,535-536`) — i.e. correct only near the longest setting and
  too dark everywhere else. No dependence on `len`/clock.
- **No companding.** Instead: mild regen-path saturation,
  `put·(1−sat) + sat·softclip(put·1.35)`, `sat = 0.05 + 0.20·fb`
  (`engine.c:541-544`). Pleasant, but it is not NE570 pumping and it does not
  reduce hiss on tails.
- **Mix law is a crossfade** (`x + wet·(y − x)`, `engine.c:547`): ECHO VOLUME
  at max deletes the dry signal. The DM-2 never does this; in our no-input
  feedback board that also changes loop gain behaviour completely.
- **Length changes click/clear:** any `len` change zeroes the whole bank and
  resets write head and LP state (`engine.c:519-523`). A live REPEAT RATE tweak
  therefore wipes existing repeats instead of gliding, unlike a real clock move.
- Feedback law `fb = u·0.85` (`engine.c:516`) is sane; tap-tempo scaling clamps
  to unscaled 640…9600 samples (`engine.c:505-512`), inconsistent with the
  scaled `delay_len` range — another scaling bug to fix with the law rework.
- No clock noise, no bias distortion, no pre-emphasis.

#### Upgrade path

1. **Fix the law and range first (cheap, high impact):** compute clock from the
   knob as the original does — e.g. `f_clock` from ~102 kHz (min time) to
   6.8 kHz (max), `len = 4096/(2·f_clock)` at 32 kHz → true 20–300 ms. Keep tap
   tempo as a multiplier on time, clamped to the same range in the same units.
2. **Clock-dependent bandwidth:** wet LP corner `fc ≈ clamp(f_clock/2, 800, 12000)`
   Hz (the /2 is the BBD sampling limit; ~3.4 kHz at 300 ms reproduces the
   present sound only at the longest setting). A 2-pole LP tracking clock will
   read instantly as "analogue delay getting darker as it gets longer".
3. **Additive ECHO:** `y = x + wet·dl` with dry unity (wet 0…~1.2). Retune
   defaults so centre ECHO matches the current loudness.
4. **Glide, don't clear:** read the line by fractional age behind the write head
   (the `loop_read_age` technique already in the file, `engine.c:469-487`) so
   REPEAT RATE moves pitch-bend the repeats like a real clock change.
5. **Compander-lite (optional, second pass):** a slow RMS gain cell compressing
   into the line and expanding on the wet read, time constants ~10–30 ms.
   Restores tail hiss modulation and the "breathing" quiet repeats. Keep depth
   modest — the NE570 in the DM-2 is a noise measure, not an effect.
6. Small fixed clock-whine component (−60 dB-ish, tracking f_clock, only
   audible at long settings) is authentic but optional; bias distortion is
   better left out unless a "worn unit" variant is wanted.

---

### Boss DD-8 GLT glitch mode — `DD8GLT` (`NIMB_FX_DD8GLT`, MF_GLT)

#### Original

- **Digital** delay mode (DD-8, 2019). GLT delay time **10–400 ms** normal
  (20–800 ms in long-output mode). Boss's own words: "machine-gun-like sound.
  The effect is applied **while you hold down the pedal switch**."
- **FEEDBACK knob changes meaning in GLT:** it sets glitch *depth*, not repeat
  count. TIME sets the fragment/loop length; E.LEVEL the effect level
  (3 o'clock ≈ unity wet, dry always present); CARRYOVER switch decides whether
  repeats continue after switch-off.
- **Momentary is the essence.** Reviews and the manual agree: press-and-hold
  captures/repeats what is being played *at the press*; a quick tap inserts a
  stutter accent, a long hold lets the repeats take over. Tap-tempo input is
  explicitly **not possible** in GLT (nor WARP/LOOP).
- Boss has not published the segment algorithm. The faithful-software model
  consistent with all manual/review evidence is: on hold, a TIME-length window
  is captured (from the press, or the preceding TIME ms) and loop-replayed with
  depth-controlled recirculation gain; release ends capture/replay (tails only
  if CARRYOVER on). Loop-point treatment (crossfade vs hard edge) is unpublished;
  the audible "glitch" implies at most a very short join treatment.

Sources:
- DD-8 Reference Manual (GLT 10–400 ms, FEEDBACK = depth, CARRYOVER, "applied while you hold"): https://static.roland.com/assets/media/pdf/DD-8_Reference_eng04_W.pdf
- Boss DD-8 product page (GLT description): https://www.boss.info/global/products/dd-8/
- Sound On Sound DD-8 review ("chopped repeats", FEEDBACK = depth): https://www.soundonsound.com/reviews/boss-dd-3t-dd-8

#### Controls

- **TIME** 10–400 ms — loop/fragment length (normal output mode).
- **FEEDBACK** — GLT depth (repeat recirculation strength), 0…max.
- **E.LEVEL** — wet level, additive (dry unity always; 3 o'clock ≈ wet = dry level).
- **CARRYOVER** — stored switch: tails continue (ON) or are cut (OFF) at bypass.
- **Pedal switch (hold)** — momentary trigger. This is a *performance* control,
  not a knob; in a stored-preset insert it must be modelled as an enable/gate
  state with a defined default (see Upgrade).

#### Quirks

- Free-running vs triggered alignment is musically obvious: the loop point is
  where you pressed. A continuously retriggering loop (ours) produces stutter
  accents at musically random places.
- At depth max the loop can overpower the performance — intended behaviour,
  gated only by holding duration.
- Short TIME (10–30 ms) turns the guitar into a pitched buzz; long TIME
  (300–400 ms) is a phrase repeater. Same knob, very different instruments.

#### Our DSP now

`MF_GLT` in `mod_config` (`engine.c:1597-1611`) and `mod_process`
(`engine.c:2204-2219`); tail handling in `dd8_tail` (`engine.c:4424-4437`,
invoked from the bypass path at `engine.c:4276-4278`).

- **Continuous auto-retrigger, no hold ever.** The code says so itself
  ("The insert has no held footswitch event, so GLT retriggers continuously",
  `engine.c:2210-2212`). Capture gate = first quarter of each TIME period
  (`phase < 0.25`), replay = the rest, period = `SRATE/n` so the gate is locked
  to the circular buffer length. Musically this is a rhythmic stutter machine
  that never turns off — related to GLT, but not the same performance object.
- **Heard TIME range 10–290 ms.** `n = (441 + u·12359)·320/441`, clamped to
  `NIMB_DD8_SAMPLES` (12800) which never binds: max is 9288 samples = 290 ms at
  32 kHz (`engine.c:1601-1602`). Same double-scaling pattern as the DM-2. The
  dedicated GLT bank is 12800 samples = 400 ms at 32 kHz (`engine.c:46-47`), so
  the top quarter of the bank is allocated but unreachable.
- **Depth law:** `put = gate·x + depth·y`, depth = 0.9·u (`engine.c:1604,2214`).
  Each sample decays by `depth` once per TIME period — a reasonable GLT-depth
  approximation. But capture only overwrites the first quarter of the buffer
  each pass, so at long TIME the "fragment" is a rolling splice of four
  successive quarters, not one captured phrase.
- **No join treatment:** hard gate edges at quarter-period and at buffer wrap.
  Some click is arguably glitch-authentic; the quarter-boundary click repeats
  every period even in the replay section.
- **Mix law is a crossfade** (`x + wet·(y − x)`): E.LEVEL at max kills dry,
  contradicting the manual's additive E.LEVEL (and the 3-o'clock unity datum).
- **CARRYOVER/`dd8_tail` is well-shaped:** while bypassed with carry on, the
  line recirculates at `depth` with no new input and adds `mix·y` to the
  through signal (`engine.c:4434-4436`). With carry off the bank simply freezes;
  on re-engage, stale audio can resurface — worth a clear-or-fade guard.

#### Upgrade path

1. **Momentary model with a preset-safe default.** Introduce an explicit
   "held" state per insert: held ⇒ capture-then-loop; released ⇒ bypass
   (or tail-only if CARRYOVER). For stored presets with no footswitch, default
   to *held* (current continuous behaviour) so existing patches don't go silent,
   but the catalogue entry should document that the faithful behaviour needs a
   gate/trigger source. If the host can supply a momentary CV, wire it here first.
2. **Trigger-locked capture:** on hold-start, capture exactly the last `n`
   samples (or the next `n`) as the loop; replay that fixed segment with
   recirculation gain = depth. This one change fixes the musical alignment.
3. **Fix TIME range** to true 10–400 ms at 32 kHz (320…12800 samples), linear or
   log — log spread is better at the short end where TIME is a pitch.
4. **Additive E.LEVEL:** `y = x + wetLevel·dl`, wetLevel calibrated so the
   stored centre ≈ unity wet.
5. **Tiny join crossfade** (~1–3 ms raised-cosine at loop point, depth-scalable):
   keeps the glitch edge controllable instead of always harsh. Optional but cheap.
6. On carry-off bypass/re-engage, fade or clear the GLT bank to avoid stale
   bursts.

---

### Boss DD-5 Mode 6 REVERSE — `DD5REV` (`NIMB_FX_DD5REV`, MF_REVDLY)

#### Original

- **Digital**, 2 s memory (DD-5, 1995 — first Boss reverse delay). Mode chart:
  Mode 6 REVERSE, delay up to **2000 ms** (Modes 1–4 are ordinary delay ranges
  1–50 / 50–200 / 200–800 / 800–2000 ms; Mode 5 HOLD is the 2 s looper sharing
  the same memory). Successor DD-7 specifies REVERSE 300–3200 ms, which confirms
  the family pattern: in reverse modes D.TIME sets a *long* window/block, not a
  slapback time.
- **Controls:** E.LEVEL (effect level), F.BACK (feedback/regeneration of the
  reversed signal), D.TIME (window/block length). No tempo input in Mode 6
  (tempo modes are 8–11).
- **Dry behaviour (important, DD-5-specific):** on the stock DD-5 the dry signal
  is **not** killed at E.LEVEL max in reverse — killing it required the well-known
  AnalogMan/Jeorge Tripps hardware mod. DD-6/DD-7/DD-8 later made max E.LEVEL in
  REVERSE kill dry automatically. A faithful DD-5 emulation must keep dry present.
- **Algorithm:** Boss unpublished. The standard double-buffer scheme — record
  block A while playing block B backwards (and vice versa), F.BACK feeding the
  reversed output into the block being recorded so repeats swell backwards —
  matches the manual, the successor manuals, and the audible behaviour. Block
  length = D.TIME window (inferred; the manual's "Reverse Playback Delay" sample
  setting and the 2000 ms ceiling are consistent with this and with no other
  known scheme).

Sources:
- DD-5 Owner's Manual via ManualsLib/manuals.plus (mode chart, HOLD/REVERSE): https://www.manualslib.com/manual/693232/Boss-Dd-5-Digital-Delay.html and https://manuals.plus/m/de651cc5bdf22190d2c4af3a0f66751b8d00a5de3d8a214dfa03f215a7d48ca9
- Boss DD-5 product page (1 ms–2 s, REVERSE, HOLD): https://www.boss.info/us/products/dd-5/
- AnalogMan DD-5 reverse-kill mod (stock DD-5 does not kill dry; DD-6/7 do at max): https://www.analogman.com/dd5.htm
- DD-7 manual (REVERSE 300–3200 ms family datum): https://static.roland.com/assets/media/pdf/DD-7_e01_W.pdf

#### Controls

- **D.TIME** — reverse window length, up to 2000 ms on the original.
- **F.BACK** — regeneration: reversed material re-enters the recording block,
  building the swell/decay stack.
- **E.LEVEL** — wet level added to always-present dry (DD-5 law, above).

#### Quirks

- The effect is a phrase/gesture tool at musical lengths (300 ms–2 s): notes
  swell backwards into the next bar. At tens of milliseconds it becomes a
  granular flutter — a different effect wearing reverse's name.
- Block joins are the audible signature: with feedback, join quality compounds
  every pass (level bumps or clicks repeat rhythmically).

#### Our DSP now

`MF_REVDLY` in `mod_config` (`engine.c:1613-1627`) and `mod_process`
(`engine.c:2221-2258`). Two-block ping-pong is correctly conceived; the scale
is not.

- **Blocks are 1.45–23.2 ms** — `n = (64 + u·960)·320/441` samples
  (`engine.c:1620`), i.e. up to **86× shorter** than the original's maximum.
  The comment acknowledges the pool constraint ("deliberately short",
  `engine.c:1616-1619`) but the musical consequence deserves stating plainly:
  this currently emulates a DD-5 reverse at its very shortest useful fringe.
- **Darkening per pass:** reversed output passes a fixed one-pole
  `lp += 0.18·(y2 − lp)` (`engine.c:2247`, ≈900 Hz corner at 32 kHz) before both
  output and feedback write. With F.BACK up, every recirculation loses more top
  end — real DD-5 reverse stays comparatively clear across repeats.
- **Edge handling:** min-distance crossfade capped at 32 samples (1 ms) against
  `d->last` (previous output sample held, `engine.c:2244-2248`) — workable, but
  at long blocks the joins will still thump under feedback.
- **Mix law:** `(1−wet)·x + wet·lp` (`engine.c:2257`) — at E.LEVEL max this is
  the DD-6/7 dry-kill behaviour, wrong for a DD-5 emulation (see Original).
- First block fills dry-only (`engine.c:2239`), correct in spirit.
- Bank: shared 2822-sample mod bank, two blocks at offsets 0/n (`engine.c:2241`).

#### Upgrade path

1. **Give DD5REV a long bank.** True 2000 ms at 32 kHz = 64 000 samples/side.
   Options in pool terms: a dedicated long line (kind-4 allocation of
   64000·2 = 128 KB/side — expensive: 32 true-stereo instances won't fit) or a
   shared-pool long bank allocated on demand like the DD-8 line
   (`engine.c:3676-3681` pattern), accepting an instance limit. Even 300 ms
   blocks (9600 samples/side, same size as a DM-2 bank) transform the effect.
   Recommend: allocate a DD5REV-long bank of 9600–12800 samples/side
   (300–400 ms windows) as the default, document the ceiling.
2. **Restore DD-5 dry law:** additive wet, dry always present.
3. **Remove/reduce the 0.18 LP** in the feedback path (keep at most a gentle
   join de-click in the *output* only, never recirculated).
4. D.TIME law: log-ish mapping knob→block (short end is pitch, long end is
   phrase) with a musically useful minimum (~50–100 ms) if the panel is
   retuned; keep the option of the original's full range if the long bank lands.
5. Slightly longer, equal-power join crossfade (2–5 ms at long blocks),
   scaled with block length.

---

### Boss CE-1 Chorus Ensemble — `CE1` (`NIMB_FX_CE1`, MF_DELAY)

#### Original

- **BBD:** MN3002, **512 stages**, clock generator 60–200 kHz per service notes;
  bench schematic analysis puts the operating delay at **1.3–4.1 ms**
  (512 stages ÷ 2·f_clock: 200 kHz→1.28 ms, 62.5 kHz→4.1 ms — consistent).
- **Preamp/level behaviour (defining trait):** the LEVEL control is at the
  *input* (50 kΩ audio pot, also the input impedance). IC1 (TA7136P/µA741-class)
  gives ~48× (34 dB) gain above ~34 Hz. Input Sensitivity switch selects
  80 mV / 10 mV (mic amp adds ~20 dB). A peak-level detector lights when the
  BBD input exceeds ~3 Vpp, and a JFET noise-gate ("noise killer", Q12) is in
  circuit. In short: LEVEL drives the BBD into its operating window (and past
  it into grit); it is not a clean post-gain. ~0.3 of the preamp output reaches
  the BBD at low frequencies, rising to ~3.4× emphasis from ~1 kHz (treble
  pre-emphasis ahead of the chip), with wet loss ~6 dB through the chip and a
  post LP cutting above ~8 kHz to hide hiss. Wet bias sits near −6 V in the
  original negative-rail design.
- **Chorus:** comparator + integrator triangle LFO, ±~10 V swing on the clock.
  **CHORUS INTENSITY sets the rate only (~0.4–3 Hz); the delay swing is always
  the full 1.3–4.1 ms range.** Pitch deviation therefore grows with rate
  (slope law): at 1.5 Hz, ±1.4 ms swing → ~±15 cents; at 3 Hz ~±29 cents.
- **Vibrato:** a separate loop (integrator + two-lag network + diode limiter)
  producing a rounded, near-sine wave at **~3.7–13 Hz**; VIBRATO RATE sets
  frequency, **VIBRATO DEPTH sets swing amplitude** (depth min ≈ 1.5 ms fixed).
- **Routing/mix:** two outputs. Mono jack ≈ dry + wet mixed ~equal (and is what
  you get from the mono jack with nothing in the stereo jack); the stereo jack
  carries **wet only**. Vibrato is used from the wet jack. S/N ~60 dB (≈75 dB
  with noise killer). Mains-powered, ±14 V rails.

Sources:
- CE-1 Service Notes (MN3002, clock 60–200 kHz, triangle/sine LFO description, mic amp, peak drive): https://stompboxelectronics.com/wp-content/uploads/2023/01/BOSS-CE1_ServiceNotes.pdf
- Swell Amps bench schematic simulation (preamp gain 48×, pre-emphasis ~1 kHz, post LP ~8 kHz, chorus 0.4–3 Hz full swing, vibrato 3.7–13 Hz rounded wave, mono-mix behaviour — an unusually complete analysis): https://bench.swellamps.com/chorus-bbd-1976/
- CE-1 Owner's Manual (controls, 80/10 mV sensitivity, S/N): https://cdn.roland.com/assets/media/pdf/CE-1_OM.pdf

#### Controls

- **INPUT SENSITIVITY** (High/Low switch) — input gain step into the preamp.
- **LEVEL CONTROL** — input drive into preamp/BBD (with peak LED as the meter).
- **CHORUS INTENSITY** — chorus LFO rate, ~0.4–3 Hz, swing fixed full.
- **VIBRATO DEPTH** — vibrato swing amplitude.
- **VIBRATO RATE** — vibrato LFO rate, ~3.7–13 Hz.
- **CHORUS/VIBRATO** — mode switch selecting which LFO network drives the clock.

#### Quirks

- Chorus depth is not a depth knob: turning INTENSITY up makes it *more*
  out-of-tune-seeming via slope, at identical delay swing. Players who model
  it as "depth = rate" (as we do) get the right idea but must get swing right.
- Input-driven saturation/hiss balance is the character: hot input → warmer,
  grittier, hissier wet; the noise gate breathes on quiet tails.
- Mono-jack users hear a fixed dry/wet mix they cannot adjust — the "CE-1
  sound" on records is usually the stereo/wet or driven stereo split.

#### Our DSP now

`MF_DELAY` CE1 branch (`engine.c:1913-1924`), process behaviour per the
cross-cutting notes above.

- **Base delay 21.5 ms (chorus) / 17.0 ms (vibrato)** — 5–13× the original's
  1.3–4.1 ms (`line[0]` 950/750 after ×320/441 scaling). Comb notches sit an
  order of magnitude lower; the CE-1's glassy top-end shimmer cannot occur.
- **Swing is far too wide:** chorus sweep ±260 samples = ±8.1 ms × fixed depth
  0.60 → ±4.9 ms at the default (INTENSITY centre → 3.05 Hz). Peak deviation
  ≈ ±100 cents vs the original's ±15–29 cents. Vibrato: ±200 samples = ±6.25 ms
  × depth at up to 10 Hz → up to ~±280–330 cents (seasick beyond any CE-1
  setting); original vibrato swing is ≲±1.4 ms.
- **Rate ranges:** chorus ours 0.1–6.0 Hz (orig ~0.4–3); vibrato ours
  0.1–10 Hz (orig ~3.7–13 — our minimum is far too slow, maximum slightly low).
- **Vibrato is not wet-only:** mix 0.82 (`engine.c:1919`) leaves 18% dry in the
  same channel; the original's vibrato usage is the wet output alone. Also both
  modes use the **triangle** LFO (`shape` stays 0): correct for chorus, wrong
  for the rounded vibrato wave.
- **LEVEL/SENSITIVITY law inverted:** `drive` scales the *mixed output*
  (`y *= g->drive`, `engine.c:2307`) — hot settings just get louder (and
  quiet settings attenuate dry too). The original drives the BBD input:
  loudness, saturation, hiss and peak behaviour all move together.
- Fixed tone 0.42 → wet LP ≈ 7.0 kHz happens to land near the original post-LP,
  but there is no pre-emphasis and no input-stage grit.

#### Upgrade path

1. **Rescale base/swing to the chip:** centre ≈ 2.2–2.7 ms (≈70–86 samples at
   32 kHz), chorus swing ±1.4 ms (±45 samples) at full (INTENSITY controls
   rate 0.4–3 Hz, log law), vibrato swing 0…±1.4 ms by DEPTH. This single
   change moves CE1 from "deep chorus" to CE-1.
2. **Vibrato wet-only + rounded LFO:** mix law for vibrato position = wet only
   (in a true-stereo insert, apply to both sides — the CE-1 mono-jack mix can
   be a documented option, wet-only is the recorded sound); LFO shape = sine-ish
   (soft-clipped sine is closer to the diode-limited loop than a pure sine).
3. **Move LEVEL/SENSITIVITY to the input:** pre-gain into the wet path with a
   soft saturation at BBD level (tanh knee scaled so centre ≈ clean, max ≈
   vintage grit + hiss rise). Keep a small post makeup so centre LEVEL is
   unity-ish. Peak-LED behaviour is UI, skip in DSP.
4. Add gentle pre-emphasis shelf (~+6 dB above 1–3 kHz) into the wet write and
   keep the post LP; together they give the hiss-vs-brightness balance.
5. Optional noise-gate-on-wet at low levels (the Klein "noise killer") —
   low priority vs items 1–3.

---

### Boss CE-2 — `CE2` (`NIMB_FX_CE2`, MF_DELAY)

#### Original

- **BBD:** MN3007 **1024 stages** + MN3101 clock; TL022-class LFO (Schmitt
  square → integrator triangle), µPC4558 input/output. Chip capability
  5.12–51.2 ms at 10–100 kHz clock (`t = N/2f`); the pedal operates at the fast
  end — reported measured delay ~4–6 ms (early) / 5–8 ms (later), i.e. clock
  ~65–128 kHz. Treat those ms figures as reputable-but-secondary (no Boss spec);
  the 5–8 ms operating region is corroborated by multiple circuit analyses.
- **Standard BBD-example topology:** input conditioning/pre-emphasis, BBD,
  post-filter reconstruction, dry+wet summed to mono out. No feedback path in
  the chorus sense (nothing labelled resonance; regen is not a feature).
- **LFO:** triangle (the CE-2 is the textbook triangle-LFO chorus — constant
  pitch-glide slopes, sudden direction changes). RATE sets the square-wave
  frequency into the integrator (~0.8–8 Hz commonly reported; Boss publishes no
  numeric range), DEPTH scales LFO amplitude into the clock.
- Two knobs only, no level control: fixed dry/wet sum, with the well-known
  slight level/tonal shift when engaged. S/N ≥90 dB (IHF-A) claimed.

Sources:
- ElectroSmash CE-2 analysis (MN3007/MN3101/TL022 parts, triangle LFO architecture): https://www.electrosmash.com/boss-ce-2-analysis (mirror: https://electrosmash.mas-effects.com/boss-ce-2-analysis.html)
- MN3007 datasheet summary (1024 stages, 5.12–51.2 ms, 10–100 kHz): https://electrosmash.mas-effects.com/mn3007-bucket-brigade-devices.html
- Anasounds CE-2 breakdown (Schmitt + integrator measurements; notes R45 mod for faster rates): https://anasounds.com/working-analog-chorus-effect-boss-ce2
- Hobby-hour CE-2 schematic/spec (470 kΩ in, S/N >90 dB): https://www.hobby-hour.com/electronics/s/boss-ce2-chorus-schematic.php

#### Controls

- **RATE** — triangle LFO frequency (≈0.8–8 Hz reported range; unpublished by Boss).
- **DEPTH** — clock swing amplitude. There is no mix, level, or feedback control.

#### Quirks

- Fixed mix means the comb depth is the effect: at high depth the notorious
  midrange scoop/notch behaviour appears — the CE-2's brighter, more nasal
  colour versus the CE-1's glassiness comes from operating point and filters,
  not from a different algorithm.
- Triangle LFO = only two pitch-glide directions; depth max + fast rate goes
  seasick quickly in cents terms (slope law), which is the CE-2's party trick.

#### Our DSP now

`engine.c:1900-1903`: rate 0.1–10 Hz linear, depth = u, mix fixed 0.55,
base 720→522 samples = **16.3 ms**, sweep ±220 samples = **±6.9 ms**,
feedback `extra = 0.12`, tone 0.35 (wet LP ≈ 6.0 kHz).

- Base is ~2–3× the reported operating delay and swing ~4–5× too wide:
  at depth 1, 5 Hz the deviation is ≈ **+223/−256 cents**; a CE-2 at ±1.5 ms,
  5 Hz is ≈ ±51 cents. Ours is a pitch-wobble instrument; the original is a
  chorus with a wobble available at extremes.
- **Phantom feedback 0.12** adds comb resonance the CE-2 does not have
  (audible as ringing on sustained notes; also shifts loop behaviour in the
  no-input board).
- Mix 0.55 crossfade ≈ fixed-sum behaviour, acceptable approximation, but the
  dry component should be unity with wet ≈ equal (see cross-cutting law).
- Triangle LFO is correct; rate law linear vs the pot/integrator law.

#### Upgrade path

1. Base → ~6 ms (≈192 samples), sweep → ±1.2–1.8 ms (±38–58 samples) at depth
   max, so depth=1/rate=5 Hz lands ≈ ±40–60 cents. Keep triangle.
2. `extra` → 0 (kill phantom regen).
3. Rate law: map knob to ~0.7–8 Hz with a log-ish taper so the first half of
   travel covers the musical chorus rates.
4. Mix: dry unity + wet ≈ 0.8–1.0 fixed (no knob change needed — just the law).
5. Optional CE-2 "brightness": slightly higher wet LP corner than CE-1
   (tone ~0.5) + mild pre-emphasis — captures CE-1-vs-CE-2 colour difference
   cheaply.

---

### Boss CE-5 Chorus Ensemble — `CE5` (`NIMB_FX_CE5`, MF_DELAY)

#### Original

- **Two distinct pedals share the name.** CE-5 (1991–Oct 2001, "pink label"):
  analogue, **MN3007 + MN3101** BBD, essentially CE-2/CE-3 circuitry plus
  E.LEVEL and wet-path filters. CE-5A (from Oct 2001): completely restructured
  **digital** (SMD, DSP-based drop-in BBD replacement) — cleaner, brighter,
  no BBD bandwidth collapse, audibly unlike the analogue pedal despite the
  same enclosure and knobs. A faithful model must choose; the analogue unit is
  the one in this catalogue's BBD family and the widely preferred version.
- **Controls:** E.LEVEL (wet level), RATE, DEPTH, and a nested dual-concentric
  FILTER knob: **HIGH FILTER** and **LOW FILTER** control the treble/bass of
  the *effect (wet) sound only* — they band-limit the chorus voice, they are
  not an overall tone control. (Manual: "adjust the tone of the effect sound".)
- **Stereo system ("dimensional space chorus"):** one modulated voice only.
  OUTPUT A (MONO) = dry+wet when B unused; with B connected, A = wet only and
  **B = dry only**. The stereo image comes from dry-vs-wet separation across
  two amps, not from two modulated voices. Lowering E.LEVEL/filters shifts the
  image toward the dry (B) side — documented behaviour.
- Specs (service notes): 1 MΩ in, -93 dBm residual noise (filters centred),
  pots DEPTH/RATE/E.LEVEL 50kA×2+250kC class, FILTER-HIGH 250kC, FILTER-LOW 100kB.

Sources:
- CE-5 Service Notes (panel, pots, S/N): https://manuals.plus/m/20752b270bc27b9b0ee8f2309e2ef03a8233fcd88601392c6d6a3e8a9bcc0369
- CE-5(T) Service Notes PDF (circuit board/filter trims): https://stompboxelectronics.com/wp-content/uploads/2023/01/BOSS-CE5_A_ServiceNotes.pdf
- CE-5 manual excerpts (filters shape the effect sound; Output B = dry only; dimensional system): https://klassikashop.ru/upload/iblock/0de/0de9d9894ea870702646dedbac04463e.pdf
- Analogue-vs-digital CE-5 history (pre-Oct-2001 MN3007, CE-5A digital): https://fr.audiofanzine.com/chorus-guitare/boss/ce-5 and https://www.tdpri.com/threads/boss-ce-5-analog-version-very-nice.377253

#### Controls

- **E.LEVEL** — wet level (0 = dry only).
- **RATE / DEPTH** — as CE-2 (Boss publishes no numeric ranges; CE-2-class
  rates are the reasonable model).
- **HIGH FILTER** — wet-path treble cutoff (CCW = more cut).
- **LOW FILTER** — wet-path bass cutoff (CCW = more cut / thinner chorus).

#### Quirks

- The filters make the CE-5 famous on bass: cut the low filter and the chorus
  shimmers on top without muddying fundamentals — the wet voice is band-limited
  while dry stays full-range (only possible because filters are wet-only).
- "Free vibrato" trick: Output A wet-only + E.LEVEL max ≈ vibrato, with a
  level drop unless compensated — a routing artefact of the dimensional system.

#### Our DSP now

`engine.c:1909-1912`: `drive = u(E.LEVEL)`, rate 0.1–10 Hz, depth = u,
`tone = 0.5·(uHIGH + uLOW)`, mix fixed 0.55, base 820→595 = **18.6 ms**,
sweep ±240 = **±7.5 ms**, feedback 0.18; post-mix gain `0.55 + 0.45·drive`
(`engine.c:2308`).

- **HIGH and LOW FILTER are averaged into one wet LP corner** — both knobs
  brighten/darken together. The LOW knob cannot high-pass the wet voice, so
  the CE-5's signature bass trick is impossible. (Credit where due: the LP
  does sit on the wet tap `dl`, so at least dry stays unfiltered by it.)
- **E.LEVEL scales the total output** (dry included) by 0.55…1.0 — at minimum
  the whole signal drops 45% instead of the wet voice fading against unity dry.
- Base/swing again ~3×/4× too large (18.6 ms, ±7.5 ms; at 5 Hz ≈ ±240 cents).
- Phantom feedback 0.18 (CE-5 analogue has none either).
- Stereo concept inverted: ours modulates both sides identically; the original
  puts dry on one side and wet on the other.

#### Upgrade path

1. **Split the filters onto the wet path:** HIGH → wet LP corner
   (~1.5–14 kHz), LOW → wet HP corner (~40–400 Hz). Independent, as labelled.
   This is a five-line change with an outsized identity payoff.
2. **E.LEVEL as wet gain** against unity dry (`y = x + level·dl`), level
   0…~1.3 with centre ≈ 0.7–1.0.
3. Rescale base/swing to CE-2 territory (~6 ms centre, ±1.5 ms swing), kill
   phantom feedback.
4. Decide the stereo story explicitly: true-stereo insert options are
   (a) both-sides chorus (modern convenience, not faithful) or
   (b) L = dry, R = wet dimensional split (faithful, surprising). Recommend
   (a) as default for a stereo insert with (b) documented — but note the
   current code does (a) with an identical-phase bug that should at least get
   the CE-3-style opposite-phase stereo chorus treatment if (a) is kept.

---

### Electro-Harmonix Electric Mistress flanger — `DEM` (`NIMB_FX_DEM`, MF_DELAY)

#### Original

- **BBD:** Reticon **SAD1024 dual 512-stage** (V1–V3, 1976–1981); later versions
  RD5106A. In the Mistress the two 512 sections run effectively in parallel for
  the same delay with improved performance (per Metzger's Mistress analysis);
  chip capability 0.34–340 ms is irrelevant — the pedal operates as a flanger
  at roughly **0.7–10 ms** sweep territory (commonly cited; some sources say
  up to ~20 ms extremes — unpublished by EHX, treat 1–10 ms as the design core).
  SAD1024's appeal for flanging is its fast clocking (low input capacitance):
  512 stages at 1 ms needs 256 kHz clock.
- **No MANUAL knob.** The centre/bottom of the sweep is set by **RANGE**, which
  sets the lower limit of the flange sweep. There is no independent centre-delay
  control (unlike BF-3 MANUAL) — RANGE *is* the manual control, active in both
  modes below.
- **COLOR** — intensity/feedback/resonance. The pedal is factory-trimmed
  (FEEDBACK trim) to just before oscillation at COLOR/RANGE max; COLOR turning
  up drives the comb toward ringing/self-oscillation. EHX manual warns noise/
  oscillation at high COLOR is normal.
- **RATE** — LFO speed, from very slow sweeps to vibrato-like fast modulation
  (EHX publishes no Hz figures).
- **FILTER MATRIX switch** — disconnects the LFO, **freezing the delay at the
  RANGE-set value**: a static resonant comb ("matrix of filters") whose peaks
  are tuned by RANGE and emphasized by COLOR. RATE is inert in this mode.
  This is a *freeze*, not a waveform change.
- Two 9 V batteries / 18 V supply; BIAS trim sets minimum distortion at the
  BBD input and FEEDBACK trim sets the oscillation threshold (alignment
  procedure is documented in detail by Metzger).

Sources:
- EHX Deluxe Electric Mistress manual (COLOR/RANGE/RATE/FILTER MATRIX definitions, freeze behaviour): https://www.ehx.com/wp-content/uploads/2021/01/deluxe-electric-mistress-manual.pdf
- EHX product page (control definitions): https://www.ehx.com/products/deluxe-electric-mistress-xo
- Metzger Mistress pages (SAD1024 as 2×512 parallel, delay arithmetic, alignment/BIAS/FEEDBACK trims): http://www.metzgerralf.de/elekt/stomp/mistress/bbd.shtml and http://www.metzgerralf.de/elekt/stomp/mistress/align.shtml
- Guitar World Mistress feature (flanger 0.7–10 ms framing, no MANUAL knob, FILTER MATRIX = frozen comb tuned by RANGE): https://www.guitarworld.com/features/electro-harmonix-electric-mistress-flanger-pedal
- SAD1024 datasheet (dual 512, 1.5 kHz–1.5 MHz clock, S/N >70 dB): http://www.geofex.com/sad1024.htm

#### Controls

- **COLOR** — feedback intensity/resonance (to the edge of oscillation).
- **RANGE** — lower limit of sweep / frozen delay in FILTER MATRIX.
- **RATE** — LFO speed (inert in FILTER MATRIX).
- **FILTER MATRIX** — switch: flange (LFO on) vs frozen comb (LFO off).

#### Quirks

- The frozen MATRIX comb at high COLOR rings like a tuned resonator bank —
  the pedal's studio-trick sound (vocal/metallic formants).
- Sweep bottom is not zero-crossing: the "jet" notches never fully collapse
  to DC cancellation; RANGE sets how low they reach.
- Unit-to-unit feedback threshold variance is notorious (hence the trim).

#### Our DSP now

Panel: COLOR, RANGE, RATE, FILTER MATRIX (`engine.c:1046`).
Config (`engine.c:1904-1908`): `tone = u0(COLOR)`, `rate = 0.05+19.95·u1(RANGE)`,
`depth = u2(RATE)`, `shape = FM?1:0`, mix 0.60, base 200→145 = **4.54 ms**,
sweep ±120 = ±3.75 ms, **feedback fixed 0.50**.

- **The control mapping is scrambled relative to the hardware:**
  COLOR drives only the wet LP tone (1200 Hz…15 kHz darkness) and does
  **nothing** to feedback — the one law COLOR exists for. RANGE sets LFO
  *rate*; RATE sets sweep *depth*. A player turning the labelled knobs gets a
  working flanger whose knobs each do a different pedal's job.
- **FILTER MATRIX is wrong in kind:** `shape 1` selects a sawtooth ramp LFO
  (`mod_lfo`: `ph·2−1`, `engine.c:2015`), so MATRIX-on sweeps continuously
  0.05–20 Hz (rate from the RANGE knob!) through the ±3.75 ms window instead
  of freezing. The frozen-comb sound — the Mistress's signature trick — is
  unreachable.
- Fixed feedback 0.50 sits permanently in the softclip region (`extra>0.4`,
  `engine.c:2301`), so resonance is always partly saturated-gritty, at a level
  the player cannot change. Base/sweep numbers (4.5 ms ± 3.75 ms·depth) are
  accidentally in the flanger ballpark, which is why it still sounds flange-y.
- Sawtooth only appears in MATRIX mode; normal flange LFO is triangle
  (plausible; EHX LFO waveform unpublished).

#### Upgrade path

1. **Remap to the hardware laws (do first, it's free):**
   COLOR → feedback `extra` 0…~0.95 with the softclip threshold following
   resonance level (clean digital-style regen until near oscillation);
   RANGE → base delay / sweep bottom: `pos = rangeDelay + depthCurve·lfo`,
   rangeDelay ≈ 0.7…8 ms by knob;
   RATE → LFO rate (log law, ~0.05–12 Hz).
2. **FILTER MATRIX = freeze:** when FM on, output delay = RANGE value exactly,
   LFO disconnected, COLOR still controls feedback. One `if` in process;
   the single most identity-defining fix in this cluster after VB-2 wet-only.
3. Keep mix ≈ 0.5–0.6 crossfade (Mistress dry/wet sum is roughly equal; the
   crossfade law is least wrong here).
4. Optional: gentle BBD-style HF loss at short delays (SAD1024 is bright;
   current tone-LP behaviour can stay as the COLOR→tone mapping is removed).

---

### Boss BF-3 flanger — `BF3_STD / BF3_ULTRA / BF3_GATEPAN` (MF_DELAY)

#### Original

- **Digital** flanger (2001), not BBD. Factory specs: **delay time
  0.3–14.4 ms (GUITAR IN) / 0.3–6.3 ms (BASS IN); LFO speed 100 ms–18 s per
  cycle (10 Hz – 0.056 Hz)**; residual noise −95 dBu. Separate guitar/bass
  inputs exist precisely to cap maximum delay for bass.
- **Controls:** MODE, RATE, DEPTH, and a dual-concentric RES(outer)/MANUAL(inner):
  **RES** = resonance/feedback amount; **MANUAL** = centre frequency (delay)
  of the sweep — and per the manual, MANUAL has **no effect with DEPTH fully
  clockwise** (sweep is then full-range regardless of centre).
- **Modes:**
  - *STANDARD* — normal flanger.
  - *ULTRA* — stronger flanger than STANDARD (deeper/wider effect; Boss's
    description, internals unpublished).
  - *GATE/PAN* — mono: radical rhythmic volume gating added to the flanging
    ("gate flanger"/slicer); stereo: output alternately panned L/R, a rotating
    flanger. The gate/pan is locked to the RATE LFO.
  - *MOMENTARY* (not in our catalogue slots) — effect only while pedal held,
    STANDARD tone starting at the low end; no tap tempo in this mode.
- **Tap tempo** sets RATE (except MOMENTARY). Stereo outputs are independent
  flanger voices in the normal modes (the width is the point of BF-3).

Sources:
- BF-3 Owner's Manual (RES/DEPTH/MANUAL law incl. "MANUAL no function at DEPTH max", mode definitions): https://static.roland.com/assets/media/pdf/BF-3_eng01_W.pdf
- BF-3 Service Notes (delay 0.3–14.4/6.3 ms, LFO 100 ms–18 s): https://www.synfo.nl/servicemanuals/Boss/BOSS_BF-3_SERVICE_NOTES.pdf
- Boss BF-3 product page (ULTRA/GATE-PAN/MOMENTARY): https://www.boss.info/au/products/bf-3/articles

#### Controls

- **RATE** — LFO speed, 0.056–10 Hz (period law from spec above).
- **DEPTH** — sweep depth; at max it overrides MANUAL.
- **RES** — feedback/resonance.
- **MANUAL** — sweep centre delay (dead at DEPTH max).
- **MODE** — STD / ULTRA / GATE-PAN (+ MOMENTARY on hardware).

#### Quirks

- GATE/PAN in mono is an amplitude effect, in stereo a pan effect — same
  mode, configuration-dependent law. A mono-insert emulation still needs the
  amplitude gate to be faithful.
- ULTRA's extra depth interacts with RES to self-oscillate readily; the
  "stronger" description understates how violent max settings get.

#### Our DSP now

`engine.c:1856-1871`, shapes/params: STD base 260→189 = 5.9 ms, sweep ±90 =
±2.81 ms·depth; ULTRA base 170→123 = 3.85 ms, sweep ±130 = ±4.06 ms,
depth×1.3; GATEPAN base 320→232 = 7.26 ms, sweep ±110, `shape 3` (step LFO).
MANUAL: `moff = drive·300` samples = ±150 samples = ±4.69 ms
(`engine.c:2268-2269`). Rates 0.1–10 Hz linear. Feedback 0.15–0.70 (STD),
0.30–0.80 (ULTRA), 0.20–0.55 (GATEPAN). Mix fixed 0.55.

- **GATEPAN has no gate and no pan.** `shape 3` quantises the *delay LFO* to a
  4-step staircase (−1,0,+1,0) — flanger steps, not amplitude gating.
  `mod_process` MF_DELAY applies no amplitude modulation for BF-3 (the only
  AM in the branch is rotary, `engine.c:2297-2298`), and L/R phases are
  identical (cross-cutting note 1), so stereo pan is structurally impossible.
  GATEPAN is currently "STD with a stepping LFO and a longer base".
- **MANUAL law partially right, range wrong-scaled:** ±4.69 ms recentring
  around a 5.9 ms base is a large fraction of the real 0.3–14.4 ms span and
  can push STD reads toward zero/negative ages (clamped at 1 sample,
  `engine.c:2285`) at extremes. The DEPTH-max-kills-MANUAL law is not modelled.
- Bases/sweeps are in the right universe for a flanger (unlike the choruses)
  — STD notch range at depth 1: 3.1–8.7 ms + MANUAL shift. ULTRA's base+sweep
  can go near-zero/negative (3.85 ± 4.06·1.3·depth) — clamp handles it, but
  through-zero behaviour is accidental, not the documented ULTRA law.
- Rate law linear 0.1–10 Hz vs real 0.056–10 Hz period law; the slow
  half of real BF-3 travel (2–18 s sweeps) is unreachable.
- Feedback softclip >0.4 adds grit the clean digital original doesn't have;
  at RES max (0.7–0.8) our resonance is saturated where the real one rings
  cleanly toward oscillation.

#### Upgrade path

1. **Implement GATE/PAN properly:** amplitude law `g(θ)` from the same LFO
   phase: mono = wet/dry sum gated by `1 − depthAmt·gateShape(θ)`;
   stereo = complementary L/R gains `pan(θ)`, `1−pan(θ)` (needs per-side
   phase support — see cross-cutting fix 1; in a true-stereo insert pan is
   *the* behaviour). Depth knob should scale gate/pan amount in this mode.
2. **MANUAL as centre with the DEPTH-max override:** `centre = manualDelay`,
   `pos = centre + lfo·depth·halfRange`, and when DEPTH→max, centre influence
   fades to full-range as documented. Map MANUAL across ~0.5–10 ms (log).
3. **Rate period law:** knob → period 18 s…100 ms (log), matching spec.
4. ULTRA: define explicitly — wider sweep multiplier with base shifted so
   ages stay >0.3 ms; keep RES behaviour linear (move softclip threshold up
   for BF-3: digital regen should ring cleanly).
5. STD/ULTRA stereo: give L/R opposite-phase LFOs option (BF-3 stereo flange
   width) once per-side phase exists.

---

### Boss VB-2 / VB-2W vibrato — `VB2STD`, `VB2CUS` (MF_DELAY)

#### Original

- **All-analogue BBD vibrato** (VB-2 1982; VB-2W Waza Craft reissue). True
  pitch vibrato: **100% wet modulated delay, no dry signal** — the defining
  law. Boss/VB-2W documentation confirms the BBD line; the original service
  material cites **~4 ms delay at DEPTH minimum** (via service-manual
  reporting; medium confidence, but consistent with BBD vibrato practice).
  Boss publishes no cent-depth figure.
- **RATE / DEPTH / RISE TIME:** RATE sets LFO speed; DEPTH sets swing
  (pitch deviation via the slope law — with a ~4 ms centre and plausible
  ±0.5–1.5 ms swings at musical rates, deviations reach the famous
  seasick ±50–150 cents — formula in the intro lets this be tuned honestly);
  **RISE TIME** controls how quickly vibrato *reaches full depth* after
  engaging (and, in unlatch use, fades in while held).
- **VB-2W STANDARD/CUSTOM switch:** STANDARD = faithful VB-2 voice;
  **CUSTOM** = "totally new vibrato sound with unique filter wave" —
  deeper, darker, more intense (Premier Guitar's measured description; the
  "filter wave" is a shaped/filtered LFO, not a sawtooth).
- **MODE knob (VB-2W):** LATCH (normal on/off, BBD stays in path) /
  UNLATCH (momentary: active only while held) / BYPASS (BBD *removed* from
  the signal path when off — no BBD colouring/latency in bypass). VB-2W also
  adds a DEPTH expression jack (not modelled in our panel).
- Original VB-2 has the latch/unlatch behaviour built around its FET
  footswitch; RISE TIME interacts with unlatch fades.

Sources:
- Boss VB-2W product page (Standard/Custom, filter wave, BBD line, RISE TIME, LATCH/UNLATCH/BYPASS): https://www.boss.info/global/products/vb-2w
- Premier Guitar VB-2W review (Custom = deeper/darker/more intense; mode behaviour): https://www.premierguitar.com/gear/boss-vb-2w-waza-craft-vibrato-review
- VB-2 Owner's Manual (RATE/DEPTH/RISE TIME definitions): http://cdn.roland.com/assets/media/pdf/VB-2_OM.pdf
- Service-manual 4 ms-at-depth-min datum (secondary reporting): https://www.madbeanpedals.com/forum/index.php?topic=31072.0

#### Controls

- **RATE** — vibrato LFO rate.
- **DEPTH** — swing amplitude (≈ pitch deviation).
- **RISE TIME** — fade-in time constant to full depth on engage/hold.
- **MODE** — latch / unlatch(momentary) / bypass-BBD-out (VB-2W); our panel's
  MODE is the stored form of this switch.
- **STANDARD/CUSTOM** — our two slots: STD = original voice, CUS = filter-wave voice.

#### Quirks

- Wet-only means any dry leak destroys the illusion instantly (chorus ≠ vibrato).
- RISE TIME is expressive: slow rise on long notes is the VB-2's signature
  vocal-like swell; instant rise is the surf/rockabilly stab.
- BYPASS mode changes the *off* sound (BBD colour in/out) — audible in a
  feedback board context as a timbre step when toggling.

#### Our DSP now

Shared else-branch (`engine.c:1925-1933`): rate 0.05–10 Hz, depth = u,
`drive = 0.4 + 0.6·u(RISE)` (**stored, never used in process** — verify:
`drive` in MF_DELAY process is consumed only by BF-3 MANUAL offset and
CE1/CE5 post-gains), STD shape 0 (triangle), CUS shape 1 (sawtooth),
mix = MODE==0 ? 0.55 : 0.45, base 650→472 = **14.7 ms**, sweep ±170 =
±5.31 ms, feedback 0.10, tone 0.60.

- **It is a chorus, not a vibrato:** 45–55% dry remains in all settings.
  This is the clearest single-law error in the cluster. (MODE knob merely
  nudges the mix 0.55↔0.45; latch/unlatch/bypass do not exist.)
- **RISE TIME is a dead knob** — no envelope state is driven by it.
- **Base/swing too large:** 14.7 ms ± 5.31 ms at depth 1 gives ≈ ±175 cents
  at 5 Hz — in the right "seasick" territory by accident, but from a centre
  3.7× too long (notch/comb colour wrong, latency wrong) and a swing law that
  ties deviation to rate far more violently than the original's clock swing.
- **CUSTOM as sawtooth LFO** (`ph·2−1`): constant one-direction glide with a
  wrap discontinuity each cycle. The real Custom is a filtered wave form —
  deeper/darker, not a ramp. Triangle (STD) is also not ideal (VB-2 LFO is
  closer to a rounded triangle/sine), but sawtooth is the wrong family.
- Phantom feedback 0.10 (BBD vibrato lines have no regen path).

#### Upgrade path

1. **Wet-only law (non-negotiable):** `y = dl` (with a hard bypass state for
   BYPASS mode). MODE knob: latch = normal wet; unlatch = wet only while a
   hold state is active (default held for presets, as with GLT); bypass =
   true bypass when off (already the insert bypass path — just don't add tails).
2. **Wire RISE TIME:** per-side envelope state `env += k·(target−env)`,
   `k` from RISE knob (fast ≈ instant … slow ≈ 1–3 s), target = engaged?
   depth : 0, multiplying swing (`vd = depth·env`). Unlatch hold/release uses
   the same env.
3. **Rescale:** centre ≈ 4 ms (128 samples), swing ±(0…1.2 ms) by DEPTH×env,
   rate law log ~0.3–10 Hz (Boss unpublished; musical range). Cents then land
   where the formula says for the chosen swing.
4. **CUSTOM:** replace sawtooth with a low-pass-filtered triangle/sine LFO
   (+small extra swing, darker wet LP) — "filter wave" implemented literally.
5. Feedback → 0.

---

### Line 6 M13 Tri-Chorus — `L6_TRICHR` (MF_DELAY)

#### Original

- Line 6 model based on the **Songbird/DyTronics (Dytronics) Tri-Stereo Chorus**:
  **three independent BBD chorus circuits (Left / Centre / Right), three delay
  lines**, described by Line 6 as working off multiple LFOs (the M13 manual says
  "3 chorus circuits working off of 12 LFOs and 3 delay lines" — phrasing from
  the manual; the Dytronics original is documented as per-channel LFOs with a
  Preset section (slow sine + faster sine vibrato layer) and a Manual section
  (per-channel waveforms)). Key point for emulation: the three voices are
  **not phase-locked copies** — independent LFO phase/waveform per channel is
  the lushness mechanism, and the channels are routed L/C/R.
- **M13/M9/MM4 control set (what our panel mirrors):** SPEED (Knob 1),
  DEPTH 1/2/3 = depth of circuit 1/2/3 (Knobs 2–4), MIX (Knob 5, 0% dry →
  100% wet). MM4 mapping: DEPTH/TWEAK/TWEEZ = circuit 1/2/3 depths.

Sources:
- Line 6 M13 Advanced Guide / FX Parameters (Tri Chorus knobs, DyTronics basis, 3 circuits/delay lines): https://line6.com/data/l/0a060072cc7048a35c3ac3ebf/application/pdf/M13%20Advanced%20Users%20Guide%20(Rev%20C)%20-%20English.pdf and https://line6.com/data/6/0a060b316ac34f0593fabe278/application/pdf/M13/M9/M5%20FX%20Parameters%20-%20English%20(%20Rev%20B%20).pdf
- UAD Dytronics Tri-Stereo Chorus (L/C/R BBD lines, per-channel LFOs, Preset slow+faster sine layers): https://www.uaudio.com/uad-plugins/delay-modulation/dytronics-tri-stereo-chorus.html and manual https://media.uaudio.com/support/manuals/dd/Dytronics%20Tri-Stereo%20Chorus%20Manual.pdf

#### Controls

- **SPEED** — chorus LFO rate.
- **DEPTH 1/2/3** — per-circuit modulation depth.
- **MIX** — dry↔wet.

#### Quirks

- With depths unequal, beats between voices create slow stereo breathing that
  no single-LFO multi-tap can imitate — the voices drift against each other.
- Centre voice anchors mono compatibility; L/R voices carry the width.

#### Our DSP now

`engine.c:1873-1879`: rate 0.1–10 Hz, `stages=3`, per-voice depths
`a[] = u1,u2,u3`, offsets `b[] = 0,+130,−110` samples, base 760→551 = 17.2 ms,
sweep ±200 samples = ±6.25 ms, feedback 0.15, mix = u4. All voices summed and
averaged (`dl = sum/voices`, `engine.c:2294`) from **one LFO value** in mono
per side.

- **One LFO for three voices:** offsets give static comb separation
  (voices at 17.2 / 21.3 / 13.8 ms) but no inter-voice drift — the defining
  Tri-Chorus motion is missing. L/R routing absent (identical mix both sides).
- **Depth-minimum bug:** voice depth is `a[v] > 0 ? a[v] : g->depth`
  (`engine.c:2279`). A DEPTH knob at exact minimum (u = 0) falls back to the
  *average* depth — turning a voice fully down leaves it modulated at the
  mean depth. Must fix with a per-voice "has explicit depth" distinction.
- Base/swing again chorus-oversized (±6.25 ms; ≈±180 cents at 5 Hz depth 1).
- Phantom feedback 0.15.

#### Upgrade path

1. **Per-voice LFO phase** (120°-ish offsets minimum; ideally independent
   phases seeded per voice — `phase2` infrastructure exists, add phase3/4 or
   per-voice phase array). Even fixed phase offsets transform the motion.
2. **Route voices:** in true-stereo, voice→pan (L→left, C→centre/both,
   R→right) instead of mono sum; mono fold-down still works via the insert sum.
3. Fix the depth-min fallback (store explicit per-voice depth incl. zero).
4. Rescale: centres ~10–18 ms are plausible for tri-chorus voices — keep base
   near current but cut swing to ±1–2 ms per voice; kill feedback.
5. Optional second layer (Preset slow sine + fast vibrato sine summed into
   each voice's LFO) — documented Dytronics behaviour, cheap to add once
   per-voice phases exist.

---

### Line 6 M13 Dimension — `L6_DIM` (MF_DELAY)

#### Original

- Line 6 model based on the **Roland Dimension D (SDD-320)**. Line 6's own
  description: "two separate delay lines working off the same oscillator…
  panned between the stereo outputs." Circuit analyses add the crucial detail:
  the two channels' sweeps run in **opposite directions** (movement without
  obvious pitch waver), modulation is shallow and slow, and the **direct
  signal is EQ'd complementarily** so overall brightness/bass barely change
  when the effect engages. Each channel used a 1024-stage MN3007-class line
  (UA/Tonalux analyses) — comparatively long centres are by design.
- **Four buttons are presets, not voices.** Documented mode list (Roland's own
  later manuals): **1, 2, 3, 4, 1+4, 2+4, 3+4**. Buttons 1–3 are increasing
  intensity presets (rate/depth combinations, no continuous controls);
  **button 4 is a wet-level boost** that only works combined with 1–3
  (measured on originals by Arturia). There is no RATE knob on the hardware;
  Line 6 exposes the buttons as SWITCH 1–4 + MIX on M13.

Sources:
- Line 6 M13 FX Parameters (Dimension description, switches + MIX): https://line6.com/data/6/0a060b316ac34f0593fabe278/application/pdf/M13/M9/M5%20FX%20Parameters%20-%20English%20(%20Rev%20B%20).pdf
- Roland SH-4d/JX-08 manuals (SDD-320 modes 1,2,3,4,1+4,2+4,3+4): https://static.roland.com/manuals/sh-4d/eng/68126346.html
- Arturia Chorus Dimension-D manual (button 4 = wet boost, measured behaviour): https://dl.arturia.net/products/chorus-dimension-d/manual/chorus-dimension-d_Manual_1_1_EN.pdf
- UA WebZine Dimension D analysis (complementary dry EQ, opposite sweep directions, 1024-stage lines): https://web.archive.org/web/20240521095410/https://www.uaudio.com/webzine/2004/september/text/content4.html

#### Controls

- **SWITCH 1–4** — preset buttons (1/2/3 intensity; 4 = wet boost modifier).
- **MIX** — dry↔wet (Line 6 addition; hardware has none).

#### Quirks

- "Mode 0" (no buttons) is a real, subtle state — near-transparent spatial
  glue from the complementary EQ alone.
- All-buttons is not "maximum voices"; invalid combinations collapse to
  documented modes. Switch *count* encodes nothing by itself.

#### Our DSP now

`engine.c:1892-1898`: `stages = 1 + count(SWITCH>0)` (1…5, then capped at 4
voices in process, `engine.c:2276`), fixed rate 0.6 Hz, fixed depth 0.55,
offsets `0,+90,−70,+140`, base 880→639 = 19.9 ms, sweep ±120·0.55 ≈ ±2.06 ms,
feedback 0.10, mix = u4. All taps share one LFO phase, summed mono per side.

- **Switches-as-voice-count is a different instrument.** Pressing more
  switches adds taps (and the 5th is silently dropped by the voice cap) —
  whereas the hardware changes (rate, depth, wet boost) preset-wise.
  E.g. switches 1+2+3+4 (full boost, a defined mode) becomes 4 taps
  (capped), and 4-alone (invalid/no-op-ish on hardware) becomes 2 taps.
- No opposite-direction L/R sweep (identical phase both sides) — the
  Dimension's width mechanism is absent; width currently comes only from
  static tap offsets summed identically into both ears.
- No complementary dry EQ; engaging the effect shifts tone (the thing the
  original was designed to avoid).
- The shallow-slow part is accidentally right: ±2.06 ms at 0.6 Hz ≈ ±8.5 cents
  — genuinely Dimension-like deviation magnitude, at a 19.9 ms centre that is
  plausible for 1024-stage lines. Keep those numbers; fix the structure.

#### Upgrade path

1. **Preset table:** decode switch mask → (rate, depth, wetBoost) with the
   documented modes 1/2/3 and 4-as-boost (1+4, 2+4, 3+4); mask 0 = bypass-ish
   subtle state. Rates/depths are slow/shallow — measured values are in the
   plugin manuals (UA/Arturia); approximate table is acceptable, document it.
2. **Opposite L/R sweep:** right side LFO inverted (phase +0.5) — needs the
   per-side phase support from cross-cutting fix 1; highest-value Dimension fix.
3. **Complementary dry EQ:** gentle fixed tilt/EQ difference between dry path
   (effect on) vs wet sum so engaged/disengaged tonality matches — approximate
   with a small shelf pair; subtlety is the point.
4. Mix law: keep Line 6 MIX as wet crossfade (that's the model's own law),
   default wet high.

---

### Line 6 Rotary Drum / Rotary Horn — `L6_ROTDUM`, `L6_ROTHRN` (MF_DELAY)

#### Original

- Line 6 M13 models (from the M13 advanced guide parameter table):
  **Rotary Drum** = SPEED, DEPTH, TONE, DRIVE, MIX;
  **Rotary Drm/Hrn** = SPEED, DEPTH, **HORN DEPTH**, DRIVE, MIX.
  (Line 6's related Roto-Machine pedal adds slow/fast speeds + ramp control —
  the M13 models simplify to a single SPEED; don't import Roto-Machine laws
  wholesale, but its drum/horn band split is the same physics.)
- **Leslie physics the models emulate:** Linkwitz-style crossover (~800 Hz–1 kHz
  class) sends lows to the rotating **drum** and highs to the rotating **horn**;
  separate motors run at **different speeds** (Leslie 122: horn ~400 rpm =
  6.7 Hz fast / ~50 rpm = 0.83 Hz slow; drum ~340 rpm = 5.7 Hz / ~40 rpm =
  0.67 Hz), with seconds-long ramp inertia between speeds. Each rotor produces
  **Doppler pitch shift** (horn fast ≈ ±38 cents peak by tangential-velocity
  arithmetic) **and** amplitude/directivity modulation **locked to the same
  rotor angle**, plus stereo movement as the horn mouth sweeps past the listener.
  Pitch-max and loudest occur together (approaching horn) — AM and FM are one
  phenomenon, phase-locked by construction.

Sources:
- Line 6 M13 Advanced Guide (Rotary Drum / Drm-Hrn knob lists): https://line6.com/data/l/0a060072cc7048a35c3ac3ebf/application/pdf/M13%20Advanced%20Users%20Guide%20(Rev%20C)%20-%20English.pdf
- Leslie speaker (122 speeds: horn 400/50 rpm, drum 340/40 rpm): https://en.wikipedia.org/wiki/Leslie_speaker
- Tonalux Leslie analysis (Doppler ±~38 cents at 400 rpm, AM+FM lock, slow-speed audibility): https://tonalux.org/blog/leslie-speaker-doppler-rotary-simulation

#### Controls

- **SPEED** — rotor rate (single-speed simplification on M13).
- **DEPTH** (drum and horn models) — modulation amount (Doppler ± AM depth).
- **HORN DEPTH** (Drm/Hrn model) — horn-band modulation amount, separate from drum.
- **TONE** (drum model) — brightness of the rotary voice.
- **DRIVE** — tube-amp grind before/around the rotary simulation.
- **MIX** — dry↔wet.

#### Quirks

- Drum and horn bands beating at *different* rates (5.7 vs 6.7 Hz fast) is
  audible as slow swirl interference — single-rate models miss it.
- Slow (chorale) speeds expose every modelling shortcut; fast speeds forgive.

#### Our DSP now

`engine.c:1880-1891`, process AM at `engine.c:2297-2298`: rate 0.1–10 Hz,
depth = u, tone ranges split by model (drum 0.15–0.60 LP, horn 0.45–1.0),
`drive = 0.5+0.5·uDRIVE` → feedback `0.12+0.25·drive` (0.245…0.37, never
reaching the 0.4 softclip — DRIVE therefore barely does anything audible),
mix = u4, base 620→449 = 14.0 ms, sweep ±150 = ±4.69 ms.

- **AM and FM are unlocked and at different rates:** pitch LFO is triangle at
  `rate` (phase); AM is `0.78 + 0.22·sin(2π·phase2)` where `phase2` advances
  at `rate·0.498` (`mod_tick`, `engine.c:2029`). The amplitude pulse runs at
  half the pitch rate and drifts through all phase relationships — the
  opposite of the rotor lock. AM depth is fixed ±22% regardless of DEPTH.
- **HORN DEPTH drives brightness, not horn depth** (p2 → tone range,
  `engine.c:1887-1888`): the labelled knob does not control the labelled thing.
- **No band split:** one full-range modulated delay in both models; drum/horn
  differ only by LP corner range. No separate drum/horn rates, no ramp
  inertia, no stereo counter-rotation (identical phases both sides).
- DRIVE is effectively a dead-ish knob (regen 0.25→0.37, no saturation path);
  DEPTH scales delay swing (±4.69 ms → up to ~±180 cents at 8 Hz) — far beyond
  Leslie Doppler (±38 cents horn-fast) at high rate/depth.
- Base 14 ms centre is chorus-like; rotary Doppler needs only a short
  predictive delay whose *variation* (±0.3–0.8 ms) makes the pitch law.

#### Upgrade path

1. **Lock AM to FM from one rotor phase:** `θ = 2π·phase`;
   `delay = D0 + depthMs·sin(θ)` (Doppler ≈ sine law),
   `gain = 1 − amDepth·(0.5 − 0.5·cos(θ + φ0))` with φ0 ≈ 0 (loudest ≈
   sharpest). Delete the `phase2` half-rate AM.
2. **Band split:** 2nd-order LP→drum path / HP→horn path at ~800 Hz, horn
   phase = θ·(hornRatio ≈ 1.15) for the beat effect; HORN DEPTH scales horn
   swing+AM only. ROTDUM = drum path emphasis, ROTHN = both (as labelled).
3. **Doppler-scale depth:** swing ±0.25 ms (slow) … ±1.0 ms (fast) →
   ±15…±45 cents; DEPTH scales swing and AM together (one physical knob).
4. **DRIVE as drive:** pre-rotary soft saturation (tanh with stored gain),
   not feedback. Cheap and immediately audible.
5. Ramp inertia: smooth `rate` toward target with a 1-pole (τ ≈ 0.5–2 s) —
   needed only if a slow/fast control is ever exposed; add the smoother now
   so SPEED tweaks behave rotor-like instead of zipper-stepping.

---

---

## 6. Phaser, tremolo, slicer, wah and filters

MXR/Boss/EHX phasers, Uni-Vibe, tremolo family, SL-2 Slicer, Cry Baby, Mu-Tron III, AW-2 and the native MODFLT (IDs 19, 58–64, 68–69, 79, 82–83, 89–92, 99, 102–105, 111).
### 1. MXR Phase 90 — `PHASE` (M101 / Script / '74 Vintage)

#### Original
Four first-order allpass stages (two notch pairs), op-amp stages with JFETs
as the voltage-variable resistors in the RC legs (Geofex, "Phase 45/90":
JFET drain-source resistance varied by the LFO). Vintage/script units use
hand-matched FETs on a hand-wired board; modern M101 is the same topology on
PCB (Dunlop '74 Vintage page: "hand-matched FETs … hand-wired circuit board"
for the reissue; M101 page for the standard pedal). The LFO is an op-amp
oscillator driving the FET gates; its waveform is not a clean sine/triangle
(it is smoothed/rounded by the FET control law), and the FET law itself
(Rds vs Vgs) is non-linear, which is part of the warm, vocal sweep. There is
a small fixed amount of feedback/resonance built in (not a panel control);
the mix is set for deep notches. Typical measured SPEED range is roughly
0.1 Hz to low-teens Hz depending on pot taper/unit (verify per unit); the
sweep covers roughly the low-hundreds Hz to several kHz.
Sources: https://www.jimdunlop.com/mxr-phase-90/ ·
https://www.jimdunlop.com/mxr-74-vintage-phase-90/ ·
http://www.geofex.com/Article_Folders/phasers/phase.html ·
https://ccrma.stanford.edu/~jos/pasp/Phasing.html

#### Controls
One knob: SPEED only (M101 panel; `FX_INFO` PHASE = `FXPN1("SPEED")`,
engine.c:976). Everything else (depth, feedback, mix, sweep floor/span) is
fixed by the circuit. No tap tempo, no expression, no depth control on
hardware.

#### Quirks
- **Script vs block vs LED boards.** Original script-logo units: no LED, no
  DC jack, battery only, hand-matched FETs. The Script-LED reissue
  (CSP101SL) adds LED + AC jack and is-voiced for "headroom and clarity …
  reduced midrange swell" (Dunlop). The block-logo M101 adds LED/jack on a
  PCB. The well-known "script mod" on block units alters the resistor
  associated with the LED supply path and audibly deepens/warms the sweep —
  i.e. board revision changes voicing, not just cosmetics. FET matching
  spread also means individual units differ in notch spacing/depth.
- **Level/midrange behaviour.** Deep notches and a slight midrange emphasis
  at the sweep extremes; sensitive to input level into the FET stages
  (soft saturation), and to supply voltage (sag changes sweep).
- No stereo, no tap, mild output loss at deep nulls.

#### Our DSP now
Dedicated path (not MF_PHASER): `phase_config` (engine.c:1374) —
`rate = 0.05·2^(5.3u)` ≈ **0.05–2.0 Hz** (×bpm/120 tap scalar), depth fixed
0.85, res fixed 0.08, floor 120 Hz, span log2(6000/120)=5.64 oct.
`phase_process` (engine.c:1394): triangle LFO; centre
`120·2^(u·span)` with `u=0.5+0.5·tri·0.85`; 4 stages staggered ±0.6 oct
(`off=(i−1.5)·0.40`); coefficients via tan-prewarp allpass
(`phase_ap_a`, engine.c:1348, fc clamped 30–7000), updated every 16 samples,
smoothed 0.25; feedback `x += 0.30·0.08·prev_out` ≈ **0.024**;
**wet = 0.30+0.55·0.85 ≈ 0.77**. Per-side state exists but both sides run
identical phase → dual-mono. Correct: 4 stages, one SPEED knob, NO-OPs truly
inert, triangle is closer than sine. Wrong/shallow: top rate (2 Hz max vs
hardware's fast swoosh), 77/23 mix (notches ≈ −11 dB instead of near-null),
near-zero feedback, no FET softness, no unit variation, tap scaling that
hardware does not have.

#### Upgrade path
1. Raise rate law to exponential ≈0.08–12 Hz (measure one unit/log pot;
   use `0.08·2^(7.2u)` as starting point) and remove `.tap` for PHASE
   (keep global tap for PH-3/SL-2/L6/native only).
2. Set mix to the hardware ratio: wet ≈0.5 of (dry+wet) path — i.e.
   `return 0.5·dry + 0.5·wet_stage_out` with stage makeup — so notches null.
   Keep a tiny fixed feedback (0.05–0.15 of stage-chain output into stage 1
   input, post-stage-2 tap like many MXR-era designs) instead of 0.024
   one-sample output feedback.
3. Add FET-stage softness: per-stage `tanh` drive ≈1.1–1.3 with the existing
   coefficient smoothing; add a fixed input high-pass (≈30–80 Hz) + slight
   mid lift to mimic coupling/headroom behaviour.
4. Voice knob is *not* a control: bake script voicing (current) as default;
   if a second slot is ever justified, make it the '74/script voicing
   (lower floor ≈100 Hz, deeper feedback), not a depth knob.
5. Optional per-strip detune (±2–3% floor) to reflect FET matching spread —
   the engine already detunes EQ per strip; do the same tiny spread here.

---

### 2. MXR Phase 45 — `PH45`

#### Original
The two-stage sibling: **2 allpass stages = one notch pair**, same JFET/op-amp
variable-resistor principle as the Phase 90 (Geofex explicitly: "the MXR
Phase 45 … has two phase delay stages, and only one notch"). Slower, wider,
more "vibrato-like" single sweep; less jet character. Single SPEED knob, no
other controls on the original (later reissues keep the one-knob format).
Typical rate range on the slow side (roughly 0.1–5 Hz class; unit-dependent).
Sources: http://www.geofex.com/Article_Folders/phasers/phase.html ·
https://en.wikipedia.org/wiki/Phaser_(effect)

#### Controls
SPEED only (engine `FX_INFO` PH45 = `FXPN1("SPEED")`, engine.c:1054).

#### Quirks
- Single notch sweeping wide is easily mistaken for chorus/vibrato at slow
  rates; notch depth is everything here (a shallow mix = almost no effect).
- Same FET-matching/unit-variation caveats as Phase 90; no LED on originals.

#### Our DSP now
MF_PHASER fallback branch (engine.c:1839-1844): stages=2 ✓, rate linear
0.1–7.9 Hz, depth fixed 0.85, tone(fixed res)=0.2, mix via generic
`wet=0.25+0.60·depth≈0.76`, floor 350 Hz, span 3.6 oct, stage stagger
0.12 oct. Floor (350 Hz) is high for a one-notch sweep — the notch never
reaches the low fundamentals that define the Phase 45 sound. Linear rate law
vs hardware log-taper pot. Tap scaling active (.tap=1) though hardware has
none.

#### Upgrade path
1. Lower floor to ≈120–180 Hz and widen span to ≈5 oct (one notch must sweep
   through the body of the note); keep 2 stages.
2. Exponential rate law ≈0.08–6 Hz; remove tap.
3. Fix mix to ≈50/50 dry/wet (full null at notch) independent of any depth
   concept — depth is fixed on hardware, so expose no depth scaling.
4. Same FET soft-clip as Phase 90 for family consistency.

---

### 3. MXR Phase 100 — `PH100`

#### Original
**Six allpass stages (three notch pairs)**, JFET/op-amp principle as above.
Panel: SPEED knob + **4-position rotary INTENSITY switch**. Per Dunlop:
"a 4-position rotary switch that selects between four different intensities,
defined as preset waveform patterns" (M107 page). The four positions change
*both* LFO depth *and* waveform shape (the preset patterns), not merely a
depth scaling — low positions are shallow/smooth, high positions deep and
more aggressive/angular. Bigger, denser sweep than the 90; classic on keys
(Tony Banks' RMI Electra-Panel, per Wikipedia phaser history).
Sources: https://www.jimdunlop.com/mxr-phase-100/ ·
http://www.geofex.com/Article_Folders/phasers/phase.html ·
https://en.wikipedia.org/wiki/Phaser_(effect)

#### Controls
SPEED (continuous) + INTENSITY (4-way rotary switch: waveform/depth preset).
Engine panel `FXPN2("SPEED","INTENSITY")` (engine.c:1055) is correct in
count; the switch must be treated as a 4-state selector, not a continuous
depth knob.

#### Quirks
- Intensity positions change sweep *shape* (dwell at extremes vs. travel),
  so two settings at the same SPEED can sound like different effects.
- Six stages → three notches; notch spacing is non-uniform (staggered RCs),
  giving the Phase 100 its denser, more vocal character vs the 90's two
  widely separated nulls.

#### Our DSP now
MF_PHASER fallback (engine.c:1839-1844): **stages=4 (wrong — hardware is 6)**,
rate linear 0.1–11.9 Hz, depth = 0.25+0.75·u1 (continuous scaling of both
sweep throw and wet mix), fixed tone 0.2, floor 240 Hz, span 4.6 oct,
generic wet ≈0.40–0.85 depending on INTENSITY. So INTENSITY currently just
turns the effect on/off-ish (mix) instead of selecting waveform presets, and
the stage count/density is Phase-90-like.

#### Upgrade path
1. **stages 4 → 6.** (Trivial, highest-value PH100 fix.)
2. Map INTENSITY p[1] to 4 discrete presets: quantise `u1` to I/II/III/IV,
   each = (LFO waveform morph, depth fraction, feedback). E.g. I: sine-ish,
   depth 0.35; II: rounded triangle, 0.6; III: triangle, 0.85; IV: sharpened
   triangle/square-blended, 1.0 + slight feedback lift. Implement waveform
   morph inside the phaser branch (blend sine↔triangle per preset) rather
   than the shared `mod_lfo` shape codes.
3. Decouple mix from INTENSITY: fixed ≈50/50 mix; INTENSITY drives sweep
   throw + waveform only.
4. Exponential SPEED law ≈0.08–12 Hz; remove tap.

---

### 4. Electro-Harmonix Small Stone — `SMALLSTONE`

#### Original
Four OTA allpass stages: each stage uses an Operational Transconductance
Amplifier (CA3080-family in the original; the OTA's internal Darlington
buffer feeds the next stage) as a *negative* variable resistor against a
phase capacitor (Geofex, "Small Stone"). gm is set by OTA bias current from
the LFO, giving an electronically controlled resistance with the OTA's
characteristic soft distortion at higher levels. Warm, low, liquid sweep —
lower and smoother than the MXR JFET units. Current reissue (2006–): RATE
knob + COLOR switch, true bypass, 9 V (EHX product page/manual).
Sources: https://www.ehx.com/products/small-stone/ ·
https://www.ehx.com/wp-content/uploads/2021/07/small-stone-manual.pdf ·
http://www.geofex.com/Article_Folders/phasers/phase.html ·
https://en.wikipedia.org/wiki/Operational_transconductance_amplifier

#### Controls
RATE (continuous, slow→rapid) + **COLOR switch (2-way)**: DOWN = full/robust
(darker, less resonant), UP = more feedback / more pronounced "tingling
swirl" (EHX manual). Engine panel `FXPN2("RATE","COLOR")` (engine.c:1078)
has the right names but treats COLOR as a continuous knob.

#### Quirks
- **"Manual mode" is a modification, not a stock mode.** Stock Small Stones
  have no manual/static mode: disconnecting the LFO and substituting a pot
  for the OTA bias (a common mod) parks the sweep at a fixed colour — the
  famous "manual mode" — at the cost of the LFO. Any faithful model should
  treat manual operation as RATE-at-minimum/parked behaviour (or an explicit
  mod voice), not a hidden switch. (Our PH3-style slots cannot express it;
  see Upgrade.)
- Originals are prone to volume drop and thump on toggle (OTA bias transients,
  no true bypass on vintage units); reissue fixes bypass but keeps the voice.
- COLOR UP adds feedback → peaks sharpen, notches deepen; it does not change
  sweep depth/rate.

#### Our DSP now
MF_PHASER (engine.c:1825-1831): stages=4 ✓, rate linear 0.05–12 Hz,
`depth=0.55+0.35u1`, `tone=0.18+0.55u1` (both driven continuously by COLOR),
floor 220 Hz, span 4.2 oct, generic wet 0.58–0.79. So COLOR currently sweeps
85% of the depth range *and* 70% of the resonance range continuously —
audibly wrong at mid-throw (hardware has two states), and still no true
feedback path (resonance = coefficient scale + tiny output feedback).
Tap scaling active; hardware has none. No OTA softness.

#### Upgrade path
1. Quantise COLOR to the 2-way switch: `p[1]>0` (or knob sign) → feedback
   preset {down: fb≈0.05, up: fb≈0.35} into a *real* stage-chain feedback;
   remove COLOR from depth entirely. Keep depth fixed (≈0.75 sweep throw).
2. Exponential RATE law (≈0.1–12 Hz class; EHX rate feels log — verify
   against reissue). Remove tap.
3. Lower floor slightly (≈150–180 Hz) for the Stone's low liquid sweep;
   add per-stage OTA soft-clip (tanh drive ≈1.15) shared with the OTA
   "negative resistor" law: coefficient from gm, gm from LFO — already the
   shape of our model, just add the saturation.
4. If a parked/manual voice is wanted, add it as RATE-minimum behaviour
   (LFO frozen at centre) — do not invent a panel switch the hardware lacks.

---

### 5. Boss PH-2 Super Phaser — `PH2`

#### Original
Boss's 1980s analogue "Super Phaser": a many-stage OTA/op-amp allpass chain
(marketed around a dozen stages in its deep mode) with RATE / DEPTH /
RESONANCE knobs and a MODE I/II switch. MODE changes the filter/feedback
voicing (Mode II is the deeper/more resonant sweep); it does **not** change
the LFO waveform. The LFO itself is a conventional analogue oscillator
(smooth, near-sine/triangle) driving all stages together. Buffered Boss
bypass, no tap tempo, no stereo.
Sources: https://www.boss.info/global/support/by_product/ph-2/ (owner's
manual locator; legacy product) ·
http://www.geofex.com/Article_Folders/phasers/phase.html (stage/feedback
practice) · https://en.wikipedia.org/wiki/Phaser_(effect)

#### Controls
RATE, DEPTH, RESONANCE, MODE (I/II switch). Engine panel matches
(engine.c:1080). DEPTH = sweep width; RESONANCE = feedback amount; MODE =
voicing switch (stage/feedback routing).

#### Quirks
- MODE I→II is a voicing jump (sweep density/depth), easily confused with a
  waveform change in a generic LFO-shape DSP — it is not one.
- RESONANCE at extremes approaches ringing peaks between notches (true
  feedback emphasis), with the level rise that implies.

#### Our DSP now
MF_PHASER (engine.c:1832-1837): stages=12 always, rate linear 0.05–20 Hz,
depth=u1, tone=res=u2, **shape = MODE? rise-saw : triangle** — a sawtooth
LFO for Mode II, which hardware does not have. Floor 110 Hz, span 5.8 oct,
generic wet law (depth also fades mix). Stage stagger 0.18 oct × 12 stages
spreads centres over >2 octaves — denser than hardware. Tap scaling active
(hardware: none).

#### Upgrade path
1. Remap MODE: p[3] selects voicing — Mode I: fewer effective stages
   (e.g. 6–8) + low fixed feedback; Mode II: 12 stages + feedback scaled by
   RESONANCE into the real feedback tap. Delete the sawtooth shape.
2. DEPTH → sweep throw only (mix fixed ≈50/50); RESONANCE → true feedback
   gain (0 to ≈0.6, tapped after stage 4–6), with makeup gain compensation.
3. Rate: exponential law ≈0.05–15 Hz class; remove tap. Reduce per-stage
   stagger for 12-stage mode (≈0.08–0.12 oct) so notches cluster like the
   analogue chain.

---

### 6. Boss PH-3 Phase Shifter — `PH3_4` … `PH3_STEP`

#### Original
Digital-era Boss compact (same triangle-capable DSP school as PH-2 lineage,
modern implementation): STAGE rotary switch selects **4 / 8 / 10 / 12-stage**
allpass phasers, plus **RISE** and **FALL** unidirectional modes (notch
frequency continuously rises or falls, wrapping each cycle — the "infinite"
phaser), plus **STEP** (filter frequency advances in held discrete steps
rather than a smooth sweep). Controls: STAGE, RES (resonance), DEPTH, RATE;
**tap-tempo sync** (tap the pedal; LFO syncs to tapped tempo) and expression
control of rate/filter. Buffered bypass. Boss product page confirms:
"new 'Rise' and 'Fall' modes for unique, unidirectional phasing … 4-, 8-,
10-, and 12-stage phasers, plus a Step effect … tap tempo sync."
Sources: https://www.boss.info/global/products/ph-3/

#### Controls
One pedal, seven of our slots: RATE / DEPTH / RES knobs (continuous) +
STAGE/mode switch (slot). RISE/FALL are ramp LFOs (sawtooth up/down with
wrap); STEP is a quantised ramp; 4/8/10/12 are bidirectional (triangle/sine-like)
sweeps at different stage counts. Tap tempo is real on this pedal (and is
the one phaser here where our `.tap=1` + `rate*=bpm/120` is faithful).

#### Quirks
- **RISE/FALL wrap click:** at the cycle wrap the notch frequency jumps back;
  with high RES the jump is audible as a tick/swish reset — it is a feature
  (the Barber-Pole family behaviour), not a bug to smooth away.
- **STEP sequencing:** the filter holds each step for an equal slice of the
  cycle then jumps; step count/height interact with RATE/tap division.
  Smoothing the jumps (as coefficient smoothing does) changes the effect.
- RESONANCE emphasises peaks between notches (feedback); at 12 stages the
  comb is dense and level-sensitive.

#### Our DSP now
MF_PHASER (engine.c:1796-1805): stages 4/8/10/12 correct for the numeric
modes; FALL/RISE/STEP use 10 stages with shapes fall/rise/step ✓ in spirit.
Rate linear 0.05–15 Hz (×tap scalar ✓ legit here), depth=u1, tone=res=u2,
mix fixed 0.72 in config but process wet = 0.25+0.60·depth (config mix
unused). STEP: shape-3 LFO (−1,0,+1,0) *further* quantised to 8 levels in
process (engine.c:2178-2182) — double quantisation giving 8 unevenly-spaced
holds instead of equal ramp steps. Coefficient updates decimated to
1/8-cycle windows (see cross-cutting note) step the coefficients for *all*
modes at slow rates. RES = coefficient scale + 0–0.2 delayed feedback.

#### Upgrade path
1. Keep tap sync (correct here). Change RATE to exponential law and define
   tap as *division*: tapped BPM sets cycle period directly (already true
   via `rate*=bpm/120` — keep, but document that knob sets rate at 120 BPM).
2. STEP: single quantiser on a ramp — `q = floor(phase·N)` with N=8 held
   levels, **no** coefficient smoothing on step boundaries (update instantly
   at step edges, smooth only within-hold if at all). Delete the shape-3
   pre-quantisation for PH3_STEP.
3. RISE/FALL: keep saw ramps; do not smooth the wrap. Fix DEPTH to sweep-throw
   only; RES to true feedback (0–0.55) with stage tap after ≈half the chain.
4. Per-mode stage stagger: keep 0.18 oct for >6 stages but verify notch
   spacing by ear/spectrum; 12-stage hardware clusters tighter than ours.

---

### 7. Uni-Vibe style — `UV1` (Shin-ei/Univox Uni-Vibe lineage)

#### Original
Discrete-transistor phaser (no op-amps in the vintage unit): a discrete
"op-amp" preamp (gain ≈4, 330 pF compensation) drives **four staggered
phase stages** (Darlington bootstrapped buffers, >1 MΩ input), each stage =
phase capacitor + **LDR (photoresistor) as the variable resistor**, followed
by an output mixer. Stage capacitors are wildly non-uniform — **0.015 µF,
0.22 µF, 470 pF, 0.0047 µF** (Keen) — so the four 90° points sit far apart
and the notches sweep hollow/wide rather than clustered. The LFO is a
phase-shift oscillator (near-sine, diode-limited) driving an incandescent
lamp through a driver transistor; static lamp bias + LFO amplitude =
brightness; LDR resistance follows light with its own lag. Original speed
control was in the expression footpedal (no pedal = no oscillation).
Sources: https://web.archive.org/web/20070622014445/http://geofex.com/Article_Folders/univibe/univtech.htm ·
https://en.wikipedia.org/wiki/Uni-Vibe

#### Controls
UV-1-class panel (as catalogued): **Speed, Volume, Intensity,
Chorus/Vibrato switch**. Speed = LFO rate. Intensity = LFO amplitude into
the lamp driver (sweep depth/width, *and* it interacts with lamp bias).
Volume = output level after the mixer. Chorus position ≈ equal dry+wet mix
(deep notches, "chorus"); Vibrato position = wet only (pitch-wobble from the
moving phase, no dry reference — notches disappear, warble remains). No
resonance/feedback control on stock units (feedback is a known mod).

#### Quirks
- **Photocell lag is asymmetric and is the sound.** The bulb has a thermal
  time constant (at speed it responds to average current, not instantaneous);
  LDRs fall fast under direct light but recover slowly in the dark. Net:
  the effective resistance waveform lags the LFO, with slower release than
  attack — a softened, breathing sweep that no symmetric smoothing matches.
  Keen also notes LFO amplitude *rises with speed* in the original circuit
  (diode limiter), partly compensating the bulb's falling response.
- **Cancel, not bypass** (original): switching "off" kills lamp current;
  signal still flows through the phase chain at high LDR resistance.
- **Input loading:** ≈69 kΩ per input on the original (dulls single-coils);
  slight level loss at full volume; transistor-stage soft distortion
  contributes to the lo-fi throb. Modern reissues fix Z/level but keep the
  photocell law (that's the point of the pedal).

#### Our DSP now
MF_PHASER (engine.c:1806-1817): stages=4 ✓, shape=4 (sine LFO) ✓ in name,
rate linear 0.05–5.0 Hz, depth=Intensity(u2), tone fixed 0.08, floor 70 Hz,
span 3.4 oct, **Volume (p[1]) never read — knob is dead**, mix>0.8 →
wet 0.92 for vibrato (engine.c:2199-2200) else generic wet law.
Stage stagger is the generic 0.12 oct (≈±0.18 oct total) — hardware stagger
is orders of magnitude wider (caps spanning ~470×). No lamp/LDR lag: the
only lag is the decimated coefficient smoothing (0.25 in 1/64-cycle
windows), which is symmetric. No asymmetric attack/release, no speed-dependent
depth, no input loading/level loss. Result: a clean slow sine phaser with a
low floor — recognisably vibe-adjacent, but missing the hollow stagger and
the breathing lag.

#### Upgrade path
1. **Wire Volume**: multiply output by Volume law (≈0–1.25, unity near ¾)
   in the UV branch.
2. **Per-stage stagger**: replace uniform stagger with fixed large offsets,
   e.g. centres × {0.35, 1.0, 2.2, 4.5} relative (≈ −1.5, 0, +1.1, +2.2 oct)
   times the swept centre — tune to Keen's cap ratios (0.015/0.22/0.00047/
   0.0047 µF → frequency ratios ≈ 1/0.015 : 1/0.22 : 1/0.00047 : 1/0.0047,
   normalised). Keep the sweep span modest (≈2–2.5 oct) on top.
3. **Lamp+LDR lag model** (cheap, per slot): drive → bulb one-pole
   (attack ≈8–15 ms, release ≈30–60 ms, speed-dependent averaging) →
   LDR law `R ∝ light^(−γ)`, γ≈0.7–1.0, with dark-recovery one-pole slower
   than illuminated fall. Apply lag to the *depth signal* before coefficient
   computation. Add slight speed→depth rise (×(0.8+0.04·rate_hz), clamp).
4. Chorus = true 50/50 dry/wet; Vibrato = wet-only (wet=1.0, with makeup
   gain so vibrato isn't quieter than chorus). Intensity = lamp LFO amplitude
   (sweep width) only — remove it from the wet-mix law.
5. Remove tap (hardware: footpedal/pot speed, no tempo sync; some modern
   clones add tap, but UV-1 lineage does not).

---

### 8. Uni-Vibe style (modern voice) — `JHW3`

#### Original
Second catalogue Uni-Vibe voice: panel SPEED / LEVEL / DEPTH / VIBE
(engine.c:1048). Treat as a modern photocell-vibe reissue in the same
Shin-ei lineage (discrete or IC photocell phaser, 4 staggered stages, lamp/
LED + LDR or equivalent opto law, Chorus/Vibrato-equivalent switch labelled
VIBE). Modern units typically: higher input impedance and unity-capable
level than the 1968 original, faster/tighter photocell response, wider
speed range. Same topology references as UV-1 above.
Sources: https://en.wikipedia.org/wiki/Uni-Vibe ·
https://web.archive.org/web/20070622014445/http://geofex.com/Article_Folders/univibe/univtech.htm

#### Controls
SPEED (LFO rate), LEVEL (output), DEPTH (Intensity/lamp drive), VIBE
(Chorus/Vibrato switch: mix dry vs wet-only).

#### Quirks
As UV-1 (photocell asymmetry, staggered caps, cancel-vs-bypass on vintage
units), but modernised: less loading, less loss, tighter lag. The two voices
should still differ audibly at centre settings (ours do, via floor/span —
70 Hz/3.4 oct vs 160 Hz/3.0 oct — keep that idea, fix the law).

#### Our DSP now
MF_PHASER (engine.c:1806-1817, shared with UV-1 except rate/floor):
rate linear 0.1–10 Hz, floor 160 Hz, span 3.0 oct, depth=DEPTH(u2),
**LEVEL (p[1]) dead**, VIBE switch → mix 0.85/0.55 → wet 0.92/generic.
Same missing stagger/lag/level as UV-1.

#### Upgrade path
Identical fixes to UV-1 (§7 steps 1–5), voiced tighter: smaller stagger
(e.g. ×{0.5, 1.0, 1.8, 3.0}), faster bulb/LDR poles (≈5–10 ms attack,
15–30 ms release), rate law ≈0.1–12 Hz exponential. Wire LEVEL. Share the
lag/stagger code with UV-1 via per-mode constants (a[0]=floor, a[1]=span
already exist — add stagger/lag constants to existing `b[]`/`c[]` slots).

---

### 9. Line 6 Barber Pole phaser — `L6_BARBER`

#### Original
Line 6's digital "Barber Pole" model (MM4/M13-era modulation modelling):
a phaser whose LFO **never reverses** — the notch frequency rises (or falls)
continuously and wraps, like the stripes on a barber pole / a Shepard-tone
phaser. Panels on the Line 6 model: SPEED, FDBK (feedback), UP/DWN/ST
(direction switch: up / down / stop), MIX; tap tempo on Line-6 hardware.
Implementation is a multi-stage allpass chain (digital) with a ramp-phase
LFO; feedback knob emphasises peaks between notches.
Sources: https://line6.com/ (Line 6 modulation-model lineage; MM4/M13
manuals via Line 6 support) · https://en.wikipedia.org/wiki/Phaser_(effect)
(notch/feedback theory) ·
https://ccrma.stanford.edu/~jos/pasp/Phasing.html

#### Controls
SPEED, FDBK, UP/DWN/ST (3-way: rise / fall / stop-freeze), MIX. Engine panel
matches (engine.c:1029). ST = LFO stopped at current phase (static notch
colour), **not** a triangle sweep.

#### Quirks
- Wrap discontinuity is inherent: each cycle the sweep jumps back to the
  start. At high FDBK/SPEED this ticks — faithful models must not smooth it.
- "Infinite" rise/fall with no reversal can make pitch/common tones appear
  to rise forever (Shepard illusion) — the whole point of the model.

#### Our DSP now
MF_PHASER (engine.c:1818-1824): stages=8, rate linear 0.1–10 Hz, depth fixed
0.8, tone=FDBK(u1), mix=u3 (but process wet ignores config mix — wet =
0.25+0.60·0.8 ≈ 0.73 always; **MIX knob is effectively dead** except via
nothing — verify: wet computed from depth only. Yes, dead), shape from
UP/DWN/ST: down→rise(1), up→fall(2), **stop→triangle(0) (wrong: should
freeze)**, floor 150 Hz, span 5.0 oct. Feedback = coefficient scale + ≤0.2
delayed output feedback. Ramp wrap is present (saw LFO) ✓.

#### Upgrade path
1. ST: when p[2]==0, freeze phase (rate=0 for LFO advance, keep audio
   running) — one-line branch in the Barber case (set shape=5 "hold" in
   `mod_lfo`, or gate `mod_tick` advance for this mode).
2. Wire MIX: `wet = g->mix` for L6_BARBER (bypass generic wet law), FDBK →
   true feedback gain 0–0.6. Depth fixed full-throw is fine (ramp uses full
   span by design).
3. Keep tap (Line 6 hardware taps ✓). Rate exponential ≈0.05–15 Hz.

---

### 10. Boss PN-2 Tremolo/Pan — `PN2`

#### Original
Boss stereo tremolo/panner (1990s compact): analogue LFO → VCA(s).
**DEPTH, RATE, MODE switch (PAN / TREM)**. In TREM mode both outputs chop
together; in PAN mode the L/R gains are complementary (one rises as the
other falls — constant-power-ish crossfade law from opposite-phase VCAs),
so the image sweeps side to side. Rate is the slow classic range (Boss
positions TR-2 as the higher-speed successor: TR-2 page — "'Rate' control
allows for higher speed adjustment than classic PN-2"). Stereo in/out,
buffered bypass.
Sources: https://www.boss.info/global/products/tr-2/ (PN-2 comparison) ·
https://www.boss.info/global/support/by_product/pn-2/ (manual locator) ·
https://en.wikipedia.org/wiki/Tremolo (amplitude-variation tremolo)

#### Controls
MODE switch sets the *law*: TREM = common gain `g(t)`; PAN = split gains
`gL(t), gR(t)` complementary around centre. DEPTH = modulation depth
(0 = flat/centre), RATE = LFO Hz (slow, roughly ≤10 Hz class — verify
against unit). Engine panel `FXPN3("DEPTH","RATE","PAN/TREM")`
(engine.c:1056) is correct.

#### Quirks
- PAN with DEPTH=0 sits dead centre; increasing DEPTH widens excursion
  without level loss in pan law (hardware VCAs crossfade).
- In mono, PAN collapses to tremolo at 2× the pan rate per ear considered
  alone — mono approximations must not invent a "half-rate tremolo" and
  call it pan.

#### Our DSP now
MF_TREM (engine.c:1988-1992 config; 2622-2623 process): rate linear
0.1–10 Hz, depth=u0, shape = PAN?1:0. Process: PAN uses sine of **phase2**
(which `mod_tick` advances at 0.498×rate, engine.c:2029) else sine of phase;
then the shared law `amp=1−depth(0.5−0.5wv)`, `out=x·(0.5+0.5·amp)`.
Consequences: (a) PAN is a **mono half-rate sine tremolo applied identically
to both sides** (per-side LFO phases initialise identically) — no pan at
all; (b) at DEPTH=1 the trough gain is **0.5× (−6 dB)**, never a chop
(shared bug, see TR-2); (c) tap scaling active, hardware has no tap.

#### Upgrade path
1. **Real pan law using existing per-side state**: in PAN mode,
   `gL = cos-law(phase)`, `gR = sin-law(phase)` (constant-power:
   `gL=√((1−d)/2 + d·(0.5+0.5sin))` style, or simpler complementary
   `gL=1−d·(0.5−0.5sin)`, `gR=1−d·(0.5+0.5sin)` normalised). Apply side-
   dependent gain in `mod_process` (it receives `side` — currently unused
   for trem gain). TREM mode: common gain law both sides.
2. Fix depth law (shared with TR-2): `gain = 1 − depth·(0.5−0.5wv)` mapped
   so depth=1, trough → 0. Return `x·gain` directly (delete the
   `(0.5+0.5amp)` halving). Add makeup only if needed for loop calibration.
3. Remove tap; rate exponential, slow range (≈0.1–10 Hz, verify).

---

### 11. Boss TR-2 Tremolo — `TR2`

#### Original
Boss compact tremolo: **RATE, DEPTH, WAVE** knobs. WAVE is a **continuous
morph from triangle (CCW) to square (CW)** — the LFO waveform itself morphs
(analogue waveshaping of the triangle core), it is not a 3-way switch and
there is no sawtooth. RATE extends higher than the PN-2's range (Boss).
Analogue VCA amplitude modulation; buffered bypass, no tap.
Sources: https://www.boss.info/global/products/tr-2/ ("'Wave' control alters
LFO waveform from triangle to square")

#### Controls
RATE (Hz, higher than PN-2 — roughly 1–16 Hz class on typical units;
verify), DEPTH (0=flat … max=full chop), WAVE (continuous triangle→square
morph, 0…1).

#### Quirks
- **Pre-Waza units drop volume** as DEPTH rises (VCA bias/level law) — a
  documented quirk players mod around; the Waza reissue fixes it. A faithful
  stock TR-2 model should reproduce a mild depth-dependent loss (≈−2…−4 dB
  at max depth class), not a hard clip to silence *without* loss either.
- Square end is softened by the analogue VCA/LFO bandwidth (not a digital
  hard square).

#### Our DSP now
MF_TREM (engine.c:1988-1991, 2624-2635): rate linear 0.1–12 Hz, depth=u1,
WAVE treated as 3-way switch from p[2] sign: <0 = **saw** (`1−2·phase`),
>0 = square (gate smoothed 0.35), =0 = triangle. **Saw does not exist on
hardware; continuous morph missing.** Shared depth law floor bug:
trough gain 0.5× at DEPTH=1 (never chops). No volume-drop quirk (the bug
accidentally halves the drop). Tap scaling active (hardware: none).

#### Upgrade path
1. WAVE as continuous u2∈[0,1]: generate triangle, then soft-clip/shape
   toward square with hardness=u2 (e.g. `wv = tanh(k·tri)/tanh(k)`,
   k=1+7u2) — one morph law, deletes the saw branch.
2. Fix depth law as PN-2 §10 step 2 (trough→0 at depth 1), then add the
   stock volume-drop: makeup `1−0.25·depth²` (≈−2.5 dB at max) if stock
   voicing is wanted; document choice.
3. Remove tap; exponential RATE (≈0.5–18 Hz class, verify vs unit).

---

### 12. Line 6 Pattern Tremolo — `L6_PATTERN`

#### Original
Line 6 modelling tremolo (MM4/M13 family): **SPEED + four pattern-step
level knobs**. Each step is a held gain level for ¼ cycle; the pattern
repeats at SPEED (tap-tempo on Line 6 hardware). Steps are direct levels
(0 = silent step … 1 = full), sequenced by the LFO phase counter, with the
model's characteristic slightly rounded step edges from the amplitude
smoothing in the original DSP.
Sources: https://line6.com/ (modulation-model lineage; MM4/M13 manuals via
Line 6 support)

#### Controls
SPEED (pattern cycle Hz / tap), PATTERN STEP 1–4 (each 0…1 level). Engine
panel `FXPN5("SPEED","PATTERN STEP 1",…)` (engine.c:1030) is correct.

#### Quirks
- Edge smoothing is part of the sound: hard digital steps click; the
  original rounds edges slightly.
- Pattern is *levels*, not on/off gates — mid levels are first-class.

#### Our DSP now
MF_TREM special case (engine.c:1982-1986, 2612-2617): rate linear
0.5–8 Hz, `d[i]=ctl_u(p,i+1)` stored levels ✓, process picks
`step=floor(phase·4)` and smooths `gate += 0.20·(target−gate)` per sample
(at 32 kHz that's a ≈0.16 ms time constant — nearly hard steps, slight
click possible), returns `x·gate` ✓ (full chop possible here, unlike
PN-2/TR-2). Tap scaling ✓ legit. This is the most faithful tremolo in the
cluster; gaps are edge law (0.20/sample is tempo-independent — at slow
SPEED edges are relatively harder, at fast SPEED relatively softer in
musical time) and rate range (0.5–8 Hz linear).

#### Upgrade path
1. Make edge smoothing tempo-relative: coefficient from SPEED so edge time
   ≈ fixed fraction of step duration (e.g. τ = step_dur/16), clamped
   0.2–2 ms. Or one-pole with `a = 1−exp(−1/(τ·SR))`, τ≈0.5 ms fixed —
   either beats fixed 0.20.
2. Exponential SPEED law; keep tap (correct here).

---

### 13. Boss SL-2 Slicer — `SL2SLICER`

#### Original
Boss Slicer (DSP, evolved from SL-20): **88 onboard patterns — 8 TYPEs × 11
VARIATIONs** — Single (1,2), Dual (3,4), Tremolo (5), Harmonic (6, pitch-shift
processed), SFX (7,8). Patterns are tempo-synced step sequences (gate levels
and, in Dual/Harmonic/SFX types, processed second paths: filters/effects/
pitch). Controls: TYPE, VARIATION, **ATTACK** (edge hardness/smoothing of
each slice), **DUTY** (slice on-length within each step), **TEMPO** (knob +
tap + MIDI sync), **BALANCE** (dry/effect mix) and ±12 dB output level.
Seven stereo output modes (Fixed, EFX/Direct, Random, Ping-Pong, Auto,
3D Cross, 3D Rotation) in the full hardware. 48 kHz DSP, buffered bypass.
Sources: https://www.boss.info/global/products/sl-2/

#### Controls
TYPE/VARIATION select the pattern *data* (step levels + paths); ATTACK =
per-slice ramp; DUTY = gate width per step; TEMPO = pattern clock
(tempo-synced divisions, tap/MIDI); BALANCE = mix. Engine panel
`FXPN6("TYPE","VARIATION","ATTACK","DUTY","BALANCE","TEMPO")`
(engine.c:1068) matches the hardware knob set.

#### Quirks
- Patterns are musical: step durations derive from tempo divisions and
  pattern length (typically 1–2 bars), not a free-running Hz LFO.
- ATTACK/DUTY interact per slice (ramp into/out of the on-window); hard
  ATTACK at fast TEMPO chops, soft ATTACK flutters.
- Dual/Harmonic/SFX types are not just gates — second slicer path through
  internal filters/pitch — inaudible in any gate-only model.

#### Our DSP now
MF_SLICE (engine.c:1629-1642 config; 2091-2105 process): rate =
(40+260·u5)/60 Hz as *cycle* frequency (then ×bpm/120 tap scaling at apply
— double tempo law), steps = 2+⌊6·u1⌋ (2–7), shape=⌊7·u0⌋ (only shape==3
does anything: first-half-steps gate), duty=0.15+0.70·u3, attack=
0.05+0.85·u2, mix=u4. Process: pattern = alternating {1.0, 0.72} by step
parity **for every TYPE/VARIATION**; gate = duty-window × pattern; one-pole
smooth `(0.02+0.55·attack)`; `y=x·gate`, mix with dry. So 88 patterns →
1 pattern; no dual path, no harmonic/SFX processing, no stereo modes, no
tempo divisions (TEMPO knob is really a Hz knob, then tap-multiplied).
ATTACK/DUTY/BALANCE laws are at least in the right places.

#### Upgrade path
1. **Pattern tables**: store 8–16 representative patterns (one per TYPE,
   variations as rotations/reversals/offsets of the base) as level arrays
   (e.g. 16 steps × {level, path-select}). VARIATION indexes table variant.
   This is data, not DSP cost — biggest fidelity win available here.
2. **Tempo law**: TEMPO knob = BPM (40–300); step duration =
   (60/BPM)·(4/pattern_steps) beats; delete the ×bpm/120 double-scaling
   (tap sets BPM directly). Cycle phase from BPM clocks in `mod_tick`
   terms: `rate_hz = BPM/60 / bars`.
3. ATTACK as tempo-relative ramp (τ ∝ step duration × attack law) instead
   of fixed per-sample coefficient; DUTY as on-fraction of step (keep).
4. Dual types (3/4): second gate path ±offset steps, mixed by pattern —
   at minimum alternate wet/dry emphasis per step; Harmonic/SFX: document
   as approximated (gate + resonant filter blip on accented steps) rather
   than fake pitch shifting. Stereo modes: Fixed only in mono insert;
   Ping-Pong/Auto are implementable cheaply with per-side gates — optional.

---

### 14. Dunlop Cry Baby GCB-95 — `GCB95` (+ fixed-wah behaviour)

#### Original
The archetypal inductor wah: series inductor (Fasel® red inductor on the
modern Standard GCB95; half-cock/Halo variants exist) + treadle pot form a
resonant bandpass/peaking network buffered by discrete transistor stages
(no op-amp wah core). Treadle angle → pot → resonant peak frequency sweeps
roughly **300 Hz–2.2 kHz class** (unit/pot/linkage dependent; the audible
peak dwell is longer at the extremes because of the rocker geometry and
pot taper). No Q, range or level controls on stock GCB95 — fixed Q from the
inductor/circuit, fixed range from pot/caps. Input impedance is low-ish and
the unbuffered input loads pickups (tone suck when parked/bypassed on
vintage-style units). Dunlop: "legendary red Fasel® inductor … heavy-duty
die-cast housing and a Hot Potz Potentiometer."
Sources: https://www.jimdunlop.com/cry-baby-standard-wah/ ·
https://www.jimdunlop.com/content/manuals/GCB95.pdf ·
https://en.wikipedia.org/wiki/Wah-wah_pedal (fixed/"cocked" wah use)

#### Controls
Hardware: treadle only (toe=high peak, heel=low peak) + footswitch.
Our panel maps this to one SWEEP knob (parked position) — correct
abstraction for a stored patch. "Fixed wah" = SWEEP parked mid-sweep.

#### Quirks
- **Sweep curve:** peak frequency vs treadle angle is markedly non-linear
  (slow dwell at both ends, faster travel mid-throw) — a linear-Hz knob law
  feels wrong in the middle.
- **Inductor non-linearity:** Fasel saturates/boosts differently with level;
  hard playing gets grit/splat at the peak. Parked wah also *cuts* both
  sides of the peak (bandpass character): low end thins as peak rises.
- Level: wah path has insertion loss off-peak; parked settings colour level
  as well as tone.

#### Our DSP now
MF_WAH (engine.c:1969-1972 config; 2538-2546 process): tone=SWEEP(u0),
`a0=op1_a(200+2600·u0)` cached Hz-linear 200–2800 Hz. Process: one-pole LP
with HP feedback (`lp += a(x−lp−0.72hp)`), `band=hp−dc` (DC-blocked HP),
output `0.65·band + 0.35·dry`. So: single resonant pole pair (effective Q
fixed by 0.72 feedback), **Hz-linear sweep law**, 35% dry leak softening the
bandpass (parked wah never fully peaks/cuts), no saturation, no level law.
Fixed/parked wah works ✓ (static SWEEP). Sweep range 200–2800 (nominal
one-pole corner; peak sits near/below corner with feedback) is Cry-Baby-like
in span but wrong in law and depth. `rate` field (300+1400u) is dead here.

#### Upgrade path
1. **Sweep law**: map SWEEP u → fc exponentially with end-dwell:
   `fc = 320·(2200/320)^(u^1.6)`-style (dwell at heel, travel mid, settle at
   toe) — tune exponent by ear against a reference sweep recording.
2. **Depth/shape**: reduce dry leak (0.35→≈0.10) and raise feedback to give
   a proper peak (+6…+10 dB class at resonance, cuts either side). Add
   one-pole input HP (≈80–120 Hz) so parked-high wah thins the low end like
   hardware; add gentle inductor saturation `tanh` in the feedback path
   driven by |band| (level-dependent grit).
3. Level compensation: mild makeup at band centre so parked wah doesn't
   collapse loop gain (insert_small_gain ×0.5 already compensates crudely —
   prefer in-process peak normalisation, then reduce the ×0.5 to ≈×0.8).

---

### 15. Musitronics Mu-Tron III — `MUTRON3`

#### Original
1970s envelope filter ("mini-synthesizer"): OTA-era resonant low/band/high
filter whose cutoff follows the input envelope via photocoupler-based
opto-mod control elements (the modern Mu-Tron lineage documents the
opto-coupler ADSR character explicitly: performance "based on the electrical
performance of the photo-couplers"). Vintage specs (Mu-Tron vintage page):
gain 0.1–40, input Z **1 MΩ at lowest GAIN falling to 3.3 kΩ at max GAIN**,
600 Ω out, ±9 V supply. Manual verbatim control list: Mode LP/BP/HP, Peak =
"volume of the cutoff frequency" (resonance), Gain = sensitivity, Range
Low/High = frequency range covered by the envelope, **Down/Up = sweep
direction** (with Down giving the inverted/"staccato snap" trajectory).
Sources: https://mu-tron.com/vintage-musitronics/mu-tron-iii/ (incl. linked
original owner's manual) · https://mu-tron.com/products/ (Micro-Tron IV /
Opto-Mod lineage)

#### Controls
MODE (LP/BP/HP switch), PEAK (resonance/Q), GAIN (envelope sensitivity/drive
into the detector — also loads the input more as it rises), RANGE (Low/High:
≈octave-class shift of the envelope→cutoff mapping), DRIVE/Down-Up switch
(sweep opens on attack, or closes on attack). Engine panel
`FXPN5("MODE","PEAK","GAIN","RANGE","DRIVE")` (engine.c:1074) matches,
with DRIVE stored as sign (p[4]).

#### Quirks
- **Up vs Down is directional**, not a sensitivity trim: Down inverts the
  vowel trajectory (filter closes as envelope rises) — audibly opposite.
- Envelope detector is programme-dependent with opto attack/release colours
  (fast-ish photocoupler attack, slower decay tail); GAIN drives detector
  harder and moves the whole sweep range.
- PEAK to self-ring territory at extremes (resonant vowel "quack").

#### Our DSP now
MF_AUTOWAH Mu-Tron branch (engine.c:1670-1680 config; 2139-2169 process).
Panel mapping as wired today:
- MODE → tone 0/0.5/1 → LP/BP/HP selection ✓ (thresholds 0.25/0.75).
- **PEAK (u1) → `rate` = 0.05+0.75u1, used as envelope attack coefficient**
  (`env += (a>env ? rate : 0.0025)(a−env)`). Knob labelled PEAK actually
  changes attack speed. Resonance is fixed: feedback `0.45+0.35·depth`.
- **GAIN (u2) → `drive` — dead**: `drive` is never read in the Mu-Tron
  process path (envelope input is raw |x|, normalised `env/(env+1800)`).
- **DRIVE switch (p[4]) → depth 0.85/0.55 → resonance 0.80/0.64**: changes
  Q slightly; **no up/down inversion anywhere**.
- RANGE → extra 1400/2600 (×1.86, <1 octave) multiplying envelope position:
  `fc = 120 + extra·(0.18+0.82·en)`, clamped 6000. Envelope release fixed
  0.0025/sample (≈400-sample τ ≈ 12 ms at 32 kHz — fast, chirpy).
Filter core: one-pole LP + HP subtraction band (shared with MODFLT) — one
effective pole, no second pole, feedback <1 so no self-ringing either.

#### Upgrade path
1. **Remap knobs to hardware law** (same panel, correct wiring):
   PEAK → resonance k (0.2…≈1.8 on a 2-pole core, see MODFLT); GAIN →
   detector drive (`a = |x|·(0.3+2.7·u2)` before normalisation) + optional
   input-load colour; DRIVE sign → `en → (down ? 1−en : en)`.
2. Envelope: proper peak detector with attack τ≈1–3 ms, release τ≈80–200 ms
   (RANGE/GAIN-dependent), plus opto lag one-pole on the control voltage
   (attack faster than release, Mu-Tron photocoupler colour).
3. RANGE: true ×2.2–2.5 base shift between Low/High (fc multiply), not ×1.86
   on a normalised position.
4. Filter core: move to the 2-pole SVF in MODFLT upgrade (§17) shared by
   MUTRON3/AW2/MODFLT — LP/BP/HP taps then come from one summing node with
   constant-Q behaviour. PEAK near self-oscillation will fall out naturally.

---

### 16. Boss AW-2 Auto Wah — `AW2`

#### Original
Boss touch/auto wah (1990s compact): an envelope+LFO resonant filter.
Panel: **RATE** (auto-wah LFO rate), **DEPTH** (LFO/envelope swing amount),
**MANUAL** (centre/base frequency), **SENS** (touch sensitivity). The pedal
blends touch response with the auto (LFO) sweep — RATE/DEPTH ride on top of
the MANUAL-centred, SENS-scaled envelope response. (No tap tempo on
hardware; engine marks `.tap=1`, engine.c:1076.) Manual locator:
https://www.boss.info/global/support/by_product/aw-2/

#### Controls
RATE = LFO Hz for the auto component; DEPTH = swing depth (LFO + envelope
excursion); MANUAL = base cutoff fc0; SENS = envelope sensitivity (how hard
playing pushes fc from fc0). All four are live on hardware.

#### Quirks
- MANUAL is a *frequency*, not a mode: the whole sweep recentres around it.
- SENS scales detector drive; at minimum the filter barely follows touch
  (LFO still sweeps around MANUAL if DEPTH>0).

#### Our DSP now
MF_AUTOWAH AW-2 branch (engine.c:1670-1680; process 2151-2157). **Severe
mapping bugs:**
- **`extra = 0` for AW-2**, and `fc = 120 + extra·(…)` → **fc ≡ 120 Hz
  constant**. The filter never moves; RATE/DEPTH/MANUAL/SENS cannot change
  cutoff at all.
- MANUAL (u2) → `tone` → LP/BP/HP *mode selection* (thresholds) instead of
  centre frequency.
- RATE (u0) → `rate` = 0.1+11.9u0 used as *envelope attack coefficient*
  (values >1 snap the envelope instantly); the LFO ride
  (`en += lfo·0.30·depth`, engine.c:2152) is multiplied by `extra=0` — dead.
- SENS (u3) → drive 0.5+0.5u3; the only live effect is `if (drive<0.55)
  en=1−en` — i.e. SENS near minimum **inverts** the envelope (still ×0).
Net: AW-2 is currently a fixed 120 Hz resonant one-pole whose LP/BP/HP tap
is chosen by the MANUAL knob. Every other knob is decorative.

#### Upgrade path
1. Give AW-2 its missing centre: `fc0 = 80·2^(u2·5.5)` (≈80 Hz–3.6 kHz) from
   MANUAL; `extra` must be the sweep *span* (Hz or octaves), never 0.
2. Envelope: `en = env/(env+K)` with K set by SENS (sensitivity = detector
   gain); LFO ride `fc = fc0·2^((en·depth_env + lfo·depth_lfo)·span_oct)`.
   RATE → LFO rate only (exponential ≈0.1–12 Hz); DEPTH → total swing.
3. Remove tap. Share the 2-pole SVF core with MUTRON3/MODFLT (§17) with
   fixed moderate Q (AW-2 is a wah, not a synth filter — no self-osc).

---

### 17. Native LFO-modulated resonant filter — `MODFLT` (state-variable / OTA-ladder / MS-20 practice)

#### Original (practice references)
Three canonical analogue resonant-filter practices a faithful native should
draw from:
- **State-variable filter (Chamberlin)** — two integrators with a summing
  feedback node producing LP/BP/HP simultaneously at constant Q; resonance via
  feedback gain k (Q rises as k→2, self-oscillates at k=2 in the ideal law).
  Clean, modular, all taps available. The right default core.
- **OTA ladder (Moog-style)** — four cascaded one-pole OTAs (gm-controlled)
  with feedback from pole-4 output; resonance k=0…4, self-oscillation at
  k=4 with level drop as k rises; per-pole tanh saturation gives the warm
  drive/compression. Small Stone's OTA practice (Geofex) is the same device
  family in phaser form.
- **Korg MS-20 filters** — *not* SVF and not a ladder: a 2-pole high-pass
  (Korg35 diode/transistor or later OTA variants) in series with a 2-pole
  low-pass, self-oscillating, heavily saturating, with the notorious peak +
  level-drop behaviour; Rev1/Rev2 differ in warmth/distortion. MS-20 is the
  reference for "screamy/gritty resonant sweep", SVF for "clean musical sweep".
Sources: https://en.wikipedia.org/wiki/Korg_MS-20 ·
https://en.wikipedia.org/wiki/Operational_transconductance_amplifier ·
http://www.geofex.com/Article_Folders/phasers/phase.html (OTA stages)

#### Controls (ours, by design)
RATE (exponential 0.05–20 Hz), DEPTH (FM depth), FREQ (centre 60 Hz–6 kHz),
RESO (band feedback), LEVEL (wet mix), MODE (LP/BP/HP switch). Engine panel
(engine.c:1109) declares exactly this; README describes MODFLT as
"tap-tempo scaled" — tap sync is correct *for this native* (unlike the
vintage phasers above).

#### Quirks (of the practice)
- Exponential FM law (V/oct) is how epoch-correct controls feel; linear-Hz
  sweeps dwell at the top.
- Resonance to self-oscillation + level drop at high Q (ladder) or constant-Q
  with makeup (SVF) — pick one behaviour and document it.
- Saturation inside the filter (OTA tanh, MS-20 diodes) is what makes high
  resonance musical instead of sterile.

#### Our DSP now
MF_MODFLT (engine.c:1700-1711 config; 2521-2536 process): rate
`0.05·2^(8.64u)` (0.05–20 Hz ✓ exp law), FREQ `60·2^(6.64u)` (60 Hz–6 kHz ✓),
RESO→`a1=0.15+0.80u3` HP-feedback into a **one-pole** LP; `hp=x−lp`,
`band=hp−dc` (extra DC-block one-pole). FM: `fc=FREQ·2^(lfo·depth·2.2)`
(±2.2 oct at full depth, clamped 30–12000), `a=op1_a(fc)` per sample.
Taps: LP=`lp`, BP=`band`, HP=`hp` — simultaneous-ish taps ✓ in spirit, but
the core is effectively **one pole + one differentiator**: slopes are
6 dB/oct LP, shallow BP, no constant-Q law (Q and fc interact through the
single feedback coefficient convolved with the per-sample `a(fc)`), resonance
capped at 0.95 feedback (no self-oscillation, no saturation, no level drop).
MODE mapping (p[5] sign → 0/2/1) ✓. This is the same core as MF_AUTOWAH/
MF_WAH — one filter everywhere, three different promises.

#### Upgrade path (shared core, three voices)
1. **Replace the one-pole core with a Chamberlin SVF** (two integrators,
   one summing node): simultaneous LP/BP/HP/notch taps, `k = 2−2·reso`
   style law mapped so RESO=1 approaches self-oscillation; exponential FM
   (`fc` via `2^(…)` into integrator coefficients, decimated update OK).
   Cost ≈ 2× current core — affordable, and MUTRON3/AW2/GCB95 taps all
   improve from the same change.
2. Add per-integrator soft saturation (`tanh` drive ≈1.0–1.5) for OTA/MS-20
   grit at high RESO/input, with makeup so self-oscillation doesn't clip
   the loop irreversibly (soft limiter on the summing node).
3. Cascaded option for MS-20 flavour: second SVF section in series
   (4-pole total, HP→LP like the MS-20 chain) behind a MODE-selectable
   "SVF / MS20" voicing if a second native slot is ever justified — do not
   complicate MODFLT's panel for it.
4. Cache `op1_a` denominators at coeff-update rate (every 8–16 samples)
   instead of per-sample `expf`; keep FM zipper smoothing on `fc` itself.

---

---

## 7. Pitch, ring/frequency modulation and dynamics

OC-2, ring and frequency shifters, compressor, gate, swell and Shallow Water (IDs 71–72, 76–78, 84–85, 100–101).
### 1. OC2 — Boss OC-2 Octave

#### Original

- **Topology (CMOS divider + JFET gating, not a square-wave synth).** Buffered input is
  low-pass filtered (series R / C-to-ground sections) and fed to an LM324-based
  comparator/edge-detector that clocks a **CD4013 dual D flip-flop wired as a ÷2 toggle**;
  a second flip-flop (**CD4027**) clocked by the first gives **÷4**. The two divider squares
  do not replace the signal — they **gate/multiply the input signal through 2SK30 JFETs**
  (Q7/Q8; 2N5457/J201 are the usual substitutes). The octave voices therefore keep the
  pick envelope and harmonic content of the input, chopped at f₀/2 and f₀/4.
  A widely-cited misconception (that a red-box diode section is an "envelope follower"
  cloned from a video mod) is corrected in the Champion Leccy analysis: that section is
  edge detection/thresholding feeding the flip-flops; there is no separate envelope follower —
  envelope behaviour comes from gating the signal itself.
  Sources: <https://championleccy.com/2018/01/01/project-2-the-rotund-robot-part-2-analysing-schematics/>,
  <https://championleccy.com/2018/01/15/the-rotund-robot-3-more-info-and-research/>,
  schematic PDF <https://championleccy.com/wp-content/uploads/2018/01/boss_octave_oc2_guitar_effect_pedal_sch.pdf>,
  Boss product page <https://www.boss.info/us/products/oc-2/>.
- **Mix law:** three independent level pots summed — DIRECT LEVEL + OCT 1 + OCT 2. No
  interaction between them; any one can be zeroed (pure sub-octave synth voice).

#### Controls

Exactly three, all level pots: **DIRECT LEVEL, OCT 1, OCT 2** (Boss page above).
No threshold, range, or tracking control. Nominal input −20 dBu class (typical Boss compact).

#### Quirks

- **Monophonic tracking:** the divider clocks from the dominant period of the filtered input.
  Chords, harmonics stronger than the fundamental, and very low notes cause mis-clocking —
  octave jumps, chatter, dropped/garbled sub-notes. Tracks best on neck pickup with top
  rolled off (hence the pre-divider lowpasses).
- **No envelope tracking to fail:** because voices are gated input, quiet notes simply get
  quieter-gated; there is no pitch-detector lock-up, but below the comparator threshold the
  divider stops and the last square state freezes (voice can stick at a DC-ish offset until
  the next edge).
- Second octave (÷4) is the most fragile: it inherits every ÷2 error twice.

#### Our DSP now (`MF_OCT`, config `engine.c:1972`, process `engine.c:2548`)

```c
if (x * d->last < 0.0f) { flip=-flip; gate toggles; if(gate) dc=-dc; }
y1 = flip>0 ? x : -x;  y2 = dc>=0 ? x : -x;
y  = (1.0f-g->mix)*g->drive*x + 0.65f*g->depth*y1 + 0.45f*g->mix*y2;
```

- **Divider rates are one octave too high (verified by simulation).** Toggling on *every*
  zero crossing (2×/period) makes `flip` a square at f₀, so `y1 = flip·x` is full-wave
  rectified input (dominant component **2f₀**, i.e. octave-up buzz), and `dc` (toggled every
  other crossing) is at f₀/2, so `y2` — the knob labelled OCT 2 — is actually the ÷2 voice.
  Replica simulation (110 Hz sine): y1 components {27.5 Hz:262, 55:145, 110:58, **220:3396**,
  440:679}; y2 {55:**6779**, 110:58, 220:74}. There is **no ÷4 voice at all**.
  The one faithful choice is structural: multiplying the input by divider squares *is* what
  the JFETs do — but the rates must come from rising-edge-only toggling ( ÷2 = one toggle per
  period, ÷4 from the ÷2 output).
- **No comparator conditioning:** raw sign change of unfiltered `x` (which in this engine
  contains loop hiss, contact defects, and every harmonic) over-triggers constantly.
  Real unit has lowpass prefilter + Schmitt-style edge detection.
- **Wrong mix law:** DIRECT is scaled by `(1−OCT2)·DIRECT` — the OCT 2 knob simultaneously
  crossfades direct down. Real pots are independent. Coefficients 0.65/0.45 are arbitrary
  but harmless once rates are fixed; loop calibration already assumes "divider/square mix
  loses most of the fundamental" (`engine.c:3526`, ×0.55).
- Hard sign flips are click-light only because x≈0 at crossings; with filtered/hysteresis
  clocks, crossings won't be at signal zero — soften JFET-style (see upgrade).

#### Upgrade path

1. Prefilter: 1-pole lowpass ≈ 700 Hz–1.4 kHz (fixed, like the hardware RCs) → Schmitt
   comparator with hysteresis ≈ ±2–5 % of full scale, clock on **rising edges only**.
2. FF1 toggles per clock (÷2 square `s1`); FF2 toggles per FF1 rising edge (÷4 square `s2`).
3. Voices = `x·s1`, `x·s2` with JFET switch softening: slew the ±1 multipliers with a
   ~0.3–1 ms one-pole toward target (mimics JFET transition + removes zipper).
4. Independent law: `y = direct·u0·x + oct1·u1·(x·s1) + oct2·u2·(x·s2)`, each pot 0…1,
   normalized so defaults (all centre) sum to ≈ unity loop gain; keep the ×0.55 calibration
   concept but recompute after the change.
5. Level blanking: track a slow |x| envelope; below threshold, stop clocking and fade the
   sub voices out (prevents hiss-driven chatter in the feedback loop — a regime the real
   pedal never sees, but our loop guarantees it).

---

### 2. RM102 — Moog MF-102 Ring Modulator (catalogue name; not Boss)

#### Original

- **Topology:** modular-synth descendant (1998): input → DRIVE gain (soft saturation;
  LEVEL lamp green→yellow→red marks onset of audible distortion) → **OTA four-quadrant
  balanced modulator** multiplying input by a sine-like **carrier VCO** → MIX crossfade
  dry↔ring. A dual-waveform **LFO frequency-modulates the carrier** (exponentially, up to
  **three octaves** at full AMOUNT). CV inputs for carrier freq, LFO rate, LFO amount, mix,
  plus a carrier-input override. **No post-ring lowpass** (contrast Randy's Revenge).
  Sources: official Moog MF-102S manual <https://moogconnect.net/m/mfs/mf-102s.html>
  ("introduced in 1998… three complete modular functions"; carrier/LFO ranges below),
  <https://vintagesynth.com/moog/mf-102-ring-modulator>.
- Ideal balanced modulator ⇒ neither input nor carrier in output; real units leak a little
  of both, increasing with drive (see RMRR manual for the general statement).

#### Controls (exact, from Moog manual)

| Control | Law |
|---|---|
| FREQUENCY + LO-HI | carrier **LO 0.6–80 Hz, HI 30 Hz–4 kHz** |
| RATE | LFO **0.1–25 Hz** ("one cycle every ten seconds to 25/s") |
| LFO AMOUNT | carrier FM depth; full CW = **±3 octaves** |
| SQUARE-SINE | **LFO** waveform switch (sine-like ↔ square) — *not* the carrier |
| DRIVE | input gain into modulator saturation |
| MIX | crossfade direct → ring-modulated |

#### Quirks

- At carrier < ~20 Hz it is a tremolo (manual's own demo); above ≈20 Hz it turns rough/
  detuned as sum/difference pairs separate. Difference frequencies fold back up through zero.
- Square LFO = trill (carrier jumps), sine LFO = siren/vibrato sweep (manual).
- High DRIVE adds low-order saturation *before* multiplication (changes sideband balance)
  and increases carrier/input bleed.

#### Our DSP now (`MF_RING`, RM102 branch config `engine.c:1944`, process `engine.c:2441`)

- Carrier ranges copied from Randy's Revenge: LO 0.5–45 Hz, HI 18–2400 Hz, linear taper —
  wrong for this unit (should be 0.6–80 / 30–4000, log-ish taper).
- **LFO is amplitude modulation, not FM:** `osc *= 1.0 + depth*lfo` (`engine.c:2451`)
  with `tone=0` forcing AM. The Moog LFO bends carrier *pitch* by up to 3 octaves; an AM
  tremolo on the carrier sounds entirely different at LFO AMOUNT > 0.
- **SQUARE-SINE switch is wired to the wrong oscillator:** `g->shape` selects the *carrier*
  waveform in `MF_RING` process (`engine.c:2448`), so the switch toggles carrier sine/square.
  Worse, `mod_lfo()` (`engine.c:2012`) reuses the same `g->shape`, so the LFO becomes
  triangle (shape 0) or sawtooth (shape 1) instead of sine/square.
- DRIVE (`0.25+0.75·u`) merely scales wet level — no pre-multiplier saturation, no bleed
  growth with drive, no LEVEL-lamp law. (Catalogue has no OUTPUT knob; plugin adds one —
  correctly absent here.)
- `mod_tick()` also advances carrier phase by `rate·0.498` Hz (`engine.c:2029`) on top of the
  carrier increment in process — a small spurious detune ∝ LFO rate (also affects L6_RING).
- LFO rate max 20 Hz vs real 25 Hz (minor).

#### Upgrade path

1. Decouple oscillator choices: carrier always sine-like (soft-clip sine if desired);
   LFO waveform = its own stored field (sine/square from SQUARE-SINE).
2. Carrier: `lo: 0.6·(80/0.6)^u`, `hi: 30·(4000/30)^u` (log taper).
3. LFO→FM: `carrier_hz = carrier_base · 2^(amount · lfo · 3.0)` bipolar (manual default);
   AMOUNT default in catalogue is −127 (u=0) — keep.
4. DRIVE as pre-gain into the multiplier with a soft saturator (tanh at Q15 scale) and
   wet makeup ≈ inverse-ish; add small carrier bleed term `+ bleed·osc·drive` and input
   bleed ∝ drive² if budget allows (both are second-order; saturation matters more).
5. Remove the `mod_tick` phase2 advance for `MF_RING` (carrier owns phase2, as FREQSH does).
6. MIX crossfade structure is already correct — keep.

---

### 3. RMRR — Fairfield Circuitry Randy's Revenge

#### Original

- **Topology (all-analogue):** JFET input buffer → four-quadrant multiplier × **sine VCO**
  (SQ/SI switch can substitute a square carrier) → **2nd-order voltage-controlled lowpass
  on the wet path only** → MIX (fully dry → fully wet) → VOLUME (unity ≈ noon).
  Stereo CV jack is switch-programmable (expression or 2-channel CV; oscillator output can
  override the carrier input; OSC shorted to REF turns it into a plain variable LPF).
  Sources (primary, Fairfield PDFs):
  <https://cdn.shopify.com/s/files/1/0234/8231/files/RM-Specs.pdf> (manual),
  <https://cdn.shopify.com/s/files/1/0234/8231/files/RM-Programming.pdf> (CV reference),
  product page <https://fairfieldcircuitry.com/products/randys-revenge>.
- Manual is explicit about bleed: *"Ideally… none of the original signals should be present.
  In reality, all multipliers exhibit some degree of bleedthrough… more audible when higher
  gain is involved."*

#### Controls (exact, from manual)

| Control | Law |
|---|---|
| FREQ + HI/LO | carrier **LO 0.5–45 Hz, HI 18 Hz–2.4 kHz** |
| SQ/SI | carrier waveform square ↔ sine |
| LPF | wet-only 2nd-order lowpass cutoff |
| MIX | dry/wet |
| VOLUME | output level, unity ≈ noon |
| (CV) | FREQ and LPF are CV-summed with panel controls; 0–5 V useful at minima |

No LFO. Low carrier = trem/vibe/chop; high carrier = bells, tuned intervals, synth-like.

#### Our DSP now (`MF_RING`, RMRR branch `engine.c:1952`)

- **Carrier ranges are exactly right** (LO `0.5+44.5u`, HI `18+2382u`) and SQ/SI correctly
  selects carrier shape. `rate=depth=0` correctly disables LFO. Defaults all-centre (LOW,
  sine, ≈22 Hz) are musically sane.
- **LPF knob is dead:** config stores `tone=u2·0.5` (`engine.c:1955`) but `MF_RING` process
  never reads `tone` except for the L6 AM/FM test. The wet path has no lowpass at all —
  biggest RMRR gap.
- VOLUME mis-law: `drive=u0` scales the *wet product* (`0.25+0.75·drive`) before the mix
  crossfade, so it acts as wet gain, not output level; at MIX=0 the knob does nothing
  (real: VOLUME still sets output). No noon-unity behaviour.
- No bleed, no JFET buffer colour, square carrier is an ideal ±1 (aliases at 32 kHz strip
  rate when HI + square: harmonics to Nyquist fold back).
- `mod_tick` phase2 spurious advance is zero here (rate=0) — RMRR is the only ring voice
  unaffected by that bug.

#### Upgrade path

1. Add wet-only 2nd-order lowpass (one biquad per side, state already available) after the
   multiplier, before MIX; cutoff log-mapped from LPF knob (suggest ≈150 Hz–12 kHz; manual
   gives no Hz endpoints — flag as calibration choice).
2. Move VOLUME post-mix: `y = (x·(1−mix) + wet·mix) · (0.35+0.65u)`-style law with unity at
   centre (e.g. gain `2^((u−0.5)·2)` ≈ 0.5…2.0) to match "unity around noon".
3. Bandlimit the square carrier: generate square via tanh-shaped sine or 1-pole-smoothed
   sign (cheap anti-alias at 32 kHz).
4. Optional bleed: `wet += k·drive·(x + 0.3·osc)` with small k — reproduces the manual's
   gain-dependent bleed quirk cheaply.

---

### 4. L6_RING — Line 6 M13 "Ring Modulator" model

#### Original

Digital model in the M13/M9/M5 family (drive/mix-style panel knobs, modelled after modular
ring modulation). The Line 6 FX Parameters manual is the primary source and is explicit
about the AM/FM knob being a **continuous blend**:

> "Knob 4: Select AM or FM. Set to minimum for AM, maximum for FM, **or anywhere in-between
> to blend the two**. Knob 3: Adjusts your Wave Shape **from Sine to Square**."

Source: Line 6 M13/M9/M5 FX Parameters (Rev B),
<https://line6.com/data/6/0a060b316ac34f0593fabe278/application/pdf/M13%20M9%20M5%20FX%20Parameters%20-%20English%20(%20Rev%20B%20).pdf>
(Ring Modulator entry, Modulation Models chapter); model list
<https://line6.com/support/manuals/m13>.
The manual publishes **no Hz ranges** for Speed/Depth. In this model family Depth is the
carrier-frequency control and Speed the internal LFO — the reading our engine already uses
(comment `engine.c:1936`); treat the exact endpoints (engine: Depth→40–2000 Hz carrier,
Speed→0.1–20 Hz) as plausible-but-unpublished.

#### Controls

**SPEED** (LFO rate), **DEPTH** (carrier), **SHAPE** (sine→square morph, continuous),
**AM/FM SELECT** (continuous AM↔FM blend), **MIX**.

#### Quirks

- Mid-knob AM/FM gives hybrid sidebands (both ring sidebands *and* carrier wobble) — a sound
  neither pure AM nor pure FM produces.
- Shape morph changes carrier harmonic content continuously (sine = pure sum/diff pairs;
  square = odd-harmonic carrier sidebands), unlike a switch.

#### Our DSP now (`MF_RING`, L6 branch `engine.c:1935`)

- AM/FM is **binary**: `fm = tone>0.5` (`engine.c:2443`); FM = linear `carrier·(1+0.6·lfo)`,
  AM = `osc·(1+0.5·lfo)` with fixed depth 0.5. The manual's headline behaviour (blend) is
  unreachable, and AM depth is not tied to any knob.
- SHAPE is a **ternary switch** (sine / 50 % square / 25 %-pulse square — `engine.c:2448`),
  not the continuous morph. The middle setting produces a pulse carrier the real model
  cannot make.
- LFO waveform is coupled to SHAPE via `mod_lfo` (triangle/saw/fall) — Shape should morph
  only the carrier; the LFO in AM/FM ring models is sinusoidal.
- Carrier phase also gets the spurious `mod_tick` advance (≤ +10 Hz at Speed max) — see RM102.
- MIX law itself is correct.

#### Upgrade path

1. Store AM/FM as continuous `u3`: `fm_amt=u3`, `am_amt=1−u3` (or bipolar −1…+1); carrier
   `hz·2^(fm_amt·0.85·lfo)` (exponential, ≈±1.7 oct… tune to taste; manual gives no depth)
   and AM multiplier `osc·(1+am_amt·lfo)` with depth from… the blend only (keep 0.5→1.0 scale).
2. SHAPE continuous: `osc = (1−m)·sin + m·soft_square(sin)` with `m=u2`; drop the pulse mode.
3. Give the LFO its own sine (ignore `g->shape` in `mod_lfo` for this family) and remove the
   `mod_tick` phase2 advance.
4. Keep Speed/Depth ranges but mark them unverified against Line 6 documentation.

---

### 5. L6_FREQSH — Line 6 M13 "Frequency Shifter" model

#### Original

True single-sideband shift model ("modular synth classic"). Manual:

> "Similar to a ring modulator, but a ring modulator gives you both up and down shifted
> frequencies. **Here you can select just the up or down shifted frequencies, or set it to
> stereo.**" — Knob 1 Freq, Knob 2 Up/Down/Stereo, Knob 5 Mix.

Source: same Line 6 FX Parameters PDF as §4 (Frequency Shifter entry; screenshot default
≈110 Hz down). "Stereo" = up-shifted in one channel, down-shifted in the other (width
trick), **not** centre/no-shift. Hardware modular shifters (Bode/Moog style) build the
Hilbert pair with cascaded allpass phaser networks (usable ≈2+ octaves, imperfect images);
commercial DSP of the era typically used FIR Hilbert transformers. Internal Line 6
implementation is unpublished — judge ours against the *behaviour*, not the circuit.

#### Controls

**FREQ** (shift Hz; manual publishes no range — engine's 20–1000 Hz is plausible for this
family), **UP/DWN/ST** (3-position), **MIX**.

#### Quirks

- Every component shifts by the same Hz (inharmonic — low notes go bell-like/clangorous).
- Near DC and near Nyquist, image leakage (the unshifted sideband) appears; phaser-based
  hardware shifters leak most at band edges. Stereo mode decorrelates L/R pitch.
- Perfect SSB has constant latency (Hilbert group delay) — audible as a small pre-echo/lag
  against dry at MIX<100 % if the dry path isn't delay-matched.

#### Our DSP now (`MF_FREQSH`, config `engine.c:1975`, process `engine.c:2564`)

This is the most correctly-structured of the shared families: a real 31-tap FIR Hilbert
(15 nonzero taps, odd-symmetric, centre 2/π) builds the analytic signal, the real path is
delayed 16 samples (integer-aligned with the FIR centre), and quadrature mixing
`y = real·cos − imag·sin` with signed carrier phase in `phase2` (which `mod_tick` correctly
leaves alone). Direction, wraparound, and mix are right.

Gaps:

- **ST = broken:** shape 2 sets `dir=0` → wet ≡ dry (`engine.c:2578`). Real STEREO must
  shift up on one side and down on the other. `mod_process` receives `side`, so this is a
  one-line-per-side fix (use `side` to choose sign when shape==2).
- **Image rejection:** 31 taps at 32 kHz gives a very wide transition band; components below
  roughly 500 Hz–1 kHz leak the opposite sideband strongly (guitar fundamentals live there).
  Expect ring-mod-like contamination on low notes, worse than the Line 6 model.
- FREQ taper is linear 20–1000 Hz; default (centre knob) = 510 Hz up vs. manual screenshot
  110 Hz down (cosmetic).
- No anti-alias consideration for up-shifted HF content (at 32 kHz strip rate, content
  above ~15 kHz shifted up folds; mostly a non-issue for guitar-band loop content).

#### Upgrade path

1. Fix ST: `dir = shape==1 ? −1 : shape==2 ? (side? −1 : +1) : +1`.
2. Lengthen Hilbert to **63 taps** (31 nonzero — same multiply count as a 31-tap full FIR,
   group delay 31 samples): dramatically better low-frequency rejection. If slots are
   hot, a 6–8-section allpass Hilbert cascade is the cheaper classic alternative
   (accept its phase ripple down to ~150–300 Hz).
3. Log-taper FREQ (musically, 20 Hz resolution matters at the low end); keep 20–1000 Hz
   endpoints flagged as unverified.
4. Keep dry-path delay matched (already: wet latency is common to the mix blend).

---

### 6. CS3 — Boss CS-3 Compression Sustainer

#### Original

- **Topology:** feedforward compressor/limiter. Detector (opamp peak-rectifier pair) drives
  a control stage; the audio path is a VCA whose gain is slashed above threshold. Measured
  behaviour of the CS-3 circuit family (via the Behringer CS400 clone analysis): a
  **short-knee transition into heavy limiting** — once detector transistor switches turn on,
  output is hard-limited; this *limiter-like* action paradoxically preserves pick feel
  better than a smooth VCA law. Threshold in that test ≈ −30 dB (test setup, not a panel spec).
  Sources: <https://www.muzique.com/lab/compx.htm> (AMZ compressor lab),
  <https://www.ovnilab.com/reviews/bosscs3.shtml> (stock-pedal measured/behavioural review),
  Boss manual <https://static.roland.com/assets/media/pdf/CS-3_eng03_W.pdf>,
  Boss product page <https://www.boss.info/us/products/cs-3/> ("high-performance VCA circuit";
  Attack CW preserves attack, CCW controls spikes; Sustain ↑ = more compression).
- **Key law (OvniLab, stock unit):** it is an *extreme high-ratio squasher*. There is no
  input trim and most signals sit **over threshold most of the time**. Turning **SUSTAIN up
  boosts the signal further into the compression circuit and raises makeup gain** — i.e.
  Sustain simultaneously deepens squash *and* lifts the noise floor on decays (hiss swell);
  usable stock range is famously narrow (around/below 9–10:30 o'clock). Tone is a long,
  shallow shelf, flat at ≈1 o'clock. Minimum-Sustain end also loses lows. Manual warns
  explicitly: Sustain CW "you may hear noise or howling."

#### Controls

**LEVEL** (output; fully CCW = silence — manual), **TONE** (shallow treble shelf/cut),
**ATTACK** (detector attack time; CW = slower attack → pick transient retained, CCW = fast
limiting of spikes; Boss publishes no ms values), **SUSTAIN** (compression amount + makeup,
coupled; CCW ≈ limiter/leveling with least sustain, CW = max squash + noise swell).

#### Quirks

- Pumping/flattening inherent: sustained notes are held at threshold level, decays bloom
  with amplified hiss/hum (makeup gain) — the pedal's signature flaw.
- Pick attack overshoots before the detector switches clamp (hard knee) — percussive
  "spank" on top of squash.
- No threshold LED, no input gain — dynamics depend entirely on instrument level.

#### Our DSP now (`MF_COMP`, config `engine.c:1960`, process `engine.c:2456`)

- Directionally feedforward (envelope from input only) — correct family.
- **Scale bug (see cross-cutting note):** knee 0.05 at Q15 scale ⇒ `wet≈1/(1+depth)`
  constant; Sustain (`depth=0.1+4.9u`, max GR ≈ −14 dB at full) is a static level cut, not
  a ratio/threshold law. No makeup coupling, so no noise swell, no threshold behaviour at all.
- ATTACK direction is right (CW u↑ → `k=1/(1+rate·64)`↓ → slower env rise) but range is
  exaggerated: τ from ~0.4 ms (CCW) to ~100 ms (CW) at 32 kHz; real detector attack spans
  the ms-to-tens-of-ms class. Release fixed 0.0009 (τ≈35 ms) regardless of Sustain.
- LEVEL gain `0.7+0.6u` (0.7…1.3): never silent at CCW (manual: silence), barely boosts.
- TONE: post-compression 1-pole LP (1.8–13.6 kHz) blended 25 % dry — always darkens, can
  never add the real pedal's presence lift; flat point ≈1 o'clock not represented.
- Loop calibration assumes "CS-3 sustain reduction at defaults ×0.55" (`engine.c:3543`),
  consistent with the constant-gain behaviour above rather than true compression.

#### Upgrade path (cheap, dB-domain)

1. Normalize envelope (Q15 → dBFS-ish via `env/32768`), peak detector with log-tapped
   attack τ ≈ 0.5 ms (CCW) … 30 ms (CW), release τ ≈ 80 ms fixed (or weakly Sustain-coupled).
2. Static law: `GRdB = −(1−1/R)·max(0, envdB − (−30 dB))`, with ratio `R` rising with
   SUSTAIN (e.g. 2:1 → ∞:1) plus a short-knee softplus of ~3 dB to mimic the switch knee.
3. **Couple makeup to Sustain** (the signature quirk): `makeup_dB ≈ 0.5·|GRdB|` or a direct
   `+12·u_sustain` dB — this is what makes hiss swell on decays; without it CS3 is generic.
4. LEVEL: `2^((u−0.5)·3)`-style law reaching 0 at CCW (multiply by `smoothstep(u·3)`),
   unity near centre, boost available CW.
5. TONE: shallow shelf via LP/HP complementary blend (dry + LP path for cut; add presence
   by blending the HP complement at CW) with electrical flat at u≈0.65 (≈1 o'clock).

---

### 7. NS2RED — Boss NS-2 Noise Suppressor (Reduction mode)

#### Original

- **Topology:** VCA expander with fast envelope detection. Two modes: **REDUCTION**
  (noise attenuated by a fixed amount while playing continues — the footswitch just engages
  the effect) and **MUTE** (full silence toggle for tuning/breaks). Signature feature:
  **send/return loop** — detector senses the *input* (clean guitar) while the VCA sits in
  the *return* path, so noisy loop pedals are gated by the clean envelope. Boss: "advanced
  VCA and high-speed envelope-detecting circuits… suppress noise while retaining natural
  decay"; in-loop use is the recommended configuration.
  Sources: <https://www.boss.info/us/products/ns-2/> (threshold/decay definitions, modes,
  send/return rationale, −20 dBu nominal), articles
  <https://articles.boss.info/the-many-uses-of-the-boss-ns-2-noise-suppressor/>.
  Boss publishes **no dB scale for THRESHOLD and no ms for DECAY**; the manual's procedure
  is prescriptive (start CCW, turn CW until noise disappears; Decay CW = longer, more
  natural fade). The deleted catalogue slot NS2MUTE (ID 86 gap, `engine.c:1051`) correctly
  drops the MUTE mode from this REDUCTION-only slot.

#### Controls

**THRESHOLD** (level at which suppression begins), **DECAY** (time for sound to fade to the
reduced floor after input drops below threshold; CW longer), **MODE** switch
(Reduction/Mute — not stored in our REDUCTION slot).

#### Quirks

- Reduction ≠ mute: below threshold the signal is attenuated to a residual floor, not
  chopped to silence — note decays fade *into* the floor rather than being cut (naturalness
  is the design goal; conventional gates chop audibly).
- In-loop (send/return) gating avoids the classic problem of the gate listening to the
  distortion's own sustained noise and never closing.
- Threshold too high eats quiet-note decays (expander pumping on releases).

#### Our DSP now (`MF_GATE`, config `engine.c:1964`, process `engine.c:2469`)

- **Threshold scale bug — gate never closes:** `tgt = env > 0.002+0.02·drive` with Q15-scale
  `env` (hiss alone ≈ 8) is always 1. THRESHOLD knob range spans 0.004 of signal level.
  The −22 dB reduction floor exists in code (`0.08+0.92·gate`, ×0.85 mix) but is unreachable
  in the feedback loop; output is a constant ×0.85 (loop calibration ×0.70 at
  `engine.c:3542` papers over the level, not the behaviour).
- DECAY law: fall coeff `0.004+rate·0.01` → τ ≈ 2–7 ms — click-avoidance only, two orders
  below musically natural fades (tens-to-hundreds of ms class). Direction (CW longer) is right.
- Envelope attack 0.25/sample is appropriately fast; no hysteresis (moot while never closing).
- No sidechain split possible in one slot — detector necessarily hears the gated signal
  (documented limitation; the real pedal's in-loop trick needs a send/return pair).

#### Upgrade path

1. Threshold in Q15 units, log range ≈ 30…4000 (≈ −60…−18 dBFS re full-scale — calibrate
   against loop peaks ~10000, so 3000 ≈ −10 dB below limiter ceiling).
2. Hysteresis: open at `env > T`, close target at `env < T·0.6` (≈4 dB) to stop chatter on decays.
3. Decay: fall τ log-mapped ≈ 15 ms (CCW) … 400 ms (CW); gate rise τ ≈ 1 ms (pick-safe).
4. Floor: keep ≈ −22 dB in REDUCTION (code's 0.08) but make open gain unity (drop the
   fixed ×0.85; keep loop calibration honest afterwards).
5. (Architectural, optional) a future send/return *pair* slot could mirror the real topology;
   single-slot NS2RED cannot.

---

### 8. SG1SLOWGEAR — Boss SG-1 Slow Gear

#### Original

- **Topology:** a tweaked noise gate used backwards — VCA normally **closed/muted**; when
  the envelope crosses threshold, the control capacitor charges through the Attack network
  and the VCA fades in at that rate (violin swell). Sensitivity sets the **level going into
  the envelope detector** (detector gain), not a dB threshold per se. The Boss NS-1 is
  "a nearly identical circuit, just tuned for more sensitivity and faster attack" — same
  VCA+detector core, different charge/discharge tuning. One of the first (1979/80) and
  rarest Boss pedals.
  Source (detailed clone engineering notes with factory calibration):
  Aion FX Onyx documentation <https://aionfx.com/app/files/docs/onyx_documentation.pdf>
  (Introduction, Usage, Build Notes: stock attack cap values make even maximum Attack
  "almost unusably fast" without their range mod; factory trim calibrates −20 dBm in →
  −25 dBm out at Sens 12:00 / Attack full); schematics via
  <http://dirtboxlayouts.blogspot.com/2022/10/boss-sg-1-slow-gear.html>.
- **No release control on the stock pedal:** the discharge ("hold") time constant is fixed
  by component values and interacts with attack speed (Aion's added Release/Range switch
  exists precisely because the two caps interact).

#### Controls

**Sens** (detector input sensitivity), **Attack** (swell charge rate; pot 20 kB in clones).
Plus an internal output trimmer (factory-set, not a panel control).

#### Quirks

- **Double-trigger / retrigger behaviour:** while the control cap is charged (during swell
  and hold), additional picks do *not* restart the swell — notes played inside the hold
  window pass at full level un-swelled. A new swell requires the envelope to fall below
  threshold and the cap to discharge first. Fast legato therefore "leaks" through.
- Sensitivity too high: string noise/decay tails keep re-crossing threshold → gate hangs
  open, swell disappears. Too low: quiet picks never trigger.
- Stock tuning surprises players expecting 'cello swells: the slowest stock swell is
  still relatively quick (Aion).

#### Our DSP now (`MF_SWELL`, config `engine.c:1644`, process `engine.c:2107`)

```c
open = a/(a + drive*0.08 + 0.0005);            // drive(Sens) <= 0.047
env += (open>env ? rate : 0.0009)*(open-env);  // rate = Attack
gate += 0.06*(env-gate);
return x * (0.02 + 0.98*gate);
```

- **Scale bug:** with Q15-scale `a` (hundreds+), `open≈1` always; Sens knob changes the
  offset by ≤0.004 against signals ≥8. The −34 dB closed floor (`0.02`) is never reached.
- **Attack range far too fast:** rise coeff 0.002…0.062/sample ⇒ τ ≈ 0.5–16 ms at 32 kHz —
  a smoothing filter, not a swell. Even the slowest setting is below the real pedal's
  fastest musical swell region.
- **No trigger/hold logic:** `open` is an instantaneous soft function of |x| (no peak hold,
  no threshold crossing event, no discharge-then-retrigger cycle), fall τ fixed ≈35 ms.
  Double-trigger quirk cannot occur; instead every pick re-smooths the same way.
- What is right: output is a pure VCA multiplier with no tone colour, and there is correctly
  no release/tempo control.

#### Upgrade path

Implement the actual two-state machine (still tiny):

1. Peak envelope (fast attack/release ~1 ms/30 ms) in Q15 units; Sens = detector gain
   `1…40×` (log) or equivalently threshold `T` log-mapped ≈ 100…6000 units.
2. State CLOSED: when `env > T`, enter SWELL; `gate` rises toward 1 with τ from Attack,
   log-mapped ≈ 25 ms (CW/fast) … 700 ms (CCW/slow) — direction per clones: Attack knob
   sets charge rate; verify direction against Aion schematic convention when coding.
3. State OPEN: hold while `env > T·0.5`; when below, start release τ ≈ 150–300 ms fixed
   (stock-fixed hold behaviour) → back to CLOSED. Picks during SWELL/OPEN do not retrigger
   (faithful double-trigger leak).
4. Closed floor ≤ −60 dB (`0.001`); open gain unity.

---

### 9. SWATER — Fairfield Circuitry Shallow Water (K-Field Modulator)

#### Original

Primary source is Fairfield's own manual (block diagram included):
<https://cdn.shopify.com/s/files/1/0234/8231/files/KFM-specs.pdf?11739322096957905343>,
product page <https://fairfieldcircuitry.com/products/shallow-water>.

- **Topology:** plain analogue chorus/vibrato BBD core (delay "a few dozen milliseconds")
  whose **clock is modulated pseudo-randomly**:
  1. **Pseudo-random generator** (microcontroller program): outputs *random stepped voltages
     separated by random time intervals*; RATE sets the overall interval range.
  2. **Filter/integrator:** slews the steps; **DAMP sets the slope** (min = near-instant
     jumps, max = slow drift heard as chorus with dry mixed in). RATE×DAMP×DEPTH interact
     strongly (manual calls this out repeatedly; at high RATE+DAMP the integrator can't
     pass the steps and perceived modulation collapses — "normal").
  3. **Depth** scales the CV into the voltage-controlled BBD clock driver.
  4. Post-BBD **recovery filter + gate:** the input envelope follower modulates a lowpass
     (the "LPG" — low-pass gate); LPG knob = envelope amount. Low LPG → darker, chokes
     subtle notes, less sustain; high LPG → brighter, more sustain, BBD noise revealed.
     An internal **LPG-adjust trimpot** sets the recovery filter's resting frequency
     (sensitive; not a panel control). This is the "gate" part of the LPG family behaviour:
     quiet signals are literally low-passed/choked by the closing filter.
  5. MIX: full wet = vibrato, dry added = chorus. VOLUME: unity ≈ noon, "plenty of output".
     Input BOOST/PAD jumpers (±6 dB, impedance) are internal, correctly not panel controls.

#### Controls

**RATE** (random-step interval range, "rare to nervous"), **DAMP** (modulation slope/slew),
**DEPTH** (modulation amount into clock), **LPG** (envelope→recovery-LPF amount),
**MIX**, **VOLUME**.

#### Quirks

- Never repeats: random intervals × random targets × slewing ⇒ non-cyclic pitch wander.
- RATE+DAMP interaction: fast steps into a heavily damped integrator vanish (manual warns).
- LPG debounce/gating: subtle/low notes are choked or darkened at low LPG because the
  recovery filter only opens with envelope; combined with BBD noise, high LPG can hiss.
- Full-wet vibrato pitch jumps are tape-like, not chorus-LFO smooth, at low DAMP.

#### Our DSP now (`MF_WATER`, config `engine.c:1654`, process `engine.c:2117`)

What exists: a short delay line is read at a randomly-jittered fractional position, output
lowpassed, enveloped, mixed, and fed back 0.32 into the line. The *idea* (random modulated
delay + envelope-gated wet) is present; almost every law is misassigned:

- **DAMP is wired to the wrong node:** config maps DAMP→output lowpass
  (`a[0]=op1_a(11000−9500·tone)`, `engine.c:1666`). On the pedal, DAMP is the **slew of the
  modulation CV**. Engine DAMP darkens audio; it does not smooth the random walk at all.
- **Random source is per-sample white jitter, not a stepped random walk:** the refresh test
  `(uint32)(phase·SRATE) != w[0]` (`engine.c:2124`) fires on almost every sample once
  RATE ≥ 1 Hz (phase·SRATE advances by `rate` per sample), so the read offset jumps to a new
  uniform random value ~32 000×/s. No step intervals, no integrator state. Result is
  audio-rate pitch noise through the (misassigned) output LP, not stepped+slewed wander.
- **LPG law is quadratic (scale bug):** `wet = hp·drive` where `hp` is a Q15-scale envelope
  of |lp|; output term `lp·hp·drive` grows with the *square* of level (see cross-cutting
  table). There is no recovery-filter cutoff modulation and no choke threshold — LPG
  behaves as a level-dependent distortion drive, not a lowpass gate.
- **Delay too short / wrong coupling:** line length 96–256 samples @44.1 k → 70–186 @32 k
  ≈ **2.2–5.8 ms**, and DEPTH knob changes both line length *and* jitter amount
  (`engine.c:1658,1660`). Manual abstract: BBD delay of "a few dozen milliseconds".
- **Spurious 0.32 feedback** (`x + 0.32·lp` into the line, `engine.c:2133`): the real pedal
  is a single-pass modulated delay (vibrato/chorus), no regeneration. In-loop this adds
  comb/regen colour the original doesn't have.
- VOLUME gain 0.35–1.0 (`extra`) never boosts; real unity is at noon with headroom above.
- L/R random draws are decorrelated (shared `chan_rnd(c)` consumed per side) — the original
  is mono with one K-field; coherent L/R would be more faithful for a mono pedal in stereo.

#### Upgrade path (all cheap; one RNG draw per step, two one-poles)

1. **Step generator:** keep `next_change` countdown in samples; on expiry draw
   `target = uniform(−1,1)` and `interval = exponential(mean = SRATE/rate)` with
   rate = 0.3…15 Hz from RATE. (True random intervals, per manual.)
2. **Integrator (the real DAMP):** `cv += slew·(target−cv)` per sample, `slew` from DAMP
   log-mapped ≈ 1.0 (min, instant steps) … 0.0005 (max, ~60 ms drift). This one pole
   replaces the current output-LP misassignment and creates the RATE×DAMP interaction free.
3. **Delay:** base length ≈ 320–640 samples @32 kHz (10–20 ms); read pos =
   `base + cv·depth·0.30·base` (fractional, existing `mod_read_age_len`); DEPTH scales only
   amount (not length). Remove the 0.32 feedback (single-pass wet).
4. **Recovery:** fixed gentle reconstruction LP ≈ 6 kHz (BBD) *plus* envelope-modulated LP:
   cutoff coeff from `env_norm = hp/(hp+K)` (K ≈ 600 Q15 units), `fc` slewing
   ≈ 800 Hz (closed) … 8 kHz (open) scaled by LPG amount; wet gain = `env_norm`-gated with
   a soft threshold so low LPG chokes quiet notes (manual behaviour). This replaces
   `lp·hp·drive` with a normalized law.
5. VOLUME: post-mix gain, unity at centre, ≈0.5…2.0 (`2^((u−.5)·2)`).
6. Optional: share one random sequence across L/R (draw once per step per slot, not per side)
   for mono-faithful coherence.

---

---

## 8. Consolidated fidelity roadmap

Ordered by impact per unit effort across the whole catalogue. Tier 0 items
are correctness bugs (dead knobs, inverted laws, impossible thresholds) —
several are one-liners. Tier 1 fixes headline knob laws catalogue-wide.
Tier 2 is shared DSP primitives. Tier 3 is architecture (memory, rates,
stereo). Per-effect detail lives in sections 3–7.

**Implementation status (v0.3.0):** Tier 0 is implemented (Q15 envelope
units, AW-2/Mu-Tron remaps, tremolo/octave/ring laws, dead-knob wiring,
DEM remap, PH-100 stages/presets, tap-flag removal), as is most of Tier 1
(reverb Tone→per-comb damping + send-law mix, per-identity wet laws,
chorus/vibrato rescaling to chip physics, DM-2 log clock law, gated/
ducking retiming, SG-1 state machine) and the Tier-2 SVF core shared by
MODFLT/AW-2/Mu-Tron/Cry Baby, per-side phaser laws, and the 63-tap Hilbert
shifter. Also implemented in v0.3.0: feedback-diode clipper structure +
diode curve and per-topology drive spans (drive cluster), 4× clipper
oversampling, SL-2 TYPE/VARIATION pattern tables with tempo law, mod-bank
growth to 5644 samples (pre-delay to ~105 ms, RV7REV window to ~53 ms,
DD5REV blocks to ~78 ms), pitch-feedback shimmer replacing the rectifier
fold, fractional modulated reads + spring tank saturation/dispersion
wobble, and 4-voice GRANREV polyphony with diffuser. Implemented in
v0.4.0: per-pedal drive spans with slew limiting (LM308/741 rates in the
oversampled clipper), dispersive allpass-in-feedback springs, and the
48 kHz strip rate (SRATE-relative laws throughout; loop pitch and all
timescales verified unchanged). Implemented in v0.5.0: a two-line
dispersive physical spring model (series dispersive lines with
frequency-dependent loss, replacing the comb network for spring slots),
true LP+HP tone blends for the Muffs, TS808 in-loop 723 Hz feedback cap,
DS-1 Q2 booster, HM-2 resonant COLOR MIX branches with coring deadzone
and HM-2W Custom mode, Blue Box absolute Schmitt threshold, Tone Machine
rectifier-ahead-of-clipper topology, transient-aligned DD-8 GLT capture,
and exponential rate laws catalogue-wide. Implemented in v0.6.0:
per-model measured clip curves (knee/asymmetry per pedal, germanium
diode stages for the Fuzz Face), Klon dual-gang clean-blend law, and an
early-reflections stage for room/hall/plate/chamber/tile/cave modes.
Implemented in v0.7.0: MT-2 fixed pre-distortion gyrator peak + 105 Hz
BASS gyrator with fixed scoop bias + parallel-HP HIGH shelf, two-pole
loss + multi-tap pickup spring refinement, long banks for DD-5 reverse
(200 ms blocks) and RV-7 reverse (~0.47 s window), SL-2 stereo dual-path
gates, per-pedal drive taper shaping (feedback-pot laws), pickup
source-impedance volume interaction, germanium bias temperature wander,
and extra hall diffusion. Implemented in v0.8.0: MT-2's fixed 4.9 kHz
post scoop and spring drip excitation with transducer saturation.
Implemented in v0.9.0: an FDN (feedback delay network) engine with
Hadamard mixing for hall/plate-class modes, spring formant resonator +
drip/crash refinements, and strike-triggered GLT capture. Still
remaining: only fine spring-tank refinements, and the
unpublished-internals ceilings noted per section (proprietary Boss/Line 6
algorithms, SL-2 factory pattern data, DD-8's true footswitch gesture)
where approximation is the limit. v0.9.0 additionally passed a full
emulator verification suite: all-pages and per-page help screenshots,
pads/touch/transport/panic/freeze/tap interactions, an all-104-effects
sweep plus all-min/all-max param extremes for every effect (no silent
or clipping slots beyond the by-design zero-gain cases), preset
save/load round-trip, state persistence across restarts, 120 s
stability, 44.1/48/96 kHz parity, and the browser-emulator server
smoke test.

### Tier 0 — correctness (dead or inverted controls)

| Fix | Where |
|---|---|
| Envelope units → Q15 (CS3 Sustain, NS2 gate, SG1 Sens/swell, SWATER wet) | `MF_COMP/MF_GATE/MF_SWELL/MF_WATER` (§1.1, §7) |
| AW-2: un-pin fc from 120 Hz; MANUAL→centre, SENS→detector gain, RATE→LFO only | `MF_AUTOWAH` (§6) |
| Mu-Tron III: PEAK→resonance, GAIN→detector drive (dead today), DRIVE→up/down inversion | `MF_AUTOWAH` (§6) |
| Tremolo depth law: trough → 0 (delete 0.5× floor); TR-2 WAVE = continuous triangle→square morph; PN-2 true complementary pan | `MF_TREM` (§6) |
| DS-1 tone blend `mix` never set; Distortion+/250 HP law inverted (720 Hz belongs at max gain) | `dirt_config` (§3) |
| OC-2: OCT 1 is a rectified 2f buzz, OCT 2 is the ÷2 voice, ÷4 doesn't exist — rising-edge ÷2→÷4 + Schmitt prefilter + independent mix law | `MF_OCT` (§7) |
| VB-2 RISE TIME envelope + wet-only law; MODE latch/unlatch/bypass states | `MF_DELAY`/VB2 (§5) |
| Verbzilla TRAILS, TrueSpring LEVEL, Randy's Revenge LPF, Barber Pole MIX, Uni-Vibe Volume/Level: wire the dead knobs | respective branches (§4–§7) |
| DEM remap: COLOR→feedback, RANGE→base delay, RATE→rate; FILTER MATRIX freezes the sweep | `MF_DELAY`/DEM (§5) |
| PH-100: 4→6 stages, INTENSITY = 4 discrete presets; remove tap flags hardware doesn't have (Phase 90/45/100, Small Stone, PH-2, PN-2, TR-2, AW-2, Uni-Vibes) | `MF_PHASER` (§6) |
| Tri-Chorus depth-min fallback; Dimension switches are a preset table, not voice count (5th tap silently capped) | `MF_DELAY` (§5) |
| MF-102: LFO is FM (±3 octaves) not AM; SQUARE-SINE drives the LFO not the carrier; drop spurious `mod_tick` carrier advance for all `MF_RING` | `MF_RING` (§7) |

### Tier 1 — headline knob laws, catalogue-wide

- **Reverb Tone/Damping/Liveliness → per-comb loop damping + RT60-derived
  loop gain** (`g = 10^(−3·T/RT60)`), removing the `0.75+0.5·tone` shortcut
  (§4). Small change, fixes every reverb mode's headline knob.
- **Per-effect wet/dry laws**: send-law (dry unity) for RV-6/HOF2/F6G15/
  TrueSpring/RV7/DM-2/CE-5/DD-8/DD-5; crossfade only where the original
  crossfades (Context, Verbzilla, CE-1 chorus); wet-only for VB-2 and
  CE-1 vibrato (§4, §5).
- **Rescale chorus/vibrato centres & swings to chip physics** (CE-1
  1.3–4.1 ms/±1.4 ms, CE-2/CE-5 ~6 ms, VB ~4 ms; swings ±1–2 ms) and fix
  DM-2's double-scaled 20–300 ms clock law with clock-tracking bandwidth
  and glide-instead-of-clear on REPEAT RATE (§5, §1.6).
- **Retiming**: gated reverb nonlinear sustain-then-cut; ducking at
  phrase rate; SG-1 threshold→swell (τ 25–700 ms)→hold→release state
  machine; NS-2 decay τ 15–400 ms with hysteresis (§3, §7).
- **Exponential knob laws** for rates/frequencies/decays instead of the
  universal linear `ctl_u` mapping (§1.3).

### Tier 2 — shared DSP primitives

- **Feedback-diode clipper** (`y = x + D(gain·x − x)`, HP/LP inside the
  difference path) + **diode-to-ground primitive** (Shockley-style, per-device
  Vf, series-R, asymmetry): fixes TS808, Klon, RAT, DS-1, Distortion+,
  250, both Muffs, MT-2/HM-2 stages (§3).
- **Oversampling**: ADAA or 4× polyphase in `clip_run` replacing linear
  interpolation + sparse FIR — biggest fuzz/edge-quality win at 32 kHz (§3).
- **Slew limiter** (LM308/741 rates) as one state in the clipper (§3).
- **Honest drive/level laws** per pedal (12–2305× ranges), makeup moved
  to the loop regulator (§3).
- **2-pole SVF core with saturation** shared by MODFLT/AW-2/Mu-Tron/Cry
  Baby (constant-Q LP/BP/HP, resonance to self-oscillation) (§6).
- **True feedback resonance** for phasers (signal feedback around the
  stage chain) and **depth = sweep width only** at fixed designed mix;
  50/50 mix for full notches on Phase 90/45, Small Stone (§6).
- **Per-side LFO phase/gain laws** — one infrastructure change unlocking
  BF-3 GATE/PAN, Dimension, Tri-Chorus routing, rotary counter-rotation,
  PN-2 pan, stereo phasing (§4–§6).

### Tier 3 — architecture and memory

- **Reverb bank growth/reallocation**: predelays to ≥150 ms, a dedicated
  long buffer for RV7REV and DD5REV-class reverse blocks (pool has the
  headroom; the 2822-sample bank is the binding constraint today) (§3, §5).
- **Spring engine**: dispersive 33/41 ms lines with frequency-dependent
  decay (Accutronics-class RT codes), drip/chirp from transverse-wave
  reflections, DWELL as tank drive + saturation — one engine serves
  RV6/HOF2/VZ×2/F6G15/TrueSpring (§4).
- **Shimmer/Octo pitch-feedback engine** replacing the rectifier fold
  (Boss/TC documented method, feedback-path low-cut) (§4).
- **Early-reflection stage** (sparse taps 1–80 ms) + more output
  allpasses + L/R comb decorrelation + interpolated modulated reads (§4).
- **GRANREV polyphony** (concurrent grains, Clouds-class 40–60 voices
  vs. today's single sequential grain per side) + diffuser stage (§4).
- **Strip rate 32→48 kHz** and/or float reverb banks: removes the 16 kHz
  ceiling, the 320/441 scaling-bug class, and Q15 tail grit (§1.6).
- **SL-2 pattern tables** (88 hardware patterns) with tempo-division
  clocking (§6); **DD-8 GLT momentary capture** locked to hold-start
  (§5); **Shallow Water chain** (stepped random K-field intervals,
  DAMP as modulation-CV slew, normalised LPG, 10–20 ms base) (§7).

### Device-model notes that bound fidelity

Some originals cannot be matched exactly from published information, and
the sections say where: Boss digital reverb/delay internals, Line 6 M13
model internals, DD-8 GLT trigger timing and BF-3 ULTRA internals are
manual-plus-successor inference. For analogue units the binding limits
are component tolerance (no two Phase 90s or germanium Fuzz Faces agree —
a "specimen" bias/stagger choice is the honest target, which the current
identical-strip design already embodies) and guitar-pickup interaction
(input impedance/cleanup), which a line-level board cannot reproduce
except as a fixed source model.


## 9. Sources

### drive part

### Bibliography (per-effect primary sources used above)
- CLEAN: https://www.jimdunlop.com/content/manuals/M133.pdf · https://electrosmash.mas-effects.com/mxr-microamp.html
- TREBLE: https://electrosmash.mas-effects.com/dallas-rangemaster.html · http://www.geofex.com/article_folders/rangemaster/drm.htm
- SCREAM: https://electrosmash.com/posts/tube-screamer-analysis · http://geofex.com/article_folders/tstech/tsxtech.htm
- PONY: https://electrosmash.mas-effects.com/klon-centaur-analysis.html · https://bench.swellamps.com/overdrive-klon-1994
- RODENT: https://electrosmash.mas-effects.com/proco-rat.html · https://cushychicken.github.io/ltspice-proco-rat
- DS1: https://electrosmash.mas-effects.com/boss-ds1-analysis.html · https://bench.swellamps.com/distortion-boosted-1994
- DISTP: https://electrosmash.mas-effects.com/mxr-distortion-plus-analysis.html · https://guitarpcb.com/mxr-distortion-analysis/
- OD250: https://generalguitargadgets.com/effects-projects/distortion/dod-overdrive-250/ · https://freestompboxes.org/museum/gaussmarkov.net/tools/software/ltspice/ltspice-analysis-and-the-dod-overdrive-250/
- OCD: https://www.zikinf.com/manuels/fulltone-ocd-manuel-utilisateur-de-la-ocd-v2-en-64441.pdf · https://musicradar.com/how-to/the-fx-files-fulltone-ocd · https://analogisnotdead.com/article34/circuit-analysis-fulltone-s-ocd
- HM1: https://www.boss.info/global/products/hm-2w/ · https://bench.swellamps.com/distortion-eq-1983 · https://davidrossmusicalinstruments.com/boss-hm-2-circuit-analysis · https://manuals.plus/asin/B098DLPFSF.pdf
- METAL: https://electricdruid.net/boss-mt-2-metal-zone-pedal-analysis
- PUFF: https://electrosmash.mas-effects.com/big-muff-pi-analysis.html · https://www.bigmuffpage.com/Big_Muff_Pi_versions_schematics_part1.html · https://guitarscience.net/papers/bigmuff.pdf
- FF: https://fuzzcentral.ssguitar.com/fuzzface.php · https://guitarpcb.com/fuzz-face-analysis/ · https://bench.swellamps.com/fuzz-ge-2t-1966/
- PERC: https://bench.swellamps.com/fuzz-ge-si-1975 · https://aionfx.com/app/files/docs/particle_documentation.pdf · https://reverb.com/news/the-curious-cult-of-the-harmonic-percolator
- OPUFF: https://ehx.com/products/op-amp-big-muff-pi · https://ehx.com/wp-content/uploads/2021/01/op-amp-big-muff-pi-manual.pdf · http://www.kitrae.net/music/big_muff_op_amp_history.html
- OCTFUZZ: https://bench.swellamps.com/fuzz-octave-diode-1971 · https://generalguitargadgets.com/effects-projects/octave/foxx-tone-machine/
- GOLD: https://www.earthquakerdevices.com/acapulco-gold · https://www.ti.com/lit/ds/symlink/lm386.pdf
- BLUEBOX: https://www.jimdunlop.com/content/manuals/M103.pdf · https://www.freestompboxes.org/viewtopic.php?t=2538 · https://parasitstudio.com/resources/cmosworkshop/

### phaserfilter part

## Source index

- R.G. Keen, Geofex — phaser/flanger technology (MXR 45/90 JFET stages,
  Small Stone OTA stages, Univibe discrete/LDR stages, feedback practice):
  http://www.geofex.com/Article_Folders/phasers/phase.html
- R.G. Keen — Technology of the Univibe (lamp/LDR lag, cap values, mixer,
  cancel, input Z): https://web.archive.org/web/20070622014445/http://geofex.com/Article_Folders/univibe/univtech.htm
- J.O. Smith, CCRMA — Phasing: https://ccrma.stanford.edu/~jos/pasp/Phasing.html
- Phaser (effect) overview/history: https://en.wikipedia.org/wiki/Phaser_(effect)
- Uni-Vibe overview: https://en.wikipedia.org/wiki/Uni-Vibe
- Wah-wah pedal (incl. fixed/cocked use): https://en.wikipedia.org/wiki/Wah-wah_pedal
- OTA operation/linearity: https://en.wikipedia.org/wiki/Operational_transconductance_amplifier
- Korg MS-20 filter practice: https://en.wikipedia.org/wiki/Korg_MS-20
- Tremolo (amplitude variation): https://en.wikipedia.org/wiki/Tremolo
- Dunlop MXR Phase 90 M101: https://www.jimdunlop.com/mxr-phase-90/
- Dunlop '74 Vintage Phase 90 (hand-matched FETs): https://www.jimdunlop.com/mxr-74-vintage-phase-90/
- Dunlop Script Phase 90 LED CSP101SL: https://www.jimdunlop.com/mxr-script-phase-90-led/
- Dunlop MXR Phase 100 M107 (4-position INTENSITY): https://www.jimdunlop.com/mxr-phase-100/
- Dunlop Cry Baby Standard GCB95 (Fasel): https://www.jimdunlop.com/cry-baby-standard-wah/
- EHX Small Stone (RATE/COLOR): https://www.ehx.com/products/small-stone/
- Boss PH-3 (STAGE/RISE/FALL/STEP/tap): https://www.boss.info/global/products/ph-3/
- Boss TR-2 (WAVE triangle→square; PN-2 comparison): https://www.boss.info/global/products/tr-2/
- Boss SL-2 Slicer (88 patterns, TYPE/VARIATION/ATTACK/DUTY/TEMPO/BALANCE): https://www.boss.info/global/products/sl-2/
- Boss legacy manual locators PH-2/PN-2/AW-2: https://www.boss.info/global/support/by_product/ph-2/ · https://www.boss.info/global/support/by_product/pn-2/ · https://www.boss.info/global/support/by_product/aw-2/
- Musitronics Mu-Tron III (controls verbatim + specs): https://mu-tron.com/vintage-musitronics/mu-tron-iii/
- Mu-Tron product/opto lineage: https://mu-tron.com/products/
- Line 6 modulation models (Barber Pole / Pattern Tremolo lineage): https://line6.com/

### pitchdynamics part

### Sources used

- Boss OC-2/CS-3/NS-2: <https://www.boss.info/us/products/oc-2/>,
  <https://www.boss.info/us/products/cs-3/>,
  <https://www.boss.info/us/products/ns-2/>, CS-3 manual
  <https://static.roland.com/assets/media/pdf/CS-3_eng03_W.pdf>
- OC-2 circuit analysis: <https://championleccy.com/2018/01/01/project-2-the-rotund-robot-part-2-analysing-schematics/>,
  <https://championleccy.com/2018/01/15/the-rotund-robot-3-more-info-and-research/>
- Moog MF-102: <https://moogconnect.net/m/mfs/mf-102s.html>,
  <https://vintagesynth.com/moog/mf-102-ring-modulator>
- Fairfield manuals (PDF): Randy's Revenge
  <https://cdn.shopify.com/s/files/1/0234/8231/files/RM-Specs.pdf>,
  <https://cdn.shopify.com/s/files/1/0234/8231/files/RM-Programming.pdf>;
  Shallow Water <https://cdn.shopify.com/s/files/1/0234/8231/files/KFM-specs.pdf?11739322096957905343>
- Line 6 M13 FX Parameters:
  <https://line6.com/data/6/0a060b316ac34f0593fabe278/application/pdf/M13%20M9%20M5%20FX%20Parameters%20-%20English%20(%20Rev%20B%20).pdf>
- CS-3 behaviour: <https://www.ovnilab.com/reviews/bosscs3.shtml>,
  <https://www.muzique.com/lab/compx.htm>
- SG-1: Aion FX Onyx (SG-1 adaptation) documentation
  <https://aionfx.com/app/files/docs/onyx_documentation.pdf>
- Our DSP: `engine.c` (MF_OCT/MF_RING/MF_FREQSH/MF_COMP/
  MF_GATE/MF_SWELL/MF_WATER in `mod_config`/`mod_process`), plus a numerical replica
  simulation of the MF_OCT divider logic run for this report (results quoted in §1).
