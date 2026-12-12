# NIMB-Vibe cheat sheet (v0.9.0)

Pocket no-input mixing board · 4 true-stereo feedback strips · 104 effects/slot.
Strips run at **32 kHz**; the host rate (44.1/48/96 kHz…) only changes the output resampler.

## First 30 seconds

- First boot loads a **demo patch** (CH1 RODENT · CH2 HOF2HALL · CH3 DD5REV · CH4 SCREAM, gain 64) so the board sings immediately. Keys/pads strike it.
- **HOME** (tap) shows what every control does on the open page. **RETURN** closes it, or goes back to MIX.
- **K1–K6** along the right of ENTER are the pages: **MIX · FX · LOOP · OUT · USER · GLOBAL** (also tappable tab row).
- No input connected → each channel **feeds back its own loop**. Input present → that channel becomes a **stereo FX board** (see below). MIX strips show `FX IN` or `FEEDBACK` live.

## Controls at a glance

| Control | Job |
|---|---|
| Encoders 1–4 | The four values drawn above F1–F6 on the open page |
| SHIFT + encoder | ×6 coarse |
| A knob | Select channel (preset slot on USER) |
| B knob | Select insert slot (FX page; preset on USER) |
| DATA knob | Select channel; hold ENTER/DATA-push 0.6 s = FOCUS walk (then DATA+ENTER reaches every encoder/key) |
| ENTER / PLAY | Tap tempo |
| STOP | Panic mute toggle (exact silence) |
| REC | Save state now |
| OCT −/+ | MIX: encoder bank · FX: browse → params A → params B |
| HOME tap | Help overlay for the open page (host opens library on HOME held) |
| RETURN | Close help, else back to MIX |
| Pads 1–4 / 5–8 / 9–12 / 13–16 | Select channel / mute channel / strike channel / select slot (opens FX) |
| White keys (C D E F G A B) | **Select effect slot** FX1–FX4 (cycles) and open the FX page — FM-1 style, notes do not strike |
| Black keys (C♯ D♯ F♯ G♯ A♯) | Select channel CH1–CH4 (cycles) |
| Touch | Tab row = pages; MIX strips = channel; FX rows = slot; USER rows = preset; OUT rows = matrix row; drag encoder columns |

## The pages

### MIX (K1) — start page here (RETURN returns here)
Four strips: input mode, OUT level, GAIN, pan, mute, source, slot names (red = bypassed).

- Bank 0 encoders: **GAIN · OUT · PAN · LOW** — bank 1 (F2 or OCT±): **MID · HIGH · LOOP · INPUT**
- F-keys: `MUTE · BANK · SOLO · STRIKE · CH− · CH+`
- **SOLO** (mixer convention): soloing one channel mutes the others structurally.
- INPUT per channel: `SUM` (stereo pair) / `L` / `R` / `OFF` — this is your FX-board source select.

### FX (K2)
- Browse mode encoders: **EFFECT** (steps the 104-slot catalogue in order, NONE included) · **FAMILY** (jumps Drive→Distortion→Fuzz→Reverb→Delay→TimeMod→PitchMod→FreqMod→Dynamics→Filter) · **SLOT** · **MODE** (→ params)
- Params mode (F2 or OCT+): encoders are the effect's real params, bank A = params 1–4, bank B = 5–8. NO-OP slots are skipped. Changing effect loads its factory defaults and returns to params A.
- F-keys: `BYPASS` (crimson everywhere) · `MODE` · `NONE` · `RND` (randomise only the visible param bank) · `CH−` · `CH+`
- Bypass is true bypass — except DD-8 GLT / RV-7 Reverse with CARRYOVER/TAILS on, and **Verbzilla with TRAILS on**, which keep decaying.

### LOOP (K3) — your drone controls
- Encoders: **LOOP length · DRIFT DEPTH · DRIFT RATE · DRIFT MODE** (OU stochastic walk / HUM mains)
- F1 `FREEZE`: loop length jumps to max and the reader cycles the captured span through the inserts with no writes (release by lowering length or F1 again). F2/F3 halve/double the length.
- Numbers shown are panel counts (32…3072). Heard delay ≈ panel × 0.0172 ms (420 ≈ 7.2 ms, 3072 ≈ 53 ms). Short loops whistle high; long loops drone low. Length changes glide — nothing is cleared.

### OUT (K4)
- Encoders 1–4: the selected channel's **matrix row** sends (to CH1…4).
- F-keys: `ROW56` (defaults) · `CLEAR` · `DIAG` · `SRC` (cycle input source) · `CH−` · `CH+`
- **The matrix is monitor routing only — it never feeds any strip's loop.** Zeroing a row fades audibility; it does not stop feedback (there is a small private self-send floor by design). To silence a loop: strip MUTE or GAIN down.

### USER (K5)
Four preset slots as big text: encoder/A/B or tap selects (`HERE` cursor), `SAVED` bright / `EMPTY` dim.

- F1 `LOAD` · F2 `SAVE` (writes the whole live board; nothing is written until you ask) · F3 `FACTORY` (blank desk: all NONE, gain 0) · F4 `CLEAR` · F5 `DEMO` patch · F6 `STATE`
- REC also saves state. The host's save request (DAW project save / shutdown) writes `state.nim4` automatically.

### GLOBAL (K6)
- Encoders: **MASTER · TEMPO (BPM) · UNIT NOISE · OS 2X** (oversampled clippers on/off)
- F-keys: `TAP` · `PANIC` · `STATE` · `STRIKE*` (all channels) · `HELP` · `RESET` (engine DSP reset; settings preserved)
- Readouts: tempo in BPM **and Hz** (0.01–20 Hz range), **POOL FREE** blocks (256 B each, 4096 total — big DD-5/RV-7/DD-8 banks eat pool; exhausted banks hard-wire dry), **WATCHDOG** (NaN resets; should stay 0), per-channel FX-board/feedback meters.

## The FX board (input mode)

- Detection is per channel: signal above ≈−34 dBFS on the selected source flips that channel to FX-board mode (short hold covers gaps; crossfade both ways). Below that, or with source `OFF`, it feeds back.
- All four channels hear the same host input by default (`SUM`). Use `L`/`R` per channel to split one stereo feed into four independent stereo chains — e.g. CH1 = L through dirt, CH2 = R through modulation, CH3 = SUM through reverb.
- A quiet input also **darkens** (pickup source model: quiet playing ≈900 Hz corner, loud ≈7 kHz) — turn the source up for brightness, like a guitar volume knob.
- In the browser emulator the "input" is your microphone: headphones on, or the board will hear its own speakers.

## Sound tips

**Making it sing (no-input):** loop gain is set by channel GAIN + EQ + loop length + insert makeup — not by the matrix. Gain 0 (factory) is deliberately subcritical (hiss only); ≈40–70 starts to edge/sing with most inserts. Keep one strip's EQ peak aligned with a comb tooth (LOW band is the main lever).

**Drones:** LOOP page → long length + FREEZE, drift depth up for slow movement, a reverb or granular insert after a dirt insert. Lowering length while frozen unfreezes into writes again.

**Stacks:** multiple dirt inserts in one strip behave like cascaded pedals (feedback-diode clipping, per-pedal knees). If a stack locks onto one whistle tooth, back off the earlier pedal's drive or move its tone — the loop-nearest insert dominates pitch.

**Reverbs:** Tone/Damping is now real per-comb damping (dark tails decay HF-first). RV-6/HOF2/Fender/TrueSpring/RV-7 are send-law (dry stays unity); Context/Verbzilla crossfade. Springs: DWELL is tank drive + decay; loud hits trigger drip chirp. Shimmer/Octo is pitch feedback (+12/+24 cascade). HOF2 PRE-DELAY / Context DELAY / Verbzilla TIME now reach real ranges (~100 ms); CTX GATED's gate length follows DECAY.

**Delay/mod:** TEMPO (tap or knob) scales only effects that have tap on the hardware (PH-3, SL-2, Line 6 models, delays/reverbs with tempo…); Phase 90, Small Stone, TR-2 etc. ignore it by design. DD-5 Reverse blocks now reach ~200 ms; RV-7 window ~0.5 s. DD-8 GLT re-captures on transients and strikes. Chorus centres are chip-true now (CE-1 ~2.8 ms) — depth is in cents, not seasickness.

**Dynamics quirks to know:** CS-3 LEVEL reaches silence CCW; its Sustain also raises makeup (hiss swell is correct). NS-2 gate has send/return-style hysteresis — in a loop it can re-sing at its floor after closing; that's the loop compensating, not a bug. SG-1 re-triggers only after release (double-trigger leak is faithful). OC-2 tracks single notes best (÷2/÷4 flip-flops). Blue Box loses tracking below its absolute threshold — quiet parts dropping out of sub is correct behaviour.

**Silence debugging:** PANIC lit? → STOP. Strip says FEEDBACK but you expect sound? → raise GAIN. Says FX IN but silent? → source is `OFF`, or input below threshold, or a gate slot (NS-2/SG-1) closed. Everything dead after a pop? → GLOBAL `RESET`; check WATCHDOG. Thin/dry effect that should ring? → POOL FREE may be exhausted by big banks (DD-5 REV/RV-7/DD-8 GLT) — drop a bank-heavy slot.

## Files & formats

- `state.nim4` — full board state (228 B, same NIM4 layout as NIMB-101).
- `preset1…4.nim4` — USER preset slots, committed only via SAVE.
- 72 DAW parameters (master, tempo, drift, per-channel gain/out/pan/EQ/loop/input, matrix, `mix_<n>_level/pan/mute/solo`, `mix_select`) with Editor groups; ids are permanent.
