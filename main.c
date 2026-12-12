/* SPDX-License-Identifier: MPL-2.0
 * NIMB-VIBE - pocket-sized no-input mixing board for Vibe FM.
 *
 * Native port of NIMB-101 (four true-stereo feedback strips, 101 effects
 * per insert, held to the NIM4 settings format).  Each channel feeds back
 * its own loop until a real audio input appears on it - then it becomes a
 * stereo FX board shaping that input through its inserts.
 *
 * Two flows (VIBE_PARALLEL_AUDIO): vibe_on_audio owns the engine.  The
 * control flow (events/draw) edits a settings copy and publishes it
 * through a small single-writer ring the audio drains once per block;
 * strikes travel through a queue, a reset through a counter.  Nothing in
 * the audio flow touches the store, the display or the parameters beyond
 * the master level the engine already smooths.
 */
#include "vibe.h"
#include "vibe_dsp.h"
#include "vibe_gfx.h"
#include "engine.h"
#include <string.h>

VIBE_PARALLEL_AUDIO

/* ------------------------------------------------------------------ pages */
enum { PG_MIX, PG_FX, PG_LOOP, PG_OUT, PG_USER, PG_GLOB, PG_N };
static const char *const PAGE_NAME[PG_N] = { "MIX", "FX", "LOOP", "OUT", "USER", "GLOBAL" };
static const char *const *const PAGE_TAB = PAGE_NAME;

#define COL_BG     0x0B0D12u
#define COL_PANEL  0x161A22u
#define COL_LINE   0x2A2F3D
#define COL_INK    0xE8ECF2u
#define COL_DIM    0x8A93A6u
#define COL_ACC    0xFF8A1Fu
#define COL_MAG    0xFF3FA4u
#define COL_RED    0xFF2040u
#define COL_GRN    0x3FE08Au
#define COL_BLU    0x4FA8FFu

/* ------------------------------------------------------------------ state */
static float g_sr = 48000.0f;
static nimb_settings_t live;                 /* control-flow owned */
static uint32_t page = PG_MIX;
static uint32_t sel_ch = 0, sel_slot = 0;
static int mix_bank = 0;                     /* 0 gain/out/pan/low, 1 mid/high/loop/src */
static int fx_mode = 0;                      /* 0 browse, 1 params A, 2 params B */
static int fam_cur = 0;                      /* index into FAMS */
static int preset_sel = 0;
static char toast[48];
static uint64_t toast_until;
static uint8_t mx_mute[NIMB_CH], mx_solo[NIMB_CH];
static uint16_t loop_prev[NIMB_CH];
static uint8_t loop_frozen[NIMB_CH];
static int shift_down;
static int help_on;
static int32_t panic_on;   /* atomic: written by control flow, read by audio flow */
static uint64_t panic_last_frame;
static void say(const char *s);
/* Debounced panic toggle: hosts/emulators can double-fire a button press
 * (pointerdown + click mapped twice), which would toggle panic back off
 * within the same click and read as "panic doesn't work". 300 ms guard. */
static void panic_toggle(void)
{
    uint64_t now = vibe_frames();
    if (now - panic_last_frame < (uint64_t)(g_sr * 0.3f)) return;
    panic_last_frame = now;
    {
        int32_t v = __atomic_load_n(&panic_on, __ATOMIC_RELAXED) ? 0 : 1;
        __atomic_store_n(&panic_on, v, __ATOMIC_RELAXED);
        say(v ? "PANIC MUTE" : "PANIC OFF");
    }
}

static uint32_t rnd_s = 0x9E3779B9u;
static uint32_t xrnd(void)
{
    uint32_t x = rnd_s ? rnd_s : 0x9E3779B9u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    rnd_s = x ? x : 0x9E3779B9u;
    return x;
}

/* settings hand-over ring: control writes slots + ring_pub, audio applies
 * the newest slot once per block and bumps ring_done. */
#define RING_N 4u
static nimb_settings_t ring[RING_N];
static volatile uint32_t ring_pub, ring_done;

/* strike queue (control -> audio) */
#define SQN 32u
static struct { uint8_t ch, vel; } sq[SQN];
static volatile uint32_t sqw, sqr;
static volatile uint32_t reset_req, reset_done;

/* tap tempo: last intervals in ms */
static uint64_t tap_last_ms, tap_iv[4];
static int tap_iv_n;

static float enc_acc[7];
static int user_has[4];

/* ------------------------------------------------------------------ params */
enum {
    P_MASTER, P_BPM, P_DRIFT_DEPTH, P_DRIFT_RATE, P_DRIFT_MODE, P_UNIT_NOISE, P_OS,
    P_CH0 = 7,                       /* + c*8 + f */
    P_MTX0 = P_CH0 + 32,             /* + i*4 + j */
    P_MIXP0 = P_MTX0 + 16,           /* + c*4 + f */
    P_MIXSEL = P_MIXP0 + 16,
    P_COUNT = P_MIXSEL + 1
};
enum { CHF_GAIN, CHF_OUT, CHF_PAN, CHF_LOW, CHF_MID, CHF_HIGH, CHF_LOOP, CHF_SRC, CHF_N };
enum { MXF_LEVEL, MXF_PAN, MXF_MUTE, MXF_SOLO, MXF_N };

static const char *const CH_HUM_OU[] = { "HUM", "OU" };
static const char *const CH_OFF_ON[] = { "OFF", "ON" };
static const char *const CH_SRC[] = { "SUM", "L", "R", "OFF" };

#define CHP(nm) { "ch" #nm, "Ch" #nm, -127.0f, 127.0f, 0.0f, "", 0, 0 }
static const vibe_param PARAMS[P_COUNT] = {
    [P_MASTER]      = { "master", "Master", 0.0f, 1.25f, 1.0f, "", 0, 0 },
    [P_BPM]         = { "bpm", "Tempo", 0.6f, 1200.0f, 120.0f, "BPM", 0, 0 },
    [P_DRIFT_DEPTH] = { "drift_depth", "Drift Depth", 0.0f, 100.0f, 25.0f, "%", 0, 0 },
    [P_DRIFT_RATE]  = { "drift_rate", "Drift Rate", 0.0f, 8.0f, 2.0f, "", 9, 0 },
    [P_DRIFT_MODE]  = { "drift_mode", "Drift Mode", 0.0f, 1.0f, 1.0f, "", 2, CH_HUM_OU },
    [P_UNIT_NOISE]  = { "unit_noise", "Unit Noise", 0.0f, 100.0f, 3.0f, "%", 0, 0 },
    [P_OS]          = { "os_enable", "Oversampling", 0.0f, 1.0f, 1.0f, "", 2, CH_OFF_ON },
    [P_CH0 + 0 * CHF_N + CHF_GAIN] = CHP(1),
    [P_CH0 + 0 * CHF_N + CHF_OUT]  = { "ch1_out", "Ch1 Out", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 0 * CHF_N + CHF_PAN]  = { "ch1_pan", "Ch1 Pan", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 0 * CHF_N + CHF_LOW]  = { "ch1_low", "Ch1 Low", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 0 * CHF_N + CHF_MID]  = { "ch1_mid", "Ch1 Mid", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 0 * CHF_N + CHF_HIGH] = { "ch1_high", "Ch1 High", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 0 * CHF_N + CHF_LOOP] = { "ch1_loop", "Ch1 Loop", 32.0f, 3072.0f, 420.0f, "", 0, 0 },
    [P_CH0 + 0 * CHF_N + CHF_SRC]  = { "ch1_src", "Ch1 Input", 0.0f, 3.0f, 0.0f, "", 4, CH_SRC },
    [P_CH0 + 1 * CHF_N + CHF_GAIN] = { "ch2_gain", "Ch2 Gain", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 1 * CHF_N + CHF_OUT]  = { "ch2_out", "Ch2 Out", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 1 * CHF_N + CHF_PAN]  = { "ch2_pan", "Ch2 Pan", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 1 * CHF_N + CHF_LOW]  = { "ch2_low", "Ch2 Low", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 1 * CHF_N + CHF_MID]  = { "ch2_mid", "Ch2 Mid", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 1 * CHF_N + CHF_HIGH] = { "ch2_high", "Ch2 High", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 1 * CHF_N + CHF_LOOP] = { "ch2_loop", "Ch2 Loop", 32.0f, 3072.0f, 420.0f, "", 0, 0 },
    [P_CH0 + 1 * CHF_N + CHF_SRC]  = { "ch2_src", "Ch2 Input", 0.0f, 3.0f, 0.0f, "", 4, CH_SRC },
    [P_CH0 + 2 * CHF_N + CHF_GAIN] = { "ch3_gain", "Ch3 Gain", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 2 * CHF_N + CHF_OUT]  = { "ch3_out", "Ch3 Out", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 2 * CHF_N + CHF_PAN]  = { "ch3_pan", "Ch3 Pan", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 2 * CHF_N + CHF_LOW]  = { "ch3_low", "Ch3 Low", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 2 * CHF_N + CHF_MID]  = { "ch3_mid", "Ch3 Mid", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 2 * CHF_N + CHF_HIGH] = { "ch3_high", "Ch3 High", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 2 * CHF_N + CHF_LOOP] = { "ch3_loop", "Ch3 Loop", 32.0f, 3072.0f, 420.0f, "", 0, 0 },
    [P_CH0 + 2 * CHF_N + CHF_SRC]  = { "ch3_src", "Ch3 Input", 0.0f, 3.0f, 0.0f, "", 4, CH_SRC },
    [P_CH0 + 3 * CHF_N + CHF_GAIN] = { "ch4_gain", "Ch4 Gain", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 3 * CHF_N + CHF_OUT]  = { "ch4_out", "Ch4 Out", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 3 * CHF_N + CHF_PAN]  = { "ch4_pan", "Ch4 Pan", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 3 * CHF_N + CHF_LOW]  = { "ch4_low", "Ch4 Low", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 3 * CHF_N + CHF_MID]  = { "ch4_mid", "Ch4 Mid", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 3 * CHF_N + CHF_HIGH] = { "ch4_high", "Ch4 High", -127.0f, 127.0f, 0.0f, "", 0, 0 },
    [P_CH0 + 3 * CHF_N + CHF_LOOP] = { "ch4_loop", "Ch4 Loop", 32.0f, 3072.0f, 420.0f, "", 0, 0 },
    [P_CH0 + 3 * CHF_N + CHF_SRC]  = { "ch4_src", "Ch4 Input", 0.0f, 3.0f, 0.0f, "", 4, CH_SRC },
    [P_MTX0 + 0]  = { "mtx_11", "CH1 to 1", -127.0f, 127.0f, 56.0f, "", 0, 0 },
    [P_MTX0 + 1]  = { "mtx_12", "CH1 to 2", -127.0f, 127.0f, 56.0f, "", 0, 0 },
    [P_MTX0 + 2]  = { "mtx_13", "CH1 to 3", -127.0f, 127.0f, 56.0f, "", 0, 0 },
    [P_MTX0 + 3]  = { "mtx_14", "CH1 to 4", -127.0f, 127.0f, 56.0f, "", 0, 0 },
    [P_MTX0 + 4]  = { "mtx_21", "CH2 to 1", -127.0f, 127.0f, 56.0f, "", 0, 0 },
    [P_MTX0 + 5]  = { "mtx_22", "CH2 to 2", -127.0f, 127.0f, 56.0f, "", 0, 0 },
    [P_MTX0 + 6]  = { "mtx_23", "CH2 to 3", -127.0f, 127.0f, 56.0f, "", 0, 0 },
    [P_MTX0 + 7]  = { "mtx_24", "CH2 to 4", -127.0f, 127.0f, 56.0f, "", 0, 0 },
    [P_MTX0 + 8]  = { "mtx_31", "CH3 to 1", -127.0f, 127.0f, 56.0f, "", 0, 0 },
    [P_MTX0 + 9]  = { "mtx_32", "CH3 to 2", -127.0f, 127.0f, 56.0f, "", 0, 0 },
    [P_MTX0 + 10] = { "mtx_33", "CH3 to 3", -127.0f, 127.0f, 56.0f, "", 0, 0 },
    [P_MTX0 + 11] = { "mtx_34", "CH3 to 4", -127.0f, 127.0f, 56.0f, "", 0, 0 },
    [P_MTX0 + 12] = { "mtx_41", "CH4 to 1", -127.0f, 127.0f, 56.0f, "", 0, 0 },
    [P_MTX0 + 13] = { "mtx_42", "CH4 to 2", -127.0f, 127.0f, 56.0f, "", 0, 0 },
    [P_MTX0 + 14] = { "mtx_43", "CH4 to 3", -127.0f, 127.0f, 56.0f, "", 0, 0 },
    [P_MTX0 + 15] = { "mtx_44", "CH4 to 4", -127.0f, 127.0f, 56.0f, "", 0, 0 },
    [P_MIXP0 + 0 * MXF_N + MXF_LEVEL] = { "mix_1_level", "Ch1 Level", 0.0f, 1.0f, 0.5f, "", 0, 0 },
    [P_MIXP0 + 0 * MXF_N + MXF_PAN]   = { "mix_1_pan", "Ch1 Pan", -1.0f, 1.0f, 0.0f, "", 0, 0 },
    [P_MIXP0 + 0 * MXF_N + MXF_MUTE]  = { "mix_1_mute", "Ch1 Mute", 0.0f, 1.0f, 0.0f, "", 2, CH_OFF_ON },
    [P_MIXP0 + 0 * MXF_N + MXF_SOLO]  = { "mix_1_solo", "Ch1 Solo", 0.0f, 1.0f, 0.0f, "", 2, CH_OFF_ON },
    [P_MIXP0 + 1 * MXF_N + MXF_LEVEL] = { "mix_2_level", "Ch2 Level", 0.0f, 1.0f, 0.5f, "", 0, 0 },
    [P_MIXP0 + 1 * MXF_N + MXF_PAN]   = { "mix_2_pan", "Ch2 Pan", -1.0f, 1.0f, 0.0f, "", 0, 0 },
    [P_MIXP0 + 1 * MXF_N + MXF_MUTE]  = { "mix_2_mute", "Ch2 Mute", 0.0f, 1.0f, 0.0f, "", 2, CH_OFF_ON },
    [P_MIXP0 + 1 * MXF_N + MXF_SOLO]  = { "mix_2_solo", "Ch2 Solo", 0.0f, 1.0f, 0.0f, "", 2, CH_OFF_ON },
    [P_MIXP0 + 2 * MXF_N + MXF_LEVEL] = { "mix_3_level", "Ch3 Level", 0.0f, 1.0f, 0.5f, "", 0, 0 },
    [P_MIXP0 + 2 * MXF_N + MXF_PAN]   = { "mix_3_pan", "Ch3 Pan", -1.0f, 1.0f, 0.0f, "", 0, 0 },
    [P_MIXP0 + 2 * MXF_N + MXF_MUTE]  = { "mix_3_mute", "Ch3 Mute", 0.0f, 1.0f, 0.0f, "", 2, CH_OFF_ON },
    [P_MIXP0 + 2 * MXF_N + MXF_SOLO]  = { "mix_3_solo", "Ch3 Solo", 0.0f, 1.0f, 0.0f, "", 2, CH_OFF_ON },
    [P_MIXP0 + 3 * MXF_N + MXF_LEVEL] = { "mix_4_level", "Ch4 Level", 0.0f, 1.0f, 0.5f, "", 0, 0 },
    [P_MIXP0 + 3 * MXF_N + MXF_PAN]   = { "mix_4_pan", "Ch4 Pan", -1.0f, 1.0f, 0.0f, "", 0, 0 },
    [P_MIXP0 + 3 * MXF_N + MXF_MUTE]  = { "mix_4_mute", "Ch4 Mute", 0.0f, 1.0f, 0.0f, "", 2, CH_OFF_ON },
    [P_MIXP0 + 3 * MXF_N + MXF_SOLO]  = { "mix_4_solo", "Ch4 Solo", 0.0f, 1.0f, 0.0f, "", 2, CH_OFF_ON },
    [P_MIXSEL] = { "mix_select", "Select Channel", 1.0f, 4.0f, 1.0f, "", 4, 0 },
};
#undef CHP
static const char *groups_buf[P_COUNT];   /* filled in vibe_on_init (one group per param) */

/* ------------------------------------------------------------------ helpers */
static int clampi(int v, int a, int b) { return v < a ? a : (v > b ? b : v); }
static float clampf(float v, float a, float b) { return v < a ? a : (v > b ? b : v); }
static int rnd_i(float v) { return (int)(v >= 0.0f ? v + 0.5f : v - 0.5f); }

static void say(const char *s)
{
    uint32_t i = 0;
    while (s[i] && i < sizeof toast - 1) { toast[i] = s[i]; i++; }
    toast[i] = 0;
    toast_until = vibe_frames() + (uint64_t)(g_sr * 2.5f);
}
static void say2(const char *a, const char *b)
{
    char buf[48];
    uint32_t i = 0;
    while (a[i]) { buf[i] = a[i]; i++; }
    if (i && b[0]) { if (i < sizeof buf - 1) buf[i++] = ' '; }
    while (b[0] && i < sizeof buf - 1) { buf[i++] = *b++; }
    buf[i] = 0;
    say(buf);
}

static uint32_t bpm_centi(const nimb_settings_t *s)
{
    return (uint32_t)s->bpm * 100u + (s->rsv[0] < 100u ? s->rsv[0] : 0u);
}
static void set_bpm_centi(uint32_t centi)
{
    if (centi < 60u) centi = 60u;
    if (centi > 120000u) centi = 120000u;
    live.bpm = (uint16_t)(centi / 100u);
    live.rsv[0] = (uint8_t)(centi % 100u);
    vibe_param_set(P_BPM, (float)centi * 0.01f);
}

static void recompute_mutes(void)
{
    uint32_t c;
    int any_solo = 0;
    for (c = 0; c < NIMB_CH; c++) if (mx_solo[c]) any_solo = 1;
    for (c = 0; c < NIMB_CH; c++)
        live.ch[c].mute = (uint8_t)(mx_mute[c] || (any_solo && !mx_solo[c]));
}

static void publish(void)
{
    uint32_t p, d;
    recompute_mutes();
    p = ring_pub; d = ring_done;
    VIBE_ACQUIRE();
    if (p - d >= RING_N) return;      /* audio behind: next tweak republishes */
    ring[p & (RING_N - 1u)] = live;
    VIBE_RELEASE();
    ring_pub = p + 1u;
}

static void queue_strike(uint32_t ch, uint32_t vel)
{
    uint32_t w = sqw;
    if (w - sqr >= SQN) return;
    sq[w & (SQN - 1u)].ch = (uint8_t)ch;
    sq[w & (SQN - 1u)].vel = (uint8_t)(vel ? vel : 1u);
    VIBE_RELEASE();
    sqw = w + 1u;
}

static void sync_params(void)
{
    uint32_t c, i, j;
    vibe_param_set(P_BPM, (float)bpm_centi(&live) * 0.01f);
    vibe_param_set(P_DRIFT_DEPTH, (float)live.drift_depth);
    vibe_param_set(P_DRIFT_RATE, (float)live.drift_rate);
    vibe_param_set(P_DRIFT_MODE, (float)live.drift_mode);
    vibe_param_set(P_UNIT_NOISE, (float)live.unit_noise);
    vibe_param_set(P_OS, (float)live.os_enable);
    for (c = 0; c < NIMB_CH; c++) {
        int base = P_CH0 + (int)c * CHF_N;
        vibe_param_set(base + CHF_GAIN, (float)live.ch[c].gain);
        vibe_param_set(base + CHF_OUT, (float)live.ch[c].out);
        vibe_param_set(base + CHF_PAN, (float)live.ch[c].pan);
        vibe_param_set(base + CHF_LOW, (float)live.ch[c].low);
        vibe_param_set(base + CHF_MID, (float)live.ch[c].mid);
        vibe_param_set(base + CHF_HIGH, (float)live.ch[c].high);
        vibe_param_set(base + CHF_LOOP, (float)live.loop[c]);
        vibe_param_set(base + CHF_SRC, (float)((live.rsv[1] >> (c * 2u)) & 3u));
        vibe_param_set(P_MIXP0 + (int)c * MXF_N + MXF_LEVEL,
                       ((float)live.ch[c].out + 127.0f) / 254.0f);
        vibe_param_set(P_MIXP0 + (int)c * MXF_N + MXF_PAN,
                       (float)live.ch[c].pan / 127.0f);
        vibe_param_set(P_MIXP0 + (int)c * MXF_N + MXF_MUTE, (float)mx_mute[c]);
        vibe_param_set(P_MIXP0 + (int)c * MXF_N + MXF_SOLO, (float)mx_solo[c]);
    }
    for (i = 0; i < NIMB_CH; i++)
        for (j = 0; j < NIMB_CH; j++)
            vibe_param_set(P_MTX0 + (int)(i * NIMB_CH + j), (float)live.matrix[i][j]);
    vibe_param_set(P_MIXSEL, (float)(sel_ch + 1u));
}

/* first-boot demo: a blank desk is honest but silent at gain 0, so a fresh
 * install starts with one insert per strip and the loops singing.  Saved
 * state (REC / VIBE_EV_SAVE) replaces it from then on. */
static void demo_patch(void)
{
    static const uint8_t fx4[NIMB_CH] = { NIMB_FX_RODENT, NIMB_FX_HOF2HALL, NIMB_FX_DD5REV, NIMB_FX_SCREAM };
    uint32_t c;
    nimb_engine_defaults(&live);
    for (c = 0; c < NIMB_CH; c++) {
        live.ch[c].gain = 64;
        live.ch[c].low = 24;
        live.ch[c].mid = 12;
        live.ch[c].fxtype[0] = fx4[c];
        nimb_fx_defaults(fx4[c], live.ch[c].fxparam[0]);
    }
    live.loop[1] = 521u;
    live.loop[2] = 643u;
    live.loop[3] = 768u;
}

/* ------------------------------------------------------------------ store */
static void store_path(char *buf, int slot)
{
    buf[0] = 'p'; buf[1] = 'r'; buf[2] = 'e'; buf[3] = 's'; buf[4] = 'e';
    buf[5] = 't'; buf[6] = (char)('1' + slot); buf[7] = '.';
    buf[8] = 'n'; buf[9] = 'i'; buf[10] = 'm'; buf[11] = '4'; buf[12] = 0;
}
static void refresh_user_has(void)
{
    char name[16];
    int i;
    for (i = 0; i < 4; i++) {
        store_path(name, i);
        user_has[i] = vibe_store_size(name) == (int)sizeof(nimb_settings_t);
    }
}
static int load_settings_file(const char *name, nimb_settings_t *out)
{
    int n = vibe_store_read(name, out, (int)sizeof *out);
    return n == (int)sizeof *out && nimb_engine_valid(out);
}
static void adopt_live(void)
{
    uint32_t c;
    for (c = 0; c < NIMB_CH; c++) {
        mx_mute[c] = live.ch[c].mute;
        mx_solo[c] = 0;
        loop_frozen[c] = live.loop[c] >= NIMB_LOOP_LIMIT;
        loop_prev[c] = loop_frozen[c] ? 420u : live.loop[c];
    }
    sync_params();
    publish();
}
static void save_state(void)
{
    recompute_mutes();
    if (vibe_store_write("state.nim4", &live, (int)sizeof live) == 0) say("STATE SAVED");
    else say("STATE SAVE FAILED");
}

/* ------------------------------------------------------------------ tap */
static void tap_tempo(void)
{
    uint64_t now = (uint64_t)((double)vibe_frames() * 1000.0 / (double)g_sr);
    uint64_t sum = 0;
    int i;
    if (tap_last_ms && now > tap_last_ms) {
        uint64_t iv = now - tap_last_ms;
        if (iv > 100000u) { tap_iv_n = 0; }
        else {
            if (tap_iv_n < 4) tap_iv[tap_iv_n++] = iv;
            else {
                for (i = 0; i < 3; i++) tap_iv[i] = tap_iv[i + 1];
                tap_iv[3] = iv;
            }
        }
    }
    tap_last_ms = now;
    if (!tap_iv_n) { say("TAP..."); return; }
    for (i = 0; i < tap_iv_n; i++) sum += tap_iv[i];
    {
        uint64_t avg = sum / (uint64_t)tap_iv_n;
        uint32_t centi = (uint32_t)(6000000ull / (avg ? avg : 1u));
        char hz[16], buf[48];
        set_bpm_centi(centi);
        publish();
        vg_ftoa((float)centi * 0.01f / 60.0f, 1, hz);
        strcpy(buf, "TEMPO ");
        {
            uint32_t k = 6;
            const char *p = hz;
            while (*p && k < sizeof buf - 1) buf[k++] = *p++;
            strcpy(buf + k, " HZ");
        }
        say(buf);
    }
}

/* ------------------------------------------------------------------ fx page */
enum { FAM_DRIVE, FAM_DIST, FAM_FUZZ, FAM_REV, FAM_DLY, FAM_TM, FAM_PM, FAM_FM, FAM_DYN, FAM_FLT, FAM_N };
static const uint8_t FAMS[FAM_N] = {
    NIMB_FXC_DRIVE, NIMB_FXC_DISTORTION, NIMB_FXC_FUZZ, NIMB_FXC_REVERB, NIMB_FXC_DELAY,
    NIMB_FXC_TIMEMOD, NIMB_FXC_PITCHMOD, NIMB_FXC_FREQMOD, NIMB_FXC_DYNAMICS, NIMB_FXC_FILTER
};
static int fam_index_of(uint8_t type)
{
    uint8_t cl = nimb_fx_class(type);
    int i;
    for (i = 0; i < FAM_N; i++) if (FAMS[i] == cl) return i;
    return 0;
}
static int order_index(uint8_t type)
{
    uint32_t i;
    for (i = 0; i < NIMB_FX_ACTIVE_N; i++) if (NIMB_FX_ORDER[i] == type) return (int)i;
    return -1;
}
static void set_effect(uint8_t type)
{
    uint8_t *slot = &live.ch[sel_ch].fxtype[sel_slot];
    if (*slot == type) return;
    *slot = type;
    nimb_fx_defaults(type, live.ch[sel_ch].fxparam[sel_slot]);
    if (fx_mode) fx_mode = 1;
    fam_cur = fam_index_of(type);
    publish();
    say2(nimb_fx_name(type), nimb_fx_class_name(type));
}
static void step_effect(int steps)
{
    int idx = order_index(live.ch[sel_ch].fxtype[sel_slot]);
    int n = (int)NIMB_FX_ACTIVE_N;
    if (idx < 0) idx = 0;
    idx = ((idx + steps) % n + n) % n;
    set_effect(NIMB_FX_ORDER[idx]);
}
static void jump_family(int steps)
{
    uint32_t i;
    fam_cur = ((fam_cur + steps) % FAM_N + FAM_N) % FAM_N;
    for (i = 0; i < NIMB_FX_ACTIVE_N; i++) {
        uint8_t t = NIMB_FX_ORDER[i];
        if (t != NIMB_FX_NONE && nimb_fx_class(t) == FAMS[fam_cur]) { set_effect(t); return; }
    }
    say(nimb_fx_class_name(NIMB_FX_ORDER[1]));
}
static void randomize_bank(void)
{
    uint8_t type = live.ch[sel_ch].fxtype[sel_slot];
    uint32_t cnt = nimb_fx_param_count(type);
    uint32_t base = fx_mode == 2 ? 4u : 0u;
    uint32_t k;
    rnd_s ^= (uint32_t)vibe_frames() + ((sel_ch * 4u + sel_slot) << 8) + 0x51u;
    if (!cnt) { say("NO PARAMS"); return; }
    for (k = base; k < base + 4u && k < cnt; k++) {
        uint32_t idx = nimb_fx_param_index(type, k);
        if (idx < NIMB_FX_PARAMS)
            live.ch[sel_ch].fxparam[sel_slot][idx] = (int8_t)clampi((int)(xrnd() % 255u) - 127, -127, 127);
    }
    publish();
    say("RANDOMIZED");
}

/* ------------------------------------------------------------------ encoders */
static int enc_steps(int id, float v)
{
    float acc;
    int s = 0;
    if (id < 0 || id >= 7) return 0;
    acc = enc_acc[id] + v;
    while (acc >= 1.0f) { acc -= 1.0f; s++; }
    while (acc <= -1.0f) { acc += 1.0f; s--; }
    enc_acc[id] = acc;
    if (shift_down && s) s *= 6;
    return s;
}
static int bump8(int *dst, int steps, int lo, int hi)
{
    int nv = clampi(*dst + steps, lo, hi);
    if (nv == *dst) return 0;
    *dst = nv;
    return 1;
}
static void sync_ch_param(uint32_t f)
{
    int c = (int)sel_ch;
    int8_t *p = 0;
    switch (f) {
    case CHF_GAIN: p = &live.ch[c].gain; break;
    case CHF_OUT:  p = &live.ch[c].out; break;
    case CHF_PAN:  p = &live.ch[c].pan; break;
    case CHF_LOW:  p = &live.ch[c].low; break;
    case CHF_MID:  p = &live.ch[c].mid; break;
    case CHF_HIGH: p = &live.ch[c].high; break;
    default: return;
    }
    vibe_param_set(P_CH0 + c * CHF_N + (int)f, (float)*p);
    if (f == CHF_OUT)
        vibe_param_set(P_MIXP0 + c * MXF_N + MXF_LEVEL, ((float)*p + 127.0f) / 254.0f);
    if (f == CHF_PAN)
        vibe_param_set(P_MIXP0 + c * MXF_N + MXF_PAN, (float)*p / 127.0f);
}

static void enc_mix(int enc, int steps)
{
    static const uint8_t bankf[2][4] = {
        { CHF_GAIN, CHF_OUT, CHF_PAN, CHF_LOW },
        { CHF_MID, CHF_HIGH, 0xFFu, 0xFEu }   /* 0xFF loop, 0xFE src */
    };
    uint8_t f = bankf[mix_bank][enc];
    int c = (int)sel_ch, v;
    if (f == 0xFFu) {
        v = (int)live.loop[c];
        if (bump8(&v, steps, (int)NIMB_LOOP_MIN, (int)NIMB_LOOP_LIMIT)) {
            live.loop[c] = (uint16_t)v;
            loop_frozen[c] = v >= (int)NIMB_LOOP_LIMIT;
            vibe_param_set(P_CH0 + c * CHF_N + CHF_LOOP, (float)v);
            publish();
        }
        return;
    }
    if (f == 0xFEu) {
        v = (int)((live.rsv[1] >> (sel_ch * 2u)) & 3u);
        if (bump8(&v, steps, 0, 3)) {
            live.rsv[1] = (uint8_t)((live.rsv[1] & ~(3u << (sel_ch * 2u))) | ((uint32_t)v << (sel_ch * 2u)));
            vibe_param_set(P_CH0 + c * CHF_N + CHF_SRC, (float)v);
            publish();
        }
        return;
    }
    {
        int8_t *p = 0;
        switch (f) {
        case CHF_GAIN: p = &live.ch[c].gain; break;
        case CHF_OUT:  p = &live.ch[c].out; break;
        case CHF_PAN:  p = &live.ch[c].pan; break;
        case CHF_LOW:  p = &live.ch[c].low; break;
        case CHF_MID:  p = &live.ch[c].mid; break;
        default:       p = &live.ch[c].high; break;
        }
        v = *p;
        if (bump8(&v, steps, -127, 127)) {
            *p = (int8_t)v;
            sync_ch_param(f);
            publish();
        }
    }
}

static void enc_fx(int enc, int steps)
{
    if (!fx_mode) {
        if (enc == 0) step_effect(steps);
        else if (enc == 1) jump_family(steps);
        else if (enc == 2) sel_slot = (uint32_t)(((int)sel_slot + steps) % NIMB_SLOTS + NIMB_SLOTS) % NIMB_SLOTS;
        else fx_mode = 1;
        return;
    }
    {
        uint8_t type = live.ch[sel_ch].fxtype[sel_slot];
        uint32_t cnt = nimb_fx_param_count(type);
        uint32_t cursor = (fx_mode == 2 ? 4u : 0u) + (uint32_t)enc;
        uint32_t idx;
        int v;
        if (cursor >= cnt) return;
        idx = nimb_fx_param_index(type, cursor);
        if (idx >= NIMB_FX_PARAMS) return;
        v = live.ch[sel_ch].fxparam[sel_slot][idx];
        if (bump8(&v, steps, -127, 127)) {
            live.ch[sel_ch].fxparam[sel_slot][idx] = (int8_t)v;
            publish();
        }
    }
}

static void enc_loop_page(int enc, int steps)
{
    int c = (int)sel_ch, v;
    if (enc == 0) {
        v = (int)live.loop[c];
        if (bump8(&v, steps, (int)NIMB_LOOP_MIN, (int)NIMB_LOOP_LIMIT)) {
            live.loop[c] = (uint16_t)v;
            loop_frozen[c] = v >= (int)NIMB_LOOP_LIMIT;
            vibe_param_set(P_CH0 + c * CHF_N + CHF_LOOP, (float)v);
            publish();
        }
    } else if (enc == 1) {
        v = live.drift_depth;
        if (bump8(&v, steps, 0, 100)) { live.drift_depth = (uint8_t)v; vibe_param_set(P_DRIFT_DEPTH, (float)v); publish(); }
    } else if (enc == 2) {
        v = live.drift_rate;
        if (bump8(&v, steps, 0, (int)NIMB_DRIFT_RATES_N - 1)) { live.drift_rate = (uint8_t)v; vibe_param_set(P_DRIFT_RATE, (float)v); publish(); }
    } else {
        if (steps) {
            live.drift_mode = steps > 0 ? NIMB_DRIFT_OU : NIMB_DRIFT_HUM;
            vibe_param_set(P_DRIFT_MODE, (float)live.drift_mode);
            publish();
        }
    }
}

static void enc_out_page(int enc, int steps)
{
    int v = live.matrix[sel_ch][enc];
    if (bump8(&v, steps, -127, 127)) {
        live.matrix[sel_ch][enc] = (int8_t)v;
        vibe_param_set(P_MTX0 + (int)sel_ch * 4 + enc, (float)v);
        publish();
    }
}

static void enc_global(int enc, int steps)
{
    if (enc == 0) {
        float m = clampf(vibe_param_get(P_MASTER) + (float)steps * 0.02f, 0.0f, 1.25f);
        vibe_param_set(P_MASTER, m);
    } else if (enc == 1) {
        int centi = (int)bpm_centi(&live) + steps * 100;
        if (centi < 60) centi = 60;
        set_bpm_centi((uint32_t)centi);
        publish();
    } else if (enc == 2) {
        int v = live.unit_noise;
        if (bump8(&v, steps, 0, 100)) { live.unit_noise = (uint8_t)v; vibe_param_set(P_UNIT_NOISE, (float)v); publish(); }
    } else if (steps) {
        live.os_enable = steps > 0 ? 1u : 0u;
        vibe_param_set(P_OS, (float)live.os_enable);
        publish();
    }
}

/* ------------------------------------------------------------------ soft keys */
static const char *const FLAB[PG_N][6] = {
    { "MUTE", "BANK", "SOLO", "STRIKE", "CH-", "CH+" },
    { "BYPASS", "MODE", "NONE", "RND", "CH-", "CH+" },
    { "FREEZE", "LOOPx2", "LOOP/2", "STRIKE", "CH-", "CH+" },
    { "ROW56", "CLEAR", "DIAG", "SRC", "CH-", "CH+" },
    { "LOAD", "SAVE", "FACTORY", "CLEAR", "DEMO", "STATE" },
    { "TAP", "PANIC", "STATE", "STRIKE*", "HELP", "RESET" },
};
static void preset_name(char *buf, int slot) { store_path(buf, slot); }

static void soft_key(int k)
{
    uint32_t c;
    switch (page) {
    case PG_MIX:
        if (k == 0) { mx_mute[sel_ch] = !mx_mute[sel_ch]; vibe_param_set(P_MIXP0 + (int)sel_ch * MXF_N + MXF_MUTE, (float)mx_mute[sel_ch]); publish(); }
        else if (k == 1) mix_bank ^= 1;
        else if (k == 2) { mx_solo[sel_ch] = !mx_solo[sel_ch]; vibe_param_set(P_MIXP0 + (int)sel_ch * MXF_N + MXF_SOLO, (float)mx_solo[sel_ch]); publish(); }
        else if (k == 3) queue_strike(sel_ch, 100u);
        else if (k == 4) sel_ch = (sel_ch + NIMB_CH - 1u) % NIMB_CH;
        else if (k == 5) sel_ch = (sel_ch + 1u) % NIMB_CH;
        break;
    case PG_FX:
        if (k == 0) {
            live.ch[sel_ch].bypass[sel_slot] = !live.ch[sel_ch].bypass[sel_slot];
            publish();
            say(live.ch[sel_ch].bypass[sel_slot] ? "BY" "PASSED" : "ENGAGED");
        } else if (k == 1) fx_mode = (fx_mode + 1) % 3;
        else if (k == 2) set_effect(NIMB_FX_NONE);
        else if (k == 3) randomize_bank();
        else if (k == 4) sel_ch = (sel_ch + NIMB_CH - 1u) % NIMB_CH;
        else if (k == 5) sel_ch = (sel_ch + 1u) % NIMB_CH;
        break;
    case PG_LOOP:
        if (k == 0) {
            if (!loop_frozen[sel_ch]) {
                loop_prev[sel_ch] = live.loop[sel_ch];
                live.loop[sel_ch] = NIMB_LOOP_LIMIT;
                loop_frozen[sel_ch] = 1;
            } else {
                live.loop[sel_ch] = loop_prev[sel_ch] ? loop_prev[sel_ch] : 420u;
                loop_frozen[sel_ch] = 0;
            }
            vibe_param_set(P_CH0 + (int)sel_ch * CHF_N + CHF_LOOP, (float)live.loop[sel_ch]);
            publish();
        } else if (k == 1) {
            int v = clampi((int)live.loop[sel_ch] * 2, (int)NIMB_LOOP_MIN, (int)NIMB_LOOP_LIMIT);
            live.loop[sel_ch] = (uint16_t)v; loop_frozen[sel_ch] = v >= (int)NIMB_LOOP_LIMIT;
            vibe_param_set(P_CH0 + (int)sel_ch * CHF_N + CHF_LOOP, (float)v); publish();
        } else if (k == 2) {
            int v = clampi((int)live.loop[sel_ch] / 2, (int)NIMB_LOOP_MIN, (int)NIMB_LOOP_LIMIT);
            live.loop[sel_ch] = (uint16_t)v; loop_frozen[sel_ch] = 0;
            vibe_param_set(P_CH0 + (int)sel_ch * CHF_N + CHF_LOOP, (float)v); publish();
        } else if (k == 3) queue_strike(sel_ch, 100u);
        else if (k == 4) sel_ch = (sel_ch + NIMB_CH - 1u) % NIMB_CH;
        else if (k == 5) sel_ch = (sel_ch + 1u) % NIMB_CH;
        break;
    case PG_OUT:
        if (k == 0) { for (c = 0; c < NIMB_CH; c++) live.matrix[sel_ch][c] = 56; }
        else if (k == 1) { for (c = 0; c < NIMB_CH; c++) live.matrix[sel_ch][c] = 0; }
        else if (k == 2) { for (c = 0; c < NIMB_CH; c++) live.matrix[sel_ch][c] = c == sel_ch ? 90 : 0; }
        else if (k == 3) {
            uint32_t v = ((live.rsv[1] >> (sel_ch * 2u)) & 3u) + 1u;
            if (v > 3u) v = 0;
            live.rsv[1] = (uint8_t)((live.rsv[1] & ~(3u << (sel_ch * 2u))) | (v << (sel_ch * 2u)));
            vibe_param_set(P_CH0 + (int)sel_ch * CHF_N + CHF_SRC, (float)v);
        }
        else if (k == 4) sel_ch = (sel_ch + NIMB_CH - 1u) % NIMB_CH;
        else if (k == 5) sel_ch = (sel_ch + 1u) % NIMB_CH;
        if (k <= 2) {
            for (c = 0; c < NIMB_CH; c++)
                vibe_param_set(P_MTX0 + (int)sel_ch * 4 + (int)c, (float)live.matrix[sel_ch][c]);
        }
        if (k <= 3) publish();
        break;
    case PG_USER: {
        char name[16];
        char buf[48];
        nimb_settings_t tmp;
        preset_name(name, preset_sel);
        if (k == 0) {
            if (load_settings_file(name, &tmp)) { live = tmp; adopt_live(); say("LOADED SLOT"); }
            else say("SLOT EMPTY");
        } else if (k == 1) {
            recompute_mutes();
            if (vibe_store_write(name, &live, (int)sizeof live) == 0) {
                user_has[preset_sel] = 1;
                vg_itoa(preset_sel + 1, buf);
                say2("SAVED SLOT", buf);
            } else say("SAVE FAILED");
        } else if (k == 2) {
            nimb_engine_defaults(&live);
            adopt_live();
            say("FACTORY");
        } else if (k == 3) {
            vibe_store_delete(name);
            user_has[preset_sel] = 0;
            say("SLOT CLEARED");
        } else if (k == 4) {
            demo_patch();
            adopt_live();
            say("DEMO PATCH");
        } else save_state();
        break;
    }
    default: /* PG_GLOB */
        if (k == 0) tap_tempo();
        else if (k == 1) panic_toggle();
        else if (k == 2) save_state();
        else if (k == 3) { for (c = 0; c < NIMB_CH; c++) queue_strike(c, 100u); }
        else if (k == 4) help_on = !help_on;
        else { reset_req++; say("ENGINE RESET"); }
        break;
    }
}

/* ------------------------------------------------------------------ init */
void vibe_on_init(float sample_rate)
{
    nimb_settings_t saved;
    int i;
    g_sr = sample_rate > 1000.0f ? sample_rate : 48000.0f;
    vibe_notes(VIBE_NOTES);
    vibe_params(PARAMS, P_COUNT);
    {
        int i;
        for (i = 0; i < P_COUNT; i++)
            groups_buf[i] = i < P_CH0 ? (i >= P_DRIFT_DEPTH && i <= P_DRIFT_MODE ? "DRIFT" : "GLOBAL")
                            : i < P_MTX0 ? (i - P_CH0) < 8 ? "CH1" : (i - P_CH0) < 16 ? "CH2" : (i - P_CH0) < 24 ? "CH3" : "CH4"
                            : i < P_MIXP0 ? "MATRIX" : "MIXER";
    }
    vibe_param_groups(groups_buf);
    vf_mode(VF_ON_HOLD);
    vf_clicks(1);
    vibe_request(VIBE_REQ_AUDIO_INPUT);
    vibe_input_link(1);
    vibe_input_mode(0, VIBE_IN_LINE);
    vibe_input_mode(1, VIBE_IN_LINE);
    nimb_engine_set_output_rate((uint32_t)g_sr);

    if (load_settings_file("state.nim4", &saved)) live = saved;
    else demo_patch();
    for (i = 0; i < (int)NIMB_CH; i++) {
        mx_mute[i] = live.ch[i].mute;
        mx_solo[i] = 0;
        loop_prev[i] = live.loop[i] >= NIMB_LOOP_LIMIT ? 420u : live.loop[i];
        loop_frozen[i] = live.loop[i] >= NIMB_LOOP_LIMIT;
    }
    nimb_engine_reset();
    nimb_engine_apply(&live);
    sync_params();
    refresh_user_has();
    rnd_s = 0x9E3779B9u ^ (uint32_t)(g_sr * 7.0f);
}

/* ------------------------------------------------------------------ events */
static const char *const HELP_MIX[] = {
    "ENCODERS", "gain out pan eq", "A KNOB", "select channel",
    "DATA", "select channel / FOCUS", "F1..F6", "mute bank solo strike",
    "PADS", "ch mute strike slot", "KEYS", "strike selected",
    "PLAY", "tap tempo", "STOP", "panic mute", "REC", "save state",
    "OCT +-", "encoder bank", "HOME", "this overview",
};
static const char *const HELP_FX[] = {
    "ENCODER 1", "effect (catalogue order)", "ENCODER 2", "jump family",
    "ENCODER 3", "insert slot", "A KNOB", "channel", "B KNOB", "slot",
    "F1", "bypass", "F2 / OCT", "browse / params A / B", "F3", "slot = NONE",
    "F4", "randomize visible params", "DATA", "channel / FOCUS", "HOME", "this overview",
};
static const char *const HELP_LOOP[] = {
    "ENCODER 1", "loop length", "ENCODER 2", "drift depth", "ENCODER 3", "drift rate",
    "ENCODER 4", "drift mode OU/HUM", "A KNOB", "channel", "F1", "freeze loop",
    "SHIFT+ENC", "coarse", "PADS/KEYS", "strike", "HOME", "this overview",
};
static const char *const HELP_OUT[] = {
    "ENCODERS 1-4", "matrix row sends", "A KNOB", "matrix row / channel",
    "F1..F3", "row 56 / clear / diagonal", "F4", "input source cycle",
    "INPUT", "present = FX board, absent = feedback", "HOME", "this overview",
};
static const char *const HELP_USER[] = {
    "ENCODER 1 / A", "preset slot", "F1", "load slot", "F2", "save live patch",
    "F3", "blank factory", "F4", "clear slot", "F5", "demo patch", "F6", "save state",
    "REC", "save state", "HOME", "this overview",
};
static const char *const HELP_GLOB[] = {
    "ENCODER 1", "master", "ENCODER 2", "tempo BPM", "ENCODER 3", "unit noise",
    "ENCODER 4", "2x clipping on/off", "F1 / PLAY / ENTER", "tap tempo",
    "F2 / STOP", "panic mute", "F3 / REC", "save state", "F6", "reset engine",
    "HOME", "this overview",
};
static const char *const *const HELP_PAGES[PG_N] = { HELP_MIX, HELP_FX, HELP_LOOP, HELP_OUT, HELP_USER, HELP_GLOB };
#define HELP_ROWS(a) ((int)(sizeof(a) / sizeof(a[0]) / 2u))
static const int HELP_N[PG_N] = {
    HELP_ROWS(HELP_MIX), HELP_ROWS(HELP_FX), HELP_ROWS(HELP_LOOP),
    HELP_ROWS(HELP_OUT), HELP_ROWS(HELP_USER), HELP_ROWS(HELP_GLOB)
};

static void apply_param_change(int id, float v)
{
    uint32_t c, f;
    switch (id) {
    case P_BPM: set_bpm_centi((uint32_t)(v * 100.0f + 0.5f)); publish(); return;
    case P_DRIFT_DEPTH: live.drift_depth = (uint8_t)clampi(rnd_i(v), 0, 100); publish(); return;
    case P_DRIFT_RATE: live.drift_rate = (uint8_t)clampi(rnd_i(v), 0, (int)NIMB_DRIFT_RATES_N - 1); publish(); return;
    case P_DRIFT_MODE: live.drift_mode = v > 0.5f ? NIMB_DRIFT_OU : NIMB_DRIFT_HUM; publish(); return;
    case P_UNIT_NOISE: live.unit_noise = (uint8_t)clampi(rnd_i(v), 0, 100); publish(); return;
    case P_OS: live.os_enable = v > 0.5f ? 1u : 0u; publish(); return;
    case P_MIXSEL: sel_ch = (uint32_t)clampi(rnd_i(v) - 1, 0, 3); return;
    default: break;
    }
    if (id >= P_CH0 && id < P_MTX0) {
        int rel = id - P_CH0;
        c = (uint32_t)(rel / (int)CHF_N);
        f = (uint32_t)(rel % (int)CHF_N);
        switch (f) {
        case CHF_GAIN: live.ch[c].gain = (int8_t)clampi(rnd_i(v), -127, 127); break;
        case CHF_OUT:  live.ch[c].out = (int8_t)clampi(rnd_i(v), -127, 127); break;
        case CHF_PAN:  live.ch[c].pan = (int8_t)clampi(rnd_i(v), -127, 127); break;
        case CHF_LOW:  live.ch[c].low = (int8_t)clampi(rnd_i(v), -127, 127); break;
        case CHF_MID:  live.ch[c].mid = (int8_t)clampi(rnd_i(v), -127, 127); break;
        case CHF_HIGH: live.ch[c].high = (int8_t)clampi(rnd_i(v), -127, 127); break;
        case CHF_LOOP:
            live.loop[c] = (uint16_t)clampi(rnd_i(v), (int)NIMB_LOOP_MIN, (int)NIMB_LOOP_LIMIT);
            loop_frozen[c] = live.loop[c] >= NIMB_LOOP_LIMIT;
            break;
        case CHF_SRC: {
            uint32_t s = (uint32_t)clampi(rnd_i(v), 0, 3);
            live.rsv[1] = (uint8_t)((live.rsv[1] & ~(3u << (c * 2u))) | (s << (c * 2u)));
            break;
        }
        default: break;
        }
        publish();
        return;
    }
    if (id >= P_MTX0 && id < P_MIXP0) {
        int rel = id - P_MTX0;
        live.matrix[rel / 4][rel % 4] = (int8_t)clampi(rnd_i(v), -127, 127);
        publish();
        return;
    }
    if (id >= P_MIXP0 && id < P_MIXSEL) {
        int rel = id - P_MIXP0;
        c = (uint32_t)(rel / (int)MXF_N);
        f = (uint32_t)(rel % (int)MXF_N);
        if (f == MXF_LEVEL) live.ch[c].out = (int8_t)clampi(rnd_i(v * 254.0f - 127.0f), -127, 127);
        else if (f == MXF_PAN) live.ch[c].pan = (int8_t)clampi(rnd_i(v * 127.0f), -127, 127);
        else if (f == MXF_MUTE) mx_mute[c] = v > 0.5f;
        else mx_solo[c] = v > 0.5f;
        publish();
    }
}

void vibe_on_event(const vibe_event *e)
{
    /* Panic must always land, even if FOCUS is active: intercept STOP
     * before vf_event gets a chance to swallow button events. */
    if (e->type == VIBE_EV_BUTTON && e->id == VB_STOP && e->down) {
        panic_toggle();
        return;
    }
    int fid, r = vf_event(e, &fid);
    if (r != VF_NO) return;              /* FOCUS took it (VF_MOVED: a synthetic turn follows) */

    switch (e->type) {
    case VIBE_EV_SAVE:
        save_state();
        return;
    case VIBE_EV_TRANSPORT:
        if (e->id == VIBE_TRANSPORT_TEMPO && e->value > 0.0f) {
            uint32_t centi = (uint32_t)(e->value * 100.0f + 0.5f);
            if (centi != bpm_centi(&live)) { set_bpm_centi(centi); publish(); }
        }
        return;
    case VIBE_EV_PARAM:
        apply_param_change(e->id, vibe_param_get(e->id));
        return;
    case VIBE_EV_NOTE:
    case VIBE_EV_KEY: {
        /* FM-1 key map: white keys are effect slots (C D E F G A B ->
         * FX1..FX4 cycling), black keys select the channel (C# D# F# G# A#
         * -> CH1..CH4 cycling).  Notes do not strike -- strikes live on
         * pads 9-12 and the STRIKE soft keys.  KEY events (id 0..24 from C)
         * take the same path for hosts that do not convert to notes. */
        uint8_t pc;
        if (!e->down) return;
        pc = (uint8_t)((e->type == VIBE_EV_KEY ? (uint32_t)e->id + 48u : (uint32_t)e->id) % 12u);
        if (pc == 0u || pc == 2u || pc == 4u || pc == 5u || pc == 7u || pc == 9u || pc == 11u) {
            static const uint8_t wsel[12] = { 0,255,1,255,2,3,255,4,255,5,255,6 };
            char b[8];
            sel_slot = (uint32_t)(wsel[pc] % 4u);
            page = PG_FX;
            fam_cur = fam_index_of(live.ch[sel_ch].fxtype[sel_slot]);
            vg_itoa((int)sel_slot + 1, b);
            say2("FX", b);
        } else {
            static const uint8_t bsel[12] = { 255,0,255,1,255,255,2,255,3,255,4,255 };
            sel_ch = (uint32_t)(bsel[pc] % 4u);
            vibe_param_set(P_MIXSEL, (float)(sel_ch + 1u));
            if (page == PG_FX) fam_cur = fam_index_of(live.ch[sel_ch].fxtype[sel_slot]);
        }
        return;
    }
    case VIBE_EV_PAD:
        if (!e->down || e->id >= 16u) return;   /* out-of-range ids (robustness fuzz) ignored */
        if (e->id < 4u) {
            sel_ch = e->id;
            vibe_param_set(P_MIXSEL, (float)(sel_ch + 1u));
        } else if (e->id < 8u) {
            uint32_t c = e->id - 4u;
            mx_mute[c] = !mx_mute[c];
            vibe_param_set(P_MIXP0 + (int)c * MXF_N + MXF_MUTE, (float)mx_mute[c]);
            publish();
        } else if (e->id < 12u) queue_strike(e->id - 8u, 110u);
        else {
            sel_slot = e->id - 12u;
            page = PG_FX;
        }
        return;
    case VIBE_EV_TOUCH:
        if (e->id != VIBE_TOUCH_DOWN) return;
        {
            int x = VIBE_TOUCH_X(e), y = VIBE_TOUCH_Y(e);
            if (y >= 40 && y < 72 && x >= 0 && x < 480) { page = (uint32_t)(x / 80); return; }
            if (page == PG_MIX && y >= 78 && y < 232) sel_ch = (uint32_t)clampi(x / 118, 0, 3);
            if (page == PG_FX && x < 240 && y >= 104 && y < 104 + 4 * 36)
                sel_slot = (uint32_t)clampi((y - 104) / 36, 0, 3);
            if (page == PG_USER && y >= 102 && y < 102 + 4 * 33)
                preset_sel = clampi((y - 102) / 33, 0, 3);
            if (page == PG_OUT && y >= 98 && y < 98 + 4 * 32 && x >= 64)
                sel_ch = (uint32_t)clampi((y - 98) / 32, 0, 3);
        }
        return;
    case VIBE_EV_ENCODER: {
        int steps = enc_steps(e->id, e->value);
        if (!steps) return;
        if (e->id == VE_A) {
            if (page == PG_USER) preset_sel = ((preset_sel + steps) % 4 + 4) % 4;
            else {
                sel_ch = (uint32_t)(((int)sel_ch + steps) % (int)NIMB_CH + (int)NIMB_CH) % (int)NIMB_CH;
                vibe_param_set(P_MIXSEL, (float)(sel_ch + 1u));
                if (page == PG_FX) fam_cur = fam_index_of(live.ch[sel_ch].fxtype[sel_slot]);
            }
        } else if (e->id == VE_B) {
            if (page == PG_FX) sel_slot = (uint32_t)(((int)sel_slot + steps) % (int)NIMB_SLOTS + (int)NIMB_SLOTS) % (int)NIMB_SLOTS;
            else if (page == PG_USER) preset_sel = ((preset_sel + steps) % 4 + 4) % 4;
        } else if (e->id == VE_DATA) {
            sel_ch = (uint32_t)(((int)sel_ch + steps) % (int)NIMB_CH + (int)NIMB_CH) % (int)NIMB_CH;
            vibe_param_set(P_MIXSEL, (float)(sel_ch + 1u));
        } else if (e->id >= VE_1 && e->id <= VE_4) {
            int enc = e->id - VE_1;
            switch (page) {
            case PG_MIX: enc_mix(enc, steps); break;
            case PG_FX: enc_fx(enc, steps); break;
            case PG_LOOP: enc_loop_page(enc, steps); break;
            case PG_OUT: enc_out_page(enc, steps); break;
            case PG_GLOB: enc_global(enc, steps); break;
            case PG_USER: preset_sel = ((preset_sel + steps) % 4 + 4) % 4; break;
            default: break;
            }
        }
        return;
    }
    case VIBE_EV_BUTTON:
        if (e->id == VB_SHIFT) { shift_down = e->down != 0; return; }
        if (!e->down) return;
        if (e->id == VB_HOME) { help_on = !help_on; return; }
        if (e->id == VB_RETURN) { if (help_on) help_on = 0; else page = PG_MIX; return; }
        if (e->id >= VB_K1 && e->id <= VB_K6) {
            page = (uint32_t)(e->id - VB_K1);
            if (page == PG_FX) fam_cur = fam_index_of(live.ch[sel_ch].fxtype[sel_slot]);
            return;
        }
        if (e->id >= VB_F1 && e->id <= VB_F6) { soft_key(e->id - VB_F1); return; }
        if (e->id == VB_PLAY || e->id == VB_ENTER || e->id == VB_DATA_PUSH) {
            if (__atomic_load_n(&panic_on, __ATOMIC_RELAXED)) { __atomic_store_n(&panic_on, 0, __ATOMIC_RELAXED); say("PANIC OFF"); }
            tap_tempo();
            return;
        }
        if (e->id == VB_STOP) { panic_toggle(); return; }
        if (e->id == VB_REC) { save_state(); return; }
        if (e->id == VB_OCT_UP || e->id == VB_OCT_DOWN) {
            if (page == PG_MIX) mix_bank ^= 1;
            else if (page == PG_FX) fx_mode = (fx_mode + 1) % 3;
            return;
        }
        return;
    default:
        return;
    }
}

/* ------------------------------------------------------------------ audio */
static float g_mix[2 * 256];
static float g_in[2 * 256];

void vibe_on_audio(const float *in, float *out_l, float *out_r, int frames)
{
    uint32_t p, d, w;
    const float *in1, *in2;
    float master;
    int i;

    /* drain control requests: newest settings, strikes, reset */
    p = ring_pub; d = ring_done;
    if (p != d) {
        VIBE_ACQUIRE();
        nimb_engine_apply(&ring[(p - 1u) & (RING_N - 1u)]);
        VIBE_RELEASE();
        ring_done = p;
    }
    if (reset_req != reset_done) {
        nimb_engine_reset();
        reset_done = reset_req;
    }
    w = sqw;
    if (w != sqr) {
        VIBE_ACQUIRE();
        while (sqr != w) {
            nimb_engine_inject(sq[sqr & (SQN - 1u)].ch, sq[sqr & (SQN - 1u)].vel);
            sqr++;
        }
        VIBE_RELEASE();
    }

    if (frames < 1) frames = 1;
    if (frames > 256) frames = 256;
    in1 = in ? in : vibe_input(0);
    in2 = vibe_input(1);
    if (in1 || in2) {
        for (i = 0; i < frames; i++) {
            float l = in1 ? in1[i] : 0.0f;
            float r = in2 ? in2[i] : l;
            g_in[2 * i] = l;
            g_in[2 * i + 1] = r;
        }
        nimb_engine_set_input(g_in, frames);
    } else nimb_engine_set_input(NULL, 0);

    master = __atomic_load_n(&panic_on, __ATOMIC_RELAXED) ? 0.0f : vibe_param_get(P_MASTER);
    nimb_engine_render_f(g_mix, (uint32_t)frames, master);
    for (i = 0; i < frames; i++) {
        out_l[i] = g_mix[2 * i];
        out_r[i] = g_mix[2 * i + 1];
    }
}

/* ------------------------------------------------------------------ draw */
static void bar(int x, int y, int w, int h, float t, uint32_t col)
{
    int fw;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    vg_rect(x, y, w, h, 0x232836u);
    fw = (int)((float)w * t);
    if (fw > 0) vg_rect(x, y, fw, h, col);
}
static const char *src_name(uint32_t v)
{
    static const char *const n[4] = { "SUM", "L", "R", "OFF" };
    return n[v & 3u];
}
static void txt_at(const char *s, int x, int y, int font, uint32_t col)
{
    vg_text(s, x, y, font, col, VG_LEFT);
}

struct encview { const char *name; char val[24]; float t; int bip; };
static void enc_info(int enc, struct encview *v)
{
    char b[16];
    v->name = "";
    v->val[0] = 0;
    v->t = 0.0f;
    v->bip = 0;
    vg_itoa(0, v->val);
    switch (page) {
    case PG_MIX: {
        int c = (int)sel_ch;
        int8_t val;
        uint32_t f;
        if (!mix_bank) {
            static const char *const nm[4] = { "GAIN", "OUT", "PAN", "LOW" };
            static const uint8_t ff[4] = { CHF_GAIN, CHF_OUT, CHF_PAN, CHF_LOW };
            v->name = nm[enc];
            f = ff[enc];
        } else {
            static const char *const nm[4] = { "MID", "HIGH", "LOOP", "INPUT" };
            v->name = nm[enc];
            if (enc == 2) {
                vg_itoa((int)live.loop[c], v->val);
                v->t = (float)(live.loop[c] - NIMB_LOOP_MIN) / (float)(NIMB_LOOP_LIMIT - NIMB_LOOP_MIN);
                return;
            }
            if (enc == 3) {
                strcpy(v->val, src_name((live.rsv[1] >> (sel_ch * 2u)) & 3u));
                v->t = (float)((live.rsv[1] >> (sel_ch * 2u)) & 3u) / 3.0f;
                return;
            }
            f = enc == 0 ? CHF_MID : CHF_HIGH;
        }
        switch (f) {
        case CHF_GAIN: val = live.ch[c].gain; break;
        case CHF_OUT:  val = live.ch[c].out; break;
        case CHF_PAN:  val = live.ch[c].pan; break;
        case CHF_LOW:  val = live.ch[c].low; break;
        case CHF_MID:  val = live.ch[c].mid; break;
        default:       val = live.ch[c].high; break;
        }
        vg_itoa((int)val, v->val);
        v->t = ((float)val + 127.0f) / 254.0f;
        v->bip = ((f == CHF_PAN || f == CHF_LOW || f == CHF_MID || f == CHF_HIGH) ||
                  f == CHF_GAIN || f == CHF_OUT) ? 0 : 0;
        v->bip = (f == CHF_PAN) ? 1 : 0;
        (void)b;
        return;
    }
    case PG_FX:
        if (!fx_mode) {
            v->name = enc == 0 ? "EFFECT" : enc == 1 ? "FAMILY" : enc == 2 ? "SLOT" : "MODE";
            if (enc == 0) strcpy(v->val, nimb_fx_name(live.ch[sel_ch].fxtype[sel_slot]));
            else if (enc == 1) strcpy(v->val, nimb_fx_class_name(live.ch[sel_ch].fxtype[sel_slot]));
            else if (enc == 2) { vg_itoa((int)sel_slot + 1, v->val); v->t = (float)sel_slot / 3.0f; }
            else { strcpy(v->val, "PARAMS"); v->t = 0.0f; }
            if (enc == 0) {
                int idx = order_index(live.ch[sel_ch].fxtype[sel_slot]);
                v->t = idx < 0 ? 0.0f : (float)idx / (float)(NIMB_FX_ACTIVE_N - 1u);
            }
            return;
        }
        {
            uint8_t type = live.ch[sel_ch].fxtype[sel_slot];
            uint32_t cursor = (fx_mode == 2 ? 4u : 0u) + (uint32_t)enc;
            uint32_t cnt = nimb_fx_param_count(type);
            uint32_t idx;
            if (cursor >= cnt) { v->name = "-"; strcpy(v->val, "-"); return; }
            idx = nimb_fx_param_index(type, cursor);
            v->name = nimb_fx_param_name(type, idx);
            vg_itoa((int)live.ch[sel_ch].fxparam[sel_slot][idx], v->val);
            v->t = ((float)live.ch[sel_ch].fxparam[sel_slot][idx] + 127.0f) / 254.0f;
            return;
        }
    case PG_LOOP: {
        static const char *const nm[4] = { "LOOP", "DRIFT", "RATE", "MODE" };
        v->name = nm[enc];
        if (enc == 0) {
            vg_itoa((int)live.loop[sel_ch], v->val);
            v->t = (float)(live.loop[sel_ch] - NIMB_LOOP_MIN) / (float)(NIMB_LOOP_LIMIT - NIMB_LOOP_MIN);
        } else if (enc == 1) {
            vg_itoa(live.drift_depth, v->val);
            v->t = (float)live.drift_depth / 100.0f;
        } else if (enc == 2) {
            vg_itoa(live.drift_rate, v->val);
            v->t = (float)live.drift_rate / (float)(NIMB_DRIFT_RATES_N - 1u);
        } else {
            strcpy(v->val, live.drift_mode == NIMB_DRIFT_OU ? "OU" : "HUM");
            v->t = (float)live.drift_mode;
        }
        return;
    }
    case PG_OUT:
        strcpy(b, "SEND ");
        v->name = "SEND";
        vg_itoa((int)live.matrix[sel_ch][enc], v->val);
        v->t = ((float)live.matrix[sel_ch][enc] + 127.0f) / 254.0f;
        (void)b;
        return;
    case PG_USER:
        v->name = "SLOT";
        vg_itoa(preset_sel + 1, v->val);
        v->t = (float)preset_sel / 3.0f;
        return;
    default: {
        static const char *const nm[4] = { "MASTER", "TEMPO", "NOISE", "OS 2X" };
        v->name = nm[enc];
        if (enc == 0) {
            vg_ftoa(vibe_param_get(P_MASTER), 2, v->val);
            v->t = vibe_param_get(P_MASTER) / 1.25f;
        } else if (enc == 1) {
            uint32_t centi = bpm_centi(&live);
            vg_itoa((int)(centi / 100u), v->val);
            v->t = (float)centi / 120000.0f;
        } else if (enc == 2) {
            vg_itoa(live.unit_noise, v->val);
            v->t = (float)live.unit_noise / 100.0f;
        } else {
            strcpy(v->val, live.os_enable ? "ON" : "OFF");
            v->t = (float)live.os_enable;
        }
        return;
    }
    }
}

static void draw_mix(void)
{
    uint32_t c, s;
    for (c = 0; c < NIMB_CH; c++) {
        int x = 6 + (int)c * 118;
        char head[8], num[12];
        float fg = nimb_engine_fx_gain(c);
        strcpy(head, "CH0");
        head[2] = (char)('1' + c);
        vg_rect(x, 78, 112, 150, c == sel_ch ? 0x1E2432u : COL_PANEL);
        if (c == sel_ch) vg_frame(x, 78, 112, 150, 2, COL_MAG);
        txt_at(head, x + 8, 84, VG_BIG, c == sel_ch ? COL_ACC : COL_INK);
        if (live.ch[c].mute) {
            vg_rect(x + 58, 86, 46, 18, COL_RED);
            txt_at("MUTE", x + 64, 88, VG_SMALL, 0xFFFFFFu);
        }
        txt_at(fg > 0.5f ? "FX IN" : "FEEDBACK", x + 8, 110, VG_SMALL, fg > 0.5f ? COL_GRN : COL_DIM);
        bar(x + 8, 126, 96, 7, fg, COL_BLU);
        bar(x + 8, 140, 96, 7, ((float)live.ch[c].out + 127.0f) / 254.0f, COL_ACC);
        bar(x + 8, 154, 96, 7, ((float)live.ch[c].gain + 120.0f) / 240.0f, COL_DIM);
        /* pan marker */
        vg_rect(x + 8, 168, 96, 5, 0x232836u);
        vg_rect(x + 8 + (int)(92.0f * ((float)live.ch[c].pan + 127.0f) / 254.0f), 166, 4, 9, COL_INK);
        for (s = 0; s < NIMB_SLOTS; s++) {
            uint8_t t = live.ch[c].fxtype[s];
            vg_itoa((int)s + 1, num);
            txt_at(num, x + 8, 178 + (int)s * 11, VG_SMALL,
                   live.ch[c].bypass[s] ? COL_RED : (t ? COL_INK : COL_DIM));
            txt_at(t ? nimb_fx_name(t) : "NONE", x + 22, 178 + (int)s * 11, VG_SMALL,
                   live.ch[c].bypass[s] ? COL_RED : (t ? COL_INK : COL_DIM));
        }
        txt_at(src_name((live.rsv[1] >> (c * 2u)) & 3u), x + 66, 84, VG_SMALL, COL_DIM);
    }
}

static void draw_fx(void)
{
    uint32_t s;
    uint8_t type = live.ch[sel_ch].fxtype[sel_slot];
    char b[24];
    vg_itoa((int)sel_ch + 1, b);
    txt_at("CH", 8, 78, VG_BIG, COL_DIM);
    txt_at(b, 40, 78, VG_BIG, COL_INK);
    txt_at("FX", 64, 78, VG_BIG, COL_DIM);
    vg_itoa((int)sel_slot + 1, b);
    txt_at(b, 96, 78, VG_BIG, COL_ACC);
    txt_at(nimb_fx_name(type), 140, 78, VG_BIG, live.ch[sel_ch].bypass[sel_slot] ? COL_RED : COL_INK);
    txt_at(nimb_fx_class_name(type), 250, 84, VG_SMALL, COL_DIM);
    if (live.ch[sel_ch].bypass[sel_slot]) {
        vg_rect(330, 78, 140, 22, COL_RED);
        txt_at("BYPASSED", 344, 82, VG_MED, 0xFFFFFFu);
    }
    for (s = 0; s < NIMB_SLOTS; s++) {
        int y = 104 + (int)s * 36;
        uint8_t t = live.ch[sel_ch].fxtype[s];
        vg_rect(8, y, 228, 32, s == sel_slot ? 0x1E2432u : COL_PANEL);
        if (s == sel_slot) vg_frame(8, y, 228, 32, 2, COL_ACC);
        txt_at("FX", 16, y + 8, VG_MED, COL_DIM);
        vg_itoa((int)s + 1, b);
        txt_at(b, 44, y + 8, VG_MED, COL_INK);
        txt_at(t ? nimb_fx_name(t) : "NONE", 70, y + 8, VG_MED,
               live.ch[sel_ch].bypass[s] ? COL_RED : (t ? COL_INK : COL_DIM));
        if (live.ch[sel_ch].bypass[s]) {
            vg_rect(196, y + 10, 30, 12, COL_RED);
        }
    }
    /* right column: browse info or visible params */
    if (!fx_mode) {
        int idx = order_index(type);
        txt_at("ENC1 steps the catalogue,", 252, 108, VG_SMALL, COL_DIM);
        txt_at("ENC2 jumps by family.", 252, 124, VG_SMALL, COL_DIM);
        vg_itoa(idx < 0 ? 0 : idx + 1, b);
        txt_at("POS", 252, 148, VG_SMALL, COL_DIM);
        txt_at(b, 292, 148, VG_MED, COL_INK);
        txt_at("/ 104", 330, 148, VG_SMALL, COL_DIM);
        txt_at("F2 / OCT+ : params", 252, 178, VG_SMALL, COL_DIM);
    } else {
        uint32_t cnt = nimb_fx_param_count(type);
        uint32_t k;
        txt_at(fx_mode == 1 ? "PARAMS A" : "PARAMS B", 252, 108, VG_SMALL, COL_ACC);
        for (k = 0; k < 4u; k++) {
            int y = 132 + (int)k * 28;
            uint32_t cursor = (fx_mode == 2 ? 4u : 0u) + k;
            if (cursor >= cnt) {
                txt_at("-", 252, y, VG_MED, COL_DIM);
                continue;
            }
            {
                uint32_t idx = nimb_fx_param_index(type, cursor);
                txt_at(nimb_fx_param_name(type, idx), 252, y, VG_SMALL, COL_INK);
                bar(252, y + 16, 120, 6, ((float)live.ch[sel_ch].fxparam[sel_slot][idx] + 127.0f) / 254.0f, COL_ACC);
                vg_itoa((int)live.ch[sel_ch].fxparam[sel_slot][idx], b);
                txt_at(b, 384, y, VG_MED, COL_INK);
            }
        }
    }
}

static void draw_loop(void)
{
    int c = (int)sel_ch;
    char b[24];
    vg_itoa((int)live.loop[c], b);
    txt_at("CH", 8, 78, VG_BIG, COL_DIM);
    vg_itoa(c + 1, b);
    txt_at(b, 48, 78, VG_BIG, COL_INK);
    txt_at("LOOP", 84, 78, VG_BIG, COL_DIM);
    vg_itoa((int)live.loop[c], b);
    vg_text(b, 240, 76, VG_HUGE, loop_frozen[c] ? COL_MAG : COL_ACC, VG_LEFT);
    if (loop_frozen[c]) txt_at("FROZEN - reader cycles, nothing writes", 8, 150, VG_MED, COL_MAG);
    else {
        vg_ftoa((float)live.loop[c] / 32.0f, 1, b);
        txt_at(b, 8, 150, VG_MED, COL_DIM);
        txt_at("ms of feedback line", 90, 150, VG_SMALL, COL_DIM);
    }
    {
        uint32_t i;
        for (i = 0; i < NIMB_CH; i++) {
            int y = 176 + (int)i * 12;
            vg_itoa((int)i + 1, b);
            txt_at(b, 8, y, VG_SMALL, i == sel_ch ? COL_ACC : COL_DIM);
            bar(36, y + 3, 220, 7, (float)(live.loop[i] - NIMB_LOOP_MIN) / (float)(NIMB_LOOP_LIMIT - NIMB_LOOP_MIN),
                i == sel_ch ? COL_ACC : COL_DIM);
            vg_itoa((int)live.loop[i], b);
            txt_at(b, 268, y, VG_SMALL, COL_DIM);
        }
    }
}

static void draw_out(void)
{
    uint32_t i, j;
    char b[16];
    txt_at("MONITOR MATRIX  (sends only - never a feedback input)", 8, 78, VG_SMALL, COL_DIM);
    for (i = 0; i < NIMB_CH; i++) {
        int y = 98 + (int)i * 32;
        vg_itoa((int)i + 1, b);
        txt_at("CH", 8, y + 6, VG_MED, i == sel_ch ? COL_ACC : COL_DIM);
        txt_at(b, 38, y + 6, VG_MED, i == sel_ch ? COL_ACC : COL_DIM);
        for (j = 0; j < NIMB_CH; j++) {
            int x = 64 + (int)j * 104;
            int v = live.matrix[i][j];
            vg_rect(x, y, 98, 28, i == sel_ch ? 0x1E2432u : COL_PANEL);
            vg_itoa(v, b);
            vg_text(b, x + 49, y + 3, VG_MED, v < 0 ? COL_RED : COL_INK, VG_CENTER);
            bar(x + 6, y + 21, 86, 5, ((float)v + 127.0f) / 254.0f, v < 0 ? COL_RED : COL_BLU);
        }
    }
}

static void draw_user(void)
{
    int i;
    char b[16];
    txt_at("PRESETS", 8, 74, VG_BIG, COL_DIM);
    for (i = 0; i < 4; i++) {
        int y = 102 + i * 33;
        int here = preset_sel == i;
        vg_rect(8, y, 464, 30, here ? 0x2A1430u : COL_PANEL);
        if (here) vg_frame(8, y, 464, 30, 2, COL_MAG);
        vg_itoa(i + 1, b);
        txt_at("SLOT", 20, y + 6, VG_BIG, COL_DIM);
        txt_at(b, 86, y + 6, VG_BIG, here ? COL_MAG : COL_INK);
        txt_at(user_has[i] ? "SAVED" : "EMPTY", 160, y + 6, VG_BIG, user_has[i] ? COL_INK : COL_DIM);
        if (here) txt_at("HERE", 330, y + 6, VG_BIG, COL_MAG);
    }
}

static void draw_global(void)
{
    char b[24];
    uint32_t centi = bpm_centi(&live);
    int y = 80;
    txt_at("MASTER", 8, y, VG_SMALL, COL_DIM);
    vg_ftoa(vibe_param_get(P_MASTER), 2, b);
    txt_at(b, 120, y - 2, VG_MED, COL_INK);
    y += 24;
    txt_at("TEMPO", 8, y, VG_SMALL, COL_DIM);
    {
        char hz[12];
        vg_ftoa((float)centi * 0.01f / 60.0f, 2, hz);
        vg_itoa((int)(centi / 100u), b);
        txt_at(b, 120, y - 2, VG_MED, COL_INK);
        txt_at("BPM =", 176, y, VG_SMALL, COL_DIM);
        txt_at(hz, 230, y - 2, VG_MED, COL_ACC);
        txt_at("HZ", 286, y, VG_SMALL, COL_DIM);
    }
    y += 24;
    txt_at("POOL FREE", 8, y, VG_SMALL, COL_DIM);
    vg_itoa((int)nimb_engine_mem_free(), b);
    txt_at(b, 120, y - 2, VG_MED, COL_INK);
    txt_at(" blocks", 190, y, VG_SMALL, COL_DIM);
    y += 24;
    txt_at("WATCHDOG", 8, y, VG_SMALL, COL_DIM);
    vg_itoa((int)nimb_engine_watchdog(), b);
    txt_at(b, 120, y - 2, VG_MED, COL_INK);
    y = 178;
    txt_at("INPUT PER CHANNEL", 8, y, VG_SMALL, COL_DIM);
    y = 194;
    {
        uint32_t c;
        for (c = 0; c < NIMB_CH; c++) {
            float fg = nimb_engine_fx_gain(c);
            vg_itoa((int)c + 1, b);
            txt_at("CH", 8 + (int)c * 118, y, VG_SMALL, COL_DIM);
            txt_at(b, 34 + (int)c * 118, y, VG_SMALL, COL_INK);
            bar(8 + (int)c * 118, y + 15, 96, 6, fg, COL_BLU);
            txt_at(fg > 0.5f ? "FX BOARD" : "FEEDBACK", 8 + (int)c * 118, y + 24, VG_SMALL, fg > 0.5f ? COL_GRN : COL_DIM);
        }
    }
}

/* Draw caching: steady-state frames (no control or meter change worth
 * showing) are a memcpy of the last frame instead of a full vg_* render.
 * In the browser emulator the draw runs on the UI thread beside the audio
 * worklet; cutting steady draw cost removes a whole class of contention
 * crackle on slower machines.  The signature covers every dynamic element;
 * LED rings/labels/pads still update every frame on the cached path. */
static uint16_t fb_cache[480 * 320];
static uint32_t fb_sig;
static int fb_valid;
static uint32_t draw_signature(void)
{
    uint32_t h = 2166136261u, i;
    const uint8_t *lp = (const uint8_t *)&live;
    const vibe_transport_info *tp = vibe_transport();
    for (i = 0; i < (uint32_t)sizeof live; i++) { h ^= lp[i]; h *= 16777619u; }
    h ^= (uint32_t)(page | (sel_ch << 3) | (sel_slot << 5) | (mix_bank << 7) |
                    ((uint32_t)fx_mode << 8) | ((uint32_t)preset_sel << 10) |
                    (help_on ? 1u << 12 : 0u) | ((uint32_t)fam_cur << 16));
    if (__atomic_load_n(&panic_on, __ATOMIC_RELAXED)) h ^= 0x8000u;
    for (i = 0; i < NIMB_CH; i++) {
        float fg = nimb_engine_fx_gain(i);
        uint32_t q = (uint32_t)(fg * 8.99f);
        if (q > 8u) q = 8u;
        h ^= q << (i * 4u);
        if (mx_mute[i]) h ^= 0x100000u << i;
        if (mx_solo[i]) h ^= 0x200000u << i;
        if (loop_frozen[i]) h ^= 0x400000u << i;
        if (user_has[i]) h ^= 0x800000u << i;
    }
    h ^= (uint32_t)(vibe_param_get(P_MASTER) * 64.0f) << 8;
    h ^= nimb_engine_watchdog() * 2654435761u;
    if (tp && tp->has) h ^= (uint32_t)tp->bpm ^ (tp->playing ? 0x80000000u : 0u);
    if (vibe_frames() < toast_until) {
        const char *p = toast;
        while (*p) { h ^= (uint8_t)*p++; h *= 16777619u; }
    }
    return h;
}
static void draw_lights(void)
{
    struct encview ev[4];
    int e;
    uint32_t i;
    for (e = 0; e < 4; e++) enc_info(e, &ev[e]);
    for (e = 0; e < 4; e++) vibe_led_ring(VE_1 + e, ev[e].t, ev[e].bip);
    for (e = 0; e < 6; e++) vibe_label(VB_F1 + e, FLAB[page][e]);
    for (i = 0; i < PG_N; i++) {
        vibe_label(VB_K1 + (int)i, PAGE_TAB[i]);
        vibe_led_button(VB_K1 + (int)i, i == page ? 0xFF8A1Fu : 0x223044u, i == page ? 1.0f : 0.35f);
    }
    for (i = 0; i < 16u; i++) {
        uint32_t col = 0x10131Cu;
        float lvl = 0.25f;
        if (i < 4u) { col = sel_ch == i ? 0xFF8A1Fu : 0x223044u; lvl = sel_ch == i ? 1.0f : 0.4f; }
        else if (i < 8u) { col = mx_mute[i - 4u] ? 0xFF2040u : 0x1C2A3Au; lvl = mx_mute[i - 4u] ? 1.0f : 0.4f; }
        else if (i < 12u) { col = 0xFF8A1Fu; lvl = 0.35f; }
        else { col = sel_slot == i - 12u ? 0xFF3FA4u : 0x223044u; lvl = sel_slot == i - 12u ? 1.0f : 0.4f; }
        vibe_led_pad((int)i, col, lvl);
    }
}

static void draw_full(uint16_t *fb)
{
    uint32_t i;
    vg_begin(fb);
    if (help_on) {
        char title[24];
        strcpy(title, "NIMB ");
        {
            const char *pn = PAGE_NAME[page];
            uint32_t k = 5, j = 0;
            while (pn[j] && k < sizeof title - 1) title[k++] = pn[j++];
            title[k] = 0;
        }
        vg_controls(title, HELP_PAGES[page], HELP_N[page]);
        return;
    }
    vg_clear(COL_BG);
    /* header */
    txt_at("NIMB-VIBE", 8, 4, VG_BIG, COL_ACC);
    txt_at(PAGE_NAME[page], 180, 8, VG_MED, COL_INK);
    {
        const vibe_transport_info *tp = vibe_transport();
        char b[24];
        if (tp && tp->has) {
            vg_ftoa(tp->bpm, 1, b);
            vg_text(b, 472, 6, VG_SMALL, tp->playing ? COL_GRN : COL_DIM, VG_RIGHT);
        }
    }
    if (panic_on) txt_at("PANIC", 330, 6, VG_BIG, COL_RED);
    /* tabs y40..68 */
    for (i = 0; i < PG_N; i++) {
        int x = (int)i * 80;
        vg_rect(x + 2, 40, 76, 28, i == page ? COL_ACC : COL_PANEL);
        vg_text(PAGE_TAB[i], x + 40, 46, VG_MED, i == page ? 0x101114u : COL_DIM, VG_CENTER);
        vibe_label(VB_K1 + (int)i, PAGE_TAB[i]);
        vibe_led_button(VB_K1 + (int)i, i == page ? 0xFF8A1Fu : 0x223044u, i == page ? 1.0f : 0.35f);
    }
    switch (page) {
    case PG_MIX: draw_mix(); break;
    case PG_FX: draw_fx(); break;
    case PG_LOOP: draw_loop(); break;
    case PG_OUT: draw_out(); break;
    case PG_USER: draw_user(); break;
    default: draw_global(); break;
    }
    /* toast */
    if (vibe_frames() < toast_until && toast[0]) {
        int w = vg_text_width(toast, VG_MED) + 16;
        vg_rect(240 - w / 2, 204, w, 26, 0x10131Cu);
        vg_frame(240 - w / 2, 204, w, 26, 1, COL_ACC);
        vg_text(toast, 240, 209, VG_MED, COL_INK, VG_CENTER);
    }
    /* encoder boxes */
    {
        struct encview ev[4];
        int e;
        for (e = 0; e < 4; e++) enc_info(e, &ev[e]);
        vf_begin();
        for (e = 0; e < 4; e++) {
            int x = e * 120;
            vg_rect(x + 3, 238, 114, 40, COL_PANEL);
            txt_at(ev[e].name, x + 8, 242, VG_SMALL, COL_DIM);
            vg_text(ev[e].val, x + 112, 254,
                    vg_text_width(ev[e].val, VG_BIG) > 100 ? VG_MED : VG_BIG, COL_INK, VG_RIGHT);
            vibe_led_ring(VE_1 + e, ev[e].t, ev[e].bip);
            vf_encoder(VE_1 + e, x + 3, 238, 114, 40);
        }
        /* soft keys */
        for (e = 0; e < 6; e++) {
            int x = e * 80;
            vg_rect(x + 2, 282, 76, 34, COL_PANEL);
            vg_text(FLAB[page][e], x + 40, 292, VG_MED, COL_INK, VG_CENTER);
            vibe_label(VB_F1 + e, FLAB[page][e]);
            vf_key(VB_F1 + e, x + 2, 282, 76, 34);
        }
        vf_end(COL_ACC);
    }
    /* pad lights: 0-3 channel, 4-7 mute, 8-11 strike, 12-15 slot */
    for (i = 0; i < 16u; i++) {
        uint32_t col = 0x10131Cu;
        float lvl = 0.25f;
        if (i < 4u) { col = sel_ch == i ? 0xFF8A1Fu : 0x223044u; lvl = sel_ch == i ? 1.0f : 0.4f; }
        else if (i < 8u) { col = mx_mute[i - 4u] ? 0xFF2040u : 0x1C2A3Au; lvl = mx_mute[i - 4u] ? 1.0f : 0.4f; }
        else if (i < 12u) { col = 0xFF8A1Fu; lvl = 0.35f; }
        else { col = sel_slot == i - 12u ? 0xFF3FA4u : 0x223044u; lvl = sel_slot == i - 12u ? 1.0f : 0.4f; }
        vibe_led_pad((int)i, col, lvl);
    }
}

void vibe_on_draw(uint16_t *fb)
{
    uint32_t sig = draw_signature();
    if (fb_valid && sig == fb_sig) {
        memcpy(fb, fb_cache, sizeof fb_cache);
        draw_lights();
        return;
    }
    draw_full(fb);
    memcpy(fb_cache, fb, sizeof fb_cache);
    fb_sig = sig;
    fb_valid = 1;
}
