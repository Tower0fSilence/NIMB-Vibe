/* SPDX-License-Identifier: MPL-2.0
 * NIMB-101 feedback engine, phase E2.
 *
 * Format contract
 * ---------------
 * The graph is a 44.1 kHz stereo feedback network, played like a real no-input
 * board: a permanent, very low-level noise floor is amplified round a loop
 * whose gain passes unity only at the frequencies selected by the resonant
 * three-band EQ.  Keys are short disturbances of an already-live system, not
 * the sound source.  Each channel has its own short 16-bit loop delay and
 * feeds only itself; the four-by-four matrix routes the finished strips to
 * the monitor bus instead of cross-feeding their inputs.  There is no shared
 * bus inside a loop, so one strip cannot entrain another.
 *
 * The loop state is signed 16-bit Q15.  Dither is triangular (two independent
 * bits, half an LSB peak) with half of the previous quantisation error fed
 * back, keeping dithered/noise-shaped 16-bit storage without an aggressive
 * upward hiss.  Quantisation happens only at real storage boundaries.  Effect
 * delay memory is plain mono int16; the four stereo loop delays are the same,
 * one line per side.  The monitor matrix is read after the loop regulator and
 * never written back into a strip.  The graph already runs at the FM-1's
 * ~44.1 kHz output rate, so the master is gently band-limited and scaled into
 * signed Q23 without a second sample-rate conversion.
 *
 * Nothing here is a synth engine.  Noise, gain, resonance, routing and the
 * effects in the loops are the whole instrument.
 */
#include "engine.h"
#include "plat.h"
#include "fastmath.h"
#include <string.h>

/* The linker's POOL is 0x54000 = 344,064 bytes.  A 240 x 60 canvas costs
 * 14,400 bytes and build.py keeps 8,192 bytes spare, so the largest round
 * delay pool we can take is 304 KiB (311,296 B).  Sixteen DM-2-style BBD
 * inserts use 16 * 9,600 * 2 = 307,200 B, leaving 16 pool blocks free.  The
 * same line is 218 ms at 44.1 kHz; a literal 300 ms for all sixteen would not
 * fit, so the pool limit is preferred over silently dropping inserts. */
/* Vibe copy: true-stereo inserts double the bank demand (32 slots), so the
 * pool grows to 640 KiB -- all 32 DM-2 BBD banks fit (600 KiB), and every
 * modulation bank fits with room to spare.  (FM-1 original: 304 KiB.) */
#define NIMB_POOL_BYTES   (1024u * 1024u)
#define NIMB_POOL_BLKS    (NIMB_POOL_BYTES / 256u)
#define NIMB_DLY_SAMPLES  14400u                   /* 300 ms at NIMB_SRATE */
#define NIMB_DLY_BYTES    (NIMB_DLY_SAMPLES * 2u)
#define NIMB_DD8_SAMPLES  19200u                   /* 400 ms at NIMB_SRATE */
#define NIMB_DD8_BYTES    (NIMB_DD8_SAMPLES * 2u)  /* 25,600 B = 100 pool blocks */
#define NIMB_BIGREV_SAMPLES 48000u                  /* 1 s at NIMB_SRATE (RV-7 reverse window) */
#define NIMB_BIGREV_BYTES   (NIMB_BIGREV_SAMPLES * 2u)

/* The feedback-path delay is the digital equivalent of a desk limiter's
 * look-ahead line: short settings whistle high, long settings drone low.
 * It spans about 0.7..70 ms at 44.1 kHz and is stored as dithered 16-bit
 * audio.  Four stereo lines cost just under 49 KiB. */
#define NIMB_LOOP_SAMPLES (NIMB_LOOP_LIMIT + 1u)

/* The old E2 tick was 16 kHz.  Rate-derived constants keep their original
 * seconds/Hz by carrying this factor explicitly. */
#define NIMB_TICK_SCALE   2.75625f
#define NIMB_LOOP_MIN_V2  16u
#define NIMB_LOOP_LIMIT_V2 1024u

/* Small-signal loop growth at the default gain/EQ/out settings, in dB per
 * second.  Positive means a real desk would howl; the amplitude regulator
 * then sets the final radius.  Gain and output knobs move the player away
 * from this calibrated point in either direction. */
#define NIMB_GROWTH_DB_S  120.0f

/* The limiter ceiling is in Q15 units.  Like Lilliput's limiter, this is a
 * gain process; the only hard clamp is a last-resort safety net. */
#define NIMB_LIM_CEIL     10000.0f

/* The monitor bus gets headroom before its gentle saturation.  A rail-hugging
 * sum was level-locked and added a fixed harmonic crust; this keeps the same
 * small-signal gain but lets the four regulated strips remain distinct. */
#define NIMB_BUS_HEAD     2.0f
/* Post-loop transformer drive.  The antiderivative curve is almost linear at
 * the old headroom, which left the monitor tone harmonically starved and dull.
 * Driving the same curve 3x creates audible upper partials without a hard clip;
 * the ADAA average still keeps their alias folding low. */
#define NIMB_BUS_DRIVE    12.0f
/* Makeup after the post-loop transformer restores the pre-drive monitor level
 * without moving the compressor point or the loop regulation. */
#define NIMB_MONITOR_MAKEUP 1.5f

/* Mains drift table.  50 Hz is the power frequency in most of the world;
 * 60 Hz covers the other region.  Off and slow organic rates remain. */
static const float DRIFT_RATES[NIMB_DRIFT_RATES_N] = {
    0.0f, 0.1f, 0.5f, 1.0f, 5.0f, 10.0f, 25.0f, 50.0f, 60.0f
};

static uint8_t  nimb_fx_pool[NIMB_POOL_BYTES] __attribute__((aligned(4))) PLAT_POOL;
static uint16_t nimb_pool_map[NIMB_POOL_BLKS + 1u];   /* block ids are 1-based up to NIMB_POOL_BLKS */

static nimb_settings_t cfg;

typedef struct {
    float b0, b1, b2, a1, a2;
    float z1, z2;
} nimb_bq;

typedef struct {
    uint16_t block;                 /* first 256-byte pool block, 0 = unallocated, 0xffff = failed */
    int16_t *bank_ptr;              /* cached pool pointer for block (NULL when unallocated/failed) */
    uint16_t len;                   /* allocated Q15 samples */
    uint16_t w;                     /* write pointer for the simple DM-2 line */
    uint8_t  kind;                  /* 1 = BBD delay, 2 = modulation/reverb line bank, 3 = DD-8 GLT line */
    float    fb;
    float    wet;
    float    qerr;                  /* private noise-shaping error, not shared */
    float    dly_lp_a;              /* DM-2/BBD clock bandwidth, private */
    float    dly_z;                 /* DM-2/BBD wet-path low-pass state */
    uint8_t  carry;                 /* DD-8 / RV-7: tails continue while bypassed */
} nimb_fx_state_t;

static nimb_bq        bq[NIMB_CH][3][2];
/* Post-insert EQ trim (mono per strip, half-throw copy of the channel EQ):
 * guarantees the mixer knobs shape the final spectrum even when the insert
 * chain saturates or filters the pre-EQ away. */
static nimb_bq        postbq[2][NIMB_CH][3];
/* Fixed console tilt, after the player's three bands.  The first low shelf
 * removes rumble below the note, the second adds body, the high shelves keep a
 * desk's 1-2 kHz presence, and the last pair is the transformer bandwidth
 * limit.  None of it is a stored control; it chooses which comb teeth can
 * reach unity instead of tuning a new note.  tilt_l is [side][stage]: every
 * side runs BOTH the sub shelf and the low-mid body peak (an earlier layout
 * used the second index as side at run time, so the left side never got the
 * body peak and the right side never got the sub shelf). */
static nimb_bq        tilt_l[NIMB_CH][2][2], tilt_h[NIMB_CH][2], tilt_t[NIMB_CH][2];
static int16_t        loop_mem[NIMB_CH][2][NIMB_LOOP_SAMPLES];
static uint16_t       loop_w[NIMB_CH];        /* write index in the ring (realtime phase) */
static float          loop_delay[NIMB_CH];    /* read delay in strip samples (continuous) */
static float          frz_age[NIMB_CH];       /* FREEZE replay age, cycles over the delay span */
static uint8_t        frz_on[NIMB_CH];
static int16_t        next_l[NIMB_CH], next_r[NIMB_CH]; /* one synchronous tick */
static float          qerr_l[NIMB_CH], qerr_r[NIMB_CH];
static float          seed_lp[NIMB_CH][2];
static float          dc_x[NIMB_CH][2], dc_y[NIMB_CH][2];
static nimb_fx_state_t fx[2][NIMB_CH][NIMB_SLOTS];   /* per side: true-stereo inserts */

/* Per-channel loop regulation and the small-signal calibration trim. */
static float    loop_cal[NIMB_CH];
static float    loop_env[NIMB_CH];
static float    loop_gain[NIMB_CH];
static uint16_t loop_hold[NIMB_CH];
static float    growth_s[NIMB_CH];              /* estimated dB/s, for UI/renders */
static float    cal_eq[NIMB_CH], cal_fx[NIMB_CH]; /* calibration components */

/* The four strips are identical by design: every tolerance-style constant
 * below carries ONE value per strip position, repeated for all four
 * channels (the values are strip 1's original reference).  Given identical
 * settings and state, each strip therefore runs the same circuit, the same
 * calibration and the same noise-seed sequence as the others. */
static const float va_eq_trim[NIMB_CH][3] = {
    {  0.000f,  0.000f,  0.000f },
    {  0.000f,  0.000f,  0.000f },
    {  0.000f,  0.000f,  0.000f },
    {  0.000f,  0.000f,  0.000f }
};
static const float va_radius[NIMB_CH] = { 0.88f, 0.88f, 0.88f, 0.88f };
/* Fixed factory-reference desk gains used only to set the insert makeup.
 * Player EQ, pan and matrix changes are deliberately NOT divided out: on a
 * real desk those knobs change the feedback gain the player hears. */
static const float va_cal_eq_ref[NIMB_CH] = { 1.738f, 1.738f, 1.738f, 1.738f };
static const float va_cal_self_ref[NIMB_CH] = { 0.441f, 0.441f, 0.441f, 0.441f };
static const float va_cal_ref[NIMB_CH] = { 0.540f, 0.540f, 0.540f, 0.540f };
static const float va_ap_coef[NIMB_CH][2] = {
    { 0.25f, 0.22f }, { 0.25f, 0.22f },
    { 0.25f, 0.22f }, { 0.25f, 0.22f }
};
/* Fixed BBD clock-filter corner of the DM-2-style delay, same on all strips. */
static const float va_dly_lp[NIMB_CH] = { 3400.0f, 3400.0f, 3400.0f, 3400.0f };
static float va_ap_z[NIMB_CH][2];
/* Runtime-only phase, thermal and supply state.  It is never stored in NIM4:
 * it is the cable/transformer phase and the small, always-on instability of a
 * physical desk.  Each strip has its own stream, so silence on one channel
 * cannot stop another channel from evolving. */
static float tap_ap_z[NIMB_CH][2][2];
static float sag_g[NIMB_CH], sag_tgt[NIMB_CH];
static uint32_t sag_cnt[NIMB_CH];
/* Hysteretic self-duck state.  A real feedback desk can cross a gain
 * threshold, collapse, then recover; Nicolas Collins' feedback kit uses a
 * ducker for exactly this pulsed rhythmic limiting.  It is a gain change on
 * each strip's own loop, never a cross-strip route or a waveform shaper. */
static float duck_g[NIMB_CH], duck_tgt[NIMB_CH];
static uint32_t duck_cnt[NIMB_CH];
static uint8_t duck_state[NIMB_CH];
/* A duck event can also move the strip to a different bounded operating
 * regime.  No-input performers report EQ/gain changes causing register jumps
 * and 20-30 dB state changes; these are runtime circuit states, not controls. */
static float regime_gain[NIMB_CH], regime_gain_tgt[NIMB_CH];
static float regime_eq[NIMB_CH], regime_eq_tgt[NIMB_CH];
static uint32_t regime_cnt[NIMB_CH];
/* Rare contact defects.  No-input practice treats wiper crackle, casing taps
 * and momentary dropouts as playable events, not as a continuous hiss bed.
 * Each event is a short decaying impulse on one side of one strip's own input;
 * it is then coloured by that strip's EQ and inserts, and never enters another
 * strip.  A random side makes the otherwise near-mono output briefly asymmetric. */
static float contact_amp[NIMB_CH][2];
static uint16_t contact_cnt[NIMB_CH][2];
static uint16_t contact_dur[NIMB_CH][2];
static uint32_t contact_wait[NIMB_CH];   /* samples until the next rare contact event */
static float ev_gain[NIMB_CH], ev_gain_tgt[NIMB_CH];
static float ev_eq[NIMB_CH], ev_eq_tgt[NIMB_CH];
static float ev_frac[NIMB_CH], ev_frac_tgt[NIMB_CH];
static uint32_t ev_cnt[NIMB_CH];
static const float va_knee[NIMB_CH] = { 6500.0f, 6500.0f, 6500.0f, 6500.0f };
static const float va_bias[NIMB_CH] = { 0.8f, 0.8f, 0.8f, 0.8f };
static const float va_noise[NIMB_CH] = { 1.00f, 1.00f, 1.00f, 1.00f };
/* The desk's fixed transformer/extra-coupling network.  A moderate sub shelf
 * tames rumble below the body range without forbidding low modes outright: a
 * real desk is flat toward 20 Hz apart from its switchable low cut, so body
 * must come from loop teeth the player EQ can actually reach.  The low-mid
 * shelf holds the factory comb cluster, and only a slight 1-2 kHz tilt lets
 * saturated harmonics give the tone clarity without an output hiss bed.  The
 * last pair is the transformer bandwidth: it still lets the panel EQ reach
 * 16 kHz, and all high content is coloured by the inserts before it reaches
 * the monitor. */
static const float va_sub_f[NIMB_CH] = { 55.0f, 55.0f, 55.0f, 55.0f };
static const float va_sub_db[NIMB_CH] = { -16.0f, -16.0f, -16.0f, -16.0f };
static const float va_tilt_lo_f[NIMB_CH] = { 330.0f, 330.0f, 330.0f, 330.0f };
static const float va_tilt_lo_db[NIMB_CH] = { 8.0f, 8.0f, 8.0f, 8.0f };
static const float va_tilt_hi_f[NIMB_CH] = { 1600.0f, 1600.0f, 1600.0f, 1600.0f };
static const float va_tilt_hi_db[NIMB_CH] = { -2.0f, -2.0f, -2.0f, -2.0f };
static const float va_tilt_top_f[NIMB_CH] = { 5500.0f, 5500.0f, 5500.0f, 5500.0f };
static const float va_rate_mult[NIMB_CH]  = {  1.00f,  1.00f,    1.00f,   1.00f };
/* One common loop-clock factor for every strip (the stored panel value is
 * unchanged; the internal line runs at this fixed ratio on all four), so
 * equal loop times produce equal combs on every strip. */
static const float va_loop_factor[NIMB_CH] = { 0.76f, 0.76f, 0.76f, 0.76f };   /* panel samples are 44.1 k counts; apply() scales to NIMB_SRATE */
/* Monitor-send trim: unity on every send, so identical matrix data routes
 * identically from every strip.  It never enters a feedback input. */
static const float va_matrix_trim[NIMB_CH][NIMB_CH] = {
    { 1.00f, 1.00f, 1.00f, 1.00f },
    { 1.00f, 1.00f, 1.00f, 1.00f },
    { 1.00f, 1.00f, 1.00f, 1.00f },
    { 1.00f, 1.00f, 1.00f, 1.00f }
};
static const float va_lfo_phase[NIMB_CH][NIMB_SLOTS] = {
    { 0.00f, 0.37f, 0.71f, 0.19f },
    { 0.00f, 0.37f, 0.71f, 0.19f },
    { 0.00f, 0.37f, 0.71f, 0.19f },
    { 0.00f, 0.37f, 0.71f, 0.19f }
};
static const float va_lfo_phase2[NIMB_CH][NIMB_SLOTS] = {
    { 0.13f, 0.61f, 0.29f, 0.77f },
    { 0.13f, 0.61f, 0.29f, 0.77f },
    { 0.13f, 0.61f, 0.29f, 0.77f },
    { 0.13f, 0.61f, 0.29f, 0.77f }
};
static uint32_t chan_rng[NIMB_CH];
static float route_l[NIMB_CH], route_r[NIMB_CH]; /* post-loop monitor sends */
static float self_fb[NIMB_CH];                 /* each strip's private feedback */

/* Adjustable drift: a periodic mains-shaped walk or a slow bounded OU walk.
 * The EQ base values are kept so its centre can be detuned without losing
 * the player's knob positions. */
static int8_t   eq_base[NIMB_CH][3];
static float    drift_v[NIMB_CH];
static float    drift_phase;
static float    drift_ou[NIMB_CH];
static float    drift_a[NIMB_CH], drift_innov[NIMB_CH]; /* OU coefficients, cached at apply (constant between applies) */
static uint32_t drift_div;

/* Per-slot processing dispatch, computed at apply: the tick must not call
 * nimb_fx_is_drive()/mod_family() for every slot on every sample. */
enum { FXK_NONE = 0, FXK_DELAY, FXK_PHASE, FXK_DRIVE, FXK_MOD };
static uint8_t  fx_kind[NIMB_CH][NIMB_SLOTS];

/* The dirt models share a small set of circuit families; every channel and
 * slot keeps its own filter and rectifier state, so the same model can appear
 * four times per strip without sharing a state byte. */
typedef struct {
    float drive, level, bias, limit;
    float soft_bias;                /* softclip(bias*K) for this topology: a config-time constant, not a per-sample tanh */
    float slew;                     /* slew limit, Q15 units per oversampled substep */
    float hp_a, lp_a, tone_a;
    /* Model-specific networks that cannot share one generic tone knob. */
    float post_hp_a;                /* fixed post-clip HP: RAT / HM-style mid scoop */
    float oct_hp_a;                 /* octave rectifier DC / fundamental reject */
    float ap_a[2];                  /* fixed all-pass phase colour of the model */
    float mix;                      /* fuzz tilt, octave amount, clean blend, ... */
    float knee;                     /* hard-clipper knee fraction (measured per model) */
    float asym;                     /* negative-half knee asymmetry */
    /* The phase shifter has its own LFO inside the insert.  It is an effect
     * control source, not a second oscillator voice or a synth engine. */
    float ph_rate, ph_depth, ph_res, ph_lo, ph_span;
    uint8_t fx;                     /* catalogue id, for details a topology shares */
    uint8_t topo;
    uint8_t eq2_on;                 /* the second tone biquad is in circuit */
    uint8_t blend;                  /* 1: blend the LP and HP tone paths */
} nimb_dirt_cfg_t;

/* MXR Phase 90 has four shifting sections (two notch pairs), not six. */
#define NIMB_PHASE_STAGES 4u

typedef struct {
    float hp, lp, tone;             /* one-pole states */
    float tone_hp;                  /* complementary HP for DS-1-style tone */
    float env;                      /* Acapulco Gold compression envelope */
    float os_prev;                  /* oversampled clipper: previous input */
    float os_hist[16];              /* 4x clipper: decimation FIR history */
    float fb_z;                     /* feedback-diode output state (TOPO_SOFT) */
    float slew_z;                   /* slew-limiter output state */
    uint8_t os_init;
    float nz_pink, nz_brown;        /* this insert's own noise colour */
    float ph_ap[NIMB_PHASE_STAGES]; /* smoothed all-pass coefficients */
    float ph_z[NIMB_PHASE_STAGES];  /* all-pass states */
    float ph_phase;                 /* internal LFO phase, turns */
    uint8_t ph_ctrl;                /* coefficient-update divider */
    float ph_fb;                    /* phase insert's local resonance state */
    float oct_dc, oct_hp, oct_bp;   /* upper-octave rectifier tracking */
} nimb_dirt_state_t;

static nimb_dirt_cfg_t   dcfg[NIMB_CH][NIMB_SLOTS];
static nimb_dirt_state_t dst[2][NIMB_CH][NIMB_SLOTS];
static nimb_bq           dirt_eq[2][NIMB_CH][NIMB_SLOTS];
static nimb_bq           dirt_tone2[2][NIMB_CH][NIMB_SLOTS];
static nimb_bq           dirt_pre[2][NIMB_CH][NIMB_SLOTS];   /* fixed pre-clip networks (MT-2 gyrator) */
static nimb_bq           dirt_post[2][NIMB_CH][NIMB_SLOTS];  /* fixed post-clip networks (MT-2 scoop) */

/* Non-clipping inserts share one small control/state block per slot.  The
 * exact hardware mode is carried in `mode`; the parameters are the printed
 * panel controls only.  Effects that need memory borrow a shared 5,644-sample
 * Q15 line bank (176 ms at the strip rate) from the pool as the DM-2
 * delay.  Grown from 2,822 on Vibe: the old bank physically capped reverb
 * pre-delay at ~16 ms and the DD-5/RV-7 reverse windows at a few ms. */
#define NIMB_MOD_SAMPLES 8466u
#define NIMB_REV_SLICE    ((NIMB_SRATE * 16u) / 1000u)   /* 16 ms comb slice: 512@32k, 768@48k */
#define NIMB_MOD_BYTES   (NIMB_MOD_SAMPLES * 2u)

enum {
    MF_NONE = 0, MF_REVERB, MF_PHASER, MF_DELAY, MF_RING,
    MF_COMP, MF_GATE, MF_WAH, MF_OCT, MF_TREM, MF_FREQSH, MF_GLT,
    MF_SLICE, MF_SWELL, MF_WATER, MF_AUTOWAH, MF_REVDLY, MF_GRAN, MF_MODFLT
};

typedef struct {
    uint8_t  family;
    uint8_t  mode;                  /* exact hardware slot id */
    uint8_t  stages;                /* phaser sections / spring tank count */
    uint8_t  shape;                 /* LFO shape: 0 tri, 1 rise, 2 fall, 3 step */
    float    rate;                  /* Hz, internal to this insert */
    float    depth;                 /* 0..1 */
    float    mix;                   /* wet share, 0..1 */
    float    tone;                  /* 0..1, dark to bright */
    float    extra;                 /* second control / resonance / pre-delay */
    float    drive;                 /* pre-effect gain, not a clipper drive */
    float    a[4], b[4], c[4], d[4];/* mode coefficients and stored switches */
    uint16_t line[4];               /* reverb comb lengths, samples */
} nimb_mod_cfg_t;

typedef struct {
    float    phase, phase2;         /* internal LFO phases, turns */
    float    env, peak, gate;       /* compressor / gate / duck envelopes */
    float    lp, hp, dc, last, flip;
    float    ap[12], apz[12];       /* phaser sections */
    uint16_t w[4];                  /* reverb line write pointers */
    float    q[4];                  /* per-line noise-shaping error */
    float    gr_pos[4], gr_pitch[4]; /* granular voices x4: fractional reads + pitches */
    uint16_t gr_left[4];             /* samples left in each voice's grain */
    uint8_t  init;
} nimb_mod_state_t;

static nimb_mod_cfg_t   mcfg[NIMB_CH][NIMB_SLOTS];
static nimb_mod_state_t mst[2][NIMB_CH][NIMB_SLOTS];

static float          inj_env[NIMB_CH];
static volatile uint8_t inj_pending[NIMB_CH];
static float          ingain[NIMB_CH], outgain[NIMB_CH];
static float          spread_l[NIMB_CH], spread_r[NIMB_CH];
static float          mx[NIMB_CH][NIMB_CH];

static uint32_t  engine_seed = 0x4E494D31u;
static nimb_bq    out_lp[10];               /* anti-alias, rumble, presence and bandwidth per side */
static float     master_now;
/* Strip-rate (32 kHz) monitor samples awaiting interpolation to the 44.1 kHz
 * output: prev/cur pairs plus a fixed-point clock in 1/320-output-sample
 * units (one output sample = 320 units, one strip sample = 441 units). */
static float     rs_prev_l, rs_prev_r, rs_cur_l, rs_cur_r;
static uint32_t  rs_acc;       /* strip-tick phase accumulator (SRATE units per output sample) */
static uint32_t  g_out_rate = 44100u;   /* host output rate (set by the Vibe glue) */
/* External stereo input (host float -1..1, interleaved), consumed at the
 * strip rate.  Per channel: if its input source is present the strip
 * shapes the input (FX board); otherwise it feedbacks its own loop. */
static const float *ext_in;
static int       ext_frames;
static float     ext_pos, ext_carry;
static float     fx_level[NIMB_CH], fx_gain[NIMB_CH];
static float     src_z[NIMB_CH][2];   /* pickup source-model LP states */
static float     ge_wander;           /* slow common Ge bias wander (temperature), -1..1 */
static uint32_t  ge_div;
static uint32_t  fx_hang[NIMB_CH];
static float     bus_x1[2], bus_y1[2];    /* one-state bus memory, per side */
static uint32_t  watchdog_events;
static uint8_t   hist_ready;

static uint32_t chan_rnd(uint32_t c);          /* private dither stream per strip */
static int16_t q15_quant(float x, float *err, uint32_t c); /* used before definition */
static float op1_a(float fc);                  /* BBD clock filter uses it early */
static float softclip(float x);                /* delay regen saturation uses it early */

static uint32_t  taps[4];
static uint8_t   tap_n, tap_i;
static float     bpm_now = 120.0f;   /* tapped tempo in BPM (0.6..1200 = 0.01..20 Hz) */
/* Tempo storage: bpm is the integer part, rsv[0] the centi fraction
 * (0..99).  Legacy patches have rsv[0] = 0, so they read as exact
 * integer BPM with no migration. */
static uint32_t bpm_centi_of(const nimb_settings_t *s)
{
    return (uint32_t)s->bpm * 100u + (s->rsv[0] < 100u ? s->rsv[0] : 0u);
}

/* ------------------------------------------------------------------ pool --- */

/* Async bank-clear queue (see bank_clear_pump below): declared here so
 * nimb_pool_free can cancel pending clears for a freed bank -- a stale
 * entry would otherwise keep writing past a smaller realloc at the same
 * base (and past the pool end for top-of-pool banks). */
#define CLR_QN 40u
static struct { int16_t *base; int16_t *cur; uint32_t left; } clr_q[CLR_QN];
static uint32_t clr_head, clr_tail;

/* Block ids are 1-based: 0 is the "unallocated" sentinel in nimb_fx_state_t. */
static int nimb_pool_alloc(uint32_t bytes, uint16_t *out)
{
    uint32_t need = (bytes + 255u) / 256u, start, e, i;
    if (!need) need = 1u;
    for (start = 1u; start + need - 1u <= NIMB_POOL_BLKS; ) {
        if (nimb_pool_map[start]) { start++; continue; }
        e = start;
        while (e < start + need && !nimb_pool_map[e]) e++;
        if (e == start + need) {
            for (i = start; i < e; i++)
                nimb_pool_map[i] = (uint16_t)start;
            *out = (uint16_t)start;
            return 1;
        }
        start = e;
    }
    return 0;
}

static void nimb_pool_free(uint16_t block)
{
    uint32_t i;
    if (!block || block > NIMB_POOL_BLKS || nimb_pool_map[block] != block)
        return;
    {
        /* Cancel any pending async clear for this bank: the block may be
         * realloc'd smaller (or not at all) and a stale entry would write
         * past its new end. */
        int16_t *base = (int16_t *)(nimb_fx_pool + ((uint32_t)block - 1u) * 256u);
        uint32_t qi;
        for (qi = clr_head; qi < clr_tail; qi++)
            if (clr_q[qi & (CLR_QN - 1u)].base == base)
                clr_q[qi & (CLR_QN - 1u)].left = 0u;
    }
    for (i = block; i <= NIMB_POOL_BLKS && nimb_pool_map[i] == block; i++)
        nimb_pool_map[i] = 0u;
}

/* Bank clearing is spread over ticks instead of memset()ing whole banks
 * (up to 96 KB for the RV-7 bank) inside one audio block -- those spikes
 * overran host deadlines and crackled.  The audio flow owns the queue
 * (apply/reset only ever run there, plus pre-audio init).  A stale read
 * for the few ticks a clear lags is inaudible (the bank is being written
 * before it is meaningfully read). */
static void bank_clear_async(int16_t *ptr, uint32_t bytes)
{
    uint32_t i;
    if (bytes <= 32768u) { memset(ptr, 0, bytes); return; }   /* small banks: sync (no stale reads) */
    for (i = clr_head; i < clr_tail; i++)
        if (clr_q[i & (CLR_QN - 1u)].base == ptr) return;   /* already clearing */
    if (clr_tail - clr_head >= CLR_QN) { memset(ptr, 0, bytes); return; }
    clr_q[clr_tail & (CLR_QN - 1u)].base = ptr;
    clr_q[clr_tail & (CLR_QN - 1u)].cur = ptr;
    clr_q[clr_tail & (CLR_QN - 1u)].left = bytes / 2u;
    clr_tail++;
}
static void bank_clear_pump(void)
{
    uint32_t budget = 16384u;   /* samples per tick */
    while (budget && clr_head != clr_tail) {
        uint32_t idx = clr_head & (CLR_QN - 1u);
        uint32_t n = clr_q[idx].left < budget ? clr_q[idx].left : budget;
        {
            uint8_t *pool_end = nimb_fx_pool + NIMB_POOL_BYTES;
            if ((uint8_t *)clr_q[idx].cur < nimb_fx_pool ||
                (uint8_t *)(clr_q[idx].cur + n) > pool_end) {
                clr_q[idx].left = 0u;   /* stale/out-of-range entry: drop it */
                clr_head++;
                continue;
            }
        }
        memset(clr_q[idx].cur, 0, (size_t)n * sizeof(int16_t));
        clr_q[idx].cur += n;
        clr_q[idx].left -= n;
        budget -= n;
        if (!clr_q[idx].left) clr_head++;
    }
}

static int16_t *nimb_pool_ptr(uint16_t block)
{
    return (int16_t *)(block && block <= NIMB_POOL_BLKS ?
        nimb_fx_pool + ((uint32_t)block - 1u) * 256u : nimb_fx_pool);
}

uint32_t nimb_engine_mem_free(void)
{
    uint32_t i, n = 0u;
    for (i = 1u; i <= NIMB_POOL_BLKS; i++)
        if (!nimb_pool_map[i]) n++;
    return n;
}

/* ---------------------------------------------------------- 16-bit store --- */

static int16_t delay_read(const nimb_fx_state_t *d, uint16_t idx)
{
    if (!d->bank_ptr || idx >= d->len)
        return 0;
    return d->bank_ptr[idx];
}

static void delay_write(nimb_fx_state_t *d, uint16_t idx, int16_t s)
{
    if (!d->bank_ptr || idx >= d->len)
        return;
    d->bank_ptr[idx] = s;
}

/* Short feedback-path delay.  Plain signed 16-bit samples, one line per side.
 * The read position is the current write position, i.e. the oldest sample in
 * the ring, with a fractional-age interpolation for clock drift. */
/* Realtime ring read: the write head advances one sample per strip tick and
 * the reader follows at a continuous fractional delay behind it, like a tape
 * loop - there is no discrete loop length in the buffer architecture, so
 * delay changes glide instead of clearing or resizing anything.  Age 1 is
 * the newest stored sample (just behind the write head); interpolating
 * between adjacent ages gives a true fractional delay. */
static float loop_read_age(uint32_t c, uint32_t side, float age)
{
    const uint32_t R = NIMB_LOOP_SAMPLES;
    uint32_t a0, i0, i1, w;
    int32_t v;
    float f, s0, s1;
    if (age < 1.0f) age = 1.0f;
    else if (age > (float)R - 2.0f) age = (float)R - 2.0f;
    a0 = (uint32_t)age;
    f = age - (float)a0;
    w = loop_w[c];
    v = (int32_t)w - (int32_t)a0;
    if (v < 0) v += (int32_t)R;
    i0 = (uint32_t)v;
    i1 = i0 == 0u ? R - 1u : i0 - 1u;   /* one sample older than i0 */
    s0 = (float)loop_mem[c][side][i0];
    s1 = (float)loop_mem[c][side][i1];
    return s0 + f * (s1 - s0);
}

static void loop_write(uint32_t c, uint32_t side, int16_t s)
{
    loop_mem[c][side][loop_w[c]] = s;
}

static uint16_t delay_len(int8_t p)
{
    /* Boss DM-2 REPEAT RATE is the BBD clock: delay time is reciprocal in
     * the pot rotation.  Log law 20..300 ms (882..13230 samples at 44.1 kHz,
     * scaled to NIMB_SRATE).  The old linear law plus the 320/441 scale
     * double-counted, giving a heard 14.5..217 ms. */
    float u = (float)((int32_t)p + 127) / 254.0f;
    float v = 882.0f * fm_exp2f(u * 3.9069f) * ((float)NIMB_SRATE / 44100.0f);
    if (v > (float)NIMB_DLY_SAMPLES) v = (float)NIMB_DLY_SAMPLES;
    return (uint16_t)v;
}

static void delay_config(uint32_t c, nimb_fx_state_t *d, const int8_t p[4])
{
    uint16_t len = delay_len(p[0]);
    if (bpm_now >= 0.05f) {
        /* Tap tempo: the REPEAT RATE knob sets the time at 120 BPM;
         * tapping scales it (120/bpm), clamped to the BBD range. */
        uint32_t l2 = (uint32_t)((float)len * 120.0f / bpm_now);
        if (l2 < NIMB_SRATE / 50u) l2 = NIMB_SRATE / 50u;   /* 20 ms floor at NIMB_SRATE */
        else if (l2 > NIMB_DLY_SAMPLES) l2 = NIMB_DLY_SAMPLES;
        len = (uint16_t)l2;
    }
    /* INTENSITY is the DM-2's regeneration control, ECHO VOLUME its wet level.
     * The clock filters a BBD to a few kHz; that bandwidth is fixed by the
     * circuit and is not a fourth player control. */
    d->fb  = (float)((int32_t)p[1] + 127) / 254.0f * 0.85f;
    d->wet = (float)((int32_t)p[2] + 127) / 254.0f;
    d->dly_lp_a = op1_a(va_dly_lp[c]);
    if (d->block && d->block != 0xFFFFu && len != d->len) {
        d->len = len;
        d->w = 0;
        d->dly_z = 0.0f;
        bank_clear_async(nimb_pool_ptr(d->block), NIMB_DLY_BYTES);
    } else {
        d->len = len;
    }
}

static float delay_process(uint32_t c, nimb_fx_state_t *d, float x)
{
    float y;
    if (!d->block || d->block == 0xFFFFu || !d->len)
        return x;                            /* allocation failed: straight wire */
    y = (float)delay_read(d, d->w);
    d->dly_z += d->dly_lp_a * (y - d->dly_z);
    y = d->dly_z;                             /* BBD clock bandwidth */
    {
        /* Record-stage saturation in the regeneration path: repeats get
         * progressively compressed/darker as INTENSITY climbs, as on the
         * real BBD drive.  Subtle at musical levels. */
        float put = x + d->fb * y;
        float sat = 0.05f + 0.20f * d->fb;
        put = put * (1.0f - sat) + sat * softclip(put * 1.35f);
        delay_write(d, d->w, q15_quant(put, &d->qerr, c));
    }
    if (++d->w >= d->len) d->w = 0;
    return x + d->wet * y;                    /* ECHO VOLUME is additive over unity dry */
}

/* ----------------------------------------------------------------- maths --- */

static int bad_float(float x)
{
    fm_bits_t b;
    b.f = x;
    return (b.u & 0x7F800000u) == 0x7F800000u;
}

/* Q15 dither uses the strip's own stream.  One serial LCG shared by all four
 * strips made their quantisation noise shifted copies of the same sequence. */
static int16_t q15_quant(float x, float *err, uint32_t c)
{
    int32_t v;
    float shaped, d;
    uint32_t a;
    if (bad_float(x)) { watchdog_events++; return 0; }
    a = chan_rnd(c);
    /* TPDF from the top two bits of one draw: -0.5/0/+0.5 at 1/4, 1/2, 1/4,
     * the same distribution as two draws, at half the RNG cost. */
    d = 0.5f * (float)((int32_t)(a >> 31) - (int32_t)((a >> 30) & 1u));
    shaped = x + 0.15f * *err + d;                 /* mild shaping; 0.5 pushed a hiss shelf */
    v = (int32_t)(shaped + (shaped >= 0.0f ? 0.5f : -0.5f));
    if (v > NIMB_Q15_MAX) v = NIMB_Q15_MAX;
    else if (v < NIMB_Q15_MIN) v = NIMB_Q15_MIN;
    *err = x - (float)v;                           /* private error feedback */
    if (*err > 1.0f) *err = 1.0f;
    else if (*err < -1.0f) *err = -1.0f;
    return (int16_t)v;
}

static float softclip(float x)
{
    return (float)NIMB_Q15_MAX * fm_tanhf(x / (float)NIMB_Q15_MAX);
}

/* Diode-to-ground curve (Shockley-flavoured exponential with unity small-
 * signal slope): rounder knee and earlier compression than tanh, the
 * shape of anti-parallel diode pairs with series resistance. */
static float diode_clip(float x)
{
    float a = fm_fabsf(x);
    float y = 20000.0f * (1.0f - fm_expf(-a * (1.0f / 20000.0f)));
    return x < 0.0f ? -y : y;
}

/* Post-loop console transformer.  The antiderivative form of x/sqrt(1+x^2)
 * averages two adjacent samples instead of applying a static map, which keeps
 * the harmonic crust from folding into the band.  A tiny fixed bias makes the
 * transfer asymmetric, and the one-state approach/recede rule gives it magnetic
 * memory: the result depends on the recent direction of the signal, not only on
 * the current sample.  Bus processing stays strictly post-loop. */
static float bus_transform(float x, uint32_t side)
{
    float prev = bus_x1[side];
    float scale = (float)NIMB_Q15_MAX * NIMB_BUS_HEAD / NIMB_BUS_DRIVE;
    float xn = x / scale, xp = prev / scale;
    float sn = fm_sqrtf(1.0f + xn * xn);
    float sp = fm_sqrtf(1.0f + xp * xp);
    float target = scale * (xn + xp) / (sn + sp);
    float bias = (side == 0u ? 0.018f : -0.018f) * scale;
    float d = target + bias - bus_y1[side];
    int8_t dir = (x > prev) ? 1 : ((x < prev) ? -1 : 0);
    if ((d > 0.0f && dir > 0) || (d < 0.0f && dir < 0))
        bus_y1[side] += 0.25f * d;
    else
        bus_y1[side] += 0.0625f * d;
    bus_x1[side] = x;
    return bus_y1[side];
}

/* One noise stream per physical strip (its own state word).  Preamp hiss,
 * unit hiss, injection, thermal drift and Q15 dither all draw from it; the
 * identical-strip seeding (reset/set_seed) starts every stream from the
 * same seed, so identical strips draw identical sequences. */
static uint32_t chan_rnd(uint32_t c)
{
    uint32_t x = chan_rng[c];
    if (!x) x = 0x9E3779B9u ^ 0x85EBCA6Bu;   /* same fallback on every strip: identical strips, identical streams */
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    chan_rng[c] = x ? x : 0x9E3779B9u;
    return chan_rng[c];
}

/* One sample of a strip's private contact defect.  `r` is the low word of the
 * strip's existing input-noise draw, so the ordinary case adds one comparison
 * and no new random stream.  Only a rare draw spends another chan_rnd(). */
static float contact_tick(uint32_t c, uint32_t side, uint32_t r)
{
    (void)r;
    /* Rare scheduled events (one per strip every ~15-45 s), like a dirty
     * pot being touched now and then — not a continuous crackle bed. */
    if (side == 0u && contact_wait[c] > 0u && --contact_wait[c] == 0u) {
        uint32_t q = chan_rnd(c);
        uint32_t s = q & 1u;
        contact_amp[c][s] = ((q & 1u) ? -1.0f : 1.0f) *
                            (800.0f + (float)((q >> 8) & 0x7FFu));
        contact_cnt[c][s] = (uint16_t)(160u + ((q >> 20) & 0x1FFu));
        contact_dur[c][s] = contact_cnt[c][s];
        contact_wait[c] = NIMB_SRATE * (15u + ((q >> 16) % 31u));
    }
    if (!contact_cnt[c][side]) return 0.0f;
    {
        float v = contact_amp[c][side];
        uint16_t left = contact_cnt[c][side];
        uint16_t dur = contact_dur[c][side] ? contact_dur[c][side] : left;
        uint16_t age = dur - left;
        float env = 1.0f;
        if (age < 4u) env = (float)(age + 1u) * 0.25f;
        if (left < 16u) env *= (float)left / 16.0f;
        contact_amp[c][side] *= 0.9960f;
        if (--contact_cnt[c][side] == 0u) contact_amp[c][side] = 0.0f;
        return v * env;
    }
}

/* Gentle, asymmetric preamp transfer.  It is deliberately gentle: the board
 * must remain a feedback resonator, not a distortion box, but a real desk at
 * the singing threshold runs well into saturation, and that saturation is
 * what fills a mode with harmonics instead of leaving a thin sine.  The
 * small even term is the single-supply bias of a real op-amp stage; the
 * following DC blocker removes its offset before the loop stores it. */
static float va_preamp(float x, uint32_t c)
{
    float k = va_knee[c];
    float y = k * fm_tanhf(x / k);
    y += va_bias[c] * 0.004f * y * y / k;
    return y;
}

/* Transformer/line-input phase colour: a unity-gain first-order all-pass with
 * a fixed per-channel coefficient.  It shifts each strip's comb teeth without
 * changing any player-facing knob. */
static float va_transformer(uint32_t c, uint32_t side, float x)
{
    float a = va_ap_coef[c][side];
    float y = a * x + va_ap_z[c][side];
    va_ap_z[c][side] = x - a * y;
    return y;
}

/* Read each strip's own loop at a fractional age just inside the oldest
 * stored sample, then diffuse the tap through two unity-gain allpasses.
 * Magnitude is unchanged; only group delay differs.  Drift and the subtle
 * always-on thermal term move the read age by well under one sample around
 * loop_len-0.5, so the stored length still means the heard comb spacing. */
static float loop_tap(uint32_t c, uint32_t side, float depth)
{
    float wow = drift_v[c] * depth * 0.25f + ev_frac[c] * 0.05f;
    float age, x, a, y;
    if (wow > 0.45f) wow = 0.45f;
    else if (wow < -0.45f) wow = -0.45f;
    age = cfg.loop[c] >= NIMB_LOOP_LIMIT ? frz_age[c] + wow : loop_delay[c] - 0.5f + wow;
    x = loop_read_age(c, side, age);
    a = va_ap_coef[c][side];
    y = a * x + tap_ap_z[c][side][0];
    tap_ap_z[c][side][0] = x - a * y;
    x = y;
    a = va_ap_coef[c][side ^ 1u];
    y = a * x + tap_ap_z[c][side][1];
    tap_ap_z[c][side][1] = x - a * y;
    return y;
}

static float dc_block(uint32_t ch, uint32_t side, float x)
{
    float y = x - dc_x[ch][side] + 0.9975f * dc_y[ch][side];
    dc_x[ch][side] = x;
    dc_y[ch][side] = y;
    return y;
}

static float bq_run(nimb_bq *b, float x)
{
    float y = b->b0 * x + b->z1;
    b->z1 = b->b1 * x - b->a1 * y + b->z2;
    b->z2 = b->b2 * x - b->a2 * y;
    if (y < 1e-15f && y > -1e-15f) {   /* flush denormals: long tails otherwise stall some hosts */
        y = 0.0f;
        if (b->z1 < 1e-15f && b->z1 > -1e-15f) b->z1 = 0.0f;
        if (b->z2 < 1e-15f && b->z2 > -1e-15f) b->z2 = 0.0f;
    }
    return y;
}

static void bq_lowshelf_calc(nimb_bq *b, float fc, float db)
{
    float A = fm_db2lin(db * 0.5f), w = FM_TWO_PI * fc / (float)NIMB_SRATE;
    float cw = fm_cosf(w), sw = fm_sinf(w);
    float al = sw * 0.5f * fm_sqrtf((A + 1.0f / A) * (1.0f / 0.9f - 1.0f) + 2.0f);
    float t = 2.0f * fm_sqrtf(A) * al;
    float b0 = A * ((A + 1.0f) - (A - 1.0f) * cw + t);
    float b1 = 2.0f * A * ((A - 1.0f) - (A + 1.0f) * cw);
    float b2 = A * ((A + 1.0f) - (A - 1.0f) * cw - t);
    float a0 = (A + 1.0f) + (A - 1.0f) * cw + t;
    float a1 = -2.0f * ((A - 1.0f) + (A + 1.0f) * cw);
    float a2 = (A + 1.0f) + (A - 1.0f) * cw - t;
    b->b0 = b0 / a0; b->b1 = b1 / a0; b->b2 = b2 / a0;
    b->a1 = a1 / a0; b->a2 = a2 / a0;
}

static void bq_lowshelf(nimb_bq *b, float fc, float db)
{
    bq_lowshelf_calc(b, fc, db);    /* preserve state: coefficient tweaks must not click */
}

static void bq_peak_calc_r(nimb_bq *b, float fc, float db, float rate)
{
    float A = fm_db2lin(db * 0.5f), w = FM_TWO_PI * fc / rate;
    float al = fm_sinf(w) / (2.0f * 0.8f), cw = fm_cosf(w);
    float b0 = 1.0f + al * A, b1 = -2.0f * cw, b2 = 1.0f - al * A;
    float a0 = 1.0f + al / A, a1 = -2.0f * cw, a2 = 1.0f - al / A;
    b->b0 = b0 / a0; b->b1 = b1 / a0; b->b2 = b2 / a0;
    b->a1 = a1 / a0; b->a2 = a2 / a0;
}

static void bq_peak_calc(nimb_bq *b, float fc, float db)
{
    bq_peak_calc_r(b, fc, db, (float)NIMB_SRATE);   /* strips run at NIMB_SRATE */
}

static void bq_peak(nimb_bq *b, float fc, float db)
{
    bq_peak_calc(b, fc, db);        /* preserve state across live tweaks */
}

/* Hardware-style fixed channel EQ: the small-desk shelf/peak/shelf layout
 * with gain-only knobs (Mackie VLZ / Yamaha MG pattern), but centred where
 * this loop's energy actually lives.  The textbook 80 Hz / 2.5 kHz /
 * 12 kHz points measured near-inaudible here at full knob swing (LOW moved
 * the 60-250 Hz band by 0.4 dB, HIGH by 0.3 dB at 8-16 kHz, because the
 * fundamentals sit at 112-147 Hz and the tilt/insert filters eat the top),
 * so the centres are a 200 Hz low shelf, an 800 Hz peaking band (Q 0.9)
 * over the core harmonics, and a 6.5 kHz high shelf.  F and Q never move
 * with the knob.  The same bands run twice at half throw after the inserts
 * (postbq, +-7 dB) so the mixer EQ audibly shapes the final spectrum even
 * when a saturating/filtering insert would otherwise bury the pre-EQ.
 * The invisible per-strip capacitor trim and slow drift detune in
 * eq_detune() still offset the centres by a few cents. */
#define NIMB_EQ_LOW_F   200.0f
#define NIMB_EQ_MID_F   800.0f
#define NIMB_EQ_MID_Q   0.9f
#define NIMB_EQ_HIGH_F  6500.0f
static void bq_highshelf_calc(nimb_bq *b, float fc, float db);  /* defined below */
static void bq_peak_q_calc(nimb_bq *b, float fc, float db, float q)
{
    float A = fm_db2lin(db * 0.5f), w = FM_TWO_PI * fc / (float)NIMB_SRATE;
    float alpha = fm_sinf(w) / (2.0f * q), cw = fm_cosf(w);
    float b0 = 1.0f + alpha * A, b1 = -2.0f * cw, b2 = 1.0f - alpha * A;
    float a0 = 1.0f + alpha / A, a1 = -2.0f * cw, a2 = 1.0f - alpha / A;
    b->b0 = b0 / a0; b->b1 = b1 / a0; b->b2 = b2 / a0;
    b->a1 = a1 / a0; b->a2 = a2 / a0;
}

static void bq_eq_band_db_calc(nimb_bq *b, float db, uint32_t band, float detune)
{
    float mult = fm_exp2f(detune);
    if (band == 0u) bq_lowshelf_calc(b, NIMB_EQ_LOW_F * mult, db);
    else if (band == 1u) bq_peak_q_calc(b, NIMB_EQ_MID_F * mult, db, NIMB_EQ_MID_Q);
    else bq_highshelf_calc(b, NIMB_EQ_HIGH_F * mult, db);
}

static void bq_eq_band_calc(nimb_bq *b, int8_t knob, uint32_t band, float detune)
{
    bq_eq_band_db_calc(b, (float)knob * 0.12f, band, detune);  /* -15.2 .. +15.2 dB */
}

static void bq_eq_band(nimb_bq *b, int8_t knob, uint32_t band)
{
    bq_eq_band_calc(b, knob, band, 0.0f);  /* preserve state across tweaks */
}

/* Butterworth 2-pole lowpass.  The caller supplies the rate so the loop and
 * output stages can use different corners at the same 44.1 kHz tick. */
static void bq_lowpass_at(nimb_bq *b, float fc, float q, float rate)
{
    float w = FM_TWO_PI * fc / rate;
    float cw = fm_cosf(w), alpha = fm_sinf(w) / (2.0f * q);
    float b0 = (1.0f - cw) * 0.5f, b1 = 1.0f - cw, b2 = b0;
    float a0 = 1.0f + alpha, a1 = -2.0f * cw, a2 = 1.0f - alpha;
    b->b0 = b0 / a0; b->b1 = b1 / a0; b->b2 = b2 / a0;
    b->a1 = a1 / a0; b->a2 = a2 / a0;
}

static void bq_lowpass(nimb_bq *b, float fc, float q)
{
    bq_lowpass_at(b, fc, q, (float)NIMB_RATE);
}

/* Butterworth 2-pole highpass, used only on the finished monitor bus.  It
 * removes the desk's rumble without deciding which loop tooth may grow. */
static void bq_highpass_at(nimb_bq *b, float fc, float q, float rate)
{
    float w = FM_TWO_PI * fc / rate;
    float cw = fm_cosf(w), alpha = fm_sinf(w) / (2.0f * q);
    float b0 = (1.0f + cw) * 0.5f, b1 = -(1.0f + cw), b2 = b0;
    float a0 = 1.0f + alpha, a1 = -2.0f * cw, a2 = 1.0f - alpha;
    b->b0 = b0 / a0; b->b1 = b1 / a0; b->b2 = b2 / a0;
    b->a1 = a1 / a0; b->a2 = a2 / a0;
}

static void bq_highpass(nimb_bq *b, float fc, float q)
{
    bq_highpass_at(b, fc, q, (float)NIMB_RATE);
}

static void bq_flat(nimb_bq *b)
{
    b->b0 = 1.0f;
    b->b1 = b->b2 = b->a1 = b->a2 = 0.0f;
    b->z1 = b->z2 = 0.0f;
}

static void bq_highshelf_calc(nimb_bq *b, float fc, float db)
{
    float A = fm_db2lin(db * 0.5f), w = FM_TWO_PI * fc / (float)NIMB_SRATE;
    float cw = fm_cosf(w), sw = fm_sinf(w);
    float al = sw * 0.5f * fm_sqrtf((A + 1.0f / A) * (1.0f / 0.9f - 1.0f) + 2.0f);
    float t = 2.0f * fm_sqrtf(A) * al;
    float b0 = A * ((A + 1.0f) + (A - 1.0f) * cw + t);
    float b1 = -2.0f * A * ((A - 1.0f) + (A + 1.0f) * cw);
    float b2 = A * ((A + 1.0f) + (A - 1.0f) * cw - t);
    float a0 = (A + 1.0f) - (A - 1.0f) * cw + t;
    float a1 = 2.0f * ((A - 1.0f) - (A + 1.0f) * cw);
    float a2 = (A + 1.0f) - (A - 1.0f) * cw - t;
    b->b0 = b0 / a0; b->b1 = b1 / a0; b->b2 = b2 / a0;
    b->a1 = a1 / a0; b->a2 = a2 / a0;
}

static void bq_highshelf(nimb_bq *b, float fc, float db)
{
    bq_highshelf_calc(b, fc, db);   /* preserve state across tweaks */
}

/* -------------------------------------------------------------- catalogue --- */

enum { TOPO_NONE, TOPO_CLEAN, TOPO_TREBLE, TOPO_SOFT, TOPO_HARD, TOPO_FUZZ,
       TOPO_DLY, TOPO_PHASE, TOPO_PERC, TOPO_FUZZOP, TOPO_OCTFUZZ, TOPO_GOLD,
       TOPO_REVERB, TOPO_PHASER2, TOPO_MODDELAY, TOPO_RING, TOPO_COMP,
       TOPO_GATE, TOPO_WAH, TOPO_OCTDOWN, TOPO_TREM, TOPO_FREQSH,
       TOPO_BLUEBOX };

typedef struct {
    const char *name;
    const char *pn[NIMB_FX_PARAMS]; /* exact real-panel names; NO-OP when absent */
    int8_t      pd[NIMB_FX_PARAMS]; /* defaults, -127..127 */
    uint8_t     topo;
    uint8_t     tap;                /* 1: this effect can use the tapped tempo */
    float       gain;               /* drive at the middle of the first knob */
    float       hp;                 /* pre-clip high-pass, Hz (0: none) */
    float       lp;                 /* clipping-stage low-pass, Hz */
    float       limit;              /* hard-clip level, 0..1 */
    float       mid;                /* fixed mid lift/scoop, dB */
    float       bias;               /* fixed asymmetry, 0..1 */
} nimb_fx_info_t;

/* Names and control order follow the specific hardware in EFFECT_REFERENCES.md.
 * A retired ID has no reachable panel and remains a silent wire. */
/* Panel names are exact; a function switch is stored like a real switch, but
 * hardware mode selectors are split into their own append-only slots above. */
#define FXPN0 { "NO-OP", "NO-OP", "NO-OP", "NO-OP", "NO-OP", "NO-OP", "NO-OP", "NO-OP" }
#define FXPN1(a) { (a), "NO-OP", "NO-OP", "NO-OP", "NO-OP", "NO-OP", "NO-OP", "NO-OP" }
#define FXPN2(a,b) { (a), (b), "NO-OP", "NO-OP", "NO-OP", "NO-OP", "NO-OP", "NO-OP" }
#define FXPN3(a,b,c) { (a), (b), (c), "NO-OP", "NO-OP", "NO-OP", "NO-OP", "NO-OP" }
#define FXPN4(a,b,c,d) { (a), (b), (c), (d), "NO-OP", "NO-OP", "NO-OP", "NO-OP" }
#define FXPN5(a,b,c,d,e) { (a), (b), (c), (d), (e), "NO-OP", "NO-OP", "NO-OP" }
#define FXPN6(a,b,c,d,e,f) { (a), (b), (c), (d), (e), (f), "NO-OP", "NO-OP" }
#define FXPN7(a,b,c,d,e,f,g) { (a), (b), (c), (d), (e), (f), (g), "NO-OP" }
#define FXPD0 { 0, 0, 0, 0, 0, 0, 0, 0 }
#define FXPD1(a) { (a), 0, 0, 0, 0, 0, 0, 0 }
#define FXPD2(a,b) { (a), (b), 0, 0, 0, 0, 0, 0 }
#define FXPD3(a,b,c) { (a), (b), (c), 0, 0, 0, 0, 0 }
#define FXPD4(a,b,c,d) { (a), (b), (c), (d), 0, 0, 0, 0 }
#define FXPD5(a,b,c,d,e) { (a), (b), (c), (d), (e), 0, 0, 0 }
#define FXPD6(a,b,c,d,e,f) { (a), (b), (c), (d), (e), (f), 0, 0 }
#define FXPD7(a,b,c,d,e,f,g) { (a), (b), (c), (d), (e), (f), (g), 0 }

static const nimb_fx_info_t FX_INFO[NIMB_FX_N] = {
    [NIMB_FX_NONE] = { .name = "NONE", .pn = FXPN0, .pd = FXPD0, .topo = TOPO_NONE },

    [NIMB_FX_CLEAN] = { .name = "CLEAN", .pn = FXPN1("GAIN"),
        .pd = FXPD1(48), .topo = TOPO_CLEAN, .gain = 1.2f, .lp = 9000.0f, .limit = 1.0f },
    [NIMB_FX_TREBLE] = { .name = "TREBLE", .pn = FXPN1("BOOST SET"),
        .pd = FXPD1(40), .topo = TOPO_TREBLE, .gain = 1.5f, .hp = 1500.0f,
        .lp = 9000.0f, .limit = 1.0f },

    [NIMB_FX_SCREAM] = { .name = "SCREAM", .pn = FXPN3("OVERDRIVE", "TONE", "LEVEL"),
        .pd = FXPD3(72, 0, 40), .topo = TOPO_SOFT, .gain = 2.2f, .hp = 350.0f,
        .lp = 4500.0f, .limit = 1.0f, .bias = 0.10f },
    [NIMB_FX_PONY] = { .name = "PONY", .pn = FXPN3("GAIN", "TREBLE", "OUTPUT"),
        .pd = FXPD3(60, 0, 0), .topo = TOPO_SOFT, .gain = 1.8f, .hp = 400.0f,
        .lp = 7000.0f, .limit = 1.0f, .mid = 3.0f, .bias = 0.05f },
    [NIMB_FX_OCD] = { .name = "OCD", .pn = FXPN4("DRIVE", "TONE", "VOLUME", "HP/LP"),
        .pd = FXPD4(70, 6, -6, 0), .topo = TOPO_HARD, .gain = 2.6f, .hp = 250.0f,
        .lp = 6000.0f, .limit = 1.0f, .mid = 2.0f, .bias = 0.05f },
    [NIMB_FX_OD250] = { .name = "OD250", .pn = FXPN2("GAIN", "LEVEL"),
        .pd = FXPD2(68, -6), .topo = TOPO_SOFT, .gain = 2.8f, .hp = 720.0f,
        .lp = 8200.0f, .limit = 1.0f, .bias = 0.04f },
    [NIMB_FX_DISTP] = { .name = "DIST+", .pn = FXPN2("OUTPUT", "DISTORTION"),
        .pd = FXPD2(-10, 76), .topo = TOPO_SOFT, .gain = 3.2f, .hp = 720.0f,
        .lp = 15900.0f, .limit = 1.0f, .bias = 0.08f },

    [NIMB_FX_RODENT] = { .name = "RODENT", .pn = FXPN3("DISTORTION", "FILTER", "VOLUME"),
        .pd = FXPD3(80, 10, 40), .topo = TOPO_HARD, .gain = 3.6f, .hp = 60.0f,
        .lp = 7200.0f, .limit = 0.90f, .mid = 4.0f, .bias = 0.06f },
    [NIMB_FX_DS1] = { .name = "DS1", .pn = FXPN3("DIST", "TONE", "LEVEL"),
        .pd = FXPD3(70, 0, 80), .topo = TOPO_HARD, .gain = 3.2f, .hp = 72.0f,
        .lp = 7200.0f, .limit = 0.95f, .bias = 0.05f },
    [NIMB_FX_HM1] = { .name = "HM1", .pn = FXPN5("DIST", "COLOR MIX H", "LEVEL", "COLOR MIX L", "C MODE"),
        .pd = FXPD5(80, 10, 40, 30, 0), .topo = TOPO_HARD, .gain = 4.2f, .hp = 200.0f,
        .lp = 3800.0f, .limit = 0.85f, .mid = 8.0f, .bias = 0.05f },
    /* ID 11 gap (deleted SWEDE). */
    [NIMB_FX_METAL] = { .name = "METAL", .pn = FXPN6("DIST", "LEVEL", "HIGH", "MIDDLE", "BASS", "MID FREQ"),
        .pd = FXPD6(82, 40, 0, 0, 0, 20), .topo = TOPO_HARD, .gain = 4.6f, .hp = 300.0f,
        .lp = 5000.0f, .limit = 0.85f, .mid = -10.0f, .bias = 0.05f },
    /* IDs 13-14 gaps (deleted BROWN/VH4). */
    [NIMB_FX_GOLD] = { .name = "GOLD", .pn = FXPN1("VOLUME"),
        .pd = FXPD1(-8), .topo = TOPO_GOLD, .gain = 5.5f, .hp = 90.0f,
        .lp = 500.0f, .limit = 0.70f },

    [NIMB_FX_PUFF] = { .name = "PUFF", .pn = FXPN3("SUSTAIN", "TONE", "VOLUME"),
        .pd = FXPD3(76, 0, -8), .topo = TOPO_FUZZ, .gain = 3.0f, .hp = 60.0f,
        .lp = 3000.0f, .limit = 1.0f, .bias = 0.05f },
    [NIMB_FX_OPUFF] = { .name = "OPUFF", .pn = FXPN4("SUSTAIN", "TONE", "VOLUME", "TONE SW"),
        .pd = FXPD4(74, 0, -8, 1), .topo = TOPO_FUZZOP, .gain = 2.8f, .hp = 55.0f,
        .lp = 1200.0f, .limit = 1.0f, .bias = 0.05f, .mid = -2.0f },
    [NIMB_FX_FF] = { .name = "FF", .pn = FXPN2("FUZZ", "VOLUME"),
        .pd = FXPD2(70, -10), .topo = TOPO_FUZZ, .gain = 3.6f, .hp = 14.0f,
        .lp = 9000.0f, .limit = 1.0f, .bias = 0.15f },
    /* ID 17 gap (deleted BENDER). */
    [NIMB_FX_PERC] = { .name = "PERC", .pn = FXPN2("HARMONICS", "BALANCE"),
        .pd = FXPD2(74, -8), .topo = TOPO_PERC, .gain = 3.4f, .hp = 60.0f,
        .lp = 9000.0f, .limit = 1.0f, .bias = 0.18f },
    [NIMB_FX_OCTFUZZ] = { .name = "OCTFUZZ", .pn = FXPN4("VOLUME", "SUSTAIN", "MELLOW-BRITE", "OCTIVE"),
        .pd = FXPD4(-8, 72, 0, 1), .topo = TOPO_OCTFUZZ, .gain = 3.4f, .hp = 50.0f,
        .lp = 4800.0f, .limit = 1.0f, .mid = 2.0f, .bias = 0.15f },   /* was 2600 Hz: Tone Machine is bright/splatty — reference octave-fuzz clips run far more 2–6 kHz energy */
    /* ID 18 gap (deleted SUBFUZZ; BLUEBOX at 109 is the octave-down fuzz). ID 20 gap (deleted LP1). */
    [NIMB_FX_DLY] = { .tap = 1u, .name = "DLY1", .pn = FXPN3("REPEAT RATE", "INTENSITY", "ECHO VOLUME"),
        .pd = FXPD3(40, 90, 96), .topo = TOPO_DLY },
    [NIMB_FX_PHASE] = { .tap = 1u, .name = "PHASE", .pn = FXPN1("SPEED"),
        .pd = FXPD1(20), .topo = TOPO_PHASE },

    [NIMB_FX_RV6HALL]    = { .name = "RV6HALL",    .pn = FXPN3("TIME", "TONE", "E.LEVEL"), .pd = FXPD3(0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_RV6PLATE]   = { .name = "RV6PLATE",   .pn = FXPN3("TIME", "TONE", "E.LEVEL"), .pd = FXPD3(0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_RV6ROOM]    = { .name = "RV6ROOM",    .pn = FXPN3("TIME", "TONE", "E.LEVEL"), .pd = FXPD3(0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_RV6SPRING]  = { .name = "RV6SPRING",  .pn = FXPN3("TIME", "TONE", "E.LEVEL"), .pd = FXPD3(0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_RV6MOD]     = { .name = "RV6MOD",     .pn = FXPN3("TIME", "TONE", "E.LEVEL"), .pd = FXPD3(0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_RV6DELAY]   = { .name = "RV6DELAY",   .pn = FXPN3("TIME", "TONE", "E.LEVEL"), .pd = FXPD3(0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_RV6SHIMMER] = { .name = "RV6SHIMMER", .pn = FXPN3("TIME", "TONE", "E.LEVEL"), .pd = FXPD3(0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_RV6DYN]     = { .name = "RV6DYN",     .pn = FXPN3("TIME", "TONE", "E.LEVEL"), .pd = FXPD3(0,0,0), .topo = TOPO_REVERB },

    [NIMB_FX_HOF2ROOM]   = { .tap = 1u, .name = "HOF2ROOM",   .pn = FXPN4("DECAY", "TONE", "LEVEL", "PRE-DELAY"), .pd = FXPD4(0,0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_HOF2HALL]   = { .tap = 1u, .name = "HOF2HALL",   .pn = FXPN4("DECAY", "TONE", "LEVEL", "PRE-DELAY"), .pd = FXPD4(0,0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_HOF2SPRING] = { .tap = 1u, .name = "HOF2SPRING", .pn = FXPN4("DECAY", "TONE", "LEVEL", "PRE-DELAY"), .pd = FXPD4(0,0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_HOF2PLATE]  = { .tap = 1u, .name = "HOF2PLATE",  .pn = FXPN4("DECAY", "TONE", "LEVEL", "PRE-DELAY"), .pd = FXPD4(0,0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_HOF2CHURCH] = { .tap = 1u, .name = "HOF2CHURCH", .pn = FXPN4("DECAY", "TONE", "LEVEL", "PRE-DELAY"), .pd = FXPD4(0,0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_HOF2MOD]    = { .tap = 1u, .name = "HOF2MOD",    .pn = FXPN4("DECAY", "TONE", "LEVEL", "PRE-DELAY"), .pd = FXPD4(0,0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_HOF2LOFI]   = { .tap = 1u, .name = "HOF2LOFI",   .pn = FXPN4("DECAY", "TONE", "LEVEL", "PRE-DELAY"), .pd = FXPD4(0,0,0,0), .topo = TOPO_REVERB },

    /* Context V1: the panel controls are BLEND, DELAY, DECAY and DAMPING.
     * V2's PRE/MOD/HI/LO controls are deliberately not mixed into this pin. */
    [NIMB_FX_CTXROOM]  = { .tap = 1u, .name = "CTXROOM",  .pn = FXPN4("BLEND", "DELAY", "DECAY", "DAMPING"), .pd = FXPD4(0,-64,64,0), .topo = TOPO_REVERB },
    [NIMB_FX_CTXHALL]  = { .tap = 1u, .name = "CTXHALL",  .pn = FXPN4("BLEND", "DELAY", "DECAY", "DAMPING"), .pd = FXPD4(0,-64,64,0), .topo = TOPO_REVERB },
    [NIMB_FX_CTXCATH]  = { .tap = 1u, .name = "CTXCATH",  .pn = FXPN4("BLEND", "DELAY", "DECAY", "DAMPING"), .pd = FXPD4(0,-64,64,0), .topo = TOPO_REVERB },
    [NIMB_FX_CTXGATED] = { .tap = 1u, .name = "CTXGATED", .pn = FXPN4("BLEND", "DELAY", "DECAY", "DAMPING"), .pd = FXPD4(0,-64,64,0), .topo = TOPO_REVERB },
    [NIMB_FX_CTXPLATE] = { .tap = 1u, .name = "CTXPLATE", .pn = FXPN4("BLEND", "DELAY", "DECAY", "DAMPING"), .pd = FXPD4(0,-64,64,0), .topo = TOPO_REVERB },
    [NIMB_FX_CTXDELAY] = { .tap = 1u, .name = "CTXDELAY", .pn = FXPN4("BLEND", "DELAY", "DECAY", "DAMPING"), .pd = FXPD4(0,-64,64,0), .topo = TOPO_REVERB },

    [NIMB_FX_VZ63SPRING] = { .tap = 1u, .name = "VZ63SPRING", .pn = FXPN5("MIX", "DECAY", "TIME", "TONE", "TRAILS"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_VZSPRING]   = { .tap = 1u, .name = "VZSPRING",   .pn = FXPN5("MIX", "DECAY", "TIME", "TONE", "TRAILS"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_VZPLATE]    = { .tap = 1u, .name = "VZPLATE",    .pn = FXPN5("MIX", "DECAY", "TIME", "TONE", "TRAILS"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_VZROOM]     = { .tap = 1u, .name = "VZROOM",     .pn = FXPN5("MIX", "DECAY", "TIME", "TONE", "TRAILS"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_VZCHAMBER]  = { .tap = 1u, .name = "VZCHAMBER",  .pn = FXPN5("MIX", "DECAY", "TIME", "TONE", "TRAILS"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_VZHALL]     = { .tap = 1u, .name = "VZHALL",     .pn = FXPN5("MIX", "DECAY", "TIME", "TONE", "TRAILS"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_VZDUCKING]  = { .tap = 1u, .name = "VZDUCKING",  .pn = FXPN5("MIX", "DECAY", "TIME", "TONE", "TRAILS"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_VZOCTO]     = { .tap = 1u, .name = "VZOCTO",     .pn = FXPN5("MIX", "DECAY", "TIME", "TONE", "TRAILS"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_VZCAVE]     = { .tap = 1u, .name = "VZCAVE",     .pn = FXPN5("MIX", "DECAY", "TIME", "TONE", "TRAILS"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_VZTILE]     = { .tap = 1u, .name = "VZTILE",     .pn = FXPN5("MIX", "DECAY", "TIME", "TONE", "TRAILS"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_VZECHO]     = { .tap = 1u, .name = "VZECHO",     .pn = FXPN5("MIX", "DECAY", "TIME", "TONE", "TRAILS"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_REVERB },

    [NIMB_FX_PH3_4]    = { .tap = 1u, .name = "PH3_4",    .pn = FXPN3("RATE", "DEPTH", "RES"), .pd = FXPD3(0,0,0), .topo = TOPO_PHASER2 },
    [NIMB_FX_PH3_8]    = { .tap = 1u, .name = "PH3_8",    .pn = FXPN3("RATE", "DEPTH", "RES"), .pd = FXPD3(0,0,0), .topo = TOPO_PHASER2 },
    [NIMB_FX_PH3_10]   = { .tap = 1u, .name = "PH3_10",   .pn = FXPN3("RATE", "DEPTH", "RES"), .pd = FXPD3(0,0,0), .topo = TOPO_PHASER2 },
    [NIMB_FX_PH3_12]   = { .tap = 1u, .name = "PH3_12",   .pn = FXPN3("RATE", "DEPTH", "RES"), .pd = FXPD3(0,0,0), .topo = TOPO_PHASER2 },
    [NIMB_FX_PH3_FALL] = { .tap = 1u, .name = "PH3_FALL", .pn = FXPN3("RATE", "DEPTH", "RES"), .pd = FXPD3(0,0,0), .topo = TOPO_PHASER2 },
    [NIMB_FX_PH3_RISE] = { .tap = 1u, .name = "PH3_RISE", .pn = FXPN3("RATE", "DEPTH", "RES"), .pd = FXPD3(0,0,0), .topo = TOPO_PHASER2 },
    [NIMB_FX_PH3_STEP] = { .tap = 1u, .name = "PH3_STEP", .pn = FXPN3("RATE", "DEPTH", "RES"), .pd = FXPD3(0,0,0), .topo = TOPO_PHASER2 },

    [NIMB_FX_BF3_STD]     = { .tap = 1u, .name = "BF3_STD",     .pn = FXPN4("RATE", "DEPTH", "RES", "MANUAL"), .pd = FXPD4(0,0,0,0), .topo = TOPO_MODDELAY },
    [NIMB_FX_BF3_ULTRA]   = { .tap = 1u, .name = "BF3_ULTRA",   .pn = FXPN4("RATE", "DEPTH", "RES", "MANUAL"), .pd = FXPD4(0,0,0,0), .topo = TOPO_MODDELAY },
    [NIMB_FX_BF3_GATEPAN] = { .tap = 1u, .name = "BF3_GATEPAN", .pn = FXPN4("RATE", "DEPTH", "RES", "MANUAL"), .pd = FXPD4(0,0,0,0), .topo = TOPO_MODDELAY },

    [NIMB_FX_L6_BARBER]  = { .tap = 1u, .name = "L6_BARBER",  .pn = FXPN4("SPEED", "FDBK", "UP/DWN/ST", "MIX"), .pd = FXPD4(0,0,0,0), .topo = TOPO_MODDELAY },
    [NIMB_FX_L6_PATTERN] = { .tap = 1u, .name = "L6_PATTREM", .pn = FXPN5("SPEED", "PATTERN STEP 1", "PATTERN STEP 2", "PATTERN STEP 3", "PATTERN STEP 4"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_PHASER2 },
    [NIMB_FX_L6_TRICHR]  = { .tap = 1u, .name = "L6_TRICHR",  .pn = FXPN5("SPEED", "DEPTH 1", "DEPTH 2", "DEPTH 3", "MIX"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_MODDELAY },
    [NIMB_FX_L6_RING]    = { .tap = 1u, .name = "L6_RING",    .pn = FXPN5("SPEED", "DEPTH", "SHAPE", "AM/FM SELECT", "MIX"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_RING },
    [NIMB_FX_L6_FREQSH]  = { .name = "L6_FREQSH",  .pn = FXPN3("FREQ", "UP/DWN/ST", "MIX"), .pd = FXPD3(0,0,0), .topo = TOPO_FREQSH },
    [NIMB_FX_L6_ROTDUM]  = { .tap = 1u, .name = "L6_ROTDUM",  .pn = FXPN5("SPEED", "DEPTH", "TONE", "DRIVE", "MIX"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_MODDELAY },
    [NIMB_FX_L6_ROTHRN]  = { .tap = 1u, .name = "L6_ROTHRN",  .pn = FXPN5("SPEED", "DEPTH", "HORN DEPTH", "DRIVE", "MIX"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_MODDELAY },
    [NIMB_FX_L6_DIM]     = { .tap = 1u, .name = "L6_DIM",     .pn = FXPN5("SWITCH 1", "SWITCH 2", "SWITCH 3", "SWITCH 4", "MIX"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_MODDELAY },

    [NIMB_FX_RM102] = { .name = "RM102", .pn = FXPN7("FREQUENCY", "RATE", "LFO AMOUNT", "MIX", "DRIVE", "SQUARE-SINE", "LO-HI"),
        .pd = FXPD7(0,0,-127,0,0,0,0), .topo = TOPO_RING },
    [NIMB_FX_RMRR]  = { .name = "RMRR",  .pn = FXPN6("VOLUME", "MIX", "LPF", "FREQ", "SQ/SI", "HI/LO"),
        .pd = FXPD6(0,0,0,0,0,0), .topo = TOPO_RING },

    [NIMB_FX_CS3]     = { .name = "CS3",     .pn = FXPN4("LEVEL", "TONE", "ATTACK", "SUSTAIN"), .pd = FXPD4(0,0,0,0), .topo = TOPO_COMP },
    [NIMB_FX_GCB95]   = { .name = "GCB95",   .pn = FXPN1("SWEEP"), .pd = FXPD1(0), .topo = TOPO_WAH },
    [NIMB_FX_CE2]     = { .tap = 1u, .name = "CE2",     .pn = FXPN2("RATE", "DEPTH"), .pd = FXPD2(0,0), .topo = TOPO_MODDELAY },
    [NIMB_FX_DEM]     = { .tap = 1u, .name = "DEM",     .pn = FXPN4("COLOR", "RANGE", "RATE", "FILTER MATRIX"), .pd = FXPD4(0,0,0,0), .topo = TOPO_MODDELAY },
    [NIMB_FX_UV1]     = { .name = "UV1",     .pn = FXPN4("Speed", "Volume", "Intensity", "Chorus/Vibrato"), .pd = FXPD4(0,0,0,0), .topo = TOPO_MODDELAY },
    [NIMB_FX_JHW3]    = { .name = "JHW3",    .pn = FXPN4("SPEED", "LEVEL", "DEPTH", "VIBE"), .pd = FXPD4(0,0,0,0), .topo = TOPO_MODDELAY },
    [NIMB_FX_OC2]     = { .name = "OC2",     .pn = FXPN3("DIRECT LEVEL", "OCT 1", "OCT 2"), .pd = FXPD3(0,0,0), .topo = TOPO_OCTDOWN },
    [NIMB_FX_NS2RED]  = { .name = "NS2RED",  .pn = FXPN2("THRESHOLD", "DECAY"), .pd = FXPD2(0,0), .topo = TOPO_GATE },
    /* ID 86 gap (deleted NS2MUTE). */
    [NIMB_FX_F6G15]   = { .name = "FENDER63", .pn = FXPN3("DWELL", "MIXER", "TONE"), .pd = FXPD3(0,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_CE5]     = { .tap = 1u, .name = "CE5",     .pn = FXPN5("E.LEVEL", "RATE", "DEPTH", "HIGH FILTER", "LOW FILTER"), .pd = FXPD5(0,0,0,0,0), .topo = TOPO_MODDELAY },
    [NIMB_FX_PH45]    = { .name = "PH45",    .pn = FXPN1("SPEED"), .pd = FXPD1(0), .topo = TOPO_PHASER2 },
    [NIMB_FX_PH100]   = { .name = "PH100",   .pn = FXPN2("SPEED", "INTENSITY"), .pd = FXPD2(0,0), .topo = TOPO_PHASER2 },
    [NIMB_FX_PN2]     = { .name = "PN2",     .pn = FXPN3("DEPTH", "RATE", "PAN/TREM"), .pd = FXPD3(0,0,0), .topo = TOPO_TREM },
    [NIMB_FX_TR2]     = { .name = "TR2",     .pn = FXPN3("RATE", "DEPTH", "WAVE"), .pd = FXPD3(0,0,0), .topo = TOPO_TREM },
    [NIMB_FX_VB2STD]  = { .tap = 1u, .name = "VB2STD",  .pn = FXPN4("RATE", "DEPTH", "RISE TIME", "MODE"), .pd = FXPD4(0,0,0,0), .topo = TOPO_MODDELAY },
    [NIMB_FX_VB2CUS]  = { .tap = 1u, .name = "VB2CUS",  .pn = FXPN4("RATE", "DEPTH", "RISE TIME", "MODE"), .pd = FXPD4(0,0,0,0), .topo = TOPO_MODDELAY },
    [NIMB_FX_TSPRSHORT] = { .tap = 1u, .name = "TSPRSHORT", .pn = FXPN7("MIX", "LEVEL", "DWELL", "TONE", "TREM DEPTH", "TREM RATE", "TREM TYPE"), .pd = FXPD7(0,0,0,0,-127,0,0), .topo = TOPO_REVERB },
    [NIMB_FX_TSPRLONG]  = { .tap = 1u, .name = "TSPRLONG",  .pn = FXPN7("MIX", "LEVEL", "DWELL", "TONE", "TREM DEPTH", "TREM RATE", "TREM TYPE"), .pd = FXPD7(0,0,0,0,-127,0,0), .topo = TOPO_REVERB },
    /* ID 97 gap (deleted TSPRTANK). */
    [NIMB_FX_DD8GLT]    = { .tap = 1u, .name = "DD8GLT",    .pn = FXPN4("TIME", "FEEDBACK", "E.LEVEL", "CARRYOVER"),
        .pd = FXPD4(0,0,0,0), .topo = TOPO_MODDELAY },

    /* Evidence-gated append-only entries.  TEMPO, hidden setup switches and
     * trimmers are not part of the stored control sets. */
    [NIMB_FX_SL2SLICER]  = { .name = "SL2SLICER",  .pn = FXPN6("TYPE", "VARIATION", "ATTACK", "DUTY", "BALANCE", "TEMPO"),
        .pd = FXPD6(0,0,0,0,64,90), .topo = TOPO_TREM },
    [NIMB_FX_SG1SLOWGEAR]= { .name = "SG1SLOWGEAR", .pn = FXPN2("Sens", "Attack"),
        .pd = FXPD2(64,0), .topo = TOPO_CLEAN },
    [NIMB_FX_SWATER]     = { .tap = 1u, .name = "SWATER",     .pn = FXPN6("RATE", "DAMP", "DEPTH", "LPG", "MIX", "VOLUME"),
        .pd = FXPD6(32,40,64,0,64,80), .topo = TOPO_MODDELAY },
    [NIMB_FX_MUTRON3]    = { .name = "MUTRON3",    .pn = FXPN5("MODE", "PEAK", "GAIN", "RANGE", "DRIVE"),
        .pd = FXPD5(0,0,48,0,0), .topo = TOPO_WAH },
    [NIMB_FX_AW2]        = { .name = "AW2",        .pn = FXPN4("RATE", "DEPTH", "MANUAL", "SENS"),
        .pd = FXPD4(32,48,0,48), .topo = TOPO_WAH },
    [NIMB_FX_SMALLSTONE] = { .name = "SMALLSTONE", .pn = FXPN2("RATE", "COLOR"),
        .pd = FXPD2(32,40), .topo = TOPO_PHASER2 },
    [NIMB_FX_PH2]        = { .name = "PH2",        .pn = FXPN4("RATE", "DEPTH", "RESONANCE", "MODE"),
        .pd = FXPD4(32,64,32,0), .topo = TOPO_PHASER2 },
    [NIMB_FX_CE1]        = { .tap = 1u, .name = "CE1",        .pn = FXPN6("INPUT SENSITIVITY", "LEVEL CONTROL",
                                                            "CHORUS INTENSITY", "VIBRATO DEPTH",
                                                            "VIBRATO RATE", "CHORUS/VIBRATO"),
        .pd = FXPD6(0,0,64,0,48,0), .topo = TOPO_MODDELAY },

    /* Mode selectors are fixed by the slot: DD-5 Mode 6 REVERSE and RV-7
     * TYPE=REVERSE.  TEMPO/hidden setup controls are not stored. */
    [NIMB_FX_DD5REV]     = { .tap = 1u, .name = "DD5REV",     .pn = FXPN3("E.LEVEL", "F.BACK", "D.TIME"),
        .pd = FXPD3(64,56,48), .topo = TOPO_MODDELAY },
    [NIMB_FX_RV7REV]     = { .tap = 1u, .name = "RV7REV",     .pn = FXPN4("LEVEL", "LIVELINESS", "DECAY", "TAILS"),
        .pd = FXPD4(72,48,64,0), .topo = TOPO_REVERB },

    /* MXR M103 Blue Box (1979): two octaves down (stock ÷4 tap),
     * square-wave sub through a triggered divider, blended with the fuzz
     * core.  Panel is BLEND and VOLUME only; fuzz drive is fixed. */
    [NIMB_FX_BLUEBOX]  = { .name = "BLUEBOX",  .pn = FXPN2("BLEND", "VOLUME"),
        .pd = FXPD2(-64, 0), .topo = TOPO_BLUEBOX, .gain = 2.6f, .hp = 55.0f,
        .lp = 7200.0f, .limit = 0.90f, .bias = 0.08f },

    /* NIMB-Vibe natives.  GRANREV: a granular cloud played back from the
     * insert's own buffer with per-grain random placement, slight detune
     * and a sine window, fed back into itself -- the reverb tail is the
     * grains recirculating, not comb lines.  MODFLT: a resonant one-pole
     * filter swept by an LFO (the envelope wahs above stay envelope-driven). */
    [NIMB_FX_GRANREV]  = { .tap = 1u, .name = "GRANREV",
        .pn = FXPN5("SIZE", "SPREAD", "PITCH", "LEVEL", "DAMP"),
        .pd = FXPD5(32, 48, 0, 80, 32), .topo = TOPO_REVERB },
    [NIMB_FX_MODFLT]   = { .tap = 1u, .name = "MODFLT",
        .pn = FXPN6("RATE", "DEPTH", "FREQ", "RESO", "LEVEL", "MODE"),
        .pd = FXPD6(0, 64, 0, 32, 64, 0), .topo = TOPO_WAH },
};

/* Real pedals are not just different gains: their input and output coupling
 * networks leave a different phase slope.  In a no-input loop that slope picks
 * the resonator, so give each model its own small, fixed all-pass colour.  The
 * values are deliberately gentle - they move the tooth, not replace it. */
static const float MODEL_PHASE[NIMB_FX_N][2] = {
    [NIMB_FX_CLEAN]    = {  0.00f,  0.00f },
    [NIMB_FX_TREBLE]   = { -0.55f, -0.30f },
    [NIMB_FX_SCREAM]   = {  0.75f,  0.38f },
    [NIMB_FX_PONY]     = { -0.75f, -0.38f },
    [NIMB_FX_OCD]      = {  0.70f,  0.35f },
    [NIMB_FX_OD250]    = { -0.45f, -0.20f },
    [NIMB_FX_DISTP]    = { -0.25f, -0.12f },
    [NIMB_FX_RODENT]   = {  0.45f, -0.20f },
    [NIMB_FX_DS1]      = {  0.25f,  0.12f },
    [NIMB_FX_HM1]      = {  0.85f,  0.45f },
    [NIMB_FX_METAL]    = { -0.55f,  0.30f },
    [NIMB_FX_GOLD]     = {  0.55f,  0.28f },
    [NIMB_FX_PUFF]     = { -0.50f, -0.25f },
    [NIMB_FX_OPUFF]    = { -0.90f, -0.50f },
    [NIMB_FX_FF]       = { -0.65f, -0.35f },
    [NIMB_FX_PERC]     = {  0.90f,  0.50f },
    [NIMB_FX_OCTFUZZ]  = { -0.60f, -0.30f },
    [NIMB_FX_BLUEBOX]  = {  0.45f, -0.20f },
};

static const nimb_fx_info_t *info_of(uint8_t type)
{
    /* Deleted IDs (11, 13, 14, 17, 18, 20, 86, 97) have no FX_INFO row:
     * the zero-initialised gap reads as an empty slot via the NULL name. */
    return (type < NIMB_FX_N && FX_INFO[type].name) ? &FX_INFO[type]
                                                   : &FX_INFO[NIMB_FX_NONE];
}

/* Only this family-ordered list is reachable from PRESET.  Deleted storage
 * IDs are absent here and have no FX_INFO row (reserved gaps). */
const uint8_t NIMB_FX_ORDER[NIMB_FX_ACTIVE_N] = {
    NIMB_FX_NONE, NIMB_FX_CLEAN, NIMB_FX_TREBLE, NIMB_FX_SCREAM, NIMB_FX_PONY, NIMB_FX_RODENT, NIMB_FX_DS1, NIMB_FX_DISTP,
    NIMB_FX_OD250, NIMB_FX_OCD, NIMB_FX_HM1, NIMB_FX_METAL, NIMB_FX_PUFF, NIMB_FX_FF, NIMB_FX_PHASE,
    NIMB_FX_DLY, NIMB_FX_PERC, NIMB_FX_OPUFF, NIMB_FX_OCTFUZZ, NIMB_FX_GOLD, NIMB_FX_RV6HALL, NIMB_FX_RV6PLATE, NIMB_FX_RV6ROOM,
    NIMB_FX_RV6SPRING, NIMB_FX_RV6MOD, NIMB_FX_RV6DELAY, NIMB_FX_RV6SHIMMER, NIMB_FX_RV6DYN, NIMB_FX_HOF2ROOM, NIMB_FX_HOF2HALL, NIMB_FX_HOF2SPRING,
    NIMB_FX_HOF2PLATE, NIMB_FX_HOF2CHURCH, NIMB_FX_HOF2MOD, NIMB_FX_HOF2LOFI, NIMB_FX_CTXROOM, NIMB_FX_CTXHALL, NIMB_FX_CTXCATH, NIMB_FX_CTXGATED,
    NIMB_FX_CTXPLATE, NIMB_FX_CTXDELAY, NIMB_FX_VZ63SPRING, NIMB_FX_VZSPRING, NIMB_FX_VZPLATE, NIMB_FX_VZROOM, NIMB_FX_VZCHAMBER, NIMB_FX_VZHALL,
    NIMB_FX_VZDUCKING, NIMB_FX_VZOCTO, NIMB_FX_VZCAVE, NIMB_FX_VZTILE, NIMB_FX_VZECHO, NIMB_FX_PH3_4, NIMB_FX_PH3_8, NIMB_FX_PH3_10,
    NIMB_FX_PH3_12, NIMB_FX_PH3_FALL, NIMB_FX_PH3_RISE, NIMB_FX_PH3_STEP, NIMB_FX_BF3_STD, NIMB_FX_BF3_ULTRA, NIMB_FX_BF3_GATEPAN, NIMB_FX_L6_BARBER,
    NIMB_FX_L6_PATTERN, NIMB_FX_L6_TRICHR, NIMB_FX_L6_RING, NIMB_FX_L6_FREQSH, NIMB_FX_L6_ROTDUM, NIMB_FX_L6_ROTHRN, NIMB_FX_L6_DIM, NIMB_FX_RM102,
    NIMB_FX_RMRR, NIMB_FX_CS3, NIMB_FX_GCB95, NIMB_FX_CE2, NIMB_FX_DEM, NIMB_FX_UV1, NIMB_FX_JHW3, NIMB_FX_OC2,
    NIMB_FX_NS2RED, NIMB_FX_F6G15, NIMB_FX_CE5, NIMB_FX_PH45, NIMB_FX_PH100, NIMB_FX_PN2, NIMB_FX_TR2,
    NIMB_FX_VB2STD, NIMB_FX_VB2CUS, NIMB_FX_TSPRSHORT, NIMB_FX_TSPRLONG,
    NIMB_FX_DD8GLT, NIMB_FX_SL2SLICER, NIMB_FX_SG1SLOWGEAR, NIMB_FX_SWATER,
    NIMB_FX_MUTRON3, NIMB_FX_AW2, NIMB_FX_SMALLSTONE, NIMB_FX_PH2, NIMB_FX_CE1,
    NIMB_FX_DD5REV, NIMB_FX_RV7REV, NIMB_FX_BLUEBOX, NIMB_FX_GRANREV, NIMB_FX_MODFLT,
};

uint8_t nimb_fx_supported(uint8_t type)
{
    uint32_t i;
    for (i = 0; i < NIMB_FX_ACTIVE_N; i++)
        if (NIMB_FX_ORDER[i] == type) return 1u;
    return 0u;
}

uint8_t nimb_fx_migrate_type(uint8_t type)
{
    /* SWEDE was only the all-controls-max HM-2 preset.  NS2MUTE and TSPRTANK
     * are retired from the reachable order but their nearest documented
     * siblings preserve the stored sound: NS-2 REDUCTION and True Spring SHORT.
     * SUBFUZZ (FZ-2 FUZZ II) measured as a hard clipper with no pitch
     * division; BLUEBOX (109) is the octave-down fuzz and inherits its
     * slots.  Every other retired ID becomes a safe empty slot. */
    /* Stored IDs of deleted effects (numeric on purpose: the effects and
     * their enum names are gone, old patches still load). */
    if (type == 11u) return NIMB_FX_HM1;        /* was SWEDE (all-max HM-2) */
    if (type == 86u) return NIMB_FX_NS2RED;     /* was NS2MUTE */
    if (type == 97u) return NIMB_FX_TSPRSHORT;  /* was TSPRTANK */
    if (type == 18u) return NIMB_FX_BLUEBOX;    /* was SUBFUZZ (FZ-2) */
    if (type == 110u) return NIMB_FX_SCREAM;    /* was OD3 (deleted; catalogue back to 101 + NONE) */
    return nimb_fx_supported(type) ? type : NIMB_FX_NONE;
}

uint8_t nimb_fx_is_drive(uint8_t type)
{
    /* Only the original calibrated dirt models may reach a clipper, plus
     * the Blue Box (an appended fuzz by circuit, not modulation DSP).
     * Every other appended effect is modulation, time, reverb, ring or
     * utility DSP. */
    return nimb_fx_supported(type) && type > NIMB_FX_NONE &&
           ((type < NIMB_FX_RV6HALL && type != NIMB_FX_PHASE &&
             type != NIMB_FX_DLY) || type == NIMB_FX_BLUEBOX);
}

const char *nimb_fx_name(uint8_t type) { return info_of(type)->name; }

/* Player-facing genre of each model.  The DSP topology decides most cases;
 * the overrides are genre corrections where topology and pedal type differ
 * (DS-1/Distortion+/Acapulco Gold are distortion pedals with soft/hard DSP
 * neighbours, OCD is an overdrive, Slow Gear is dynamics on a clean path,
 * and the glitch/reverse delay modes are delays with modulated-delay DSP). */
uint8_t nimb_fx_class(uint8_t type)
{
    if (type >= NIMB_FX_N || type == NIMB_FX_NONE) return NIMB_FXC_NONE;
    switch (type) {
    case NIMB_FX_DS1:
    case NIMB_FX_DISTP:
    case NIMB_FX_GOLD:      return NIMB_FXC_DISTORTION;
    case NIMB_FX_OCD:       return NIMB_FXC_DRIVE;
    case NIMB_FX_SG1SLOWGEAR: return NIMB_FXC_DYNAMICS;
    case NIMB_FX_DD8GLT:
    case NIMB_FX_DD5REV:    return NIMB_FXC_DELAY;
    default: break;
    }
    switch (FX_INFO[type].topo) {
    case TOPO_CLEAN:
    case TOPO_TREBLE:
    case TOPO_SOFT:     return NIMB_FXC_DRIVE;
    case TOPO_HARD:     return NIMB_FXC_DISTORTION;
    case TOPO_FUZZ:
    case TOPO_FUZZOP:
    case TOPO_PERC:
    case TOPO_OCTFUZZ:
    case TOPO_BLUEBOX:
    case TOPO_GOLD:     return NIMB_FXC_FUZZ;
    case TOPO_DLY:      return NIMB_FXC_DELAY;
    case TOPO_REVERB:   return NIMB_FXC_REVERB;
    case TOPO_PHASE:
    case TOPO_PHASER2:
    case TOPO_MODDELAY:
    case TOPO_TREM:     return NIMB_FXC_TIMEMOD;
    case TOPO_RING:
    case TOPO_FREQSH:   return NIMB_FXC_FREQMOD;
    case TOPO_COMP:
    case TOPO_GATE:     return NIMB_FXC_DYNAMICS;
    case TOPO_WAH:      return NIMB_FXC_FILTER;
    case TOPO_OCTDOWN:  return NIMB_FXC_PITCHMOD;
    default:            return NIMB_FXC_NONE;
    }
}

const char *nimb_fx_class_name(uint8_t type)
{
    switch (nimb_fx_class(type)) {
    case NIMB_FXC_DRIVE:      return "DRIVE";
    case NIMB_FXC_DISTORTION: return "DISTORTION";
    case NIMB_FXC_FUZZ:       return "FUZZ";
    case NIMB_FXC_REVERB:     return "REVERB";
    case NIMB_FXC_DELAY:      return "DELAY";
    case NIMB_FXC_TIMEMOD:    return "TIME MOD";
    case NIMB_FXC_PITCHMOD:   return "PITCH MOD";
    case NIMB_FXC_FREQMOD:    return "FREQ MOD";
    case NIMB_FXC_DYNAMICS:   return "DYNAMICS";
    case NIMB_FXC_FILTER:     return "FILTER";
    default:                  return "NONE";
    }
}

const char *nimb_fx_speech_name(uint8_t type)
{
    /* Announce the product, not a generic panel word that is shared with a
     * control or with another pedal. */
    if (type == NIMB_FX_TREBLE) return "RANGEMASTER";
    if (type == NIMB_FX_F6G15) return "FENDER63";
    if (type == NIMB_FX_L6_PATTERN) return "PATTERNTREM";
    if (type == NIMB_FX_SL2SLICER) return "SL2SLICER";
    if (type == NIMB_FX_SG1SLOWGEAR) return "SG1SLOWGEAR";
    if (type == NIMB_FX_SWATER) return "SWATER";
    if (type == NIMB_FX_MUTRON3) return "MUTRON3";
    if (type == NIMB_FX_AW2) return "AW2";
    if (type == NIMB_FX_SMALLSTONE) return "SMALLSTONE";
    if (type == NIMB_FX_PH2) return "PH2";
    if (type == NIMB_FX_CE1) return "CE1";
    if (type == NIMB_FX_DD5REV) return "DD5REV";
    if (type == NIMB_FX_RV7REV) return "RV7REV";
    return nimb_fx_name(type);
}

const char *nimb_fx_param_name(uint8_t type, uint32_t i)
{
    return i < NIMB_FX_PARAMS ? info_of(type)->pn[i] : "NO-OP";
}

/* The device libc has no strcmp (bsp/chip/libc.c is mem* only); the NO-OP
 * test is an exact constant compare. */
static int fx_pn_is_noop(const char *s)
{
    return s[0] == 'N' && s[1] == 'O' && s[2] == '-' && s[3] == 'O' && s[4] == 'P' && s[5] == 0;
}

uint32_t nimb_fx_param_count(uint8_t type)
{
    uint32_t i, n = 0u;
    const nimb_fx_info_t *f = info_of(type);
    for (i = 0; i < NIMB_FX_PARAMS; i++)
        if (!fx_pn_is_noop(f->pn[i])) n++;
    return n;
}

uint32_t nimb_fx_param_index(uint8_t type, uint32_t cursor)
{
    uint32_t i, n = 0u;
    const nimb_fx_info_t *f = info_of(type);
    for (i = 0; i < NIMB_FX_PARAMS; i++) {
        if (fx_pn_is_noop(f->pn[i])) continue;
        if (n == cursor) return i;
        n++;
    }
    return NIMB_FX_PARAMS;
}

void nimb_fx_defaults(uint8_t type, int8_t p[NIMB_FX_PARAMS])
{
    uint32_t i;
    const nimb_fx_info_t *f = info_of(type);
    for (i = 0; i < NIMB_FX_PARAMS; i++) p[i] = f->pd[i];
}

/* --------------------------------------------------------------- dirt DSP --- */

static float op1(float *z, float a, float x)
{
    *z += a * (x - *z);
    if (*z < 1e-15f && *z > -1e-15f) *z = 0.0f;
    return *z;
}

static float op1_a(float fc)
{
    if (fc <= 0.0f) return 0.000001f;
    if (fc >= (float)NIMB_SRATE * 0.45f) return 1.0f;
    return 1.0f - fm_expf(-FM_TWO_PI * fc / (float)NIMB_SRATE);
}

/* -------------------------------------------------------------- phaser DSP --- */

/* First-order all-pass, H(z) = (a + z^-1) / (1 + a z^-1).  Its magnitude is
 * exactly one; only the phase moves.  fm_tanf keeps the coefficient accurate
 * near 4 kHz, where the pole is close to the unit circle at this rate. */
static float phase_ap_a(float fc)
{
    float t;
    if (fc < 30.0f) fc = 30.0f;
    else if (fc > 7000.0f) fc = 7000.0f;
    t = fm_tanf(FM_PI * fc / (float)NIMB_SRATE);
    return (1.0f - t) / (1.0f + t);
}

/* Direct-form all-pass section.  Magnitude is one for any |a| < 1. */
static float ap1_run(float *z, float a, float x)
{
    float y = a * x + *z;
    *z = x - a * y;
    if (*z < 1e-15f && *z > -1e-15f) *z = 0.0f;
    if (y < 1e-15f && y > -1e-15f) y = 0.0f;
    return y;
}

/* A fixed a=0 all-pass is just a unit delay, which would detune every model.
 * Blend from the dry signal with the coefficient itself so "no colour" really
 * is a straight wire and larger coefficients give more phase slope. */
static float ap1_colour(float *z, float a, float x)
{
    float y = ap1_run(z, a, x);
    return x + (a / 0.92f) * (y - x);
}

static void phase_config(uint32_t c, uint32_t s, const int8_t p[4])
{
    nimb_dirt_cfg_t *g = &dcfg[c][s];
    float u0 = (float)((int32_t)p[0] + 127) / 254.0f;

    g->topo = TOPO_PHASE;
    /* MXR M101 Phase 90 has one SPEED control.  Its lamp/LFO, four all-pass
     * stages, sweep depth and feedback are fixed by the circuit: p[1..3] are
     * explicit NO-OPs and must not touch the audio. */
    g->ph_rate  = 0.05f * fm_exp2f(u0 * 5.3f);   /* 0.05..2 Hz */
    if (bpm_now >= 0.05f) g->ph_rate *= bpm_now / 120.0f;   /* tapped tempo */
    g->ph_depth = 0.85f;
    g->ph_res   = 0.08f;
    g->ph_lo    = 120.0f;
    g->ph_span  = fm_log2f(6000.0f / g->ph_lo);
}

/* Four staggered all-pass sections sweep together: the Phase 90's two notch
 * pairs.  The motor is a triangle (the original's lamp/LFO is not sinusoidal);
 * the small local feedback is fixed, not a player control. */
static float phase_process(uint32_t c, uint32_t s, float x, uint32_t side)
{
    nimb_dirt_cfg_t *g = &dcfg[c][s];
    nimb_dirt_state_t *d = &dst[side][c][s];
    float dry = x, tri, u, center, wet;
    uint32_t i;

    d->ph_phase += g->ph_rate / (float)NIMB_SRATE;
    if (d->ph_phase >= 1.0f) d->ph_phase -= 1.0f;

    /* -1 at phase 0, +1 at 0.5, back to -1 at 1: a symmetric triangle. */
    tri = d->ph_phase < 0.5f ? 4.0f * d->ph_phase - 1.0f : 3.0f - 4.0f * d->ph_phase;
    u = 0.5f + 0.5f * tri * g->ph_depth;
    center = g->ph_lo * fm_exp2f(u * g->ph_span);

    if (++d->ph_ctrl >= 16u) {
        d->ph_ctrl = 0;
        for (i = 0; i < NIMB_PHASE_STAGES; i++) {
            float off = ((float)i - 0.5f * (float)(NIMB_PHASE_STAGES - 1u)) * 0.40f;
            float fc = center * fm_exp2f(off);
            float a = phase_ap_a(fc);
            /* Fixed, stable phase slope of the four original sections. */
            a *= 0.80f + 0.17f * g->ph_res;
            if (a > 0.97f) a = 0.97f;
            else if (a < -0.97f) a = -0.97f;
            d->ph_ap[i] += 0.25f * (a - d->ph_ap[i]);
        }
    }

    x += 0.30f * g->ph_res * d->ph_fb;
    for (i = 0; i < NIMB_PHASE_STAGES; i++)
        x = ap1_run(&d->ph_z[i], d->ph_ap[i], x);
    d->ph_fb = x;
    wet = 0.5f;   /* Phase 90 is a fixed 50/50 mix for full notches */
    return (1.0f - wet) * dry + wet * x;
}

/* ------------------------------------------------------ non-clipping DSP --- */

/* A stored -127 is the real control's minimum; switches use 0/1 or signed
 * ranges exactly as marked on the panel.  No new effect is a drive stage. */
static float ctl_u(const int8_t *p, uint32_t i)
{
    return (float)((int32_t)p[i] + 127) * (1.0f / 254.0f);
}

static void reverb_lines(uint8_t type, uint16_t *l, float *fb, float *damp)
{
    uint32_t i;
    for (i = 0; i < 4u; i++) { l[i] = 311u + i * 67u; fb[i] = 0.972f; damp[i] = 0.32f; }
    switch (type) {
    case NIMB_FX_RV6HALL:
        l[0]=241u; l[1]=373u; l[2]=491u; l[3]=503u; fb[0]=0.987f; fb[1]=0.985f; fb[2]=0.982f; fb[3]=0.980f; break;
    case NIMB_FX_RV6PLATE:
        l[0]=173u; l[1]=239u; l[2]=311u; l[3]=397u; fb[0]=0.988f; fb[1]=0.986f; fb[2]=0.984f; fb[3]=0.982f; damp[0]=0.48f; break;
    case NIMB_FX_RV6ROOM:
        l[0]=89u; l[1]=131u; l[2]=197u; l[3]=251u; fb[0]=0.968f; fb[1]=0.964f; fb[2]=0.960f; fb[3]=0.956f; break;
    case NIMB_FX_RV6SPRING:
        l[0]=281u; l[1]=307u; l[2]=337u; l[3]=367u; fb[0]=0.990f; fb[1]=0.989f; fb[2]=0.988f; fb[3]=0.987f; damp[0]=0.14f; damp[1]=0.14f; damp[2]=0.14f; damp[3]=0.14f; break;
    case NIMB_FX_RV6MOD:
        l[0]=223u; l[1]=331u; l[2]=419u; l[3]=499u; fb[0]=0.982f; fb[1]=0.980f; fb[2]=0.978f; fb[3]=0.976f; break;
    case NIMB_FX_RV6DELAY:
        l[0]=331u; l[1]=499u; l[2]=503u; l[3]=503u; fb[0]=0.976f; fb[1]=0.962f; fb[2]=0.940f; fb[3]=0.920f; break;
    case NIMB_FX_RV6SHIMMER:
        l[0]=211u; l[1]=317u; l[2]=431u; l[3]=503u; fb[0]=0.986f; fb[1]=0.984f; fb[2]=0.982f; fb[3]=0.980f; break;
    case NIMB_FX_RV6DYN:
        l[0]=251u; l[1]=353u; l[2]=449u; l[3]=503u; fb[0]=0.981f; fb[1]=0.978f; fb[2]=0.975f; fb[3]=0.972f; break;
    case NIMB_FX_HOF2ROOM:
        l[0]=97u; l[1]=149u; l[2]=211u; l[3]=283u; fb[0]=0.966f; fb[1]=0.962f; fb[2]=0.958f; fb[3]=0.954f; break;
    case NIMB_FX_HOF2HALL:
    case NIMB_FX_HOF2CHURCH:
        l[0]=379u; l[1]=431u; l[2]=479u; l[3]=503u; fb[0]=0.993f; fb[1]=0.992f; fb[2]=0.991f; fb[3]=0.990f; damp[0]=0.10f; break;
    case NIMB_FX_HOF2SPRING:
        l[0]=257u; l[1]=283u; l[2]=311u; l[3]=347u; fb[0]=0.989f; fb[1]=0.987f; fb[2]=0.985f; fb[3]=0.983f; break;
    case NIMB_FX_HOF2PLATE:
        l[0]=181u; l[1]=251u; l[2]=337u; l[3]=421u; fb[0]=0.987f; fb[1]=0.985f; fb[2]=0.983f; fb[3]=0.981f; break;
    case NIMB_FX_HOF2MOD:
        l[0]=233u; l[1]=307u; l[2]=389u; l[3]=463u; fb[0]=0.983f; fb[1]=0.981f; fb[2]=0.979f; fb[3]=0.977f; break;
    case NIMB_FX_HOF2LOFI:
        l[0]=127u; l[1]=191u; l[2]=263u; l[3]=349u; fb[0]=0.973f; fb[1]=0.969f; fb[2]=0.965f; fb[3]=0.961f; damp[0]=0.82f; damp[1]=0.82f; damp[2]=0.82f; damp[3]=0.82f; break;
    case NIMB_FX_CTXROOM:
        l[0]=113u; l[1]=167u; l[2]=229u; l[3]=293u; fb[0]=0.970f; fb[1]=0.966f; fb[2]=0.962f; fb[3]=0.958f; break;
    case NIMB_FX_CTXHALL:
        l[0]=337u; l[1]=389u; l[2]=443u; l[3]=499u; fb[0]=0.990f; fb[1]=0.988f; fb[2]=0.986f; fb[3]=0.984f; break;
    case NIMB_FX_CTXCATH:
        l[0]=431u; l[1]=457u; l[2]=479u; l[3]=503u; fb[0]=0.995f; fb[1]=0.994f; fb[2]=0.993f; fb[3]=0.992f; damp[0]=0.08f; break;
    case NIMB_FX_CTXGATED:
        l[0]=227u; l[1]=293u; l[2]=367u; l[3]=443u; fb[0]=0.974f; fb[1]=0.970f; fb[2]=0.966f; fb[3]=0.962f; break;
    case NIMB_FX_CTXPLATE:
        l[0]=197u; l[1]=269u; l[2]=353u; l[3]=431u; fb[0]=0.985f; fb[1]=0.983f; fb[2]=0.981f; fb[3]=0.979f; break;
    case NIMB_FX_CTXDELAY:
        l[0]=349u; l[1]=457u; l[2]=503u; l[3]=503u; fb[0]=0.970f; fb[1]=0.930f; fb[2]=0.850f; fb[3]=0.700f; break;
    case NIMB_FX_VZ63SPRING:
    case NIMB_FX_VZSPRING:
        l[0]=263u; l[1]=281u; l[2]=307u; l[3]=331u; fb[0]=0.988f; fb[1]=0.986f; fb[2]=0.984f; fb[3]=0.982f; break;
    case NIMB_FX_VZPLATE:
        l[0]=191u; l[1]=263u; l[2]=349u; l[3]=421u; fb[0]=0.986f; fb[1]=0.984f; fb[2]=0.982f; fb[3]=0.980f; break;
    case NIMB_FX_VZROOM:
        l[0]=101u; l[1]=157u; l[2]=223u; l[3]=277u; fb[0]=0.965f; fb[1]=0.961f; fb[2]=0.957f; fb[3]=0.953f; break;
    case NIMB_FX_VZCHAMBER:
        l[0]=157u; l[1]=223u; l[2]=293u; l[3]=359u; fb[0]=0.978f; fb[1]=0.975f; fb[2]=0.972f; fb[3]=0.969f; break;
    case NIMB_FX_VZHALL:
        l[0]=359u; l[1]=409u; l[2]=457u; l[3]=499u; fb[0]=0.990f; fb[1]=0.988f; fb[2]=0.986f; fb[3]=0.984f; break;
    case NIMB_FX_VZDUCKING:
        l[0]=293u; l[1]=353u; l[2]=409u; l[3]=461u; fb[0]=0.980f; fb[1]=0.977f; fb[2]=0.974f; fb[3]=0.971f; break;
    case NIMB_FX_VZOCTO:
        l[0]=149u; l[1]=251u; l[2]=353u; l[3]=457u; fb[0]=0.977f; fb[1]=0.974f; fb[2]=0.971f; fb[3]=0.968f; break;
    case NIMB_FX_VZCAVE:
        l[0]=443u; l[1]=461u; l[2]=479u; l[3]=503u; fb[0]=0.995f; fb[1]=0.994f; fb[2]=0.993f; fb[3]=0.992f; damp[0]=0.06f; break;
    case NIMB_FX_VZTILE:
        l[0]=139u; l[1]=197u; l[2]=263u; l[3]=337u; fb[0]=0.981f; fb[1]=0.978f; fb[2]=0.975f; fb[3]=0.972f; damp[0]=0.62f; break;
    case NIMB_FX_VZECHO:
        l[0]=373u; l[1]=479u; l[2]=503u; l[3]=503u; fb[0]=0.966f; fb[1]=0.924f; fb[2]=0.860f; fb[3]=0.760f; break;
    case NIMB_FX_F6G15:
        l[0]=241u; l[1]=263u; l[2]=293u; l[3]=319u; fb[0]=0.987f; fb[1]=0.985f; fb[2]=0.983f; fb[3]=0.981f; break;
    case NIMB_FX_TSPRSHORT:
        l[0]=151u; l[1]=181u; l[2]=211u; l[3]=241u; fb[0]=0.984f; fb[1]=0.982f; fb[2]=0.980f; fb[3]=0.978f; break;
    case NIMB_FX_TSPRLONG:
        l[0]=311u; l[1]=347u; l[2]=389u; l[3]=431u; fb[0]=0.990f; fb[1]=0.988f; fb[2]=0.986f; fb[3]=0.984f; break;
    case NIMB_FX_RV7REV:
        /* Three combs occupy offsets 0..1535; the fourth offset is reserved
         * for the bounded reverse-build window.  No sample is duplicated. */
        l[0]=337u; l[1]=389u; l[2]=443u; l[3]=1u;
        fb[0]=0.990f; fb[1]=0.988f; fb[2]=0.986f; fb[3]=0.0f;
        damp[0]=0.08f; damp[1]=0.08f; damp[2]=0.08f; damp[3]=0.0f; break;
    default: break;
    }
    for (i = 0; i < 4u; i++) {   /* comb lengths are samples: same pitch at NIMB_SRATE */
        uint32_t v = ((uint32_t)l[i] * NIMB_SRATE) / 44100u;
        l[i] = (uint16_t)(v < 16u ? 16u : v);
    }

}

static uint8_t mod_family(uint8_t type)
{
    if (type >= NIMB_FX_RV6HALL && type <= NIMB_FX_VZECHO) return MF_REVERB;
    if (type >= NIMB_FX_PH3_4 && type <= NIMB_FX_PH3_STEP) return MF_PHASER;
    if (type >= NIMB_FX_BF3_STD && type <= NIMB_FX_BF3_GATEPAN) return MF_DELAY;
    if (type == NIMB_FX_L6_BARBER) return MF_PHASER;   /* Barber Pole is a phaser */
    if (type >= NIMB_FX_L6_BARBER && type <= NIMB_FX_L6_DIM) {
        if (type == NIMB_FX_L6_RING) return MF_RING;
        if (type == NIMB_FX_L6_FREQSH) return MF_FREQSH;
        if (type == NIMB_FX_L6_PATTERN) return MF_TREM;  /* pattern tremolo */
        return MF_DELAY;
    }
    if (type == NIMB_FX_RM102 || type == NIMB_FX_RMRR) return MF_RING;
    if (type == NIMB_FX_CS3) return MF_COMP;
    if (type == NIMB_FX_GCB95) return MF_WAH;
    if (type == NIMB_FX_UV1 || type == NIMB_FX_JHW3) return MF_PHASER;  /* Uni-Vibe: photocell phaser, not BBD chorus */
    if (type == NIMB_FX_CE2 || type == NIMB_FX_DEM ||
        type == NIMB_FX_CE5 || type == NIMB_FX_VB2STD ||
        type == NIMB_FX_VB2CUS) return MF_DELAY;
    if (type == NIMB_FX_OC2) return MF_OCT;
    if (type == NIMB_FX_NS2RED) return MF_GATE;
    if (type == NIMB_FX_F6G15) return MF_REVERB;
    if (type == NIMB_FX_PH45 || type == NIMB_FX_PH100) return MF_PHASER;
    if (type == NIMB_FX_PN2 || type == NIMB_FX_TR2) return MF_TREM;
    if (type == NIMB_FX_DD8GLT) return MF_GLT;
    if (type == NIMB_FX_DD5REV) return MF_REVDLY;
    if (type == NIMB_FX_RV7REV) return MF_REVERB;
    if (type == NIMB_FX_SL2SLICER) return MF_SLICE;
    if (type == NIMB_FX_SG1SLOWGEAR) return MF_SWELL;
    if (type == NIMB_FX_SWATER) return MF_WATER;
    if (type == NIMB_FX_MUTRON3 || type == NIMB_FX_AW2) return MF_AUTOWAH;
    if (type == NIMB_FX_SMALLSTONE || type == NIMB_FX_PH2) return MF_PHASER;
    if (type == NIMB_FX_GRANREV) return MF_GRAN;
    if (type == NIMB_FX_MODFLT) return MF_MODFLT;
    if (type == NIMB_FX_CE1) return MF_DELAY;
    if (type >= NIMB_FX_TSPRSHORT) return MF_REVERB;
    return MF_NONE;
}

static void mod_config(uint32_t c, uint32_t s, uint8_t type, const int8_t p[NIMB_FX_PARAMS], uint32_t side, int keep_state)
{
    nimb_mod_cfg_t *g = &mcfg[c][s];
    nimb_mod_state_t *d = &mst[side][c][s];   /* per-side state; the shared config is rewritten identically for both calls */
    uint32_t i;
    float u0 = ctl_u(p, 0), u1 = ctl_u(p, 1), u2 = ctl_u(p, 2);
    float u3 = ctl_u(p, 3), u4 = ctl_u(p, 4), u5 = ctl_u(p, 5);

    {
        nimb_mod_state_t keep = *d;
        memset(g, 0, sizeof *g);
        memset(d, 0, sizeof *d);
        if (keep_state) *d = keep;      /* live knob tweak: keep running state (both sides) */
    }
    /* Fixed per-slot phase offsets (same on every strip: identical strips
     * start their LFOs at the same phase for a given slot). */
    if (!d->phase && !d->phase2) {
        d->phase = va_lfo_phase[c][s];
        d->phase2 = va_lfo_phase2[c][s];
    }
    g->family = mod_family(type);
    g->mode = type;
    g->shape = 0;
    g->rate = 0.5f;
    g->depth = 0.5f;
    g->mix = 0.5f;
    g->tone = 0.5f;
    g->extra = 0.0f;
    g->drive = 1.0f;

    if (g->family == MF_GLT) {
        /* DD-8 GLT: TIME is the 10..400 ms line period, FEEDBACK is GLT depth,
         * E.LEVEL is the wet share and CARRYOVER is a stored switch.  MODE is
         * fixed to GLT; the held footswitch is a performance action only. */
        uint32_t n = ((441u + (uint32_t)(u0 * 12359.0f)) * NIMB_SRATE) / 44100u;   /* 10..400 ms at NIMB_SRATE */
        if (n > NIMB_DD8_SAMPLES) n = NIMB_DD8_SAMPLES;
        g->line[0] = (uint16_t)n;
        g->depth = 0.90f * u1;
        g->mix = u2;
        g->drive = p[3] > 0 ? 1.0f : 0.0f;
        g->rate = (float)NIMB_SRATE / (float)n;
        g->shape = 3u;
        g->tone = 0.0f;                /* clean digital path, no BBD roll-off */
        return;
    }

    if (g->family == MF_REVDLY) {
        /* DD-5 Mode 6 REVERSE: E.LEVEL is the wet share, F.BACK the reversed
         * regeneration and D.TIME the bounded input window.  The real pedal's
         * 2 s memory cannot fit sixteen instances in this pool, so the window
         * is deliberately short; no TEMPO/BPM value is persisted. */
        /* Two equal blocks must fit the shared 2,048-sample bank, so the
         * bounded window tops out at 1,024 samples (32 ms) per pass. */
        g->line[0] = (uint16_t)(((64u + (uint32_t)(u2 * 8700.0f)) * NIMB_SRATE) / 44100u);
        g->depth = 0.82f * u1;
        g->mix = u0;
        g->rate = (float)NIMB_SRATE / (float)g->line[0];
        g->shape = 3u;
        g->tone = 0.0f;                /* clean digital path, no BBD roll-off */
        return;
    }

    if (g->family == MF_SLICE) {
        /* SL-2: TYPE(8) x VARIATION(11) pattern data (process tables),
         * ATTACK ramp, DUTY width, BALANCE mix, TEMPO knob = BPM 40-300
         * (tap flag removed: the knob IS the tempo now, no double scaling). */
        g->rate = (40.0f + 260.0f * u5) / 240.0f;   /* 16 steps per 4 beats */
        g->stages = 16u;
        g->shape = (uint8_t)(u0 * 7.99f);
        g->d[0] = u1 * 10.99f;
        g->depth = 0.15f + 0.70f * u3;
        g->extra = 0.05f + 0.85f * u2;
        g->mix = u4;
        return;
    }

    if (g->family == MF_SWELL) {
        /* SG-1: SENS sets the normalised trigger threshold (a[0]; clockwise =
         * more sensitive = lower threshold), ATTACK sets the swell time
         * constant (a[1], tau 20 ms..0.7 s). */
        g->drive = u0;
        g->rate = 0.002f + 0.060f * u1;
        g->a[0] = 0.008f + 0.28f * (1.0f - u0);
        g->a[1] = op1_a(1.0f / ((0.02f + u1 * u1 * 0.68f) * 6.2831853f));
        g->mix = 1.0f;
        return;
    }

    if (g->family == MF_WATER) {
        /* Shallow Water (K-Field): the BBD clock phase walks to stepped
         * pseudo-random targets (RATE sets the step rate); DAMP slews that
         * modulation CV (a[0] is the slew coefficient -- more DAMP, slower
         * CV, not an output low-pass); LPG is a normalised envelope opening
         * the wet path.  Base delay is a few dozen ms class: line[0] is
         * 300..640 samples at NIMB_SRATE (9..20 ms), DEPTH sets the walk. */
        g->line[0] = (uint16_t)((300.0f + u2 * 340.0f) * ((float)NIMB_SRATE / 32000.0f));
        g->rate = 0.3f + 14.7f * u0;
        g->depth = 0.15f + 0.65f * u2;
        g->tone = u1;
        g->drive = 0.10f + 0.90f * u3;
        g->mix = u4;
        g->extra = 0.35f + 0.65f * u5;
        g->shape = 3u;
        g->a[0] = op1_a(30.0f * fm_exp2f(-u1 * 4.0f));
        g->c[0] = op1_a(3200.0f);   /* fixed BBD-ish output bandwidth */
        return;
    }

    if (g->family == MF_AUTOWAH) {
        /* Mu-Tron III: MODE(p0) LP/BP/HP tap, PEAK(p1) resonance, GAIN(p2)
         * detector drive (knee c[1]), RANGE(p3) sweep span (extra), DRIVE(p4)
         * envelope up/down (shape: 1=up, 0=down).  AW-2: RATE(p0) is the LFO,
         * DEPTH(p1) blends LFO into the sweep, MANUAL(p2) is the centre
         * frequency (extra, Hz), SENS(p3) the detector knee (c[1]). */
        if (type == NIMB_FX_AW2) {
            g->tone = 0.5f;
            g->drive = u3;
            g->rate = 0.1f * fm_exp2f(u0 * 6.907f);
            g->depth = u1;
            g->extra = 100.0f * fm_exp2f(u2 * 4.9f);
            g->c[0] = 0.75f;
            g->c[1] = 1800.0f * fm_exp2f(-u3 * 3.0f);
            g->shape = 0u;
        } else {
            g->tone = p[0] < 0 ? 0.0f : p[0] > 0 ? 1.0f : 0.5f;
            g->drive = u2;
            g->rate = 0.25f;
            g->depth = 0.0f;
            g->c[0] = 0.25f + 0.70f * u1;
            g->c[1] = 1800.0f * fm_exp2f(-(u2 - 0.5f) * 3.5f);
            g->extra = p[3] > 0 ? 2600.0f : 1400.0f;
            g->shape = p[4] > 0 ? 1u : 0u;
        }
        g->mix = 1.0f;
        return;
    }

    if (g->family == MF_GRAN) {
        /* SIZE sets the grain window (64..1764 samples at NIMB_SRATE),
         * SPREAD how far behind the write head grains may start, PITCH the
         * playback rate (0.25x..4x, centre 1), LEVEL the wet share and DAMP
         * the wet low-pass.  Feedback is fixed: the cloud must recirculate
         * to become a tail, and a level knob already governs audibility. */
        g->line[0] = (uint16_t)((64.0f + u0 * u0 * 1700.0f) * ((float)NIMB_SRATE / 32000.0f));
        if (g->line[0] > 2700u) g->line[0] = 2700u;
        g->a[0] = (300.0f + u1 * 2300.0f) * ((float)NIMB_SRATE / 32000.0f);
        g->depth = fm_exp2f((u2 - 0.5f) * 4.0f);
        g->mix = 0.15f + 0.85f * u3;
        g->c[0] = op1_a(500.0f + 14500.0f * u4);
        g->extra = 0.35f;
        g->rate = 0.0f;
        return;
    }

    if (g->family == MF_MODFLT) {
        /* RATE is exponential (0.05..20 Hz at the ends), FREQ the sweep
         * centre (60 Hz..6 kHz), RESO the band feedback, LEVEL the wet
         * share and MODE the LP/BP/HP switch (stored, sign-coded). */
        g->rate = 0.05f * fm_exp2f(u0 * 8.64f);
        g->depth = u1;
        g->a[0] = 60.0f * fm_exp2f(u2 * 6.64f);
        g->a[1] = 0.15f + 0.80f * u3;
        g->mix = u4;
        g->shape = p[5] < 0 ? 0u : p[5] > 0 ? 2u : 1u;
        return;
    }

    if (g->family == MF_REVERB) {
        reverb_lines(type, g->line, g->a, g->b);
        if (type >= NIMB_FX_RV6HALL && type <= NIMB_FX_RV6DYN) {
            /* TIME, TONE, E.LEVEL */
            g->extra = 0.94f + 0.055f * u0;
            g->tone = u1; g->mix = u2; g->stages = 4u;
        } else if (type >= NIMB_FX_HOF2ROOM && type <= NIMB_FX_HOF2LOFI) {
            /* DECAY, TONE, LEVEL, PRE-DELAY */
            g->extra = 0.93f + 0.067f * u0;
            g->tone = u1; g->mix = u2; g->depth = (float)((int32_t)(16u + (uint32_t)(u3 * 4600.0f)));
        } else if (type >= NIMB_FX_CTXROOM && type <= NIMB_FX_CTXDELAY) {
            /* Context V1: BLEND, DELAY, DECAY, DAMPING */
            g->mix = u0; g->depth = 8.0f + u1 * 4600.0f;
            g->extra = 0.90f + 0.098f * u2;
            g->tone = 1.0f - u3; g->rate = 0.35f; g->drive = 1.0f;
            g->c[1] = 0.004f * fm_exp2f(-u2 * 3.5f);   /* gated release coeff from DECAY */
        } else if (type >= NIMB_FX_VZ63SPRING && type <= NIMB_FX_VZECHO) {
            /* MIX, DECAY, TIME, TONE, TRAILS */
            g->mix = u0; g->extra = 0.90f + 0.099f * u1;
            g->depth = 8.0f + u2 * 4600.0f; g->tone = u3;
            g->drive = p[4] > 0 ? 1.0f : 0.0f;   /* TRAILS is a real switch */
        } else if (type == NIMB_FX_RV7REV) {
            /* RV-7 TYPE=REVERSE: LEVEL, LIVELINESS, DECAY and the internal
             * TAILS switch.  LIVELINESS sets tail damping; DECAY sets both the
             * reverse-build window and comb regeneration. */
            g->mix = u0;
            g->tone = u1;
            g->extra = 0.90f + 0.099f * u2;
            g->drive = p[3] > 0 ? 1.0f : 0.0f;
            g->stages = 3u;
            /* The window occupies the fourth 512-sample bank; two halves of
             * at most 256 samples fit it and leave room for the crossfade. */
            g->depth = (300.0f + u2 * 20000.0f) * ((float)NIMB_SRATE / 44100.0f);
            if (g->depth > 22400.0f) g->depth = 22400.0f;
        } else if (type == NIMB_FX_F6G15) {
            /* DWELL, MIXER, TONE */
            g->extra = 0.90f + 0.099f * u0; g->mix = u1; g->tone = u2;
        } else if (type >= NIMB_FX_TSPRSHORT) {
            /* MIX, LEVEL, DWELL, TONE, TREM DEPTH, TREM RATE, TREM TYPE */
            g->mix = u0; g->drive = u1; g->extra = 0.90f + 0.099f * u2;
            g->tone = u3; g->depth = u4; g->rate = 0.1f * fm_exp2f(u5 * 6.644f);
            if (p[6] == 1) g->shape = 1;
            else if (p[6] == 2) g->shape = 3;
        }
        for (i = 0; i < 4u; i++) {
            g->a[i] *= g->extra;                    /* feedback survives only here */
            g->b[i] = 0.15f + 0.70f * g->b[i] * (1.0f - 0.6f * g->tone);
            g->c[i] = 1.0f - g->b[i];
        }
        if (type == NIMB_FX_RV6HALL || type == NIMB_FX_RV6PLATE ||
            type == NIMB_FX_HOF2HALL || type == NIMB_FX_HOF2PLATE || type == NIMB_FX_HOF2CHURCH ||
            type == NIMB_FX_CTXHALL || type == NIMB_FX_CTXCATH || type == NIMB_FX_CTXPLATE ||
            type == NIMB_FX_VZHALL || type == NIMB_FX_VZPLATE || type == NIMB_FX_VZCAVE)
            g->c[1] = fm_powf(g->extra, 3.5f);   /* FDN loop gain (RT-calibrated) */
        /* Per-mode voicing beyond line lengths: output diffuser coefficient
         * (g->d[0]), input-diffusion amount (g->d[1]) and tail read
         * modulation in samples (g->d[2]).  Springs diffuse hard at the
         * input (tank splash), caves/churches long at the output, MOD and
         * LOFI tails move. */
        g->d[0] = -0.68f; g->d[1] = 0.35f; g->d[2] = 0.0f;
        switch (type) {
        case NIMB_FX_RV6SPRING: case NIMB_FX_HOF2SPRING:
        case NIMB_FX_VZSPRING:
        case NIMB_FX_F6G15:
            g->d[0] = -0.25f; g->d[1] = 0.85f; g->d[2] = 16.0f; break;
        case NIMB_FX_VZ63SPRING:
            /* Verbzilla '63 Spring is the tighter, brighter Fender-style tank. */
            g->d[0] = -0.45f; g->d[1] = 0.65f; g->d[2] = 12.0f; break;
        case NIMB_FX_TSPRSHORT: case NIMB_FX_TSPRLONG:
            g->d[0] = -0.45f; g->d[1] = 0.70f; g->d[2] = 16.0f; break;
        case NIMB_FX_RV6PLATE: case NIMB_FX_HOF2PLATE:
        case NIMB_FX_CTXPLATE: case NIMB_FX_VZPLATE:
            g->d[0] = -0.55f; g->d[1] = 0.55f; break;
        case NIMB_FX_HOF2CHURCH: case NIMB_FX_CTXCATH: case NIMB_FX_VZCAVE:
            g->d[0] = -0.74f; g->d[1] = 0.25f; break;
        case NIMB_FX_RV6ROOM: case NIMB_FX_HOF2ROOM:
        case NIMB_FX_CTXROOM: case NIMB_FX_VZROOM:
            g->d[0] = -0.45f; g->d[1] = 0.20f; break;
        case NIMB_FX_VZTILE:
            g->d[0] = -0.35f; g->d[1] = 0.25f; break;
        case NIMB_FX_RV6MOD: case NIMB_FX_HOF2MOD:
            g->d[2] = 6.0f; break;
        case NIMB_FX_HOF2LOFI:
            g->d[0] = -0.30f; g->d[1] = 0.60f; g->d[2] = 4.0f; break;
        case NIMB_FX_VZOCTO:
            g->d[2] = 3.0f; break;
        default: break;
        }
    } else if (g->family == MF_PHASER) {
        if (type >= NIMB_FX_PH3_4 && type <= NIMB_FX_PH3_STEP) {
            /* RATE, DEPTH, RES; STAGE is the slot. */
            g->rate = 0.05f * fm_exp2f(u0 * 8.229f);
            g->depth = u1; g->tone = u2; g->mix = 0.72f;
            if (type == NIMB_FX_PH3_4) g->stages = 4u;
            else if (type == NIMB_FX_PH3_8) g->stages = 8u;
            else if (type == NIMB_FX_PH3_10) g->stages = 10u;
            else if (type == NIMB_FX_PH3_12) g->stages = 12u;
            else { g->stages = 10u; g->shape = type == NIMB_FX_PH3_FALL ? 2u :
                          type == NIMB_FX_PH3_RISE ? 1u : 3u; }
        } else if (type == NIMB_FX_UV1 || type == NIMB_FX_JHW3) {
            /* Uni-Vibe: lamp/LDR four-stage phaser with a sine lamp LFO and a
             * low, slow photocell sweep.  Chorus/Vibrato (UV-1) or VIBE
             * (JHW-3): chorus mixes dry, vibrato is wet-only. */
            g->rate = type == NIMB_FX_UV1 ? 0.05f * fm_exp2f(u0 * 6.644f) : 0.1f * fm_exp2f(u0 * 6.644f);
            g->stages = 4u;
            g->drive = u1;   /* VOLUME/LEVEL (was dead) */
            g->depth = u2; g->tone = 0.08f; g->shape = 4u;
            /* UV-1 photocells sweep lower/wider and lamp slower than the
             * modern JHW-3, so the two voices differ even at centre. */
            g->a[0] = type == NIMB_FX_UV1 ? 70.0f : 160.0f;
            g->a[1] = type == NIMB_FX_UV1 ? 3.4f : 3.0f;
            g->mix = p[3] > 0 ? 0.85f : 0.55f;
        } else if (type == NIMB_FX_L6_BARBER) {
            /* Barber Pole: continuously rotating phaser; UP/DWN/ST is the
             * direction switch, FDBK the stored feedback. */
            g->rate = 0.1f * fm_exp2f(u0 * 6.644f); g->stages = 8u;
            g->depth = 0.8f; g->tone = u1; g->mix = u3;
            g->shape = p[2] > 120 ? 5u : p[2] < 0 ? 1u : p[2] > 0 ? 2u : 0u;   /* ST (top of throw) freezes */
            g->a[0] = 150.0f; g->a[1] = 5.0f;
        } else if (type == NIMB_FX_SMALLSTONE) {
            /* Current two-control reissue: COLOR raises the feedback/resonance.
             * Its four stages sweep low and warm compared with the PH-3. */
            g->rate = 0.05f * fm_exp2f(u0 * 7.912f); g->stages = 4u;
            g->depth = 0.55f + 0.35f * u1; g->tone = 0.18f + 0.55f * u1;
            g->mix = 0.72f;
            g->a[0] = 220.0f; g->a[1] = 4.2f;
        } else if (type == NIMB_FX_PH2) {
            /* Twelve-stage analogue phaser; MODE I/II is a stored switch. */
            g->rate = 0.05f * fm_exp2f(u0 * 8.644f); g->stages = 12u;
            g->depth = u1; g->tone = u2; g->mix = 0.75f;
            g->shape = 0u;   /* MODE I/II is a voicing switch, not a saw LFO */
            if (p[3] > 0) { g->a[0] = 90.0f; g->a[1] = 6.4f; }
            else { g->a[0] = 110.0f; g->a[1] = 5.8f; }
        } else {
            g->rate = type == NIMB_FX_PH45 ? 0.1f * fm_exp2f(u0 * 6.321f) : 0.1f * fm_exp2f(u0 * 6.907f);
            g->stages = type == NIMB_FX_PH45 ? 2u : 6u;   /* PH-100 hardware is 6 stages */
            if (type == NIMB_FX_PH100) {
                /* INTENSITY is a 4-position switch (waveform+depth presets),
                 * not a continuous depth/mix scaling. */
                static const float idepth[4] = { 0.35f, 0.55f, 0.75f, 0.95f };
                uint32_t stp = (uint32_t)(u1 * 3.99f);
                g->depth = idepth[stp];
                g->shape = (uint8_t)stp;
            } else g->depth = 0.85f;
            g->tone = 0.2f; g->mix = 0.70f;
            g->a[0] = type == NIMB_FX_PH45 ? 350.0f : 240.0f;
            g->a[1] = type == NIMB_FX_PH45 ? 3.6f : 4.6f;
        }
    } else if (g->family == MF_DELAY) {
        /* Per-model BBD voice: g->line[0] base age in samples, g->extra
         * feedback (regen saturates in the loop past 0.4, as on a resonant
         * flanger), g->c[0] LFO sweep width in samples, g->tone output
         * low-pass colour, g->a[]/g->b[] per-voice depth/offset for the
         * multi-tap chorus models.  BF-3 MANUAL recentres the sweep. */
        g->line[0] = 700u;
        g->depth = 0.5f; g->rate = 1.0f; g->mix = 0.5f; g->tone = 0.5f;
        g->extra = 0.15f; g->c[0] = 220.0f; g->drive = 0.0f;
        g->stages = 1u;
        if (type >= NIMB_FX_BF3_STD && type <= NIMB_FX_BF3_GATEPAN) {
            /* RATE, DEPTH, RES, MANUAL */
            g->rate = 0.1f * fm_exp2f(u0 * 6.644f); g->depth = u1;
            g->drive = u3 - 0.5f; g->mix = 0.55f;
            g->extra = 0.15f + 0.55f * u2; g->tone = 0.55f; g->c[0] = 35.0f;
            g->line[0] = 260u;
            if (type == NIMB_FX_BF3_ULTRA) {
                g->depth *= 1.3f; g->line[0] = 170u;
                g->extra = 0.30f + 0.50f * u2; g->c[0] = 45.0f; g->tone = 0.60f;
            }
            if (type == NIMB_FX_BF3_GATEPAN) {
                g->shape = 3; g->line[0] = 320u;
                g->extra = 0.20f + 0.35f * u2; g->c[0] = 40.0f; g->tone = 0.50f;
            }
        } else if (type >= NIMB_FX_L6_BARBER && type <= NIMB_FX_L6_DIM) {
            if (type == NIMB_FX_L6_TRICHR) {
                /* Three voices, one depth knob each (DEPTH 1/2/3). */
                g->rate = 0.1f * fm_exp2f(u0 * 6.644f); g->depth = (u1 + u2 + u3) / 3.0f;
                g->stages = 3u; g->mix = u4;
                g->a[0] = u1; g->a[1] = u2; g->a[2] = u3;
                g->b[0] = 0.0f; g->b[1] = 60.0f; g->b[2] = -50.0f;
                g->line[0] = 760u; g->extra = 0.0f; g->c[0] = 90.0f; g->tone = 0.35f;
            } else if (type == NIMB_FX_L6_ROTDUM || type == NIMB_FX_L6_ROTHRN) {
                /* Rotary drum/horn: pitch wobble plus the amplitude pulse of
                 * the rotating speaker (applied in the process). */
                g->rate = 0.1f * fm_exp2f(u0 * 6.644f); g->depth = u1;
                /* Drum stays in the darker half of the tone range, horn in
                 * the brighter half: both TONE knobs live, and the two
                 * voices differ even at centre settings. */
                g->tone = type == NIMB_FX_L6_ROTHRN ? 0.45f + 0.55f * u2
                                                    : 0.15f + 0.45f * u2;
                g->drive = 0.5f + 0.5f * u3; g->mix = u4;
                g->c[1] = u2;   /* ROTHRN: HORN DEPTH drives AM depth in process */
                g->line[0] = 345u; g->extra = 0.05f;
                g->c[0] = 110.0f;
            } else if (type == NIMB_FX_L6_DIM) {
                /* Four switches select stage routes; stored, never split.
                 * No RATE control exists on the Dimension: fixed slow drift. */
                {
                    uint32_t pc = (uint32_t)((p[0] > 0) + (p[1] > 0) + (p[2] > 0) + (p[3] > 0));
                    g->stages = pc > 4u ? 4u : pc ? pc : 1u;   /* switches pick taps; <=4 voices ever run */
                }
                g->mix = u4; g->depth = 0.55f; g->rate = 0.6f;
                g->a[0] = 0.55f; g->a[1] = 0.85f; g->a[2] = 0.35f; g->a[3] = 0.65f;
                g->b[0] = 0.0f; g->b[1] = 90.0f; g->b[2] = -70.0f; g->b[3] = 140.0f;
                g->line[0] = 414u; g->extra = 0.0f; g->c[0] = 50.0f; g->tone = 0.30f;
            }
        } else if (type == NIMB_FX_CE2) {
            /* CE-2: ~6 ms BBD centre (line is pre-320/441-scale: 276->200
             * samples = 6.25 ms), +-40-sample sweep, no regeneration. */
            g->rate = 0.1f * fm_exp2f(u0 * 6.644f); g->depth = u1; g->mix = 0.45f;
            g->line[0] = 276u; g->extra = 0.0f; g->c[0] = 40.0f; g->tone = 0.35f;
        } else if (type == NIMB_FX_DEM) {
            /* Electric Mistress, correctly mapped: COLOR(p0) = feedback,
             * RANGE(p1) = base delay (the frozen-comb tune), RATE(p2) = LFO
             * rate, FILTER MATRIX(p3) = freeze the sweep at RANGE.  Depth
             * is fixed by the circuit's clock swing. */
            g->tone = 0.5f; g->rate = 0.05f * fm_exp2f(u2 * 7.912f); g->depth = 0.55f;
            g->shape = p[3] > 0 ? 1u : 0u; g->mix = 0.60f;
            g->line[0] = (uint16_t)(44u + (uint32_t)(u1 * 397u));
            g->extra = 0.10f + 0.75f * u0; g->c[0] = 45.0f;
        } else if (type == NIMB_FX_CE5) {
            /* CE-5: HIGH FILTER(p3) is the wet LP (tone->c[3] at config tail),
             * LOW FILTER(p4) the wet HP (c[1]).  E.LEVEL(p0) is additive wet. */
            g->drive = u0; g->rate = 0.1f * fm_exp2f(u1 * 6.644f); g->depth = u2;
            g->tone = u3; g->c[1] = op1_a(40.0f + 460.0f * u4); g->mix = 0.5f;
            g->line[0] = 276u; g->extra = 0.0f; g->c[0] = 40.0f;
        } else if (type == NIMB_FX_CE1) {
            /* INPUT SENSITIVITY, LEVEL CONTROL, CHORUS INTENSITY, VIBRATO
             * DEPTH, VIBRATO RATE and CHORUS/VIBRATO are the six real knobs.
             * Centres are the CE-1's ~2.8 ms BBD (line 124 -> 90 samples),
             * swings +-45/+-35 samples -- the old 17-22 ms / +-260 settings
             * deviated +-180..330 cents where the hardware moves +-25..60. */
            g->drive = (0.35f + 0.65f * u1) * (0.80f + 0.40f * u0);
            g->tone = 0.42f;
            if (p[5] > 0) {
                g->rate = 0.1f * fm_exp2f(u4 * 6.644f); g->depth = u3; g->mix = 0.82f;
                g->shape = 1u;   /* vibrato position: wet-only in process */
                g->line[0] = 124u; g->extra = 0.0f; g->c[0] = 35.0f;
            } else {
                g->rate = 0.1f * fm_exp2f(u2 * 5.910f); g->depth = 0.35f + 0.65f * u2; g->mix = 0.55f;
                g->shape = 0u;
                g->line[0] = 124u; g->extra = 0.06f; g->c[0] = 45.0f;
            }
        } else {
            /* VB-2W: ~4 ms centre (line 179 -> 130 samples), +-60 sweep.
             * RISE TIME(p2) is now the depth-envelope attack (c[2]); the
             * output is wet-only in process.  MODE(p3) latch/unlatch is a
             * footswitch function the insert cannot express -- stored only. */
            g->rate = 0.05f * fm_exp2f(u0 * 7.644f); g->depth = u1;
            g->drive = 0.4f + 0.6f * u2;
            g->c[2] = op1_a(1.0f / ((0.05f + u2 * u2 * 1.95f) * 6.2831853f));
            g->shape = type == NIMB_FX_VB2CUS ? 1u : 0u;
            g->mix = p[3] == 0 ? 0.55f : 0.45f;
            g->line[0] = 179u; g->extra = 0.0f; g->c[0] = 60.0f; g->tone = 0.60f;
        }
    } else if (g->family == MF_RING) {
        if (type == NIMB_FX_L6_RING) {
            /* SPEED, DEPTH, SHAPE, AM/FM SELECT, MIX.  The internal DEPTH
             * control sets the carrier; SPEED remains the LFO. */
            g->c[0] = 40.0f + 1960.0f * u1;
            g->rate = 0.1f + 19.9f * u0;
            g->depth = 0.50f;                 /* fixed LFO amount */
            g->c[1] = u2;                     /* SHAPE: continuous sine->square carrier morph */
            g->tone = u3;                     /* AM/FM SELECT: continuous blend 0=AM, 1=FM */
            g->mix = u4;
        } else if (type == NIMB_FX_RM102) {
            /* Moog MF-102: FREQUENCY (LO 0.6-80 Hz / HI 30 Hz-4 kHz by LO-HI),
             * RATE is the internal LFO (0.1-25 Hz), LFO AMOUNT FM-sweeps the
             * carrier by up to +-3 octaves, SQUARE-SINE selects the LFO wave
             * (shape 6=square, 4=sine; the carrier itself stays sine). */
            g->c[0] = p[6] > 0 ? 30.0f * fm_exp2f(u0 * 7.06f) : 0.6f * fm_exp2f(u0 * 7.06f);
            g->rate = 0.1f * fm_exp2f(u1 * 7.97f);
            g->depth = u2;                    /* LFO AMOUNT */
            g->mix = u3; g->drive = u4;
            g->shape = p[5] > 0 ? 6u : 4u;
            g->tone = 0.0f;
        } else {
            /* VOLUME, MIX, LPF, FREQ, SQ/SI, HI/LO.  Randy's Revenge has no
             * LFO; its FREQ is the carrier and LPF is the tone control. */
            g->drive = u0; g->mix = u1; g->tone = u2 * 0.5f;
            g->c[0] = p[5] > 0 ? 18.0f + 2382.0f * u3 : 0.5f + 44.5f * u3;
            g->c[1] = op1_a(300.0f + 11400.0f * g->tone);   /* wet LPF (was stored, never read) */
            g->shape = p[4] > 0 ? 1u : 0u;
            g->rate = 0.0f; g->depth = 0.0f;
        }
    } else if (g->family == MF_COMP) {
        /* CS-3: LEVEL, TONE, ATTACK, SUSTAIN */
        g->drive = u0; g->tone = u1;
        g->rate = 0.2f + 49.8f * u2; g->depth = 0.1f + 4.9f * u3;
    } else if (g->family == MF_GATE) {
        /* NS-2: THRESHOLD sets the normalised detector threshold (a[1]),
         * DECAY the release tau 15..400 ms (a[0] release coefficient). */
        g->mode = type;
        g->drive = u0; g->rate = 0.02f + 0.98f * u1;
        g->a[1] = 0.001f + 0.15f * u0 * u0;
        g->a[0] = op1_a(1.0f / ((0.015f + u1 * u1 * 0.385f) * 6.2831853f));
        g->mix = 0.85f;
    } else if (g->family == MF_WAH) {
        /* GCB-95 SWEEP only; Q and range are fixed by the real inductor. */
        g->tone = u0; g->rate = 300.0f + 1400.0f * u0;
    } else if (g->family == MF_OCT) {
        /* OC-2: DIRECT LEVEL, OCT 1, OCT 2 */
        g->drive = u0; g->depth = u1; g->mix = u2;
    } else if (g->family == MF_FREQSH) {
        /* L6 FREQ SHIFTER: FREQ, UP/DWN/ST, MIX */
        g->rate = 20.0f + 980.0f * u0;
        g->shape = p[1] < 0 ? 1u : p[1] > 0 ? 2u : 0u;
        g->mix = u2;
    } else if (g->family == MF_TREM) {
        /* PN-2's PAN/TREM and TR2's WAVE are function switches, not slots. */
        if (type == NIMB_FX_L6_PATTERN) {
            /* Pattern Tremolo: SPEED cycles four stored step levels. */
            g->rate = 0.5f * fm_exp2f(u0 * 4.0f); g->stages = 4u;
            g->depth = 1.0f; g->mix = 1.0f;
            for (i = 0; i < 4u; i++) g->d[i] = ctl_u(p, i + 1u);
        } else {
            g->rate = type == NIMB_FX_PN2 ? 0.1f * fm_exp2f(u1 * 6.644f) : 0.1f * fm_exp2f(u0 * 6.907f);
            g->depth = type == NIMB_FX_PN2 ? u0 : u1;
            if (type == NIMB_FX_PN2) g->shape = p[2] > 0 ? 1u : 0u;
            else { g->shape = 0u; g->c[0] = u2; }   /* TR-2 WAVE: continuous tri->square morph */
            g->mix = 1.0f;
        }
    }
    /* Sample-count lengths above were written for 44.1 kHz: scale the
     * remaining ones (MF_DELAY base line, reverb pre-delay) to NIMB_SRATE
     * so the heard times stay the same. */
    if (g->family == MF_DELAY && g->line[0]) {
        uint32_t ln = ((uint32_t)g->line[0] * NIMB_SRATE) / 44100u;
        g->line[0] = (uint16_t)(ln < 16u ? 16u : ln);
    } else if (g->family == MF_REVERB && g->mode >= NIMB_FX_HOF2ROOM && g->mode <= NIMB_FX_VZECHO) {
        g->depth *= (float)NIMB_SRATE / 44100.0f;   /* pre-delay samples at NIMB_SRATE */
    }
    /* Output low-pass coefficients were recomputed per sample in process;
     * they depend only on the configured tone: cache the exact op1_a here.
     * (c[3] is unused by MF_DELAY; a[0] is unused by MF_COMP/MF_WAH.) */
    if (g->family == MF_DELAY)      g->c[3] = op1_a(1200.0f + 13800.0f * g->tone);
    else if (g->family == MF_COMP)  g->a[0] = op1_a(1800.0f + 11800.0f * g->tone);
    else if (g->family == MF_WAH)   g->a[0] = 80.0f * fm_exp2f(g->tone * 4.32f);   /* fc Hz: exp treadle law 80..1600 */
}

/* Shared 2-pole state-variable filter core for the wah/filter cluster
 * (MODFLT, Mu-Tron III, AW-2, Cry Baby).  States: d->lp (low-pass),
 * d->dc (band-pass).  tap: 0=LP, 1=BP, 2=HP.  The band state is soft-
 * saturated OTA-style so high resonance approaches self-oscillation
 * gracefully instead of exploding. */
static float svf2_tick(nimb_mod_state_t *d, float x, float fc, float reso, uint32_t tap)
{
    float F = 2.0f * fm_sinf(3.14159265f * fc / (float)NIMB_SRATE);
    float k, lp, hp, bp;
    if (F > 1.8f) F = 1.8f;
    else if (F < 0.01f) F = 0.01f;
    k = 2.0f * (1.0f - reso);
    if (k < 0.02f) k = 0.02f;
    else if (k > 2.0f) k = 2.0f;
    lp = d->lp + F * d->dc;
    hp = x - lp - k * d->dc;
    bp = d->dc + F * hp;
    bp = softclip(bp);
    d->lp = lp;
    d->dc = bp;
    return tap == 0u ? lp : tap == 2u ? hp : bp;
}

static float mod_lfo(const nimb_mod_cfg_t *g, nimb_mod_state_t *d)
{
    float ph = d->phase;
    if (g->shape == 5u) return 0.0f;                        /* frozen (Barber Pole ST) */
    if (g->shape == 6u) return ph < 0.5f ? -1.0f : 1.0f;   /* square (MF-102 LFO) */
    if (g->shape == 1u) return ph * 2.0f - 1.0f;
    if (g->shape == 2u) return 1.0f - ph * 2.0f;
    if (g->shape == 4u) return fm_sinf(2.0f * (float)FM_PI * ph);   /* sine (Uni-Vibe lamp) */
    if (g->shape == 3u) return ph < 0.25f ? -1.0f :
                                 ph < 0.50f ? 0.0f :
                                 ph < 0.75f ? 1.0f : 0.0f;
    return ph < 0.5f ? 4.0f * ph - 1.0f : 3.0f - 4.0f * ph;
}

static void mod_tick(nimb_mod_cfg_t *g, nimb_mod_state_t *d)
{
    d->phase += g->rate / (float)NIMB_SRATE;
    while (d->phase >= 1.0f) d->phase -= 1.0f;
    if (g->family != MF_FREQSH && g->family != MF_RING) {   /* these own phase2 as carrier */
        d->phase2 += (g->rate * 0.498f) / (float)NIMB_SRATE;
        while (d->phase2 >= 1.0f) d->phase2 -= 1.0f;
    }
}

static int16_t *mod_bank(nimb_fx_state_t *f)
{
    return f->bank_ptr;
}

static float mod_read(nimb_fx_state_t *f, uint32_t off, uint32_t idx)
{
    uint32_t v = off + idx;
    if (!f->bank_ptr || !f->len) return 0.0f;
    if (v >= f->len) v %= f->len;   /* callers stay below 2*len; % is the cold path */
    return (float)f->bank_ptr[v];
}

static void mod_write(nimb_fx_state_t *f, uint32_t c, uint32_t off, uint32_t idx,
                      float v, float *qerr)
{
    uint32_t at = off + idx;
    if (!f->bank_ptr || !f->len) return;
    if (at >= f->len) at %= f->len;
    f->bank_ptr[at] = q15_quant(v, qerr, c);
}

/* Fractional read at a given age behind the write head of a circular line.
 * Modulated delays must be read relative to the moving write pointer;
 * an absolute tap would sawtooth in age as the write head circles. */
static float mod_read_age_len(nimb_fx_state_t *f, uint32_t len, float age)
{
    uint32_t a0, w, i0, i1;
    float frac;
    if (!len || !mod_bank(f)) return 0.0f;
    if (age < 1.0f) age = 1.0f;
    else if (age > (float)len - 1.0f) age = (float)len - 1.0f;
    a0 = (uint32_t)age;
    frac = age - (float)a0;
    /* f->w is maintained below NIMB_MOD_SAMPLES by every writer, so for the
     * common full-bank length no division remains; i1 is one sample older
     * than i0.  All equivalent to the % forms for the clamped ranges. */
    w = f->w;
    if (w >= len) w %= len;
    i0 = w + len - a0;
    if (i0 >= len) i0 -= len;
    i1 = i0 == 0u ? len - 1u : i0 - 1u;
    return mod_read(f, 0, i0) * (1.0f - frac) + mod_read(f, 0, i1) * frac;
}

/* Fractional read at an age behind a write head in a bank sub-region
 * (shimmer pitch shifter).  wpos is the current write index in-region. */
static float ps_read_age(nimb_fx_state_t *f, uint32_t off, uint32_t len, uint32_t wpos, float age)
{
    uint32_t a0, i0, i1;
    float frac;
    if (!f->bank_ptr || !len) return 0.0f;
    if (age < 1.0f) age = 1.0f;
    else if (age > (float)len - 1.0f) age = (float)len - 1.0f;
    a0 = (uint32_t)age;
    frac = age - (float)a0;
    i0 = (wpos + len - a0) % len;
    i1 = i0 == 0u ? len - 1u : i0 - 1u;
    return mod_read(f, off, i0) * (1.0f - frac) + mod_read(f, off, i1) * frac;
}

static float mod_process(uint32_t c, uint32_t s, float x, uint32_t side)
{
    nimb_mod_cfg_t *g = &mcfg[c][s];
    nimb_mod_state_t *d = &mst[side][c][s];
    nimb_fx_state_t *f = &fx[side][c][s];
    float lfo, y, wet;
    uint32_t i, off, idx;

    if (g->family == MF_NONE) return x;
    mod_tick(g, d);
    lfo = mod_lfo(g, d);

    if (g->family == MF_SLICE) {
        /* SL-2 pattern gates: 16-step level tables per TYPE (Single/Dual/
         * Tremolo/Harmonic/SFX families from the hardware), VARIATION
         * rotates (and reverses at the top end) the pattern.  Dual types
         * interleave a second pattern half a cycle offset; Harmonic adds
         * a resonant blip on accented steps. */
        static const uint8_t PAT[8][16] = {
            { 127,0,0,0, 90,0,0,0, 127,0,0,0, 90,0,60,0 },
            { 127,0,40,0, 0,0,127,0, 60,0,0,40, 127,0,0,0 },
            { 127,50,0,50, 110,50,0,50, 127,50,0,50, 110,50,80,50 },
            { 90,127,50,0, 50,127,90,0, 90,127,50,0, 110,127,60,0 },
            { 30,55,80,105, 127,105,80,55, 30,55,80,105, 127,105,80,55 },
            { 127,0,127,60, 0,90,0,127, 80,0,127,0, 60,90,0,0 },
            { 127,0,30,110, 0,60,0,127, 40,0,100,0, 127,70,0,50 },
            { 60,127,0,0, 110,40,127,0, 0,90,50,127, 70,0,127,30 },
        };
        uint32_t steps = 16u;
        float pos = d->phase * (float)steps;
        uint32_t step = (uint32_t)pos;
        float phase = pos - (float)step;
        uint32_t var = (uint32_t)(g->d[0] + 0.5f);
        uint32_t si, lvl;
        float gate, tgt;
        if (step >= steps) step = steps - 1u;
        si = (step + var) % 16u;
        if (var >= 8u) si = (var - step) % 16u;
        if (side == 1u && (g->shape == 2u || g->shape == 3u)) si = (si + 8u) % 16u;   /* Dual: offset path on R */
        lvl = PAT[g->shape & 7u][si];
        if (phase < g->depth) {
            tgt = (float)lvl / 127.0f;
            if (g->shape == 2u || g->shape == 3u) {
                /* Dual: second pattern half a cycle later owns the back
                 * half of each on-window. */
                uint32_t si2 = (step + 8u + var) % 16u;
                if (phase > g->depth * 0.5f) tgt = (float)PAT[g->shape & 7u][si2] / 127.0f;
            }
        } else tgt = 0.0f;
        gate = tgt;
        d->gate += (0.02f + 0.55f * g->extra) * (gate - d->gate);
        y = x * d->gate;
        if (g->shape == 5u && lvl > 100u && phase < g->depth) {
            /* Harmonic accent blip: resonant band edge on loud steps. */
            float kk = op1_a(900.0f);
            d->lp += kk * (x - d->lp);
            y += 0.35f * (x - d->lp) * d->gate;
        }
        return x + g->mix * (y - x);
    }

    if (g->family == MF_SWELL) {
        /* SG-1 state machine (normalised envelope): a threshold crossing
         * latches a swell (tau from ATTACK); the gate then holds open while
         * the envelope stays above a quarter of threshold, and only rearms
         * after decaying below it -- the pedal's characteristic double-
         * trigger leak.  Floor is near-silence, not the old always-open. */
        float a = fm_fabsf(x) * (1.0f / 32768.0f);
        float tgt, coeff;
        d->env += (a > d->env ? 0.30f : 0.004f) * (a - d->env);
        if (!d->w[0] && d->env > g->a[0]) d->w[0] = 1u;
        else if (d->w[0] == 1u && d->gate > 0.95f) d->w[0] = 2u;
        else if (d->w[0] == 2u && d->env < g->a[0] * 0.25f) d->w[0] = 0u;
        tgt = d->w[0] ? 1.0f : 0.0f;
        coeff = tgt > d->gate ? g->a[1] : 0.0004f;
        d->gate += coeff * (tgt - d->gate);
        return x * (0.015f + 0.985f * d->gate);
    }

    if (g->family == MF_WATER) {
        /* Shallow Water (K-Field): stepped random targets (d->last) at the
         * RATE interval, slewed by DAMP into the delay-time CV (d->gate);
         * LPG opens the wet path from a normalised envelope (d->hp).  The
         * old code re-randomised every sample (per-sample jitter) and made
         * the wet term quadratic in Q15 units; both are gone. */
        uint32_t n = g->line[0] ? (uint32_t)g->line[0] : 480u;
        float pos, dl, wetn;
        if (!mod_bank(f)) return x;
        if (!d->w[1]) {
            uint32_t iv = (uint32_t)((float)NIMB_SRATE / (g->rate > 0.05f ? g->rate : 0.05f));
            iv = iv / 2u + (chan_rnd(c) % (iv + 1u));
            d->w[1] = (uint16_t)(iv > 60000u ? 60000u : iv);
            d->last = ((float)((int32_t)(chan_rnd(c) >> 16) - 32768) / 32768.0f) * g->depth;
        } else d->w[1]--;
        d->gate += g->a[0] * (d->last - d->gate);
        pos = (float)n * 0.5f + d->gate * (float)n * 0.16f;
        dl = mod_read_age_len(f, n, pos);
        d->lp += g->c[0] * (dl - d->lp);
        d->hp += 0.05f * (fm_fabsf(d->lp) * (1.0f / 32768.0f) - d->hp);
        mod_write(f, c, 0, f->w % n, x + 0.08f * d->lp, &f->qerr);
        f->w = (uint16_t)((f->w + 1u) % n);
        wetn = d->hp * g->drive;
        if (wetn > 1.5f) wetn = 1.5f;
        return (x + g->mix * (d->lp * wetn - x)) * (0.35f + 0.65f * g->extra);
    }

    if (g->family == MF_AUTOWAH) {
        /* Envelope -> cutoff through the shared 2-pole SVF core.  AW-2:
         * MANUAL is the centre, SENS the detector knee, RATE the LFO and
         * DEPTH blends LFO sweep against envelope sweep.  Mu-Tron III:
         * PEAK sets resonance (c[0]), GAIN the detector knee (c[1]),
         * DRIVE the up/down direction (shape). */
        float a = fm_fabsf(x);
        float fc, en, y2;
        uint32_t tap;
        d->env += (a > d->env ? (g->mode == NIMB_FX_AW2 ? 0.30f : g->rate) : 0.0025f) * (a - d->env);
        en = d->env / (d->env + g->c[1]);
        if (g->mode == NIMB_FX_AW2) {
            float sweep = en * 0.65f + (0.5f + 0.5f * lfo) * g->depth * 0.70f;
            fc = g->extra * fm_exp2f((sweep - 0.45f) * 2.2f);
            tap = 1u;
        } else {
            if (!g->shape) en = 1.0f - en;
            fc = 120.0f + g->extra * (0.18f + 0.82f * en);
            tap = g->tone < 0.25f ? 0u : g->tone > 0.75f ? 2u : 1u;
        }
        if (fc > 7000.0f) fc = 7000.0f;
        else if (fc < 40.0f) fc = 40.0f;
        y2 = svf2_tick(d, x, fc, g->c[0], tap);
        return x + g->mix * (y2 - x);
    }

    if (g->family == MF_PHASER) {
        /* Per-model sweep floor/span (g->a[0]/g->a[1], PH-3 defaults when
         * unset); DEPTH scales the LFO throw as well as the wet share, and
         * PH-3 STEP quantises the sweep to eight held positions. */
        float lo = g->a[0] > 0.0f ? g->a[0] : 180.0f;
        float span = g->a[1] > 0.0f ? g->a[1] : 5.4f;
        float lf = lfo * g->depth;   /* DEPTH is sweep width only */
        if (g->mode == NIMB_FX_UV1 || g->mode == NIMB_FX_JHW3) {
            /* Lamp+LDR lag: asymmetric smoothing of the sine LFO. */
            d->dc += (lf > d->dc ? 0.0018f : 0.006f) * (lf - d->dc);
            lf = d->dc;
        }
        if (g->mode == NIMB_FX_PH3_STEP) {
            uint32_t q = (uint32_t)((0.5f + 0.5f * lf) * 8.0f);
            if (q > 7u) q = 7u;
            lf = (((float)q + 0.5f) / 8.0f) * 2.0f - 1.0f;
        }
        if ((d->phase2 - g->rate * 0.0f) >= 0.0f && ((uint32_t)(d->phase * 64.0f) % 8u) == 0u) {
            float smooth = g->mode == NIMB_FX_PH3_STEP ? 1.0f : 0.25f;
            for (i = 0; i < g->stages && i < 12u; i++) {
                /* Higher stage counts stagger wider, so 8/10/12-stage sweeps
                 * notch at audibly different densities, not just deeper.
                 * Uni-Vibe stages stagger wildly (Keen's cap ratios). */
                float stag, fc, a;
                if (g->mode == NIMB_FX_UV1 || g->mode == NIMB_FX_JHW3) {
                    static const float uoff[4] = { -1.7f, -0.5f, 0.6f, 1.8f };
                    stag = uoff[i & 3u];
                } else stag = ((float)i - 0.5f * (float)g->stages) * (g->stages > 6u ? 0.18f : 0.12f);
                fc = lo * fm_exp2f((0.18f + 0.72f * (0.5f + 0.5f * lf)) * span + stag);
                a = phase_ap_a(fc);   /* RES is feedback (below), not a coefficient scale */
                d->ap[i] += smooth * (a - d->ap[i]);
            }
        }
        y = x + g->tone * 0.50f * d->last;   /* RES: signal feedback around the chain */
        for (i = 0; i < g->stages && i < 12u; i++)
            y = ap1_run(&d->apz[i], d->ap[i], y);
        d->last = y;
        /* Mix is the designed ratio per unit, not a depth side-effect:
         * full notches at ~50/50 for the MXR/EHX one-knob units. */
        wet = 0.5f;
        if (g->mode >= NIMB_FX_PH3_4 && g->mode <= NIMB_FX_PH3_STEP) wet = g->mix;
        else if (g->mode == NIMB_FX_L6_BARBER) wet = g->mix;   /* MIX knob (was dead) */
        else if (g->mode == NIMB_FX_PH2) wet = g->mix;
        else if (g->mode == NIMB_FX_UV1 || g->mode == NIMB_FX_JHW3)
            wet = g->mix > 0.8f ? 0.92f : 0.5f;   /* chorus 50/50, vibrato wet-only */
        y = (1.0f - wet) * x + wet * y;
        if (g->mode == NIMB_FX_UV1 || g->mode == NIMB_FX_JHW3)
            y *= 0.35f + 1.3f * g->drive;   /* VOLUME/LEVEL (was dead) */
        return y;
    }

    if (g->family == MF_GLT) {
        uint32_t n = g->line[0] ? (uint32_t)g->line[0] : NIMB_DD8_SAMPLES;
        float gate, put;
        if (!mod_bank(f)) return x;
        idx = f->w % n;
        y = mod_read(f, 0, idx);
        /* The insert has no held footswitch event, so GLT retriggers
         * continuously: the first quarter of each TIME period captures the
         * input and the rest replays it at FEEDBACK depth. */
        {
            /* Capture re-arms on input transients and on strikes (the
             * held-footswitch gesture, approximated by envelope + inject
             * triggers): a fresh attack restarts the capture quarter
             * phase-aligned to the hit. */
            float an = fm_fabsf(x);
            if (inj_env[c] > 0.6f && d->phase > 0.25f) d->phase = 0.0f;
            if (an > 6000.0f && d->env < 3000.0f) d->phase = 0.0f;
            d->env = an > d->env ? an : d->env * 0.999f;
        }
        gate = d->phase < 0.25f ? 1.0f : 0.0f;
        put = gate * x + g->depth * y;
        mod_write(f, c, 0, idx, put, &f->qerr);
        if (++f->w >= n) f->w = 0;
        wet = g->mix;
        return x + wet * y;   /* E.LEVEL additive over unity dry */
    }

    if (g->family == MF_REVDLY) {
        /* DD-5 REVERSE needs a block played backwards while the next block is
         * recorded.  Two half banks alternate; a short crossfade joins one
         * reverse pass to the next.  F.BACK feeds the reversed result into the
         * block being recorded instead of inventing a tempo clock. */
        uint32_t n = g->line[0] ? (uint32_t)g->line[0] : 256u;
        uint32_t play_off, rec_off;
        float edge, y2;
        if (!mod_bank(f)) return x;
        if (!d->init) {
            mod_write(f, c, 0, d->w[0], x, &f->qerr);
            d->w[0]++;
            if (d->w[0] >= n) {
                d->w[0] = 0u;
                d->w[1] = 1u;           /* next pass: record B, play A */
                d->w[2] = n - 1u;
                d->init = 1u;
            }
            return x;                   /* dry only while the first block fills */
        }
        play_off = d->w[1] ? 0u : n;
        rec_off = d->w[1] ? n : 0u;
        y = mod_read(f, play_off, d->w[2]);
        edge = d->w[2] < n - 1u - d->w[2] ? d->w[2] : (n - 1u - d->w[2]);
        if (edge > 32u) edge = 32u;
        y2 = y * ((float)edge / 32.0f) + d->last * (1.0f - (float)edge / 32.0f);
        d->lp += 0.18f * (y2 - d->lp);
        d->last = y2;
        mod_write(f, c, rec_off, d->w[0], x + g->depth * y2, &f->qerr);
        d->w[0]++;
        if (d->w[2] == 0u) {
            d->w[2] = n - 1u;
            d->w[1] ^= 1u;
            d->w[0] = 0u;
        } else d->w[2]--;
        wet = g->mix;
        return x + wet * d->lp;   /* DD-5 reverse never kills dry (DD-6+ does) */
    }

    if (g->family == MF_DELAY) {
        /* Per-model BBD voice: base age + optional MANUAL recentre (BF-3),
         * per-voice depth/offset taps (Tri-Chorus, Dimension), sweep width
         * in samples, one-pole output colour from TONE, and regeneration
         * that saturates in the loop past 0.4 (flanger resonance).  Rotary
         * models add the speaker's amplitude pulse on the wet path. */
        float base = g->line[0] ? (float)g->line[0] : (float)NIMB_MOD_SAMPLES * 0.5f;
        float sweep = g->c[0] > 0.0f ? g->c[0] : 220.0f;
        float moff = (g->mode >= NIMB_FX_BF3_STD && g->mode <= NIMB_FX_BF3_GATEPAN)
                     ? g->drive * 300.0f : 0.0f;
        uint32_t voices = g->stages ? (uint32_t)g->stages : 1u;
        float sum = 0.0f, dl;
        uint32_t v;
        int16_t *bank = mod_bank(f);
        uint32_t wpos;
        if (!bank) return x;
        if (voices > 4u) voices = 4u;
        wpos = f->w;   /* maintained below NIMB_MOD_SAMPLES (see mod_read_age_len) */
        {
            /* VB-2 RISE TIME: depth envelope attacks toward 1 after the
             * voice (re)configures; DEM FILTER MATRIX freezes the sweep. */
            float lfo_use = (g->mode == NIMB_FX_DEM && g->shape == 1u) ? 0.0f : lfo;
            float vb_env = 1.0f;
            if (g->mode == NIMB_FX_VB2STD || g->mode == NIMB_FX_VB2CUS) {
                d->env += g->c[2] * (1.0f - d->env);
                vb_env = d->env;
            }
        for (v = 0; v < voices; v++) {
            float vd = g->a[v] > 0.0f ? g->a[v] : g->depth;
            float lfov = lfo_use;
            if (g->mode == NIMB_FX_L6_TRICHR) {
                float phv = d->phase + (float)v * 0.333333f;
                vd = g->a[v];
                while (phv >= 1.0f) phv -= 1.0f;
                lfov = phv < 0.5f ? 4.0f * phv - 1.0f : 3.0f - 4.0f * phv;
            }
            lfov *= vb_env;
            float pos = base + g->b[v] + moff + lfov * vd * sweep;
            /* mod_read_age_len(f, NIMB_MOD_SAMPLES, pos), inlined with the
             * bank hoisted: same clamp, indices and interpolation. */
            float age = pos, frac;
            uint32_t a0, i0, i1;
            if (age < 1.0f) age = 1.0f;
            else if (age > (float)NIMB_MOD_SAMPLES - 1.0f) age = (float)NIMB_MOD_SAMPLES - 1.0f;
            a0 = (uint32_t)age;
            frac = age - (float)a0;
            i0 = wpos + NIMB_MOD_SAMPLES - a0;
            if (i0 >= NIMB_MOD_SAMPLES) i0 -= NIMB_MOD_SAMPLES;
            i1 = i0 == 0u ? NIMB_MOD_SAMPLES - 1u : i0 - 1u;
            sum += (float)bank[i0] * (1.0f - frac) + (float)bank[i1] * frac;
        }
        dl = sum / (float)voices;
        d->lp += g->c[3] * (dl - d->lp);
        dl = d->lp;
        if (g->mode == NIMB_FX_CE5) {
            float hpv = d->hp;
            hpv += g->c[1] * (dl - hpv);
            d->hp = hpv;
            dl -= hpv;   /* LOW FILTER is a wet high-pass, split from HIGH */
        }
        if (g->mode == NIMB_FX_L6_ROTDUM || g->mode == NIMB_FX_L6_ROTHRN) {
            /* AM locked to the rotor phase (90 deg ahead per side), HORN
             * DEPTH sets AM depth on the horn, DRIVE saturates the wet. */
            float amd = g->mode == NIMB_FX_L6_ROTHRN ? 0.05f + 0.45f * g->c[1] : 0.22f;
            dl *= 1.0f - amd + amd * fm_sinf(2.0f * (float)FM_PI * (d->phase + (side ? 0.75f : 0.25f)));
            dl = softclip(dl * (0.6f + 0.8f * g->drive)) * 0.85f;
        }
        {
            float put = x + g->extra * dl;
            if (g->extra > 0.40f) put = softclip(put);
            bank[wpos] = q15_quant(put, &f->qerr, c);
        }
        if (++f->w >= NIMB_MOD_SAMPLES) f->w = 0;
        }   /* vb_env/lfo_use scope */
        wet = g->mix;
        /* Per-identity wet laws (the old universal crossfade was wrong for
         * nearly every model here): */
        if (g->mode == NIMB_FX_VB2STD || g->mode == NIMB_FX_VB2CUS)
            return dl;                                   /* vibrato is wet-only */
        if (g->mode == NIMB_FX_CE1) {
            if (g->shape == 1u) return dl * g->drive;    /* vibrato position */
            return (x + wet * dl) * g->drive;            /* LEVEL CONTROL is real */
        }
        if (g->mode == NIMB_FX_CE5)
            return x + g->drive * dl;                    /* E.LEVEL additive */
        if (g->mode == NIMB_FX_BF3_GATEPAN) {
            float tgt = lfo > 0.0f ? 1.0f : 0.0f;
            float sg;
            d->gate += 0.30f * (tgt - d->gate);
            sg = side == 0u ? d->gate : 1.0f - d->gate;
            return x + wet * dl * (0.25f + 1.5f * sg);
        }
        if (g->mode == NIMB_FX_L6_ROTDUM || g->mode == NIMB_FX_L6_ROTHRN)
            return x + wet * (dl - x);                   /* MIX knob: blend */
        return x + wet * dl;                             /* additive echo/chorus wet */
    }

    if (g->family == MF_REVERB) {
        float sum = 0.0f, damp, tail, feed = x;
        int16_t *bank = mod_bank(f);
        if (!bank) return x;
        tail = g->drive;      /* TRAILS switch */
        /* Hall/plate-class modes run a feedback delay network instead of
         * the 4-comb/Freeverb voice (below).  Their bank layout differs:
         * FDN lines occupy 0..6399, pre-delay/ER line sits at 6400. */
        uint32_t fdn_on = (g->mode == NIMB_FX_RV6HALL || g->mode == NIMB_FX_RV6PLATE ||
                           g->mode == NIMB_FX_HOF2HALL || g->mode == NIMB_FX_HOF2PLATE || g->mode == NIMB_FX_HOF2CHURCH ||
                           g->mode == NIMB_FX_CTXHALL || g->mode == NIMB_FX_CTXCATH || g->mode == NIMB_FX_CTXPLATE ||
                           g->mode == NIMB_FX_VZHALL || g->mode == NIMB_FX_VZPLATE || g->mode == NIMB_FX_VZCAVE) ? 1u : 0u;
        uint32_t pb = fdn_on ? 6400u : 4u * NIMB_REV_SLICE;
        uint32_t plen = NIMB_MOD_SAMPLES - pb;
        if (g->mode == NIMB_FX_RV7REV) {
            /* RV-7 REVERSE: two halves of the fourth bank alternate so one
             * recorded block can be replayed backwards into three combs while
             * the next block is captured.  The envelope makes the reversed
             * material quietly swell before it dies away. */
            uint32_t n = (uint32_t)g->depth;
            uint32_t play_off, rec_off;
            float rev, edge;
            if (n < 23u) n = 23u;
            else if (n > 22400u) n = 22400u;
            if (!d->init) {
                mod_write(f, c, 4u * NIMB_REV_SLICE, d->w[0], x, &f->qerr);
                d->w[0]++;
                if (d->w[0] >= n) {
                    d->w[0] = 0u;
                    d->w[1] = 1u;
                    d->w[2] = n - 1u;
                    d->init = 1u;
                }
                rev = x;
            } else {
                play_off = d->w[1] ? 4u * NIMB_REV_SLICE : 4u * NIMB_REV_SLICE + n;
                rec_off = d->w[1] ? 4u * NIMB_REV_SLICE + n : 4u * NIMB_REV_SLICE;
                rev = mod_read(f, play_off, d->w[2]);
                mod_write(f, c, rec_off, d->w[0], x, &f->qerr);
                edge = d->w[2] < n - 1u - d->w[2] ? d->w[2] : (n - 1u - d->w[2]);
                if (edge > 16u) edge = 16u;
                rev = rev * ((float)edge / 16.0f) +
                      d->last * (1.0f - (float)edge / 16.0f);
                d->last = rev;
                d->w[0]++;
                if (d->w[2] == 0u) {
                    d->w[2] = n - 1u;
                    d->w[1] ^= 1u;
                    d->w[0] = 0u;
                } else d->w[2]--;
            }
            d->env += (fm_fabsf(x) > d->env ? 0.025f : 0.0008f) *
                      (fm_fabsf(x) - d->env);
            feed = 0.25f * x + 0.75f * rev;
            feed *= 0.35f + 0.65f * d->env / (0.02f + d->env);
        }
        {
            /* Early reflections for room/hall/plate/chamber/tile identity:
             * sparse taps (1.3..19 ms, mode-scaled) read from the bank tail
             * line and summed into feed.  The line is written by the
             * pre-delay branch for HOF2..VZ modes, or here for RV-6 modes. */
            uint32_t er_on = (g->mode == NIMB_FX_RV6ROOM || g->mode == NIMB_FX_RV6HALL || g->mode == NIMB_FX_RV6PLATE ||
                              (g->mode >= NIMB_FX_HOF2ROOM && g->mode <= NIMB_FX_HOF2CHURCH) ||
                              (g->mode >= NIMB_FX_CTXROOM && g->mode <= NIMB_FX_CTXPLATE) ||
                              g->mode == NIMB_FX_VZROOM || g->mode == NIMB_FX_VZCHAMBER ||
                              g->mode == NIMB_FX_VZHALL || g->mode == NIMB_FX_VZPLATE ||
                              g->mode == NIMB_FX_VZCAVE || g->mode == NIMB_FX_VZTILE) ? 1u : 0u;
            uint32_t er_idx = 0;
            int er_written = 0;
        if (g->mode >= NIMB_FX_HOF2ROOM && g->mode <= NIMB_FX_VZECHO && g->mode != NIMB_FX_VZOCTO) {
            /* Pre-delay (HOF2 PRE-DELAY / Context DELAY / Verbzilla TIME,
             * depth in samples, tap-scaled at apply): input delay line in
             * the bank tail at offset 2048 (3596 samples on the grown bank:
             * up to ~105 ms, vs the old 508-sample/16 ms cap). */
            uint32_t n = (uint32_t)(g->depth + 0.5f);
            uint32_t idx, rp;
            if (n > plen - 8u) n = plen - 8u;
            idx = f->w % plen;
            er_idx = idx; er_written = 1;
            rp = (idx + plen - (n % plen)) % plen;
            bank[pb + idx] = q15_quant(x, &f->qerr, c);
            feed = (float)bank[pb + rp];
        }
        else if (er_on) {
            er_idx = f->w % plen;
            bank[pb + er_idx] = q15_quant(x, &f->qerr, c);
            er_written = 1;
        }
        if (er_on && er_written) {
            static const float er_age[6] = { 0.0013f, 0.0027f, 0.0051f, 0.0089f, 0.013f, 0.019f };
            static const float er_sgn[6] = { 1.0f, -0.7f, 1.0f, 0.7f, -0.5f, 0.4f };
            uint32_t plen3 = plen;
            float esc = 1.0f, er = 0.0f;
            uint32_t k3;
            if (g->mode == NIMB_FX_RV6ROOM || (g->mode >= NIMB_FX_HOF2ROOM && g->mode == NIMB_FX_HOF2ROOM) ||
                (g->mode >= NIMB_FX_CTXROOM && g->mode <= NIMB_FX_CTXROOM) ||
                g->mode == NIMB_FX_VZROOM || g->mode == NIMB_FX_VZTILE) esc = 0.7f;
            else if (g->mode == NIMB_FX_VZCAVE || g->mode == NIMB_FX_CTXCATH) esc = 1.6f;
            else if (g->mode == NIMB_FX_RV6HALL || g->mode == NIMB_FX_HOF2HALL || g->mode == NIMB_FX_HOF2CHURCH ||
                     g->mode == NIMB_FX_CTXHALL || g->mode == NIMB_FX_VZHALL) esc = 1.3f;
            for (k3 = 0; k3 < 6u; k3++) {
                uint32_t age = (uint32_t)(er_age[k3] * esc * (float)NIMB_SRATE);
                uint32_t ii = (er_idx + plen3 - (age % plen3)) % plen3;
                er += er_sgn[k3] * (float)bank[pb + ii];
            }
            feed += er * 0.16f;
        }
        }
        if (g->mode == NIMB_FX_RV6SHIMMER || g->mode == NIMB_FX_VZOCTO)
            feed += d->last;   /* pitch-shifted tail feedback (set below) */
        if (g->d[1] > 0.01f) {
            /* Input diffusion: springs/plates smear the attack before the
             * combs, halls/rooms stay comparatively direct. */
            float df = ap1_run(&d->apz[2], -0.85f * g->d[1], feed);
            df = ap1_run(&d->apz[3], -0.45f * g->d[1], df);
            feed += g->d[1] * (df - feed);
        }
        uint32_t is_spring = (g->mode == NIMB_FX_RV6SPRING || g->mode == NIMB_FX_HOF2SPRING ||
                g->mode == NIMB_FX_VZ63SPRING || g->mode == NIMB_FX_VZSPRING ||
                g->mode == NIMB_FX_F6G15 ||
                (g->mode >= NIMB_FX_TSPRSHORT && g->mode <= NIMB_FX_TSPRLONG)) ? 1u : 0u;
            if (is_spring) {
                feed -= op1(&d->hp, 0.0118f, feed);   /* input transducer band edge ~90 Hz at 48 kHz */
                feed = softclip(feed * 1.35f);        /* tank drive: transducer saturation */
            }
            if (is_spring) {
                /* Physical spring model: two dispersive delay lines in
                 * series (the tank's input/output springs, ~21 ms each at
                 * NIMB_SRATE), each read through a 2-allpass dispersion
                 * chain (flexural waves are dispersive: high frequencies
                 * travel faster, hence the chirp/drip), with the recirculating
                 * path through a Tone-controlled loss low-pass (q[0]) and
                 * DWELL-derived feedback (extra 0.90..0.999 -> fb 0.50..0.93,
                 * calibrated to tank RT codes ~1-4 s).  Replaces the comb
                 * network entirely for spring slots. */
                uint32_t LA = (uint32_t)NIMB_SRATE / 48u, LB = (uint32_t)NIMB_SRATE / 48u;
                uint32_t wa = d->w[0] % LA, wb = d->w[1] % LB;
                float fr = (g->extra - 0.90f) * 10.1f;
                float fbg, sA, sB;
                if (fr < 0.0f) fr = 0.0f;
                else if (fr > 1.0f) fr = 1.0f;
                {
                    float an = feed > 0.0f ? feed : -feed;
                    d->q[2] *= 0.9995f;
                    if (an > 9000.0f && d->q[2] < 0.2f) d->q[2] = 1.0f;
                }
                fbg = (0.50f + 0.43f * fr) * (1.0f + 0.08f * d->q[2]);   /* crash: transient lifts recirculation */
                if (fbg > 0.97f) fbg = 0.97f;
                bank[wa] = q15_quant(feed + fbg * d->last, &f->qerr, c);
                {
                    /* Drip excitation: a loud transient kicks the dispersion
                     * coefficients and they relax back (q[2] decay ~0.4 s) --
                     * the tank's transverse-wave chirp after hard hits. */
                    float ca, cb;
                    ca = -0.70f + d->q[2] * 0.45f;
                    cb = -0.30f + d->q[2] * 0.25f;
                    sA = (float)bank[(wa + 1u) % LA];
                    sA = ap1_run(&d->apz[4], ca, sA);
                    sA = ap1_run(&d->apz[5], cb, sA);
                    bank[LA + wb] = q15_quant(sA, &f->qerr, c);
                    sB = (float)bank[LA + ((wb + 1u) % LB)];
                    sB = ap1_run(&d->apz[6], ca, sB);
                    sB = ap1_run(&d->apz[7], cb, sB);
                }
                {
                    /* Pickup formant: a damped resonator at the tank's main
                     * spring resonance (~900 Hz) coupled into the output. */
                    float res = sB + 1.8273f * d->apz[8] - 0.8464f * d->apz[9];   /* 2Rcos(w), R^2=0.8464: poles at R=0.92 */
                    if (res > 50000.0f) res = 50000.0f;
                    else if (res < -50000.0f) res = -50000.0f;
                    d->apz[9] = d->apz[8];
                    d->apz[8] = res;
                    sB += 0.35f * res;
                }
                d->q[0] += (0.004f + 0.5f * g->tone * g->tone) * (sB - d->q[0]);
                d->q[1] += (0.004f + 0.5f * g->tone * g->tone) * (d->q[0] - d->q[1]);
                d->last = d->q[1];
                sum = (softclip(sB * 1.1f) * 0.9f + 0.5f * sA + 0.35f * d->q[1]) * 4.0f;   /* pickup transducer saturation */
                d->w[0] = (wa + 1u) % LA;
                d->w[1] = (wb + 1u) % LB;
            } else if (fdn_on) {
                /* Feedback delay network: 4 mutually-coupled lines through a
                 * Hadamard mixer, per-line Tone damping (q[i] low-passes),
                 * unitary mixing scaled by the RT-calibrated gain (c[1]).
                 * Lines at offsets 0/1600/3200/4800 (stride > longest line);
                 * write heads in d->w[0..3]. */
                static const uint16_t fdn_base[4] = { 1061u, 1187u, 1279u, 1403u };
                static const uint32_t fdn_off[4] = { 0u, 1600u, 3200u, 4800u };
                float rd[4], mx[4];
                uint32_t ii;
                for (ii = 0; ii < 4u; ii++) {
                    uint32_t ln = (uint32_t)(((uint32_t)fdn_base[ii] * NIMB_SRATE) / 44100u);
                    uint32_t wp = d->w[ii] % ln;
                    rd[ii] = (float)bank[fdn_off[ii] + ((wp + 1u) % ln)];
                    d->q[ii] += (0.004f + 0.5f * g->tone * g->tone) * (1.15f - g->b[ii] * 0.5f) * (rd[ii] - d->q[ii]);
                }
                mx[0] = 0.5f * (d->q[0] + d->q[1] + d->q[2] + d->q[3]);
                mx[1] = 0.5f * (d->q[0] - d->q[1] + d->q[2] - d->q[3]);
                mx[2] = 0.5f * (d->q[0] + d->q[1] - d->q[2] - d->q[3]);
                mx[3] = 0.5f * (d->q[0] - d->q[1] - d->q[2] + d->q[3]);
                for (ii = 0; ii < 4u; ii++) {
                    uint32_t ln = (uint32_t)(((uint32_t)fdn_base[ii] * NIMB_SRATE) / 44100u);
                    uint32_t wp = d->w[ii] % ln;
                    bank[fdn_off[ii] + wp] = q15_quant(feed * 0.5f + g->c[1] * mx[ii], &f->qerr, c);
                    d->w[ii] = (wp + 1u) % ln;
                }
                sum = d->q[0] + d->q[1] + d->q[2] + d->q[3];
            } else
            for (i = 0; i < 4u; i++) {
            uint32_t ridx;
            if (g->mode == NIMB_FX_RV7REV && i == 3u) continue;
            off = i * NIMB_REV_SLICE;
            idx = f->w % g->line[i];
            ridx = idx;
            if (g->d[2] > 0.5f) {
                /* Fractional read: smooth dispersion/modulation instead of
                 * integer-sample stepping. */
                float rp2 = (float)idx + lfo * g->d[2];
                uint32_t ln = g->line[i];
                uint32_t i0;
                float fr2;
                while (rp2 < 0.0f) rp2 += (float)ln;
                while (rp2 >= (float)ln) rp2 -= (float)ln;
                i0 = (uint32_t)rp2;
                fr2 = rp2 - (float)i0;
                damp = (float)bank[off + i0] * (1.0f - fr2)
                     + (float)bank[off + ((i0 + 1u) % ln)] * fr2;
                ridx = i0;
            }
            /* off+idx and off+ridx stay below 2048+503 < NIMB_MOD_SAMPLES for
             * every reverb comb (line lengths come from reverb_lines). */
            if (g->d[2] <= 0.5f) damp = (float)bank[off + ridx];
            /* Tone now actually drives per-comb loop damping: coefficient
             * from the Tone knob (dark: long LP in the loop, tails decay
             * HF-first; bright: near-transparent), lightly varied per comb
             * by its nominal damping.  Was fixed 0.02 for every mode while
             * Tone mostly moved output gain -- the catalogue's biggest
             * single control-law defect. */
            d->q[i] += (0.004f + 0.5f * g->tone * g->tone) * (1.15f - g->b[i] * 0.5f) * (damp - d->q[i]);
            {
                float fbv = d->q[i] - d->lp;
                if (g->mode == NIMB_FX_RV6SPRING || g->mode == NIMB_FX_HOF2SPRING ||
                    g->mode == NIMB_FX_VZ63SPRING || g->mode == NIMB_FX_VZSPRING ||
                    g->mode == NIMB_FX_F6G15 ||
                    (g->mode >= NIMB_FX_TSPRSHORT && g->mode <= NIMB_FX_TSPRLONG))
                    /* Dispersive spring feedback: an allpass in each comb's
                     * recirculation makes wave speed frequency-dependent
                     * (the tank's chirp/drip character), on top of the
                     * fractional-read wobble. */
                    fbv = ap1_run(&d->apz[4u + i], -0.62f, fbv);
                bank[off + idx] = q15_quant(feed + g->a[i] * fbv, &f->qerr, c);
            }
            sum += damp;
            if (i == 2u) d->lp += g->c[0] * (damp - d->lp);
        }
            /* end comb loop (else-branch when not a spring) */
        if (++f->w >= NIMB_MOD_SAMPLES) f->w = 0;
        /* Two all-pass diffusers (per-mode coefficient) break the comb
         * colour without adding another time control. */
        {
            float a = g->d[0] != 0.0f ? g->d[0] : -0.68f;
            for (i = 0; i < 2u; i++) sum = ap1_run(&d->apz[i], a, sum);
            if (!is_spring &&
                (g->mode == NIMB_FX_RV6HALL || g->mode == NIMB_FX_RV6PLATE ||
                 g->mode == NIMB_FX_HOF2HALL || g->mode == NIMB_FX_HOF2PLATE || g->mode == NIMB_FX_HOF2CHURCH ||
                 g->mode == NIMB_FX_CTXHALL || g->mode == NIMB_FX_CTXCATH || g->mode == NIMB_FX_CTXPLATE ||
                 g->mode == NIMB_FX_VZHALL || g->mode == NIMB_FX_VZPLATE || g->mode == NIMB_FX_VZCAVE)) {
                /* Two more output allpasses: denser late diffusion for
                 * hall/plate-class modes (cheap: one sample of state each). */
                sum = ap1_run(&d->apz[4], -0.55f, sum);
                sum = ap1_run(&d->apz[5], -0.38f, sum);
            }
        }
        y = (g->mode == NIMB_FX_RV7REV ? (1.0f / 3.0f) : 0.25f) * sum;
        if (g->mode == NIMB_FX_HOF2LOFI) {
            d->hp += 0.08f * (y - d->hp);
            y = d->hp;
        }
        if (g->mode == NIMB_FX_RV6SHIMMER || g->mode == NIMB_FX_VZOCTO) {
            /* Pitch-feedback octave (the documented Boss/TC method, replacing
             * the old rectifier fold): the tail is written into the bank tail
             * region and read back through a dual-tap delay pitch shifter at
             * 2x; the shifted tail also feeds the combs next sample
             * (d->last), so octaves cascade +12/+24.  gr_pos is reused as
             * the shifter age (free in this family). */
            uint32_t plen = NIMB_MOD_SAMPLES - 4u * NIMB_REV_SLICE;
            float r1, r2, age, age2, phc, oct;
            mod_write(f, c, 4u * NIMB_REV_SLICE, d->w[3] % plen, y, &f->qerr);
            d->gr_pos[0] -= 1.0f;
            if (d->gr_pos[0] < 2.0f) d->gr_pos[0] += 300.0f;
            age = d->gr_pos[0];
            age2 = age + 150.0f;
            if (age2 > 300.0f) age2 -= 300.0f;
            r1 = ps_read_age(f, 4u * NIMB_REV_SLICE, plen, d->w[3] % plen, age);
            r2 = ps_read_age(f, 4u * NIMB_REV_SLICE, plen, d->w[3] % plen, age2);
            phc = age / 300.0f;
            oct = r1 * (1.0f - phc) + r2 * phc;
            d->w[3] = (d->w[3] + 1u) % plen;
            d->last = oct * 0.35f;
            y += oct * (g->mode == NIMB_FX_RV6SHIMMER ? 0.50f : 0.30f);
        }
        if (g->mode == NIMB_FX_VZDUCKING || g->mode == NIMB_FX_RV6DYN) {
            /* Normalised envelope, phrase-rate timing (the old Q15-scale
             * env pinned the duck at a constant ~0.3x with 0.3-8 ms taus):
             * RV-6 DYN ducks in ~8 ms, back in ~300 ms; Verbzilla DUCKING
             * swells in ~25 ms, hangs ~1 s. */
            float an = fm_fabsf(x) * (1.0f / 32768.0f);
            float atk = g->mode == NIMB_FX_RV6DYN ? 0.004f : 0.0013f;
            float rel = g->mode == NIMB_FX_RV6DYN ? 0.00011f : 0.00003f;
            d->env += (an > d->env ? atk : rel) * (an - d->env);
            y *= 1.0f - 0.70f * d->env / (0.02f + d->env);
        }
        if (g->mode == NIMB_FX_CTXGATED) {
            /* Gated: tail sustains while input plays, then cuts with the
             * DECAY-derived release (c[1]) instead of a 17 ms noise gate. */
            float an = fm_fabsf(x) * (1.0f / 32768.0f);
            float tgt = an > 0.01f ? 1.0f : 0.0f;
            d->gate += (tgt > d->gate ? 0.20f : g->c[1]) * (tgt - d->gate);
            y *= d->gate * tail;
        }
        if (g->mode >= NIMB_FX_TSPRSHORT && g->mode <= NIMB_FX_TSPRLONG)
            y *= 0.25f + 1.5f * g->drive;   /* TrueSpring LEVEL (was dead) */
        /* (former unconditional 0.75+0.5*tone output gain removed: Tone is
         * per-comb damping now, see the comb loop.) */
        if (g->mode >= NIMB_FX_TSPRSHORT) {
            /* True Spring tremolo on the wet path (was configured in
             * depth/rate/shape but never applied).  Phase advances via
             * mod_tick at g->rate, so tap tempo tracks it. */
            float amp = 1.0f - g->depth * (0.5f - 0.5f * lfo);
            y *= amp;
        }
        wet = g->mix;
        /* Send-law units keep dry at unity and add wet (RV-6, HOF2, F6G15,
         * True Spring, RV7REV); Context/Verbzilla genuinely crossfade. */
        if ((g->mode >= NIMB_FX_RV6HALL && g->mode <= NIMB_FX_RV6DYN) ||
            (g->mode >= NIMB_FX_HOF2ROOM && g->mode <= NIMB_FX_HOF2LOFI) ||
            g->mode == NIMB_FX_F6G15 || g->mode == NIMB_FX_RV7REV ||
            (g->mode >= NIMB_FX_TSPRSHORT && g->mode <= NIMB_FX_TSPRLONG))
            return x + wet * y;
        return x + wet * (y - x);
    }

    if (g->family == MF_RING) {
        float lfo_v = g->depth > 0.0f ? mod_lfo(g, d) : 0.0f;
        float carrier, osc, sine_v;
        if (g->mode == NIMB_FX_RM102) {
            /* Moog MF-102: sine carrier, LFO FM by up to +-3 octaves. */
            carrier = g->c[0] * fm_exp2f(lfo_v * g->depth * 3.0f);
            d->phase2 += carrier / (float)NIMB_SRATE;
            while (d->phase2 >= 1.0f) d->phase2 -= 1.0f;
            while (d->phase2 < 0.0f) d->phase2 += 1.0f;
            osc = fm_sinf(2.0f * (float)FM_PI * d->phase2);
            y = x * osc * (0.25f + 0.75f * g->drive);
            return x + g->mix * (y - x);
        }
        if (g->mode == NIMB_FX_L6_RING) {
            /* Continuous AM<->FM blend (tone) and sine<->square carrier morph (c[1]). */
            carrier = g->c[0] * (1.0f + 0.60f * g->tone * lfo_v);
            d->phase2 += carrier / (float)NIMB_SRATE;
            while (d->phase2 >= 1.0f) d->phase2 -= 1.0f;
            while (d->phase2 < 0.0f) d->phase2 += 1.0f;
            sine_v = fm_sinf(2.0f * (float)FM_PI * d->phase2);
            osc = sine_v * (1.0f - g->c[1])
                + (d->phase2 < 0.5f ? 1.0f : -1.0f) * g->c[1] * 0.785f;
            osc *= 1.0f + (1.0f - g->tone) * g->depth * lfo_v;
            y = x * osc * (0.25f + 0.75f * g->drive);
            return x + g->mix * (y - x);
        }
        /* Randy's Revenge: carrier by SQ/SI, wet-only LPF, VOLUME post-mix
         * (unity at noon). */
        carrier = g->c[0];
        d->phase2 += carrier / (float)NIMB_SRATE;
        while (d->phase2 >= 1.0f) d->phase2 -= 1.0f;
        osc = g->shape == 1u ? (d->phase2 < 0.5f ? 1.0f : -1.0f) :
                               fm_sinf(2.0f * (float)FM_PI * d->phase2);
        y = x * osc;
        d->lp += g->c[1] * (y - d->lp);
        return (x + g->mix * (d->lp - x)) * (0.6f + 0.8f * g->drive);
    }

    if (g->family == MF_COMP) {
        /* CS-3 (normalised envelope): ATTACK sets the detector attack
         * coefficient, SUSTAIN sets ratio and its coupled makeup (the hiss
         * swell is the pedal's signature), LEVEL reaches silence at CCW,
         * TONE is the shallow post-shelf (a[0] LP cached at config). */
        float a = fm_fabsf(x) * (1.0f / 32768.0f);
        float k = 1.0f / (1.0f + g->rate * 64.0f);
        float cy;
        d->env += (a > d->env ? k : 0.0009f) * (a - d->env);
        wet = 1.0f / (1.0f + g->depth * d->env / (0.05f + d->env));
        cy = x * wet * (0.5f + 0.18f * g->depth) * (g->drive * 1.6f);
        d->lp += g->a[0] * (cy - d->lp);
        return 0.25f * cy + 0.75f * d->lp;
    }

    if (g->family == MF_GATE) {
        /* NS-2 (normalised envelope, ~3 dB hysteresis around a[1]): smoothed
         * edges, REDUCTION leaves a -22 dB floor instead of a hard chop.
         * The envelope detector was previously authored against [-1,1]
         * signals, so the threshold was never reached on Q15-scale audio
         * and the gate could not close at all. */
        float a = fm_fabsf(x) * (1.0f / 32768.0f);
        float tgt;
        d->env += (a > d->env ? 0.25f : 0.02f) * (a - d->env);
        if (!d->w[0] && d->env > g->a[1] * 1.3f) d->w[0] = 1u;
        else if (d->w[0] && d->env < g->a[1] * 0.7f) d->w[0] = 0u;
        tgt = d->w[0] ? 1.0f : 0.0f;
        d->gate += (tgt > d->gate ? 0.25f : g->a[0]) * (tgt - d->gate);
        if (g->mode == NIMB_FX_NS2RED)
            return x * g->mix * (0.08f + 0.92f * d->gate);
        return x * g->mix * d->gate;
    }

    if (g->family == MF_GRAN) {
        /* Polyphonic granular cloud: 4 concurrent sine-windowed grains per
         * side (each with its own random age behind the write head and a
         * detuned playback rate), summed into a 2-allpass diffuser and the
         * DAMP low-pass; the wet feeds back into the buffer so grains
         * recirculate into a tail.  Fresh randomness per grain and per side
         * (channel stream) keeps the cloud decorrelated in stereo. */
        uint32_t L = NIMB_MOD_SAMPLES;
        uint32_t glen = g->line[0] ? g->line[0] : 256u;
        uint32_t gv;
        float wet_s = 0.0f;
        if (!mod_bank(f)) return x;
        if (glen > L - 16u) glen = L - 16u;
        for (gv = 0; gv < 4u; gv++) {
            uint32_t maxage, age, i0;
            float frac, env, rd;
            if (!d->gr_left[gv]) {
                float r01 = (float)(chan_rnd(c) >> 16) / 65535.0f;
                maxage = (uint32_t)g->a[0];
                if (maxage > L - glen - 2u) maxage = L - glen - 2u;
                if (maxage < 16u) maxage = 16u;
                age = 8u + (uint32_t)(r01 * (float)(maxage - 8u));
                d->gr_pos[gv] = (float)((f->w + L - age) % L);
                d->gr_pitch[gv] = g->depth * (0.82f + 0.36f * ((float)(chan_rnd(c) >> 16) / 65535.0f));
                if (d->gr_pitch[gv] < 0.05f) d->gr_pitch[gv] = 0.05f;
                d->gr_left[gv] = (uint16_t)glen;
            }
            i0 = (uint32_t)d->gr_pos[gv];
            frac = d->gr_pos[gv] - (float)i0;
            if (i0 >= L) { i0 %= L; }
            rd = mod_read(f, 0, i0) * (1.0f - frac) + mod_read(f, 0, (i0 + 1u) % L) * frac;
            env = fm_sinf(3.14159265f * (1.0f - (float)d->gr_left[gv] / (float)glen));
            wet_s += env * rd;
            d->gr_pos[gv] += d->gr_pitch[gv];
            while (d->gr_pos[gv] >= (float)L) d->gr_pos[gv] -= (float)L;
            if (d->gr_left[gv]) d->gr_left[gv]--;
        }
        wet_s *= 0.45f;
        wet_s = ap1_run(&d->apz[0], -0.55f, wet_s);
        wet_s = ap1_run(&d->apz[1], -0.35f, wet_s);
        d->lp += g->c[0] * (wet_s - d->lp);
        mod_write(f, c, 0, f->w, x + g->extra * d->lp, &f->qerr);
        if (++f->w >= L) f->w = 0;
        return x + g->mix * (d->lp - x);
    }

    if (g->family == MF_MODFLT) {
        /* LFO-swept 2-pole SVF (shared core): DEPTH sweeps the centre in
         * octaves, RESO approaches self-oscillation, MODE taps LP/BP/HP. */
        float fc = g->a[0] * fm_exp2f(lfo * g->depth * 2.2f);
        float y2;
        if (fc > 12000.0f) fc = 12000.0f;
        else if (fc < 30.0f) fc = 30.0f;
        y2 = svf2_tick(d, x, fc, g->a[1], g->shape);
        return x + g->mix * (y2 - x);
    }

    if (g->family == MF_WAH) {
        /* GCB-95: fixed-resonance SVF band peaked at the treadle frequency
         * (a[0] is now Hz, exponential law); output is the band with a
         * small dry bleed, as the inductor path behaves. */
        float bp = svf2_tick(d, x, g->a[0], 0.85f, 1u);
        return bp * 1.15f + x * 0.12f;
    }

    if (g->family == MF_OCT) {
        /* OC-2 done as the hardware does it: a low-passed signal hits a
         * Schmitt comparator (hysteresis scaled by the peak envelope);
         * its rising edges clock flip-flop 1 (÷2 = "OCT 1"), whose rising
         * edges clock flip-flop 2 (÷4 = "OCT 2").  Square amplitudes follow
         * the envelope with a soft low-level gate.  DIRECT/OCT1/OCT2 are
         * independent pots.  (The old every-zero-crossing version made
         * OCT 1 a rectified 2f buzz and contained no ÷4 voice at all.) */
        float xf, a, h, prev, p1, envs;
        d->lp += 0.25f * (x - d->lp);
        xf = d->lp;
        a = fm_fabsf(xf);
        d->env += (a > d->env ? 0.05f : 0.001f) * (a - d->env);
        h = 0.18f * d->env + 40.0f;
        if (!d->hp) d->hp = -1.0f;
        prev = d->hp;
        if (xf > h) d->hp = 1.0f;
        else if (xf < -h) d->hp = -1.0f;
        if (d->hp > 0.0f && prev < 0.0f) {
            p1 = d->flip;
            d->flip = -d->flip;
            if (p1 < 0.0f && d->flip > 0.0f) d->dc = -d->dc;
        }
        if (!d->flip) d->flip = 1.0f;
        if (!d->dc) d->dc = 1.0f;
        d->last = xf;
        envs = d->env / (d->env + 2500.0f);
        y = g->drive * x
          + g->depth * 0.8f * d->flip * d->env * envs
          + g->mix * 0.8f * d->dc * d->env * envs;
        return y;
    }

    if (g->family == MF_FREQSH) {
        /* True single-sideband frequency shift: a 31-tap FIR Hilbert
         * transformer builds the analytic signal (real path delayed to the
         * FIR group delay of 15 samples), quadrature mixing by the carrier
         * shifts every component by the set Hz amount, direction from the
         * UP/DWN/ST switch.  (A modulated delay alone is vibrato, not a
         * frequency shift; the carrier phase lives in phase2, which
         * mod_tick leaves alone for this family.) */
        static const float HC[63] = {
            -0.00164f, 0.00000f, -0.00196f, 0.00000f, -0.00277f, 0.00000f, -0.00414f, 0.00000f, -0.00617f, 0.00000f, -0.00899f, 0.00000f, -0.01274f, 0.00000f, -0.01761f, 0.00000f, -0.02391f, 0.00000f, -0.03209f, 0.00000f, -0.04298f, 0.00000f, -0.05811f, 0.00000f, -0.08085f, 0.00000f, -0.11996f, 0.00000f, -0.20773f, 0.00000f, -0.63512f, 0.00000f, 0.63512f, 0.00000f, 0.20773f, 0.00000f, 0.11996f, 0.00000f, 0.08085f, 0.00000f, 0.05811f, 0.00000f, 0.04298f, 0.00000f, 0.03209f, 0.00000f, 0.02391f, 0.00000f, 0.01761f, 0.00000f, 0.01274f, 0.00000f, 0.00899f, 0.00000f, 0.00617f, 0.00000f, 0.00414f, 0.00000f, 0.00277f, 0.00000f, 0.00196f, 0.00000f, 0.00164f
        };
        float dir = g->shape == 1u ? -1.0f : g->shape == 2u ? (side == 0u ? 1.0f : -1.0f) : 1.0f;   /* ST: up one side, down the other */
        float sh = dir * g->rate;
        float imag = 0.0f, real, co, si;
        uint32_t j;
        int16_t *bank = mod_bank(f);
        uint32_t wpos;
        if (!bank) return x;
        d->phase2 += sh / (float)NIMB_SRATE;
        while (d->phase2 >= 1.0f) d->phase2 -= 1.0f;
        while (d->phase2 < 0.0f) d->phase2 += 1.0f;
        wpos = f->w;   /* maintained below NIMB_MOD_SAMPLES (see mod_read_age_len) */
        for (j = 0; j < 63u; j++) {
            int32_t ii;
            if (HC[j] == 0.0f) continue;
            /* Integer ages: mod_read_age_len with frac 0 is this exact tap. */
            ii = (int32_t)wpos - (int32_t)(j + 1u);
            if (ii < 0) ii += (int32_t)NIMB_MOD_SAMPLES;
            imag += HC[j] * (float)bank[ii];
        }
        {
            int32_t ii = (int32_t)wpos - 32;
            if (ii < 0) ii += (int32_t)NIMB_MOD_SAMPLES;
            real = (float)bank[ii];
        }
        co = fm_cosf(2.0f * (float)FM_PI * d->phase2);
        si = fm_sinf(2.0f * (float)FM_PI * d->phase2);
        y = real * co - imag * si;
        bank[wpos] = q15_quant(x, &f->qerr, c);
        if (++f->w >= NIMB_MOD_SAMPLES) f->w = 0;
        return x + g->mix * (y - x);
    }

    if (g->family == MF_TREM) {
        float amp, wv;
        if (g->mode == NIMB_FX_L6_PATTERN) {
            uint32_t steps = g->stages ? (uint32_t)g->stages : 4u;
            uint32_t step = (uint32_t)(d->phase * (float)steps);
            if (step >= steps) step = steps - 1u;
            d->gate += 0.20f * (g->d[step] - d->gate);   /* click-free step edges */
            return x * d->gate;
        }
        /* PN-2: TREM is a sine tremolo; PAN is complementary L/R gains from
         * the same LFO (per-side state).  TR-2 WAVE morphs continuously
         * triangle->square (c[0]); there is no sawtooth mode on the pedal.
         * Depth now reaches silence at the trough (was floored at ~0.75x). */
        if (g->mode == NIMB_FX_PN2) {
            wv = fm_sinf(2.0f * (float)FM_PI * d->phase);
            if (g->shape == 1u) {
                float gl = 1.0f - g->depth * (0.5f - 0.5f * wv);
                float gr = 1.0f - g->depth * (0.5f + 0.5f * wv);
                return x * (side == 0u ? gl : gr);
            }
            amp = 1.0f - g->depth * (0.5f - 0.5f * wv);
            return x * amp;
        }
        {
            float tri = d->phase < 0.5f ? 4.0f * d->phase - 1.0f : 3.0f - 4.0f * d->phase;
            float tgt = d->phase < 0.5f ? -1.0f : 1.0f;
            d->gate += 0.35f * (tgt - d->gate);
            wv = tri * (1.0f - g->c[0]) + d->gate * g->c[0];
        }
        amp = 1.0f - g->depth * (0.5f - 0.5f * wv);
        return x * amp;
    }

    return x;
}

/* Configure one insert from its real control set.  drive_u/level_p/tone_u are
 * the circuit's active controls; phase_u follows only a real tone/filter pot.
 * Every NO-OP parameter is therefore absent from the audio path, including the
 * coupling-network phase tilt. */
static void dirt_config(uint32_t c, uint32_t s, uint8_t type, const int8_t p[NIMB_FX_PARAMS])
{
    const nimb_fx_info_t *f = info_of(type);
    nimb_dirt_cfg_t *g = &dcfg[c][s];
    float u0 = (float)((int32_t)p[0] + 127) / 254.0f;
    float u1 = (float)((int32_t)p[1] + 127) / 254.0f;
    float u2 = (float)((int32_t)p[2] + 127) / 254.0f;
    float u3 = (float)((int32_t)p[3] + 127) / 254.0f;
    float u4 = (float)((int32_t)p[4] + 127) / 254.0f;
    float u5 = (float)((int32_t)p[5] + 127) / 254.0f;
    float drive_u = 0.5f, level_p = 0.0f, tone_u = 0.5f, phase_u = 0.5f;
    float fc, notch;

    g->fx = type;
    g->topo = f->topo;
    g->limit = f->limit;
    g->bias = f->bias;
    g->hp_a = op1_a(f->hp);
    g->lp_a = op1_a(f->lp > 0.0f ? f->lp : 12000.0f);
    g->tone_a = 1.0f;                         /* flat (pass-through) until a model says otherwise */
    g->knee = 0.6f;
    g->asym = 0.0f;
    bq_flat(&dirt_post[0][c][s]);
    g->post_hp_a = op1_a(0.0f);
    g->oct_hp_a = op1_a(0.0f);
    g->eq2_on = 0;
    g->blend = 0;
    g->mix = 0.5f;
    bq_flat(&dirt_eq[0][c][s]);
    bq_flat(&dirt_tone2[0][c][s]);

    switch (type) {
    case NIMB_FX_CLEAN:
        /* MXR M133 Micro Amp: one GAIN control, fixed full-range boost. */
        drive_u = u0;
        break;
    case NIMB_FX_TREBLE:
        /* Dallas Rangemaster: one VOLUME control, fixed ~2.6 kHz input corner. */
        level_p = p[0];
        g->hp_a = op1_a(2600.0f);
        g->lp_a = 1.0f;                         /* no output low-pass in this model */
        break;
    case NIMB_FX_SCREAM:
        /* TS808: OVERDRIVE / TONE / LEVEL.  The input coupling pole and
         * the active ~3.2 kHz tone shelf are fixed circuit values.  The
         * pole sits at 350 Hz here (the guitar-circuit 720 Hz pushed
         * stacked overdrives in a feedback loop onto one locked tooth). */
        drive_u = u0; level_p = p[2]; tone_u = u1; phase_u = u1;
        g->hp_a = op1_a(350.0f);
        g->lp_a = op1_a(4500.0f);
        g->post_hp_a = op1_a(723.0f);   /* 51 pF feedback cap: LP inside the diode loop */
        bq_highshelf_calc(&dirt_eq[0][c][s], 3200.0f, -12.0f + 24.0f * tone_u);
        break;
    case NIMB_FX_PONY:
        /* Original Klon: GAIN / TREBLE / OUTPUT.  The clean blend is a
         * dual-gang pot: clean share falls as gain rises (mix set below). */
        drive_u = u0; level_p = p[2]; tone_u = u1; phase_u = u1;
        g->hp_a = op1_a(400.0f);
        g->lp_a = op1_a(7000.0f);
        bq_highshelf_calc(&dirt_eq[0][c][s], 408.0f, -4.0f + 8.0f * tone_u);   /* noon ≈ neutral; the old +5 dB step at 408 Hz selected one tooth in stacks */
        g->mix = 0.35f + 0.40f * drive_u;   /* dual-gang: clipped share follows GAIN */
        break;
    case NIMB_FX_OCD:
        /* OCD V2: DRIVE / TONE / VOLUME plus the real HP/LP toggle. */
        drive_u = u0; level_p = p[2]; tone_u = u1; phase_u = u1;
        if (p[3] <= 0) {                        /* HP: tighter bottom */
            g->hp_a = op1_a(300.0f);
            g->lp_a = op1_a(6000.0f);
        } else {                                /* LP: fuller bottom */
            g->hp_a = op1_a(120.0f);
            g->lp_a = op1_a(4000.0f);
        }
        bq_highshelf_calc(&dirt_eq[0][c][s], 2800.0f, -12.0f + 12.0f * tone_u);
        bq_peak_calc(&dirt_tone2[0][c][s], 1000.0f, 2.0f);   /* halved: stack tooth selection */
        g->eq2_on = 1;
        break;
    case NIMB_FX_OD250:
        /* DOD 250: GAIN then LEVEL. */
        drive_u = u0; level_p = p[1]; phase_u = 0.5f;
        /* fall through to the shared 250/Dist+ one-op-amp voicing */
    case NIMB_FX_DISTP:
        /* MXR M104 panel order is OUTPUT then DISTORTION. */
        if (type == NIMB_FX_DISTP) { drive_u = u1; level_p = p[0]; }
        phase_u = 0.5f;
        g->hp_a = op1_a(720.0f * fm_exp2f(-5.6f * (1.0f - drive_u)));   /* corner rises with gain (was inverted) */
        g->lp_a = op1_a(type == NIMB_FX_DISTP ? 15900.0f : 8200.0f);
        bq_peak_calc(&dirt_eq[0][c][s], 1500.0f,
                     type == NIMB_FX_DISTP ? 4.0f : 1.0f);   /* OD-250 half: stack tooth selection */
        break;
    case NIMB_FX_RODENT:
        g->knee = 0.55f; g->asym = 0.04f;   /* RAT: measured hard knee, slight Si asymmetry */
        /* RAT2: DISTORTION / FILTER / VOLUME.  The mid hump is fixed. */
        drive_u = u0; level_p = p[2]; tone_u = u1; phase_u = u1;
        g->hp_a = op1_a(60.0f);
        g->lp_a = op1_a(7200.0f);
        g->post_hp_a = op1_a(500.0f);   /* post-clip HP: was 1539>750 Hz, which starved loop teeth / pushed stacks onto one high tooth */
        fc = 475.0f * fm_exp2f(tone_u * 6.1f);
        if (fc > 16000.0f) fc = 16000.0f;
        g->tone_a = op1_a(fc);
        bq_peak_calc(&dirt_eq[0][c][s], 1000.0f, 2.0f);   /* halved: cascaded mid peaks locked stacks onto one tooth */
        break;
    case NIMB_FX_DS1:
        /* DS-1: DIST / TONE / LEVEL and its fixed two-path tone network. */
        drive_u = u0; level_p = p[2]; tone_u = u1; phase_u = u1;
        g->hp_a = op1_a(72.0f * fm_exp2f(-4.6f * drive_u));
        g->lp_a = op1_a(7200.0f);
        g->tone_a = op1_a(320.0f);
        g->post_hp_a = op1_a(500.0f);   /* blend crossover: was 234/1063 Hz, whose deep mid dip starved loop teeth */
        g->blend = 1;
        g->knee = 0.62f; g->asym = 0.10f;   /* DS-1: softer knee, Si-diode asymmetry */
        g->mix = tone_u;   /* TONE is the two-path blend (was: never set, stuck at 0.5) */
        bq_flat(&dirt_eq[0][c][s]);
        (void)notch;
        break;
    case NIMB_FX_HM1:
        /* HM-2/HM-2W: DIST / COLOR MIX H / LEVEL / COLOR MIX L / C MODE.
         * COLOR MIX are resonant branches (L ~87 Hz gyrator, H ~958+1278 Hz
         * pair -- one wide peak at their geometric mean here), not shelves:
         * noon is not flat.  C MODE (Custom) adds drive (tail) and +3 dB
         * branch gain.  The series-diode "coring" deadzone is in process. */
        drive_u = u0; level_p = p[2]; tone_u = u1; phase_u = u1;
        g->hp_a = op1_a(180.0f);
        g->lp_a = op1_a(4200.0f);
        g->post_hp_a = op1_a(700.0f + (u1 - 0.5f) * 400.0f);
        g->knee = 0.58f; g->asym = -0.08f;   /* HM-2 opamp stage: lopsided Si diodes */
        bq_peak_calc(&dirt_eq[0][c][s], 87.0f, -4.0f + 18.0f * u3 + (p[4] > 0 ? 3.0f : 0.0f));
        bq_peak_calc(&dirt_tone2[0][c][s], 1100.0f, -4.0f + 20.0f * u1 + (p[4] > 0 ? 3.0f : 0.0f));
        g->eq2_on = 1;
        break;
    case NIMB_FX_METAL:
        /* Fixed pre-distortion gyrator peak ~1 kHz (loop-safe +10 dB of the
         * theoretical +36) -- the Metal Zone's front-end character; runs
         * before the clipper in TOPO_HARD. */
        bq_peak_calc(&dirt_pre[0][c][s], 1000.0f, 10.0f);
        bq_peak_calc(&dirt_post[0][c][s], 4900.0f, -6.0f);   /* fixed post-distortion scoop */
        /* MT-2 full panel (manual): DIST / LEVEL / HIGH / MIDDLE / BASS /
         * MID FREQ, every EQ band ±15 dB, mid sweep 200 Hz–5 kHz.  HIGH is
         * the tone2 shelf; BASS is a parallel 180 Hz one-pole shelf in the
         * TOPO_HARD tail (g->mix is its throw, tone_a its coefficient). */
        g->knee = 0.50f; g->asym = 0.05f;   /* MT-2: earlier, harder knee */
        drive_u = u0; level_p = p[1]; tone_u = u3; phase_u = u5;
        g->hp_a = op1_a(300.0f);
        g->lp_a = op1_a(5000.0f);
        g->post_hp_a = op1_a(900.0f);
        g->tone_a = op1_a(180.0f);
        g->post_hp_a = op1_a(2500.0f);          /* HIGH shelf one-pole (parallel HP below) */
        g->oct_hp_a = (u2 - 0.5f) * 2.4f;       /* HIGH throw */
        fc = 200.0f * fm_exp2f(u5 * 4.64f);
        bq_peak_calc(&dirt_eq[0][c][s], fc, -15.0f + 30.0f * u3);
        /* BASS: 105 Hz gyrator peak +-15 dB with the fixed post scoop bias */
        bq_peak_calc(&dirt_tone2[0][c][s], 105.0f, -6.0f + (u4 - 0.5f) * 30.0f);
        g->eq2_on = 1;
        break;
    case NIMB_FX_GOLD:
        /* Acapulco Gold: one VOLUME control.  LM386 stages and their sag are
         * fixed circuit behaviour, not player knobs. */
        level_p = p[0];
        g->hp_a = op1_a(90.0f);
        g->lp_a = op1_a(500.0f);
        g->tone_a = op1_a(1800.0f);
        break;
    case NIMB_FX_PUFF:
        /* Transistor Big Muff: SUSTAIN / TONE / VOLUME. */
        drive_u = u0; level_p = p[2]; tone_u = u1; phase_u = u1;
        g->lp_a = op1_a(3000.0f);
        fc = 700.0f * fm_exp2f(tone_u * 2.2f);
        if (fc > 3200.0f) fc = 3200.0f;
        g->tone_a = op1_a(fc);
        bq_flat(&dirt_eq[0][c][s]);   /* tone is the LP blend in TOPO_FUZZ, no extra notch */
        g->mix = 0.35f + 0.30f * tone_u;
        break;
    case NIMB_FX_OPUFF:
        /* Op-amp Big Muff: SUSTAIN / TONE / VOLUME / TONE SW.  EHX specifies
         * that TONE SW removes the TONE control from the circuit; engaged, the
         * tone network and its coupling phase tilt are deliberately absent. */
        drive_u = u0; level_p = p[2];
        g->lp_a = op1_a(1200.0f);
        if (p[3] > 0) {                         /* TONE SW on: tone removed */
            phase_u = 0.5f;
            g->tone_a = 1.0f;                   /* tone network bypassed: pass through */
            g->mix = 0.0f;
        } else {                                /* TONE SW off: TONE active */
            tone_u = u1;
            phase_u = u1;
            fc = 500.0f * fm_exp2f(tone_u * 2.4f);
            if (fc > 3200.0f) fc = 3200.0f;
            g->tone_a = op1_a(fc);
            g->mix = 0.35f + 0.30f * tone_u;
        }
        break;
    case NIMB_FX_FF:
        /* Original Arbiter Fuzz Face: FUZZ / VOLUME only; no TONE pot. */
        drive_u = u0; level_p = p[1]; phase_u = 0.5f;
        g->hp_a = op1_a(14.0f);
        g->lp_a = op1_a(6000.0f);   /* Miller capacitance rolls the Ge stages off earlier */
        g->post_hp_a = op1_a(31.0f);
        break;
    case NIMB_FX_PERC:
        /* Interfax HP-1: HARMONICS / BALANCE only.  The Ge/Si pair and its
         * lopsided intermodulation are the sound, not a 3 kHz EQ knob. */
        drive_u = u0; level_p = p[1]; phase_u = 0.5f;
        g->lp_a = op1_a(9000.0f);
        g->mix = 0.5f;
        break;
    case NIMB_FX_OCTFUZZ:
        /* fOXX Tone Machine: VOLUME / SUSTAIN / MELLOW-BRITE / OCTIVE switch. */
        drive_u = u1; level_p = p[0]; tone_u = u2; phase_u = u2;
        g->lp_a = op1_a(4800.0f);   /* was 2600 Hz: Tone Machine is bright/splatty (see FX_INFO note) */
        g->oct_hp_a = op1_a(60.0f);
        fc = 600.0f * fm_exp2f(tone_u * 3.4f);
        if (fc > 6500.0f) fc = 6500.0f;
        g->tone_a = op1_a(fc);
        g->mix = p[3] > 0 ? 0.80f : 0.0f;
        break;
    case NIMB_FX_BLUEBOX:
        /* MXR M103 Blue Box: BLEND / VOLUME.  The fuzz drive is fixed by
         * the circuit (no gain knob on the pedal); BLEND is the octave
         * square's share of the output. */
        drive_u = 0.62f; level_p = p[1];
        /* Hardware blend law (M103 manual/reviews): clockwise = MORE FUZZ,
         * counter-clockwise = more octave, on the pedal's 50k log blend
         * pot.  g->mix is the SUB share, hence the inversion; the square
         * root is the log-pot taper.  Shipped default BLEND −64 gives an
         * even mix (0.50) — measured cleanest ÷4 loop locks (x1 68.5 Hz,
         * x2 65.3 Hz dominant); stronger sub settings re-divide every
         * loop pass and settle on neighbouring comb teeth instead. */
        g->mix = 1.0f - fm_sqrtf(u0);
        g->oct_hp_a = op1_a(6500.0f);   /* sub square edge softening */
        g->tone_a = op1_a(3200.0f);     /* reissue output treble cap (C11 10nF) */
        break;
    default:
        break;
    }

    /* Only a real tone/filter control tilts the coupling network. */
    g->ap_a[0] = MODEL_PHASE[type][0] * (0.65f + 0.70f * phase_u);
    g->ap_a[1] = MODEL_PHASE[type][1] * (0.65f + 0.70f * phase_u);
    if (g->ap_a[0] > 0.92f) g->ap_a[0] = 0.92f;
    else if (g->ap_a[0] < -0.92f) g->ap_a[0] = -0.92f;
    if (g->ap_a[1] > 0.92f) g->ap_a[1] = 0.92f;
    else if (g->ap_a[1] < -0.92f) g->ap_a[1] = -0.92f;

    /* The bias-softclip constants are config-time values: cache the exact
     * softclip(bias*K) each topology subtracts, instead of a tanh per sample. */
    switch (g->topo) {
    case TOPO_SOFT:
        g->soft_bias = diode_clip(g->bias * 24000.0f); break;
    case TOPO_FUZZ: case TOPO_OCTFUZZ:
        g->soft_bias = softclip(g->bias * 24000.0f); break;
    case TOPO_PERC:   g->soft_bias = softclip(g->bias * 27200.0f); break;
    case TOPO_FUZZOP: g->soft_bias = softclip(g->bias * 19200.0f); break;
    case TOPO_BLUEBOX: case TOPO_HARD:
        g->soft_bias = softclip(g->bias * 16000.0f); break;   /* HARD: OCD branch only */
    case TOPO_GOLD:   g->soft_bias = softclip(g->bias * 1280.0f); break;
    default:          g->soft_bias = 0.0f; break;
    }
    {
        /* Per-pedal drive spans (octaves across the knob), from the measured
         * hardware gain ranges in docs/EFFECT_RESEARCH.md section 3. */
        float dspan = 3.0f;
        switch (g->fx) {
        case NIMB_FX_RODENT: dspan = 6.0f; break;      /* RAT: LM308 gain pot, ~1k:1 */
        case NIMB_FX_DS1: case NIMB_FX_HM1: case NIMB_FX_METAL: dspan = 5.0f; break;
        case NIMB_FX_DISTP: case NIMB_FX_OD250: dspan = 6.0f; break;
        case NIMB_FX_OCD: dspan = 4.0f; break;
        case NIMB_FX_SCREAM: case NIMB_FX_PONY: dspan = 3.6f; break;
        case NIMB_FX_CLEAN: dspan = 4.32f; break;      /* Micro Amp: 0..+26 dB */
        case NIMB_FX_BLUEBOX: dspan = 0.0f; break;     /* fixed fuzz drive */
        case NIMB_FX_GOLD: dspan = 1.0f; break;        /* VOLUME only */
        default: break;
        }
        {
            /* Taper shaping: feedback-gain pots (RAT/TS/Dist+/DS-1...) are
             * resistance laws, not log tapers -- gain rises late in the knob
             * travel.  gamma>1 bends the exponent; anchored at u=0.5. */
            float dgamma = 1.0f;
            float uu = drive_u < 0.0f ? 0.0f : drive_u > 1.0f ? 1.0f : drive_u;
            switch (g->fx) {
            case NIMB_FX_RODENT: dgamma = 1.6f; break;
            case NIMB_FX_DISTP: case NIMB_FX_OD250: dgamma = 1.5f; break;
            case NIMB_FX_DS1: dgamma = 1.4f; break;
            case NIMB_FX_SCREAM: case NIMB_FX_PONY: case NIMB_FX_HM1: dgamma = 1.3f; break;
            case NIMB_FX_METAL: case NIMB_FX_OCD: dgamma = 1.2f; break;
            default: break;
            }
            g->drive = f->gain * fm_exp2f(dspan * (fm_powf(uu, dgamma) - fm_powf(0.5f, dgamma)));
        }
        if (g->drive > 40.0f) g->drive = 40.0f;
        else if (g->drive < 0.05f) g->drive = 0.05f;
        /* Opamp slew limits (Q15 units/substep at 128 kHz, FS~12 V):
         * LM308 0.3 V/us (RAT), 741 0.5 V/us (Dist+/250, op-amp Muff). */
        g->slew = g->fx == NIMB_FX_RODENT ? 6400.0f
                : (g->fx == NIMB_FX_DISTP || g->fx == NIMB_FX_OD250 || g->fx == NIMB_FX_OPUFF) ? 10600.0f
                : (g->topo == TOPO_HARD || g->topo == TOPO_FUZZOP) ? 12000.0f : 1.0e9f;
        if (g->fx == NIMB_FX_DS1) g->drive *= 1.5f;             /* Q2 transistor booster ahead of the clipper */
        if (g->fx == NIMB_FX_HM1 && p[4] > 0) g->drive *= 1.6f; /* HM-2W Custom mode: more drive gain */
    }
    /* Makeup falls as drive rises: clipping grows progressively, while an
     * output/level/volume knob remains a real loop-gain control. */
    g->level = fm_db2lin(level_p * 0.10f) / (1.0f + 0.10f * g->drive);
}

/* Re-centre the three fixed EQ bands around the player's knob positions.  The
 * detune is in octaves and is applied at a slow control rate so the biquad
 * coefficients do not chatter at audio rate. */
static void eq_detune(uint32_t c, float oct)
{
    uint32_t pi;
    /* `oct` is the player's slow drift; va_eq_trim[] is the (common) fixed
     * EQ centre offset, identical on every strip. */
    bq_eq_band_calc(&bq[c][0][0], eq_base[c][0], 0u, oct + va_eq_trim[c][0]);
    bq_eq_band_calc(&bq[c][0][1], eq_base[c][0], 0u, oct + va_eq_trim[c][0]);
    bq_eq_band_calc(&bq[c][1][0], eq_base[c][1], 1u, oct + va_eq_trim[c][1]);
    bq_eq_band_calc(&bq[c][1][1], eq_base[c][1], 1u, oct + va_eq_trim[c][1]);
    bq_eq_band_calc(&bq[c][2][0], eq_base[c][2], 2u, oct + va_eq_trim[c][2]);
    bq_eq_band_calc(&bq[c][2][1], eq_base[c][2], 2u, oct + va_eq_trim[c][2]);
    /* Post-insert trim follows the same detune at half throw (+-7.6 dB). */
    bq_eq_band_db_calc(&postbq[0][c][0], (float)eq_base[c][0] * 0.06f, 0u, oct + va_eq_trim[c][0]);
    bq_eq_band_db_calc(&postbq[0][c][1], (float)eq_base[c][1] * 0.06f, 1u, oct + va_eq_trim[c][1]);
    bq_eq_band_db_calc(&postbq[0][c][2], (float)eq_base[c][2] * 0.06f, 2u, oct + va_eq_trim[c][2]);
    for (pi = 0; pi < 3u; pi++) {   /* side 1 shares the coefficients, keeps its own state */
        float z1 = postbq[1][c][pi].z1, z2 = postbq[1][c][pi].z2;
        postbq[1][c][pi] = postbq[0][c][pi];
        postbq[1][c][pi].z1 = z1;
        postbq[1][c][pi].z2 = z2;
    }
}

/* The OU walk's coefficients depend only on the applied drift rate: cache
 * them at apply/reset instead of an expf+sqrt per strip per sample.  The
 * values are the same floats the per-sample form computed. */
static void drift_coeffs_update(void)
{
    uint32_t c, rate = cfg.drift_rate < NIMB_DRIFT_RATES_N ? cfg.drift_rate : 2u;
    float f = DRIFT_RATES[rate];
    for (c = 0; c < NIMB_CH; c++) {
        float a = fm_expf(-FM_TWO_PI * (f * va_rate_mult[c]) / (float)NIMB_SRATE);
        drift_a[c] = a;
        drift_innov[c] = fm_sqrtf(1.0f - a * a);
    }
}

/* Drift is a control signal, not a voice.  Its depth scales both loop gain and
 * a tiny EQ detune, so a real desk's instability moves the whole resonator
 * rather than adding a 'synth LFO' on top of it. */
static void update_drift(void)
{
    uint32_t c;
    float depth = (float)cfg.drift_depth / 100.0f;
    uint32_t rate = cfg.drift_rate;

    if (rate == 0u || depth == 0.0f) {
        for (c = 0; c < NIMB_CH; c++) drift_v[c] = 0.0f;
        return;
    }
    if (cfg.drift_mode == NIMB_DRIFT_HUM) {
        float f = DRIFT_RATES[rate];
        drift_phase += f / (float)NIMB_SRATE;
        if (drift_phase >= 1.0f) drift_phase -= 1.0f;
        for (c = 0; c < NIMB_CH; c++) {
            float ph = drift_phase * va_rate_mult[c];
            float w;
            /* Identical strips share the mains phase exactly. */
            while (ph >= 1.0f) ph -= 1.0f;
            w = FM_TWO_PI * ph;
            /* Mains hum is not a sine: the 2nd and 3rd harmonics matter. */
            drift_v[c] = (5.0f * fm_sinf(w) + 3.0f * fm_sinf(2.0f * w)
                          + 2.0f * fm_sinf(3.0f * w)) / 10.0f;
        }
    } else {
        for (c = 0; c < NIMB_CH; c++) {
            /* One innovation draw per strip from its own stream; with the
             * identical-strip seeding above the four walks coincide, as one
             * desk's four identical channels would. */
            float a = drift_a[c];
            float innov = drift_innov[c]
                        * ((float)((int32_t)(chan_rnd(c) >> 16) - 32768) / 32768.0f);
            drift_ou[c] = a * drift_ou[c] + innov;
            if (drift_ou[c] > 1.0f) drift_ou[c] = 1.0f;
            else if (drift_ou[c] < -1.0f) drift_ou[c] = -1.0f;
            drift_v[c] = drift_ou[c];
        }
    }
}

/* Always-on thermal evolution.  This is runtime circuit behaviour, not a
 * stored sequencer or a second LFO voice: every strip slowly chooses new
 * bounded gain, EQ and loop-clock offsets from its own noise stream.  DRIFT
 * scales the range, but even DRIFT/RATE/NOISE at zero leave a small residual
 * wander, as they would on a real desk that is switched on. */
static void update_evolve(void)
{
    uint32_t c;
    float depth = (float)cfg.drift_depth / 100.0f;
    /* No random evolution: a real desk's character comes from its fixed
     * tolerances (va_* constants), not from internal random modulation.
     * Spans are zero; ev_* decay to neutral and stay there. */
    float gain_span = 0.0f;
    float eq_span = 0.0f;
    float frac_span = 0.0f;
    (void)depth;

    for (c = 0; c < NIMB_CH; c++) {
        uint32_t r;
        if (--ev_cnt[c] == 0u) {
            r = chan_rnd(c);
            ev_cnt[c] = NIMB_SRATE * (3u + ((r & 0xFFFFu) * 5u / 65535u));
            ev_gain_tgt[c] = 1.0f + gain_span *
                (2.0f * (float)((r >> 16) & 0x7FFFu) / 32767.0f - 1.0f);
            r = chan_rnd(c);
            ev_eq_tgt[c] = eq_span *
                (2.0f * (float)((r >> 16) & 0x7FFFu) / 32767.0f - 1.0f);
            r = chan_rnd(c);
            ev_frac_tgt[c] = frac_span *
                (2.0f * (float)((r >> 16) & 0x7FFFu) / 32767.0f - 1.0f);
        }
        ev_gain[c] += 0.000008f * (ev_gain_tgt[c] - ev_gain[c]);
        ev_eq[c] += 0.000006f * (ev_eq_tgt[c] - ev_eq[c]);
        ev_frac[c] += 0.000012f * (ev_frac_tgt[c] - ev_frac[c]);
    }
    if (++drift_div >= 16u) {
        drift_div = 0;
        for (c = 0; c < NIMB_CH; c++)
            eq_detune(c, ev_eq[c] + regime_eq[c] + drift_v[c] * depth * 0.02f);
    }
}

/* Every insert has its own hiss source.  It is added after the unit, so the
 * next insert amplifies and colours it exactly as it would on a real board.
 * A bypassed or empty slot contributes nothing. */
static float unit_noise(uint32_t c, uint32_t s, uint8_t type, uint32_t side)
{
    nimb_dirt_state_t *d = &dst[side][c][s];
    const nimb_fx_info_t *f = info_of(type);
    float white, v, scale;
    if (!cfg.unit_noise) return 0.0f;
    white = (float)((int32_t)(chan_rnd(c) >> 16) - 32768) / 32768.0f;
    switch (f->topo) {
    case TOPO_FUZZ:
    case TOPO_PERC:
    case TOPO_FUZZOP:
    case TOPO_OCTFUZZ:
    case TOPO_BLUEBOX:
        d->nz_brown = 0.9975f * d->nz_brown + 0.0248f * white;
        v = 3.0f * d->nz_brown;
        scale = 1.2f;
        break;
    case TOPO_CLEAN:
    case TOPO_TREBLE:
        d->nz_pink += 0.0253f * (white - d->nz_pink);
        v = 0.35f * white + 0.65f * d->nz_pink;
        scale = 0.35f;
        break;
    case TOPO_DLY:
        v = white;
        scale = 0.15f;
        break;
    default:
        d->nz_pink += 0.0619f * (white - d->nz_pink);
        v = 0.45f * white + 0.55f * d->nz_pink;
        scale = 1.0f;
        break;
    }
    return v * ((float)cfg.unit_noise / 100.0f) * scale * 40.0f;
}

/* One nonlinear stage at the oversampled rate.  Hard clipping uses a
 * soft knee into the rail plus a small bias asymmetry, so stacked
 * distortion/overdrive keeps broadband harmonics (even order included)
 * instead of locking the loop onto one tooth as a square/sine whistle;
 * the other models keep their soft transfer curves. */
static float clip_stage(float s, const nimb_dirt_cfg_t *g)
{
    switch (g->topo) {
    case TOPO_HARD:
        {
            float lim = g->limit * (float)NIMB_Q15_MAX;
            float b = g->bias * 8000.0f;
            float a, y;
            if (g->fx == NIMB_FX_OCD) {
                /* MOSFET clip with a Ge diode on one leg: hard rails, but a
                 * slower knee and a visibly asymmetric transfer curve. */
                s = softclip(s * 1.8f + g->bias * 16000.0f) - g->soft_bias;
                if (s > lim) return lim;
                if (s < -lim) return -lim;
                return s;
            }
            s += b;
            a = fm_fabsf(s);
            if (a <= g->knee * lim) {
                y = s;
            } else {
                /* tanh shoulder above the (per-model) knee instead of a flat
                 * rail: continuous value and slope at knee*lim, asymptote lim.
                 * Negative half is scaled by the model's measured asymmetry. */
                float u = (a - g->knee * lim) / ((1.0f - g->knee) * lim);
                float m = lim * (g->knee + (1.0f - g->knee) * fm_tanhf(u));
                y = s > 0.0f ? m : -m * (1.0f + g->asym);
            }
            return y - b;
        }
    case TOPO_SOFT:
        return softclip(s + g->bias * 24000.0f) - g->soft_bias;
    case TOPO_FUZZ:
        if (g->fx == NIMB_FX_FF) {
            /* Ge two-stage fuzz: exponential diode curves, lower knee; bias
             * wanders slowly with the common temperature state. */
            float be = g->bias * (1.0f + 0.35f * ge_wander);
            s = diode_clip(s + be * 24000.0f) - diode_clip(g->bias * 24000.0f);
            return diode_clip(s * 1.8f);
        }
        s = softclip(s + g->bias * 24000.0f) - g->soft_bias;
        return softclip(s * 2.0f);
    case TOPO_PERC:
        /* PNP Ge into NPN Si: two cascaded, deliberately lopsided stages.
         * The square term is the even-order "percolator" intermodulation.
         * Ge bias wanders with temperature (common slow state). */
        s = softclip(s + g->bias * (1.0f + 0.35f * ge_wander) * 27200.0f) - g->soft_bias;
        s = s * 1.7f + 0.22f * s * s / 32768.0f;
        return softclip(s);
    case TOPO_FUZZOP:
        /* Three op-amp gain stages instead of the PUFF's four transistor
         * blocks: smoother, flatter clipping and longer compressed sustain. */
        s = softclip(s + g->bias * 19200.0f) - g->soft_bias;
        s = softclip(s * 1.65f);
        return softclip(s * 1.45f);
    case TOPO_OCTFUZZ:
        s = softclip(s + g->bias * 24000.0f) - g->soft_bias;
        return softclip(s * 2.0f);
    case TOPO_BLUEBOX:
        /* Op-amp fuzz core with a touch of bias asymmetry; the octave
         * square is generated separately in dirt_process. */
        return softclip(s * 1.7f + g->bias * 16000.0f) - g->soft_bias;
    case TOPO_GOLD:
        /* Two cascaded LM386-style power-amp stages, no clipping diodes:
         * stage one runs hot, stage two adds the final rail compression. */
        s = softclip(s * 2.2f);
        s = softclip(s * 1.7f + g->bias * 1280.0f) - g->soft_bias;
        return s * 0.90f;
    default:
        return softclip(s);
    }
}

/* 4x only inside the clipper: the 32 kHz strip tick reaches a 128 kHz
 * nonlinear evaluation rate without doubling the whole graph.  A 16-tap
 * Hamming-windowed sinc decimator (cutoff ~0.12 of the substep rate)
 * keeps clipped harmonics from folding back into the loop band.  The old
 * 2x linear-interpolation version aliased fuzz/octave edges audibly. */
static float clip_run(float x, const nimb_dirt_cfg_t *g, nimb_dirt_state_t *d)
{
    static const float FIR[16] = { -0.002209f, -0.007551f, -0.013851f, -0.007893f, 0.027496f, 0.096006f, 0.176517f, 0.231486f, 0.231486f, 0.176517f, 0.096006f, 0.027496f, -0.007893f, -0.013851f, -0.007551f, -0.002209f };
    float prev = d->os_prev, y = 0.0f;
    uint32_t k, i;
    if (!cfg.os_enable) {
        float c = clip_stage(x, g);
        float dl = c - d->slew_z, dm = g->slew * 4.0f;
        if (dl > dm) dl = dm;
        else if (dl < -dm) dl = -dm;
        d->slew_z += dl;
        return d->slew_z;
    }
    d->os_prev = x;
    if (!d->os_init) {
        for (i = 0; i < 16u; i++) d->os_hist[i] = clip_stage(prev, g);
        d->os_init = 1;
    }
    for (k = 0; k < 4u; k++) {
        float sub = prev + (x - prev) * (0.25f * (float)(k + 1u));
        float c = clip_stage(sub, g);
        {
            float dl = c - d->slew_z;
            if (dl > g->slew) dl = g->slew;
            else if (dl < -g->slew) dl = -g->slew;
            c = d->slew_z + dl;
            d->slew_z = c;
        }
        for (i = 0; i < 15u; i++) d->os_hist[i] = d->os_hist[i + 1u];
        d->os_hist[15u] = c;
    }
    for (i = 0; i < 16u; i++) y += FIR[i] * d->os_hist[i];
    return y;
}

static float dirt_process(uint32_t c, uint32_t s, float x, uint32_t side)
{
    nimb_dirt_cfg_t *g = &dcfg[c][s];
    nimb_dirt_state_t *d = &dst[side][c][s];
    float y;

    switch (g->topo) {
    case TOPO_CLEAN:
        y = clip_run(x * g->drive, g, d);
        y = op1(&d->tone, g->tone_a, y);
        break;
    case TOPO_TREBLE:
        y = x - op1(&d->hp, g->hp_a, x);
        y = clip_run(y * g->drive, g, d);
        y = op1(&d->tone, g->tone_a, y);
        break;
    case TOPO_SOFT:
        y = x - op1(&d->hp, g->hp_a, x);
        {
            /* Feedback-diode pair: the diodes sit between opamp output and
             * the non-inverting input, so they clamp (out - in) through an
             * exponential curve -- frequency-selective clipping from inside
             * the loop, as on the TS808/Klon/Dist+/250, instead of a
             * memoryless tanh with pre/post filters.  One-sample delayed
             * feedback (stable: diode slope <= 1, coefficient 0.6). */
            float dv = y * g->drive;
            float fbv = d->fb_z - y;
            float fb;
            if (g->fx == NIMB_FX_SCREAM) {
                d->os_prev += g->post_hp_a * (fbv - d->os_prev);
                fbv = d->os_prev;
            }
            fb = diode_clip(fbv);
            d->fb_z = dv - 0.6f * fb;
            y = d->fb_z;
        }
        y = op1(&d->lp, g->lp_a, y);
        if (g->fx == NIMB_FX_PONY)
            y = y * g->mix + x * (1.0f - g->mix); /* clean feed-forward */
        y = op1(&d->tone, g->tone_a, y);
        break;
    case TOPO_HARD:
        y = x - op1(&d->hp, g->hp_a, x);
        if (g->fx == NIMB_FX_HM1) {
            /* HM-2 coring: series diode pair blocks below ~300 mV -- a soft
             * deadzone that collapses distortion on quiet passages. */
            float ay = fm_fabsf(y);
            float dz = ay > 1800.0f ? ay - 1800.0f : 0.0f;
            y = (y < 0.0f ? -dz : dz) * 1.6f;
        }
        if (g->fx == NIMB_FX_METAL) y = bq_run(&dirt_pre[side][c][s], y);
        if (g->fx == NIMB_FX_METAL) y = softclip(y * 2.2f) * 0.55f;   /* opamp 3a rail clip ahead of the diodes */
        y = clip_run(y * g->drive, g, d);
        y = op1(&d->lp, g->lp_a, y);
        if (g->blend) {
            /* DS-1: two one-pole paths cross near 500 Hz. */
            float lo = op1(&d->tone, g->tone_a, y);
            float hi = y - op1(&d->tone_hp, g->post_hp_a, y);
            y = 1.3f * ((1.0f - g->mix) * lo + g->mix * hi);
        } else {
            if (g->post_hp_a > 0.00001f)
                y = y - op1(&d->tone_hp, g->post_hp_a, y);
            if (g->fx == NIMB_FX_METAL) {
                /* BASS is the 105 Hz peak on dirt_tone2 (applied after the
                 * switch); HIGH is a parallel-HP shelf here. */
                float hi = y - op1(&d->tone_hp, g->post_hp_a, y);
                y += g->oct_hp_a * hi;
            } else {
                y = op1(&d->tone, g->tone_a, y);
            }
        }
        break;
    case TOPO_FUZZ:
        y = clip_run(x * g->drive, g, d);
        y = op1(&d->lp, g->lp_a, y);
        if (g->post_hp_a > 0.00001f)
            y = y - op1(&d->tone_hp, g->post_hp_a, y);
        {
            float lo = op1(&d->tone, g->tone_a, y);
            y = y * g->mix + lo * (1.0f - g->mix);
        }
        break;
    case TOPO_PERC:
        y = clip_run(x * g->drive, g, d);
        y = op1(&d->lp, g->lp_a, y);
        {
            float lo = op1(&d->tone, g->tone_a, y);
            y = y * (0.45f + 0.55f * g->mix) + lo * (0.55f - 0.55f * g->mix);
        }
        break;
    case TOPO_FUZZOP:
        y = clip_run(x * g->drive, g, d);
        y = op1(&d->lp, g->lp_a, y);
        {
            float hi = y - op1(&d->hp, g->hp_a, y);
            y = op1(&d->tone, g->tone_a, y);
            y = y * (1.0f - 0.35f * g->mix) + hi * (0.35f * g->mix);
        }
        break;
    case TOPO_OCTFUZZ:
        /* Tone Machine: the full-wave rectified signal is summed into the
         * fuzz input ahead of the clipper (the octave is generated before
         * clipping, not rectified from the clipped output). */
        y = clip_run((x + g->mix * 0.8f * (x > 0.0f ? x : -x)) * g->drive, g, d);
        y = op1(&d->lp, g->lp_a, y);
        {
            /* Full-wave rectification folds energy up an octave.  Remove the
             * rectifier's DC and band-limit the doubled component before
             * blending it with the fuzz core. */
            float a = y > 0.0f ? y : -y;
            float oct;
            d->oct_dc += 0.001f * (a - d->oct_dc);
            oct = a - d->oct_dc;
            oct = op1(&d->oct_hp, g->oct_hp_a, oct);
            oct = op1(&d->oct_bp, g->tone_a, oct);
            y = y * (1.0f - 0.40f * g->mix) + oct * (0.8f * 0.40f * g->mix);
        }
        break;
    case TOPO_BLUEBOX:
        y = clip_run(x * g->drive, g, d);
        y = op1(&d->lp, g->lp_a, y);
        {
            /* Triggered flip-flop divider, as in the real pedal (CD4013:
             * two cascaded toggle stages — the stock M103 output taps the
             * SECOND stage, two octaves down, ÷4; the famous mod taps the
             * first stage for ÷2).  A Schmitt comparator watches the fuzz
             * output (IC1b in the original) and clocks the first stage
             * once per input cycle; the second stage toggles the audible
             * square only on alternate clocks, giving exactly f/4.
             * Amplitude follows the fuzz envelope (the original's Q2/Q3
             * envelope gating).  Stacked units divide by 4 per pass.
             * The comparator swing is a fixed absolute Schmitt band
             * (+-2.2k Q15): below it the divider stops tracking, exactly
             * as the hardware loses lock on quiet parts.  tone_hp holds
             * the first stage's bit. */
            float a = y > 0.0f ? y : -y;
            float sq;
            d->env += (a > d->env ? 0.03f : 0.0015f) * (a - d->env);
            if (d->oct_bp == 0.0f) d->oct_bp = y >= 0.0f ? 1.0f : -1.0f;
            {
                float h = 2200.0f;
                if (y < -h) {
                    d->oct_dc = 1.0f;   /* armed by the negative swing */
                } else if (y > h && d->oct_dc > 0.5f) {
                    d->oct_dc = 0.0f;
                    if (d->tone_hp > 0.5f) {
                        d->tone_hp = 0.0f;
                        d->oct_bp = -d->oct_bp;   /* second stage flips */
                    } else {
                        d->tone_hp = 1.0f;        /* first stage only */
                    }
                }
            }
            sq = d->oct_bp * d->env;
            sq = op1(&d->oct_hp, g->oct_hp_a, sq);
            y = y * (1.0f - g->mix) + sq * (1.25f * g->mix);
            y = op1(&d->tone, g->tone_a, y);   /* output treble cap */
        }
        break;
    case TOPO_GOLD:
        y = clip_run(x * g->drive, g, d);
        y = op1(&d->lp, g->lp_a, y);
        {
            float a = y > 0.0f ? y : -y;
            float k = a > d->env ? 0.0101f : 0.000250f;
            d->env += k * (a - d->env);
            y *= 1.0f - 0.35f * g->mix * (d->env / (6400.0f + d->env));
        }
        y = op1(&d->tone, g->tone_a, y);
        break;
    default:
        return x;
    }
    y = ap1_colour(&d->ph_z[0], g->ap_a[0], y);
    y = ap1_colour(&d->ph_z[1], g->ap_a[1], y);
    /* The two transistor fuzz families have opposite output coupling polarity:
     * the Ge/Ge percolator pushes a leading tooth, the op-amp Muff a lagging
     * one.  That extra all-pass is part of the pedal, not a separate LFO. */
    if (g->topo == TOPO_PERC)
        y = ap1_colour(&d->ph_z[2], 0.85f, y);
    else if (g->topo == TOPO_FUZZOP)
        y = ap1_colour(&d->ph_z[2], -0.85f, y);
    y = bq_run(&dirt_eq[side][c][s], y);
    if (g->eq2_on) y = bq_run(&dirt_tone2[side][c][s], y);
    if (g->fx == NIMB_FX_METAL) y = bq_run(&dirt_post[side][c][s], y);
    return y * g->level;
}

/* --------------------------------------------------------------- settings --- */

void nimb_engine_defaults(nimb_settings_t *s)
{
    uint32_t c, i, sidx;
    memset(s, 0, sizeof *s);
    s->magic = NIMB_SETTINGS_MAGIC;
    s->bpm = 120u;
    {
        /* First boot is a blank desk of four IDENTICAL strips: every insert
         * slot empty, every channel volume (OUT) at 0 (unity), and every
         * panel control (gain/EQ/pan/loop) the same on all four strips, so
         * the strips drone bare in unison until the player patches inserts
         * in or deliberately unbalances the panel.  The fixed EQ knobs are
         * set for the hardware layout centred on the loop's energy
         * (200 Hz shelf / 800 Hz peak Q=0.9 / 6.5 kHz shelf, gain only,
         * plus the half-throw post-insert trim).  EQ and pan start at
         * natural: every band 0, pan dead centre, gain 0. */
        static const int8_t gain0[NIMB_CH] = { 0, 0, 0, 0 };
        static const int8_t low0[NIMB_CH]  = { 0, 0, 0, 0 };
        static const int8_t mid0[NIMB_CH]  = { 0, 0, 0, 0 };
        static const int8_t high0[NIMB_CH] = { 0, 0, 0, 0 };
        static const int8_t out0[NIMB_CH]  = { 0, 0, 0, 0 };
        static const int8_t pan0[NIMB_CH]  = { 0, 0, 0, 0 };
        for (c = 0; c < NIMB_CH; c++) {
            s->ch[c].gain = gain0[c];
            s->ch[c].low = low0[c];
            s->ch[c].mid = mid0[c];
            s->ch[c].high = high0[c];
            s->ch[c].out = out0[c];
            s->ch[c].pan = pan0[c];
            s->ch[c].mute = 0;
            for (i = 0; i < NIMB_CH; i++)
                s->matrix[i][c] = 0;
            for (sidx = 0; sidx < NIMB_SLOTS; sidx++) {
                s->ch[c].fxtype[sidx] = NIMB_FX_NONE;
                s->ch[c].bypass[sidx] = 0;
                for (i = 0; i < NIMB_FX_PARAMS; i++)
                    s->ch[c].fxparam[sidx][i] = 0;
            }
        }
        /* The reference is near-mono: equal monitor sends make each strip's
         * finished output feed both sides, identically from every strip. */
        for (i = 0; i < NIMB_CH; i++)
            for (c = 0; c < NIMB_CH; c++)
                s->matrix[i][c] = 56;
    }
    /* First boot inserts: none.  Every slot on every channel is `NONE`
     * with zeroed controls (set by the loop above); the player patches the
     * desk in from a blank slate. */

    /* Stored loop 420 on every strip becomes a real 319-sample line after
     * the common clock factor, putting the lowest comb near 138 Hz before
     * EQ and insert phase shift, with its harmonics filling the core band
     * above it (a tooth must sit where the panel LOW band and the desk's
     * own low tilt can reach it).  The panel EQ is the fixed
     * 200 Hz / 800 Hz / 6.5 kHz layout. */
    s->loop[0] = 420u;
    s->loop[1] = 420u;
    s->loop[2] = 420u;
    s->loop[3] = 420u;
    /* Slow, independent component drift: the 0.5 Hz walk moves gain, EQ and
     * loop clock by a small amount.  It is thermal instability, not a stored
     * sequencer or a tempo-locked modulation source. */
    s->drift_depth = 25u;
    s->drift_rate = 2u;                         /* 0.5 Hz stochastic walk */
    s->drift_mode = NIMB_DRIFT_OU;
    s->unit_noise = 3u;                         /* low seed: colour without a hiss bed */
    s->os_enable = 1u;                          /* 2x clippers on */
}

static int settings_valid(const nimb_settings_t *s, uint32_t magic,
                          uint32_t loop_min, uint32_t loop_limit)
{
    uint32_t c, i, j;
    if (s->magic != magic || bpm_centi_of(s) < 60u || bpm_centi_of(s) > 120000u || s->rsv[0] > 99u)
        return 0;
    for (c = 0; c < NIMB_CH; c++) {
        if (s->ch[c].gain < -120 || s->ch[c].gain > 120 ||
            s->ch[c].out  < -120 || s->ch[c].out  > 120 ||
            s->ch[c].low  < -120 || s->ch[c].low  > 120 ||
            s->ch[c].mid  < -120 || s->ch[c].mid  > 120 ||
            s->ch[c].high < -120 || s->ch[c].high > 120 ||
            s->ch[c].pan  < -127 || s->ch[c].pan  > 127 ||
            s->ch[c].mute > 1u)
            return 0;
        for (i = 0; i < NIMB_CH; i++)
            if (s->matrix[i][c] < -127 || s->matrix[i][c] > 127) return 0;
        for (i = 0; i < NIMB_SLOTS; i++) {
            if (s->ch[c].fxtype[i] >= NIMB_FX_N || s->ch[c].bypass[i] > 1u) return 0;
            for (j = 0; j < NIMB_FX_PARAMS; j++)
                if (s->ch[c].fxparam[i][j] < -127 || s->ch[c].fxparam[i][j] > 127) return 0;
        }
        if (s->loop[c] < loop_min || s->loop[c] > loop_limit) return 0;
    }
    if (s->drift_depth > 100u || s->drift_rate >= NIMB_DRIFT_RATES_N ||
        s->drift_mode > NIMB_DRIFT_OU || s->unit_noise > 100u || s->os_enable > 1u)
        return 0;
    return 1;
}

int nimb_engine_valid(const nimb_settings_t *s)
{
    return settings_valid(s, NIMB_SETTINGS_MAGIC, NIMB_LOOP_MIN, NIMB_LOOP_LIMIT);
}

/* The 164-byte NIM2/NIM3 object has four parameter slots per insert.  It is
 * decoded field-by-field; no legacy struct is ever cast over the new one. */
typedef struct {
    uint32_t magic;
    uint16_t bpm;
    int8_t matrix[NIMB_CH][NIMB_CH];
    struct {
        int8_t  gain, low, mid, high, out, pan;
        uint8_t mute;
        uint8_t fxtype[NIMB_SLOTS];
        int8_t  fxparam[NIMB_SLOTS][4];
        uint8_t bypass[NIMB_SLOTS];
    } ch[NIMB_CH];
    uint16_t loop[NIMB_CH];
    uint8_t drift_depth, drift_rate, drift_mode, unit_noise, os_enable;
    uint8_t rsv[5];                    /* three reserved + two alignment bytes */
} nimb_legacy_settings_t;

int nimb_engine_migrate_legacy(const uint8_t raw[NIMB_SETTINGS_LEGACY_BYTES],
                               nimb_settings_t *out)
{
    nimb_legacy_settings_t old;
    nimb_settings_t t;
    uint32_t c, i, sidx;

    if (!raw || !out) return 0;
    memcpy(&old, raw, sizeof old);
    if (old.magic != NIMB_SETTINGS_MAGIC_V2 && old.magic != NIMB_SETTINGS_MAGIC_V3)
        return 0;
    memset(&t, 0, sizeof t);
    t.magic = NIMB_SETTINGS_MAGIC_V3;
    t.bpm = old.bpm;
    for (c = 0; c < NIMB_CH; c++) {
        for (i = 0; i < NIMB_CH; i++) t.matrix[i][c] = old.matrix[i][c];
        t.ch[c].gain = old.ch[c].gain;
        t.ch[c].low = old.ch[c].low;
        t.ch[c].mid = old.ch[c].mid;
        t.ch[c].high = old.ch[c].high;
        t.ch[c].out = old.ch[c].out;
        t.ch[c].pan = old.ch[c].pan;
        t.ch[c].mute = old.ch[c].mute;
        for (sidx = 0; sidx < NIMB_SLOTS; sidx++) {
            t.ch[c].fxtype[sidx] = old.ch[c].fxtype[sidx];
            t.ch[c].bypass[sidx] = old.ch[c].bypass[sidx];
            for (i = 0; i < 4u; i++)
                t.ch[c].fxparam[sidx][i] = old.ch[c].fxparam[sidx][i];
        }
        t.loop[c] = old.loop[c];
        if (old.magic == NIMB_SETTINGS_MAGIC_V2) t.loop[c] = (uint16_t)(t.loop[c] * 2u);
    }
    t.drift_depth = old.drift_depth;
    t.drift_rate = old.drift_rate;
    t.drift_mode = old.drift_mode;
    t.unit_noise = old.unit_noise;
    t.os_enable = old.os_enable;
    if (t.magic == NIMB_SETTINGS_MAGIC_V3 &&
        !settings_valid(&t, NIMB_SETTINGS_MAGIC_V3, NIMB_LOOP_MIN, NIMB_LOOP_LIMIT))
        return 0;
    for (c = 0; c < NIMB_CH; c++) {
        for (sidx = 0; sidx < NIMB_SLOTS; sidx++) {
            uint8_t was = t.ch[c].fxtype[sidx];
            uint8_t now = nimb_fx_migrate_type(was);
            int8_t fresh[NIMB_FX_PARAMS];
            nimb_fx_defaults(now, fresh);
            t.ch[c].fxtype[sidx] = now;
            for (i = 0; i < NIMB_FX_PARAMS; i++) {
                if (was != now) t.ch[c].fxparam[sidx][i] = fresh[i];
                else if (i >= 4u) t.ch[c].fxparam[sidx][i] = fresh[i];
            }
            if (was == 11u)   /* deleted SWEDE preset: all-controls-max HM1 */
                for (i = 0; i < NIMB_FX_PARAMS; i++) t.ch[c].fxparam[sidx][i] = 127;
        }
    }
    t.magic = NIMB_SETTINGS_MAGIC_V4;
    *out = t;
    return 1;
}

int nimb_engine_migrate_v2(nimb_settings_t *s)
{
    uint32_t c;
    if (!s || !settings_valid(s, NIMB_SETTINGS_MAGIC_V2,
                             NIMB_LOOP_MIN_V2, NIMB_LOOP_LIMIT_V2))
        return 0;
    for (c = 0; c < NIMB_CH; c++)
        s->loop[c] = (uint16_t)(s->loop[c] * 2u);
    s->magic = NIMB_SETTINGS_MAGIC;
    return 1;
}

/* Small-signal gain of the insert chain.  The calibration below cancels the
 * unit's fixed drive so the DRIVE knob changes clipping, not loop radius, but
 * it deliberately leaves LEVEL out: a pedal's output knob is a real loop-gain
 * control, so turning it down must be able to take a strip subcritical. */
static float insert_small_gain(uint32_t c, const nimb_settings_t *s)
{
    float g = 1.0f;
    uint32_t sidx;
    for (sidx = 0; sidx < NIMB_SLOTS; sidx++) {
        uint8_t type = s->ch[c].fxtype[sidx];
        float v;
        if (s->ch[c].bypass[sidx] || type == NIMB_FX_NONE) continue;
        if (type == NIMB_FX_BLUEBOX) {
            /* The heard path is the divider square, whose level follows
             * the envelope, not the fuzz drive the generic dirt branch
             * would cancel: calibrate it like the OC-2 divider. */
            g *= 0.55f;
        } else if (nimb_fx_is_drive(type)) {
            v = fm_fabsf(dcfg[c][sidx].drive);
            if (v < 0.01f) v = 0.01f;
            else if (v > 8.0f) v = 8.0f;
            g *= v;
        } else if (type == NIMB_FX_PHASE) {
            /* Dry/wet all-pass never exceeds unity and dips a little at the
             * moving notch; leave headroom so the loop still finds unity. */
            g *= 0.80f;
        } else if (type == NIMB_FX_OC2) {
            g *= 0.55f;   /* divider/square mix loses most of the fundamental */
        } else if (type == NIMB_FX_CE1) {
            /* CE-1's LEVEL CONTROL drive scaling (0.675 at defaults) is a
             * fixed insert loss the loop calibration must cover, like the
             * dirt drives; the knob still moves the real gain around it. */
            v = fm_fabsf(mcfg[c][sidx].drive);
            if (v < 0.2f) v = 0.2f;
            else if (v > 1.0f) v = 1.0f;
            g *= v;
        } else if (type == NIMB_FX_L6_PATTERN) {
            g *= 0.55f;   /* pattern gate averages ~half level at defaults */
        } else {
            /* Resonant-band and gated inserts can lose the comb tooth almost
             * entirely at their fixed centres; compensate like the dirt trims. */
            uint8_t fam = mod_family(type);
            if (fam == MF_WAH || fam == MF_AUTOWAH) g *= 0.50f;
            else if (fam == MF_GATE) g *= 0.70f;
            else if (fam == MF_COMP) g *= 0.55f;   /* CS-3 sustain reduction at defaults */
            else if (fam == MF_SLICE) g *= 0.65f;  /* slicer duty cycle gates level */
            else if (fam == MF_REVERB)
                /* wet/dry diffusion dip at the teeth; the ducking modes
                 * additionally swallow the wet tail under sustained signal */
                g *= (type == NIMB_FX_RV6DYN || type == NIMB_FX_VZDUCKING) ? 0.50f : 0.70f;
        }
    }
    if (g < 0.01f) g = 0.01f;
    else if (g > 8.0f) g = 8.0f;
    return g;
}

/* Gain compensation above must not change a model's character, so it cancels
 * out of loop_cal.  The real loop gain also depends on each unit's coupling
 * filters and clipping curve: soft/hard-clipping pedals lose far more at the
 * selected comb tooth than a clean boost does.  These measured trims put every
 * model past unity when it is the only active strip, without changing its
 * topology or its knob mapping. */
static const float MODEL_BOOST[NIMB_FX_N] = {
    [NIMB_FX_CLEAN]    =    0.0f,
    [NIMB_FX_TREBLE]   =  500.0f,
    [NIMB_FX_SCREAM]   = 1250.0f,
    [NIMB_FX_PONY]     =  800.0f,
    [NIMB_FX_RODENT]   = 1000.0f,
    [NIMB_FX_DS1]      = 1000.0f,
    [NIMB_FX_DISTP]    = 1000.0f,
    [NIMB_FX_OD250]    = 1000.0f,
    [NIMB_FX_OCD]      = 1000.0f,
    [NIMB_FX_HM1]      = 1000.0f,
    [NIMB_FX_METAL]    = 1500.0f,
    [NIMB_FX_GOLD]     = 1000.0f,
    [NIMB_FX_PUFF]     =    0.0f,
    [NIMB_FX_OPUFF]    =    0.0f,
    [NIMB_FX_FF]       =    0.0f,
    [NIMB_FX_PERC]     =    0.0f,
    [NIMB_FX_OCTFUZZ]  = 1000.0f,
    [NIMB_FX_BLUEBOX]  = 1200.0f,
    [NIMB_FX_DLY]      = 1000.0f,
    [NIMB_FX_PHASE]    =    0.0f,
};

static float insert_target_boost(uint32_t c, const nimb_settings_t *s)
{
    uint32_t sidx;
    float boost = 0.0f;
    for (sidx = 0; sidx < NIMB_SLOTS; sidx++) {
        uint8_t type = nimb_fx_migrate_type(s->ch[c].fxtype[sidx]);
        if (s->ch[c].bypass[sidx] || type == NIMB_FX_NONE) continue;
        boost += MODEL_BOOST[type];
    }
    return boost;
}

void nimb_engine_apply(const nimb_settings_t *s)
{
    uint32_t c, i, sidx, side;
    int os_changed = (cfg.os_enable != s->os_enable);

    bpm_now = (float)bpm_centi_of(s) * 0.01f;   /* tap tempo applies to this whole config pass */

    for (c = 0; c < NIMB_CH; c++) {
        {
            /* Realtime delay in strip samples: a continuous time, not a
             * buffer size.  Changing it only moves the read head. */
            float dly = (float)s->loop[c] * va_loop_factor[c] * ((float)NIMB_SRATE / 44100.0f);
            if (dly < 12.0f) dly = 12.0f;
            else if (dly > (float)NIMB_LOOP_SAMPLES - 2.0f) dly = (float)NIMB_LOOP_SAMPLES - 2.0f;
            loop_delay[c] = dly;
        }
        /* Muting silences the strip structurally (the tick skips it); drop any
         * pending strike and quantiser error so nothing stale speaks on unmute. */
        if (s->ch[c].mute && !cfg.ch[c].mute) {
            inj_pending[c] = 0;
            qerr_l[c] = 0.0f;
            qerr_r[c] = 0.0f;
        }
        for (sidx = 0; sidx < NIMB_SLOTS; sidx++) {
            uint8_t want = nimb_fx_migrate_type(s->ch[c].fxtype[sidx]);
            uint8_t changed = (want != cfg.ch[c].fxtype[sidx]) ||
                              (s->ch[c].bypass[sidx] && !cfg.ch[c].bypass[sidx]);
            /* Unchanged slot (type/bypass/params) needs no reconfigure: during
             * a knob turn only the touched slot pays its config cost.  A tempo
             * change still reconfigures the modulation/delay slots it scales. */
            uint8_t same = want == cfg.ch[c].fxtype[sidx] &&
                           s->ch[c].bypass[sidx] == cfg.ch[c].bypass[sidx];
            uint32_t pi;
            if (same) {
                for (pi = 0; pi < NIMB_FX_PARAMS; pi++)
                    if (s->ch[c].fxparam[sidx][pi] != cfg.ch[c].fxparam[sidx][pi]) { same = 0; break; }
            }
            uint8_t skip_base = same && s->bpm == cfg.bpm && s->rsv[0] == cfg.rsv[0];
            {
                uint8_t fam = mod_family(want);
                fx_kind[c][sidx] = want == NIMB_FX_DLY ? FXK_DELAY :
                                   want == NIMB_FX_PHASE ? FXK_PHASE :
                                   nimb_fx_is_drive(want) ? FXK_DRIVE :
                                   fam != MF_NONE ? FXK_MOD : FXK_NONE;
                /* captured before either side's mod_config rewrites g->mode */
                {
                    uint8_t keep_state = mcfg[c][sidx].mode == want;
                for (side = 0; side < 2u; side++)
                if (!(skip_base && (want == NIMB_FX_NONE || fx[side][c][sidx].block != 0))) {
                if (want == NIMB_FX_DLY) {
                    if (fx[side][c][sidx].block && fx[side][c][sidx].kind != 1u) {
                        nimb_pool_free(fx[side][c][sidx].block);
                        fx[side][c][sidx].block = 0;
                        fx[side][c][sidx].bank_ptr = NULL;
                    }
                    if (!fx[side][c][sidx].block) {
                        uint16_t blk;
                        if (nimb_pool_alloc(NIMB_DLY_BYTES, &blk)) {
                            fx[side][c][sidx].block = blk;
                            fx[side][c][sidx].bank_ptr = (int16_t *)nimb_pool_ptr(blk);
                            fx[side][c][sidx].len = NIMB_DLY_SAMPLES;
                            fx[side][c][sidx].w = 0;
                            fx[side][c][sidx].kind = 1u;
                            fx[side][c][sidx].qerr = 0.0f;
                            bank_clear_async(nimb_pool_ptr(blk), NIMB_DLY_BYTES);
                        } else {
                            fx[side][c][sidx].block = 0xFFFFu;    /* out of memory: hard-wire it */
                            fx[side][c][sidx].bank_ptr = NULL;
                        }
                    }
                    delay_config(c, &fx[side][c][sidx], s->ch[c].fxparam[sidx]);
                } else if (want == NIMB_FX_DD8GLT) {
                    if (fx[side][c][sidx].block && fx[side][c][sidx].kind != 3u) {
                        nimb_pool_free(fx[side][c][sidx].block);
                        fx[side][c][sidx].block = 0;
                        fx[side][c][sidx].bank_ptr = NULL;
                    }
                    if (!fx[side][c][sidx].block) {
                        uint16_t blk;
                        if (nimb_pool_alloc(NIMB_DD8_BYTES, &blk)) {
                            fx[side][c][sidx].block = blk;
                            fx[side][c][sidx].bank_ptr = (int16_t *)nimb_pool_ptr(blk);
                            fx[side][c][sidx].len = NIMB_DD8_SAMPLES;
                            fx[side][c][sidx].w = 0;
                            fx[side][c][sidx].kind = 3u;
                            fx[side][c][sidx].qerr = 0.0f;
                            bank_clear_async(nimb_pool_ptr(blk), NIMB_DD8_BYTES);
                        } else {
                            fx[side][c][sidx].block = 0xFFFFu;
                            fx[side][c][sidx].bank_ptr = NULL;
                        }
                    }
                    mod_config(c, sidx, want, s->ch[c].fxparam[sidx], side, keep_state);
                    if (info_of(want)->tap && bpm_centi_of(s) >= 60u) {
                        mcfg[c][sidx].rate *= bpm_now / 120.0f;   /* tapped tempo */
                        if (want == NIMB_FX_DD5REV || want == NIMB_FX_SWATER) {
                            /* D.TIME / BBD line length: scale inversely with tempo */
                            uint32_t w = (uint32_t)((float)mcfg[c][sidx].line[0] * 120.0f / bpm_now);
                            uint32_t lo = want == NIMB_FX_DD5REV ? 46u : 23u;
                            if (w < lo) w = lo;
                            else if (w > 9550u) w = 9550u;
                            mcfg[c][sidx].line[0] = (uint16_t)w;
                        } else if ((want >= NIMB_FX_HOF2ROOM && want <= NIMB_FX_HOF2LOFI) ||
                                   (want >= NIMB_FX_CTXROOM && want <= NIMB_FX_CTXDELAY) ||
                                   (want >= NIMB_FX_VZ63SPRING && want <= NIMB_FX_VZECHO) ||
                                   want == NIMB_FX_RV7REV) {
                            /* Reverb pre-delay / reverse window (samples in depth):
                             * scale inversely with tempo, bank limits kept. */
                            float d = mcfg[c][sidx].depth * 120.0f / bpm_now;
                            float lo = want == NIMB_FX_RV7REV ? 12.0f : 4.0f;
                            float hi = want == NIMB_FX_RV7REV ? 22400.0f : (float)(NIMB_MOD_SAMPLES - 4u * NIMB_REV_SLICE - 100u);
                            if (d < lo) d = lo;
                            else if (d > hi) d = hi;
                            mcfg[c][sidx].depth = d;
                        }
                    }
                } else if (fam != MF_NONE) {
                    /* Bank size by model: DD-5 reverse gets a DD-8-class bank
                     * (200 ms blocks vs the old 78 ms), RV-7 reverse a 1 s bank
                     * for its swell window.  Pool exhaustion hard-wires dry. */
                    uint32_t bank_bytes = want == NIMB_FX_RV7REV ? NIMB_BIGREV_BYTES
                                        : want == NIMB_FX_DD5REV ? NIMB_DD8_BYTES : NIMB_MOD_BYTES;
                    uint16_t bank_kind = want == NIMB_FX_RV7REV ? 4u
                                       : want == NIMB_FX_DD5REV ? 3u : 2u;
                    uint16_t bank_len = want == NIMB_FX_RV7REV ? NIMB_BIGREV_SAMPLES
                                      : want == NIMB_FX_DD5REV ? NIMB_DD8_SAMPLES : NIMB_MOD_SAMPLES;
                    if (fx[side][c][sidx].block && fx[side][c][sidx].kind != bank_kind) {
                        nimb_pool_free(fx[side][c][sidx].block);
                        fx[side][c][sidx].block = 0;
                        fx[side][c][sidx].bank_ptr = NULL;
                    }
                    if (!fx[side][c][sidx].block) {
                        uint16_t blk;
                        if (nimb_pool_alloc(bank_bytes, &blk)) {
                            fx[side][c][sidx].block = blk;
                            fx[side][c][sidx].bank_ptr = (int16_t *)nimb_pool_ptr(blk);
                            fx[side][c][sidx].len = bank_len;
                            fx[side][c][sidx].kind = bank_kind;
                            fx[side][c][sidx].w = 0;
                            fx[side][c][sidx].qerr = 0.0f;
                            bank_clear_async(nimb_pool_ptr(blk), bank_bytes);
                        } else {
                            fx[side][c][sidx].block = 0xFFFFu;
                            fx[side][c][sidx].bank_ptr = NULL;
                        }
                    }
                    mod_config(c, sidx, want, s->ch[c].fxparam[sidx], side, keep_state);
                    if (info_of(want)->tap && bpm_centi_of(s) >= 60u) {
                        mcfg[c][sidx].rate *= bpm_now / 120.0f;   /* tapped tempo */
                        if (want == NIMB_FX_DD5REV || want == NIMB_FX_SWATER) {
                            /* D.TIME / BBD line length: scale inversely with tempo */
                            uint32_t w = (uint32_t)((float)mcfg[c][sidx].line[0] * 120.0f / bpm_now);
                            uint32_t lo = want == NIMB_FX_DD5REV ? 46u : 23u;
                            if (w < lo) w = lo;
                            else if (w > 9550u) w = 9550u;
                            mcfg[c][sidx].line[0] = (uint16_t)w;
                        } else if ((want >= NIMB_FX_HOF2ROOM && want <= NIMB_FX_HOF2LOFI) ||
                                   (want >= NIMB_FX_CTXROOM && want <= NIMB_FX_CTXDELAY) ||
                                   (want >= NIMB_FX_VZ63SPRING && want <= NIMB_FX_VZECHO) ||
                                   want == NIMB_FX_RV7REV) {
                            /* Reverb pre-delay / reverse window (samples in depth):
                             * scale inversely with tempo, bank limits kept. */
                            float d = mcfg[c][sidx].depth * 120.0f / bpm_now;
                            float lo = want == NIMB_FX_RV7REV ? 12.0f : 4.0f;
                            float hi = want == NIMB_FX_RV7REV ? 22400.0f : (float)(NIMB_MOD_SAMPLES - 4u * NIMB_REV_SLICE - 100u);
                            if (d < lo) d = lo;
                            else if (d > hi) d = hi;
                            mcfg[c][sidx].depth = d;
                        }
                    }
                } else if (fx[side][c][sidx].block) {
                    nimb_pool_free(fx[side][c][sidx].block);
                    fx[side][c][sidx].block = 0;
                    fx[side][c][sidx].bank_ptr = NULL;
                    fx[side][c][sidx].len = 0;
                    fx[side][c][sidx].w = 0;
                    fx[side][c][sidx].kind = 0;
                }
                }   /* !skip_mod */
                }   /* keep_state scope */
            }
            for (side = 0; side < 2u; side++) fx[side][c][sidx].carry = s->ch[c].bypass[sidx] &&
                                ((want == NIMB_FX_DD8GLT || want == NIMB_FX_RV7REV) &&
                                 s->ch[c].fxparam[sidx][3] > 0) ? 1u : 0u;
            if (!same && nimb_fx_is_drive(want))
                { dirt_config(c, sidx, want, s->ch[c].fxparam[sidx]);
                dirt_eq[1][c][sidx] = dirt_eq[0][c][sidx];
                dirt_tone2[1][c][sidx] = dirt_tone2[0][c][sidx];
                dirt_pre[1][c][sidx] = dirt_pre[0][c][sidx];
                dirt_post[1][c][sidx] = dirt_post[0][c][sidx]; }
            if (!same && want == NIMB_FX_PHASE)
                phase_config(c, sidx, s->ch[c].fxparam[sidx]);
            for (side = 0; side < 2u; side++) if (changed || os_changed) {
                dst[side][c][sidx].hp = dst[side][c][sidx].lp = dst[side][c][sidx].tone = 0.0f;
                dst[side][c][sidx].tone_hp = 0.0f;
                dst[side][c][sidx].env = 0.0f;
                fx[side][c][sidx].dly_z = 0.0f;
                fx[side][c][sidx].dly_lp_a = op1_a(va_dly_lp[c]);
                dst[side][c][sidx].os_prev = 0.0f;
                dst[side][c][sidx].fb_z = 0.0f;
                dst[side][c][sidx].slew_z = 0.0f;
                dst[side][c][sidx].os_init = 0;
                memset(dst[side][c][sidx].os_hist, 0, sizeof dst[side][c][sidx].os_hist);
                memset(dst[side][c][sidx].ph_ap, 0, sizeof dst[side][c][sidx].ph_ap);
                memset(dst[side][c][sidx].ph_z, 0, sizeof dst[side][c][sidx].ph_z);
                dst[side][c][sidx].ph_phase = va_lfo_phase[c][sidx];
                dst[side][c][sidx].ph_ctrl = 0;
                dst[side][c][sidx].ph_fb = 0.0f;
                dst[side][c][sidx].oct_dc = dst[side][c][sidx].oct_hp = dst[side][c][sidx].oct_bp = 0.0f;
                dirt_eq[side][c][sidx].z1 = dirt_eq[side][c][sidx].z2 = 0.0f;
                dirt_tone2[side][c][sidx].z1 = dirt_tone2[side][c][sidx].z2 = 0.0f;
                dirt_post[side][c][sidx].z1 = dirt_post[side][c][sidx].z2 = 0.0f;
                dirt_pre[side][c][sidx].z1 = dirt_pre[side][c][sidx].z2 = 0.0f;
            }
        }

        ingain[c] = fm_db2lin((float)s->ch[c].gain * 0.125f);
        outgain[c] = fm_db2lin((float)s->ch[c].out * 0.125f);
        {
            float p = (float)s->ch[c].pan / 127.0f;
            /* -127 = hard left, 0 = centre, +127 = hard right: a quarter
             * circle, not the half circle that made 0 a hard right pan. */
            float a = (p + 1.0f) * (float)(FM_PI * 0.25);
            spread_l[c] = fm_cosf(a);
            spread_r[c] = fm_sinf(a);
        }
        eq_base[c][0] = s->ch[c].low;
        eq_base[c][1] = s->ch[c].mid;
        eq_base[c][2] = s->ch[c].high;
        bq_eq_band(&bq[c][0][0], s->ch[c].low,  0u);
        bq_eq_band(&bq[c][0][1], s->ch[c].low,  0u);
        bq_eq_band(&bq[c][1][0], s->ch[c].mid,  1u);
        bq_eq_band(&bq[c][1][1], s->ch[c].mid,  1u);
        bq_eq_band(&bq[c][2][0], s->ch[c].high, 2u);
        bq_eq_band(&bq[c][2][1], s->ch[c].high, 2u);
        for (i = 0; i < 2u; i++) {
            bq_lowshelf(&tilt_l[c][i][0], va_sub_f[c], va_sub_db[c]);
            bq_peak(&tilt_l[c][i][1], va_tilt_lo_f[c], va_tilt_lo_db[c]);
        }
        bq_highshelf(&tilt_h[c][0], va_tilt_hi_f[c], va_tilt_hi_db[c]);
        bq_highshelf(&tilt_h[c][1], va_tilt_hi_f[c], va_tilt_hi_db[c]);
        bq_lowpass_at(&tilt_t[c][0], va_tilt_top_f[c], 0.707f, (float)NIMB_SRATE);
        bq_lowpass_at(&tilt_t[c][1], va_tilt_top_f[c], 0.707f, (float)NIMB_SRATE);
        for (i = 0; i < NIMB_CH; i++)
            /* Monitor-send trim (unity on every send: identical strips). */
            mx[i][c] = (float)s->matrix[i][c] / 127.0f * va_matrix_trim[i][c];
        /* Isolation does not mean silence: the diagonal self send always has a
         * small private feedback floor, even if the player zeroes that bar.
         * The floor keeps the diagonal polarity instead of flipping a small
         * negative send positive. */
        self_fb[c] = fm_fabsf(mx[c][c]) > 0.05f ? mx[c][c]
                     : (mx[c][c] < 0.0f ? -0.05f : 0.05f);
        {
            /* Monitor routing only.  The two left-row and two right-row sends
             * set this strip's absolute contribution to the stereo bus; they
             * never feed another strip's input.  Sends are not normalised
             * away, so turning a strip's matrix row down really fades it. */
            route_l[c] = fm_fabsf(mx[c][0]) + fm_fabsf(mx[c][1]);
            route_r[c] = fm_fabsf(mx[c][2]) + fm_fabsf(mx[c][3]);
        }
        {
            /* Calibrate well above unity at the default gain and output: the
             * envelope sets the final radius.  The knobs still decide which
             * side of the singing threshold the player is on. */
            float eqpk = (float)fm_db2lin((float)s->ch[c].low  * 0.12f);
            float m = (float)fm_db2lin((float)s->ch[c].mid  * 0.12f);
            float h = (float)fm_db2lin((float)s->ch[c].high * 0.12f);
            float refgain = fm_db2lin(64.0f * 0.125f);
            float static_g, target, db;
            if (m > eqpk) eqpk = m;
            if (h > eqpk) eqpk = h;
            cal_eq[c] = eqpk;
            cal_fx[c] = insert_small_gain(c, s);
            /* Insert makeup only.  The denominator uses the fixed factory
             * desk reference (va_cal_ref), not the player's current EQ, pan
             * or matrix: those controls must move the real loop gain.  The
             * mono insert round trip at the factory reference is inside
             * va_cal_ref. */
            static_g = refgain * cal_fx[c] * va_cal_ref[c];
            if (static_g < 0.01f) static_g = 0.01f;
            db = (NIMB_GROWTH_DB_S + insert_target_boost(c, s))
               * loop_delay[c] / (float)NIMB_SRATE;
            /* va_radius[] is the common fixed radius trim (same on all four
             * strips, like every other va_* constant). */
            target = fm_db2lin(db) * va_radius[c];
            loop_cal[c] = target / static_g;
            if (loop_cal[c] < 0.05f) loop_cal[c] = 0.05f;
            else if (loop_cal[c] > 16.0f) loop_cal[c] = 16.0f;
            {
                /* The knobs are the player's loop-growth control.  Report the
                 * resulting dB/s so the UI and renders can say HISS/EDGE/SING. */
                float self_ref = va_cal_self_ref[c];
                float self_now = fm_fabsf(self_fb[c]) > 0.01f ? fm_fabsf(self_fb[c]) : 0.01f;
                float spread_now = 0.5f * (spread_l[c] + spread_r[c]);
                float ratio = ingain[c] * outgain[c] / refgain
                            * (eqpk / va_cal_eq_ref[c])
                            * (self_now / self_ref)
                            * (spread_now / 0.705f);
                float ratio_db = 6.0205999f * fm_log2f(ratio > 0.000001f ? ratio : 0.000001f);
                growth_s[c] = NIMB_GROWTH_DB_S
                            + ratio_db * (float)NIMB_SRATE / loop_delay[c];
                if (growth_s[c] > 200.0f) growth_s[c] = 200.0f;
                else if (growth_s[c] < -200.0f) growth_s[c] = -200.0f;
            }
        }
    }
    if (cfg.drift_mode != s->drift_mode || cfg.drift_rate == 0u || s->drift_rate == 0u) {
        memset(drift_ou, 0, sizeof drift_ou);
        drift_phase = 0.0f;
    }
    drift_div = 0;
    cfg = *s;
    bpm_now = (float)bpm_centi_of(&cfg) * 0.01f;
    drift_coeffs_update();
    for (c = 0; c < NIMB_CH; c++) eq_detune(c, 0.0f);
}

void nimb_engine_reset(void)
{
    uint32_t c, i, j, side;
    for (side = 0; side < 2u; side++)
        for (c = 0; c < NIMB_CH; c++)
            for (i = 0; i < NIMB_SLOTS; i++)
                if (fx[side][c][i].block && fx[side][c][i].block != 0xFFFFu)
                    bank_clear_async(nimb_pool_ptr(fx[side][c][i].block),
                           fx[side][c][i].kind == 4u ? NIMB_BIGREV_BYTES :
                           fx[side][c][i].kind == 3u ? NIMB_DD8_BYTES :
                           fx[side][c][i].kind == 2u ? NIMB_MOD_BYTES : NIMB_DLY_BYTES);
    memset(loop_mem, 0, sizeof loop_mem);
    memset(loop_w, 0, sizeof loop_w);
    memset(frz_age, 0, sizeof frz_age);
    memset(frz_on, 0, sizeof frz_on);
    memset(seed_lp, 0, sizeof seed_lp);
    memset(dc_x, 0, sizeof dc_x);
    memset(dc_y, 0, sizeof dc_y);
    memset(va_ap_z, 0, sizeof va_ap_z);
    memset(tap_ap_z, 0, sizeof tap_ap_z);
    memset(dst, 0, sizeof dst);
    memset(mst, 0, sizeof mst);
    for (side = 0; side < 2u; side++)
        for (c = 0; c < NIMB_CH; c++)
            for (i = 0; i < NIMB_SLOTS; i++) {
                dst[side][c][i].ph_phase = va_lfo_phase[c][i];
                mst[side][c][i].flip = 1.0f;   /* OC-2 divider starts armed (negating 0 stays 0) */
                mst[side][c][i].phase = va_lfo_phase[c][i];
                mst[side][c][i].phase2 = va_lfo_phase2[c][i];
            }
    for (side = 0; side < 2u; side++)
        for (c = 0; c < NIMB_CH; c++)
            for (i = 0; i < NIMB_SLOTS; i++) {
                fx[side][c][i].dly_z = 0.0f;
                fx[side][c][i].dly_lp_a = op1_a(va_dly_lp[c]);
                dirt_eq[side][c][i].z1 = dirt_eq[side][c][i].z2 = 0.0f;
                dirt_tone2[side][c][i].z1 = dirt_tone2[side][c][i].z2 = 0.0f;
            }
    memset(inj_env, 0, sizeof inj_env);
    memset((void *)inj_pending, 0, sizeof inj_pending);
    for (c = 0; c < NIMB_CH; c++) {
        for (i = 0; i < 3u; i++) {
            for (j = 0; j < 2u; j++) {
                bq[c][i][j].z1 = 0.0f;
                bq[c][i][j].z2 = 0.0f;
            }
            for (side = 0; side < 2u; side++) {
                postbq[side][c][i].z1 = 0.0f;
                postbq[side][c][i].z2 = 0.0f;
            }
        }
        for (j = 0; j < 2u; j++) {
            tilt_l[c][j][0].z1 = tilt_l[c][j][0].z2 = 0.0f;
            tilt_l[c][j][1].z1 = tilt_l[c][j][1].z2 = 0.0f;
            tilt_h[c][j].z1 = tilt_h[c][j].z2 = 0.0f;
            tilt_t[c][j].z1 = tilt_t[c][j].z2 = 0.0f;
        }
    }
    for (c = 0; c < NIMB_CH; c++) {
        loop_env[c] = 0.0f;
        loop_gain[c] = 1.0f;
        loop_hold[c] = 0;
        qerr_l[c] = 0.0f;
        qerr_r[c] = 0.0f;
        for (side = 0; side < 2u; side++)
            for (i = 0; i < NIMB_SLOTS; i++) {
                fx[side][c][i].w = 0;
                fx[side][c][i].qerr = 0.0f;
                fx[side][c][i].carry = 0;
            }
    }
    memset(drift_v, 0, sizeof drift_v);
    memset(drift_ou, 0, sizeof drift_ou);
    drift_phase = 0.0f;
    drift_div = 0;
    drift_coeffs_update();
    for (c = 0; c < NIMB_CH; c++) {
        chan_rng[c] = engine_seed ^ 0x9E3779B9u;   /* one seed for all strips: identical strips run identical streams */
        sag_g[c] = sag_tgt[c] = 1.0f;
        sag_cnt[c] = NIMB_SRATE + (chan_rng[c] & 0xFFFFu);
        duck_g[c] = duck_tgt[c] = 1.0f;
        duck_cnt[c] = NIMB_SRATE + ((chan_rng[c] >> 8) & 0xFFFFu);
        duck_state[c] = 0u;
        regime_gain[c] = regime_gain_tgt[c] = 1.0f;
        regime_eq[c] = regime_eq_tgt[c] = 0.0f;
        regime_cnt[c] = 0u;
        for (j = 0; j < 2u; j++) contact_amp[c][j] = 0.0f, contact_cnt[c][j] = 0u, contact_dur[c][j] = 0u;
        contact_wait[c] = NIMB_SRATE * (6u + (chan_rng[c] % 10u));
        ev_gain[c] = ev_gain_tgt[c] = 1.0f;
        ev_eq[c] = ev_eq_tgt[c] = 0.0f;
        ev_frac[c] = ev_frac_tgt[c] = 0.0f;
        ev_cnt[c] = (NIMB_SRATE >> 1) + (chan_rng[c] & 0x7FFFu);
    }
    /* The graph already matches the output rate.  Each side gets a gentle
     * 16.5 kHz anti-alias pair, an 80 Hz rumble cut and a broad 2.4 kHz
     * presence lift and a 12 kHz console bandwidth after the regulated loops.
     * A real desk's main path is flat toward the bottom of the audible range
     * apart from its switchable low cut, so the monitor must not throw away
     * the 100-250 Hz body the loops have just grown; the second highpass at
     * 60 Hz still tames masked sub-bass.  None of this decides which comb
     * teeth sing; the player EQ still spans 20 Hz-16 kHz. */
    memset(out_lp, 0, sizeof out_lp);
    bq_lowpass_at(&out_lp[0], 16500.0f, 0.7071f, (float)g_out_rate);
    bq_highpass_at(&out_lp[1], 80.0f, 0.7071f, (float)g_out_rate);
    bq_highpass_at(&out_lp[2], 60.0f, 0.7071f, (float)g_out_rate);
    bq_peak_calc_r(&out_lp[3], 2400.0f, 3.0f, (float)g_out_rate);
    bq_lowpass(&out_lp[4], 12000.0f, 0.7071f);
    bq_lowpass(&out_lp[5], 16500.0f, 0.7071f);
    bq_highpass(&out_lp[6], 80.0f, 0.7071f);
    bq_highpass(&out_lp[7], 60.0f, 0.7071f);
    bq_peak_calc_r(&out_lp[8], 2400.0f, 3.0f, (float)g_out_rate);
    bq_lowpass(&out_lp[9], 12000.0f, 0.7071f);
    bus_x1[0] = bus_x1[1] = 0.0f;
    bus_y1[0] = bus_y1[1] = 0.0f;
    rs_prev_l = rs_prev_r = rs_cur_l = rs_cur_r = 0.0f;
    rs_acc = 0;
    ext_in = NULL;
    ext_frames = 0;
    ext_pos = ext_carry = 0.0f;
    memset(fx_gain, 0, sizeof fx_gain);
    memset(fx_level, 0, sizeof fx_level);
    memset(fx_hang, 0, sizeof fx_hang);
    master_now = 0.0f;
    hist_ready = 0;
}

/* ------------------------------------------------------------------- taps --- */

void nimb_engine_tap(uint32_t ms)
{
    uint32_t i, sum = 0, avg, centi;
    if (tap_n) {
        /* Fresh-start rule: a gap over 100 s always resets (that is also the
         * longest 0.01 Hz interval); once two taps exist, a gap over twice
         * the running average (and over 2 s) resets instead. */
        uint32_t last = taps[(tap_i + 3u) & 3u];
        uint32_t gap = ms > last ? ms - last : 0u;
        uint32_t reset = gap > 110000u;   /* >100 s: fresh start (longest 0.01 Hz interval) */
        if (!reset && tap_n >= 2u && gap > 2000u) {
            uint32_t prev_sum = 0, prev_avg;
            for (i = 1u; i < tap_n; i++)
                prev_sum += taps[i & 3u] > taps[(i - 1u) & 3u] ? taps[i & 3u] - taps[(i - 1u) & 3u] : 0u;
            prev_avg = prev_sum / (tap_n - 1u);
            if (prev_avg && gap > 2u * prev_avg) reset = 1;
        }
        if (reset) tap_n = 0;
    }
    taps[tap_i & 3u] = ms;
    tap_i = (tap_i + 1u) & 3u;
    if (tap_n < 4u) tap_n++;
    if (tap_n < 2u) return;
    for (i = 1u; i < tap_n; i++)
        sum += taps[i & 3u] > taps[(i - 1u) & 3u] ? taps[i & 3u] - taps[(i - 1u) & 3u] : 0u;
    if (!sum) return;
    avg = sum / (tap_n - 1u);
    centi = 6000000u / (avg ? avg : 1u);
    if (centi < 60u) centi = 60u;          /* 0.01 Hz = 0.6 BPM */
    if (centi > 120000u) centi = 120000u;   /* 20 Hz = 1200 BPM */
    bpm_now = (float)centi * 0.01f;
    cfg.bpm = (uint16_t)(centi / 100u);
    cfg.rsv[0] = (uint8_t)(centi % 100u);
}

uint32_t nimb_engine_bpm(void) { return (uint32_t)(bpm_now * 100.0f + 0.5f); }   /* centi-BPM */
uint32_t nimb_engine_watchdog(void) { return watchdog_events; }

void nimb_engine_set_seed(uint32_t seed)
{
    uint32_t c, j;
    engine_seed = seed ? seed : 0x4E494D31u;
    for (c = 0; c < NIMB_CH; c++) {
        chan_rng[c] = engine_seed ^ 0x9E3779B9u;   /* one seed for all strips: identical strips run identical streams */
        sag_g[c] = sag_tgt[c] = 1.0f;
        sag_cnt[c] = NIMB_SRATE + (chan_rng[c] & 0xFFFFu);
        duck_g[c] = duck_tgt[c] = 1.0f;
        duck_cnt[c] = NIMB_SRATE + ((chan_rng[c] >> 8) & 0xFFFFu);
        duck_state[c] = 0u;
        regime_gain[c] = regime_gain_tgt[c] = 1.0f;
        regime_eq[c] = regime_eq_tgt[c] = 0.0f;
        regime_cnt[c] = 0u;
        for (j = 0; j < 2u; j++) contact_amp[c][j] = 0.0f, contact_cnt[c][j] = 0u, contact_dur[c][j] = 0u;
        contact_wait[c] = NIMB_SRATE * (6u + (chan_rng[c] % 10u));
        ev_gain[c] = ev_gain_tgt[c] = 1.0f;
        ev_eq[c] = ev_eq_tgt[c] = 0.0f;
        ev_frac[c] = ev_frac_tgt[c] = 0.0f;
        ev_cnt[c] = (NIMB_SRATE >> 1) + (chan_rng[c] & 0x7FFFu);
    }
}

uint32_t nimb_engine_growth(uint32_t ch)
{
    float env;
    if (ch >= NIMB_CH || cfg.ch[ch].mute) return 0u;
    /* Use the regulated loop envelope, not the static gain estimate: a pedal's
     * LEVEL or a deep EQ cut can take an otherwise "unity" strip subcritical.
     * The envelope is the peak seen by the limiter, refreshed while the loop
     * actually regenerates and decaying to the noise floor when it does not. */
    env = loop_env[ch];
    if (env > 1024.0f) return 2u;               /* sustained regeneration */
    if (env > 128.0f) return 1u;                /* edge / decaying strike */
    return 0u;                                  /* hiss */
}

void nimb_engine_debug(float *out)
{
    /* 16 floats: four per channel (loop_cal, cal_eq, cal_fx, growth_s) for
     * CH1..CH4.  (An earlier 12-float layout only wrote the first three
     * channels and then overwrote CH3's slot with CH1 values.) */
    uint32_t c, i;
    if (!out) return;
    for (i = 0; i < 16u; i++) out[i] = 0.0f;
    for (c = 0; c < NIMB_CH; c++) {
        out[c * 4u]      = loop_cal[c];
        out[c * 4u + 1u] = cal_eq[c];
        out[c * 4u + 2u] = cal_fx[c];
        out[c * 4u + 3u] = growth_s[c];
    }
}

void nimb_engine_toggle_mute(uint32_t ch)
{
    if (ch < NIMB_CH) {
        cfg.ch[ch].mute = (uint8_t)!cfg.ch[ch].mute;
        if (cfg.ch[ch].mute) {
            memset(loop_mem[ch], 0, sizeof loop_mem[ch]);
            loop_w[ch] = 0;
            inj_env[ch] = 0.0f;
        }
    }
}

void nimb_engine_inject(uint32_t ch, uint32_t vel)
{
    if (ch < NIMB_CH) inj_pending[ch] = (uint8_t)(vel ? vel : 1u);
}

/* ----------------------------------------------------------------- engine --- */

static float dd8_tail(uint32_t c, uint32_t s, float x, uint32_t side);
static float rv7_tail(uint32_t c, uint32_t s, float x, uint32_t side);

void nimb_engine_set_output_rate(uint32_t r) { if (r >= 8000u) g_out_rate = r; }

void nimb_engine_set_input(const float *in, int frames)
{
    if (ext_in && ext_frames > 0) {
        float car = ext_pos - (float)(ext_frames - 1);
        ext_carry = car < 0.0f ? 0.0f : car > 1.0f ? 1.0f : car;
    }
    ext_in = in;
    ext_frames = frames > 0 ? frames : 0;
    ext_pos = ext_carry;
}

float nimb_engine_fx_gain(uint32_t ch) { return ch < NIMB_CH ? fx_gain[ch] : 0.0f; }

/* This tick's external sample for a channel, in engine (Q15) domain, plus
 * its presence detector: source select is packed in settings rsv[1]
 * (2 bits per channel: 0 = stereo sum, 1 = L, 2 = R, 3 = off; legacy
 * patches have rsv[1] = 0 = sum).  fx_gain crossfades feedback <-> input. */
static void ext_sample(uint32_t c, float *el, float *er)
{
    float l = 0.0f, r = 0.0f, src;
    uint32_t sel = (cfg.rsv[1] >> (c * 2u)) & 3u;
    if (ext_in && ext_frames > 0) {
        int32_t i0 = (int32_t)ext_pos;
        float fr = ext_pos - (float)i0;
        int32_t i1;
        if (i0 < 0) { i0 = 0; fr = 0.0f; }
        if (i0 > ext_frames - 1) { i0 = ext_frames - 1; fr = 0.0f; }
        i1 = i0 + 1 < ext_frames ? i0 + 1 : i0;
        l = ext_in[2 * i0] * (1.0f - fr) + ext_in[2 * i1] * fr;
        r = ext_in[2 * i0 + 1] * (1.0f - fr) + ext_in[2 * i1 + 1] * fr;
    }
    src = sel == 1u ? l : sel == 2u ? r : sel == 3u ? 0.0f : 0.5f * (l + r);
    {
        float a = src < 0.0f ? -src : src;
        fx_level[c] *= 0.9997f;
        if (a > fx_level[c]) fx_level[c] = a;
        if (sel != 3u && fx_level[c] > 0.02f) fx_hang[c] = 8000u;
        else if (fx_hang[c]) fx_hang[c]--;
        fx_gain[c] += ((fx_hang[c] ? 1.0f : 0.0f) - fx_gain[c]) * 0.0006f;
    }
    {
        /* Pickup/volume interaction: a guitar's source impedance rises as
         * its volume knob turns down, dulling the top end into the first
         * insert.  Modelled as a level-tracked one-pole: quiet playing
         * darkens (~900 Hz), loud playing opens (~7 kHz).  Only audible in
         * FX-board mode (fx_gain), where the external path is heard. */
        float corner = 900.0f + 6100.0f * (fx_level[c] > 0.17f ? 1.0f : fx_level[c] * 5.9f);
        float ca = op1_a(corner);
        src_z[c][0] += ca * (l - src_z[c][0]);
        src_z[c][1] += ca * (r - src_z[c][1]);
        l = src_z[c][0];
        r = src_z[c][1];
    }
    if (sel == 1u) { *el = l * 32767.0f; *er = l * 32767.0f; }
    else if (sel == 2u) { *el = r * 32767.0f; *er = r * 32767.0f; }
    else if (sel == 3u) { *el = 0.0f; *er = 0.0f; }
    else { *el = l * 32767.0f; *er = r * 32767.0f; }
}

static void internal_tick(void)
{
    uint32_t c, sidx;
    float sum_l = 0.0f, sum_r = 0.0f;
    float depth = (float)cfg.drift_depth / 100.0f;

    bank_clear_pump();
    update_drift();
    update_evolve();
    if ((++ge_div & 1023u) == 0u) {
        float innov = (float)((int32_t)(chan_rnd(0) >> 16) - 32768) / 32768.0f;
        ge_wander = 0.9995f * ge_wander + 0.0316f * innov;
        if (ge_wander > 1.0f) ge_wander = 1.0f;
        else if (ge_wander < -1.0f) ge_wander = -1.0f;
    }
    ext_pos += (float)NIMB_SRATE / (float)g_out_rate;

    /* Hard isolation: a strip reads only its own loop and its own self send.
     * The matrix bars route the finished output to the monitor bus below;
     * they never enter another strip's feedback path.  Writes are still
     * committed together at the end of the tick. */
    for (c = 0; c < NIMB_CH; c++) {
        /* Muted strip: contributes nothing to the monitor sum and its loop
         * clock pauses (no reads, no writes, inserts frozen), so no state
         * in a muted channel can ever reach the main output. */
        if (cfg.ch[c].mute) { next_l[c] = 0; next_r[c] = 0; continue; }
        if (cfg.loop[c] >= NIMB_LOOP_LIMIT) {
            if (!frz_on[c]) { frz_on[c] = 1; frz_age[c] = loop_delay[c]; }
            frz_age[c] -= 1.0f;
            if (frz_age[c] < 1.0f) frz_age[c] += loop_delay[c];
        } else frz_on[c] = 0;
        float tap_l = self_fb[c] * loop_tap(c, 0, depth);
        float tap_r = self_fb[c] * loop_tap(c, 1, depth);
        float exl, exr;
        ext_sample(c, &exl, &exr);
        float fxg = fx_gain[c], fbg = 1.0f - fxg;
        float il = fbg * tap_l + fxg * exl;
        float ir = fbg * tap_r + fxg * exr;
        float ol, orr, inj, white, dgain, peak;
        uint8_t pend;

        /* The board's own input-stage noise is now only one source among
         * many: every insert adds its own colour later in the chain. */
        white = (float)((int32_t)(chan_rnd(c) >> 16) - 32768) / 32768.0f;
        seed_lp[c][0] += 0.0450f * (white - seed_lp[c][0]);
        il += fbg * 8.0f * va_noise[c] * (0.55f * white + 0.45f * seed_lp[c][0]);
        il += fbg * contact_tick(c, 0u, chan_rng[c]);
        white = (float)((int32_t)(chan_rnd(c) >> 16) - 32768) / 32768.0f;
        seed_lp[c][1] += 0.0450f * (white - seed_lp[c][1]);
        ir += fbg * 8.0f * va_noise[c] * (0.55f * white + 0.45f * seed_lp[c][1]);
        ir += fbg * contact_tick(c, 1u, chan_rng[c]);

        pend = inj_pending[c];
        if (pend) {
            inj_pending[c] = 0;
            inj_env[c] = (float)pend / 127.0f;
        }
        inj = (float)((int32_t)(chan_rnd(c) >> 20) - 2048) / 2048.0f * inj_env[c] * 5120.0f;
        inj_env[c] *= 0.9908f;                   /* same seconds at 44.1 kHz */
        il += inj * fbg;
        ir += inj * fbg;

        /* Fixed input-stage character: mild asymmetric preamp saturation and
         * a unity-gain transformer all-pass.  Both are inside the feedback
         * loop, so their phase error shifts the strip's resonant comb. */
        il = va_preamp(il, c);
        ir = va_preamp(ir, c);
        il = va_transformer(c, 0, il);
        ir = va_transformer(c, 1, ir);

        dgain = fm_db2lin(drift_v[c] * depth * 1.0f) * ev_gain[c] * regime_gain[c];
        il *= ingain[c] * dgain;
        ir *= ingain[c] * dgain;
        il = bq_run(&bq[c][0][0], il);
        ir = bq_run(&bq[c][0][1], ir);
        il = bq_run(&bq[c][1][0], il);
        ir = bq_run(&bq[c][1][1], ir);
        il = bq_run(&bq[c][2][0], il);
        ir = bq_run(&bq[c][2][1], ir);
        il = bq_run(&tilt_l[c][0][0], il);
        il = bq_run(&tilt_l[c][0][1], il);
        ir = bq_run(&tilt_l[c][1][0], ir);
        ir = bq_run(&tilt_l[c][1][1], ir);
        il = bq_run(&tilt_h[c][0], il);
        ir = bq_run(&tilt_h[c][1], ir);
        il = bq_run(&tilt_t[c][0], il);
        ir = bq_run(&tilt_t[c][1], ir);

        {
            float xl = il, xr = ir;   /* true stereo through the inserts */
            for (sidx = 0; sidx < NIMB_SLOTS; sidx++) {
                uint8_t kind = fx_kind[c][sidx];
                uint8_t type;
                if (kind == FXK_NONE) continue;
                type = cfg.ch[c].fxtype[sidx];
                if (cfg.ch[c].bypass[sidx]) {
                    if (type == NIMB_FX_DD8GLT) {
                        if (fx[0][c][sidx].carry) xl = dd8_tail(c, sidx, xl, 0);
                        if (fx[1][c][sidx].carry) xr = dd8_tail(c, sidx, xr, 1);
                    } else if (type == NIMB_FX_RV7REV) {
                        if (fx[0][c][sidx].carry) xl = rv7_tail(c, sidx, xl, 0);
                        if (fx[1][c][sidx].carry) xr = rv7_tail(c, sidx, xr, 1);
                    } else if (type >= NIMB_FX_VZ63SPRING && type <= NIMB_FX_VZECHO &&
                               mcfg[c][sidx].drive > 0.5f) {
                        /* Verbzilla TRAILS on: combs keep decaying on zero
                         * input and the tail is added over the true bypass. */
                        xl += mod_process(c, sidx, 0.0f, 0);
                        xr += mod_process(c, sidx, 0.0f, 1);
                    }
                    continue;                   /* every other insert stays true bypass */
                }
                switch (kind) {
                case FXK_DELAY:
                    xl = delay_process(c, &fx[0][c][sidx], xl);
                    xr = delay_process(c, &fx[1][c][sidx], xr);
                    break;
                case FXK_PHASE:
                    xl = phase_process(c, sidx, xl, 0);
                    xr = phase_process(c, sidx, xr, 1);
                    break;
                case FXK_DRIVE:
                    xl = dirt_process(c, sidx, xl, 0);
                    xr = dirt_process(c, sidx, xr, 1);
                    break;
                default:
                    xl = mod_process(c, sidx, xl, 0);
                    xr = mod_process(c, sidx, xr, 1);
                    break;
                }
                xl += unit_noise(c, sidx, type, 0); /* accumulated, unit by unit */
                xr += unit_noise(c, sidx, type, 1);
            }
            /* Post-insert EQ trim: the mixer knobs also shape the finished
             * strip spectrum after the inserts, at half throw. */
            xl = bq_run(&postbq[0][c][0], xl);
            xl = bq_run(&postbq[0][c][1], xl);
            xl = bq_run(&postbq[0][c][2], xl);
            xr = bq_run(&postbq[1][c][0], xr);
            xr = bq_run(&postbq[1][c][1], xr);
            xr = bq_run(&postbq[1][c][2], xr);
            ol = xl * outgain[c] * spread_l[c] * loop_cal[c];
            orr = xr * outgain[c] * spread_r[c] * loop_cal[c];
        }

        ol = dc_block(c, 0, ol);
        orr = dc_block(c, 1, orr);

        /* Slow peak regulation: a safety gain servo, not a fast waveshaper.
         * It moves over tens of milliseconds so the limit cycle is set mainly
         * by the strip saturation and the player's gain staging. */
        peak = ol > 0.0f ? ol : -ol;
        {
            float pa = orr > 0.0f ? orr : -orr;
            if (pa > peak) peak = pa;
        }
        if (peak > loop_env[c]) {
            loop_env[c] = peak;
            loop_hold[c] = (uint32_t)loop_delay[c];
        } else if (loop_hold[c]) {
            loop_hold[c]--;
        } else {
            loop_env[c] *= 0.99989f;   /* ~200 ms envelope decay at 44.1 kHz */
            if (loop_env[c] < 1.0f) loop_env[c] = 1.0f;
        }
        {
            float want = loop_env[c] > NIMB_LIM_CEIL ? NIMB_LIM_CEIL / loop_env[c] : 1.0f;
            if (want < 0.20f) want = 0.20f;
            if (want < loop_gain[c]) loop_gain[c] += 0.0006f * (want - loop_gain[c]);
            else loop_gain[c] += 0.00008f * (want - loop_gain[c]);
            if (loop_gain[c] > 1.0f) loop_gain[c] = 1.0f;
            ol *= loop_gain[c];
            orr *= loop_gain[c];
        }

        /* Load-dependent supply droop: louder strips pull their own rail down
         * a little (at most ~2 dB) and recover slowly.  No random timer: the
         * droop follows the strip's own peak, so quiet strips stay firm. */
        {
            float pn = peak / NIMB_LIM_CEIL;
            if (pn > 1.20f) pn = 1.20f;
            sag_tgt[c] = 1.0f - 0.12f * pn;
        }
        sag_g[c] += 0.00004f * (sag_tgt[c] - sag_g[c]);
        ol *= sag_g[c];
        orr *= sag_g[c];

        /* Gentle load knee only.  The old random collapse/regime-jump state
         * machine is gone: overload now just eases this strip's gain down a
         * little and lets it recover, with no imposed note jump.  Regime
         * state is held neutral for compatibility with the drift path. */
        {
            float hi = NIMB_LIM_CEIL * 0.85f;   /* common knee: identical strips */
            duck_tgt[c] = 1.0f;
            if (peak > hi) {
                duck_tgt[c] = 1.0f - 0.25f * (1.0f - hi / peak);
                if (duck_tgt[c] < 0.75f) duck_tgt[c] = 0.75f;
            }
            regime_gain_tgt[c] = 1.0f;
            regime_eq_tgt[c] = 0.0f;
            regime_gain[c] += 0.00035f * (regime_gain_tgt[c] - regime_gain[c]);
            regime_eq[c] += 0.00025f * (regime_eq_tgt[c] - regime_eq[c]);
            if (duck_tgt[c] < duck_g[c]) duck_g[c] += 0.0005f * (duck_tgt[c] - duck_g[c]);
            else duck_g[c] += 0.00005f * (duck_tgt[c] - duck_g[c]);
            ol *= duck_g[c];
            orr *= duck_g[c];
        }

        /* Last-resort clamp only; the envelope above does the regulation. */
        if (ol > (float)NIMB_Q15_MAX) ol = (float)NIMB_Q15_MAX;
        else if (ol < (float)NIMB_Q15_MIN) ol = (float)NIMB_Q15_MIN;
        if (orr > (float)NIMB_Q15_MAX) orr = (float)NIMB_Q15_MAX;
        else if (orr < (float)NIMB_Q15_MIN) orr = (float)NIMB_Q15_MIN;

        next_l[c] = q15_quant(ol, &qerr_l[c], c);
        next_r[c] = q15_quant(orr, &qerr_r[c], c);
        /* The matrix is a post-loop monitor routing now.  It can change what
         * is heard, but it is not an input to any strip's feedback loop. */
        sum_l += (float)next_l[c] * route_l[c];
        sum_r += (float)next_r[c] * route_r[c];
    }

    /* Commit the stereo loop delays only after all four strips are computed.
     * At maximum stored loop length the strip FREEZES: the write head stops
     * and the captured buffer replays forever through the inserts. */
    for (c = 0; c < NIMB_CH; c++) {
        if (cfg.ch[c].mute) continue;   /* paused: contents and write head frozen */
        if (cfg.loop[c] < NIMB_LOOP_LIMIT) {
            loop_write(c, 0, next_l[c]);
            loop_write(c, 1, next_r[c]);
            if (++loop_w[c] >= NIMB_LOOP_SAMPLES) loop_w[c] = 0;
        }   /* FREEZE: write phase holds; the reader cycles the captured span */
    }

    rs_prev_l = rs_cur_l;
    rs_prev_r = rs_cur_r;
    rs_cur_l = bus_transform(sum_l, 0u);
    rs_cur_r = bus_transform(sum_r, 1u);
    /* No output-only noise source.  Board hiss, insert hiss and Q15 accumulated
     * noise all enter a strip before its effects and are coloured by those
     * effects on this and later loop passes; the monitor only sums and filters. */
}

static int32_t to_q23(float x)
{
    if (bad_float(x)) return 0;
    if (x > 8388607.0f) return 8388607;
    if (x < -8388608.0f) return -8388608;
    return (int32_t)x;
}

static float dd8_tail(uint32_t c, uint32_t s, float x, uint32_t side)
{
    nimb_mod_cfg_t *g = &mcfg[c][s];
    nimb_fx_state_t *f = &fx[side][c][s];
    uint32_t n = g->line[0] ? (uint32_t)g->line[0] : NIMB_DD8_SAMPLES;
    uint32_t idx;
    float y;
    if (!mod_bank(f)) return x;
    idx = f->w % n;
    y = mod_read(f, 0, idx);
    mod_write(f, c, 0, idx, g->depth * y, &f->qerr);
    if (++f->w >= n) f->w = 0;
    return x + g->mix * y;                 /* no new input while bypassed */
}

static float rv7_tail(uint32_t c, uint32_t s, float x, uint32_t side)
{
    nimb_mod_cfg_t *g = &mcfg[c][s];
    nimb_fx_state_t *f = &fx[side][c][s];
    float sum = 0.0f, damp;
    uint32_t i, idx;
    if (!mod_bank(f)) return x;
    for (i = 0; i < 3u; i++) {
        idx = f->w % g->line[i];
        damp = mod_read(f, i * NIMB_REV_SLICE, idx);
        mod_write(f, c, i * NIMB_REV_SLICE, idx, g->a[i] * damp, &f->qerr);
        sum += damp;
    }
    if (++f->w >= NIMB_MOD_SAMPLES) f->w = 0;
    return x + g->mix * (sum / 3.0f);       /* TAILS: no new input while bypassed */
}

/* Shared render core.  Strips tick at the fixed NIMB_SRATE (32000); the
 * host output rate is g_out_rate (set by the Vibe glue in init, 44100 on
 * FM-1).  A fixed-point phase accumulator (1/65536 tick steps) pulls
 * ticks at whatever the host rate is, with linear interpolation between
 * the last two strip ticks -- the general form of the old fixed
 * 320/441 resampler.  Exactly one of dst_f/dst_i is non-NULL. */
static void render_core(float *dst_f, int32_t *dst_i, uint32_t n, float target)
{
    uint32_t i;
    uint32_t step = (uint32_t)(((uint64_t)NIMB_SRATE << 16) / (uint64_t)g_out_rate);
    if (!hist_ready) {
        master_now = target;                       /* no boot-up fade-in */
        internal_tick();
        internal_tick();                           /* prev/cur strip pair for the interpolator */
        rs_acc = 0;
        hist_ready = 1;
    }
    for (i = 0; i < n; i++) {
        float yl, yr, fr;
        rs_acc += step;
        while (rs_acc >= 65536u) {
            internal_tick();
            rs_acc -= 65536u;
        }
        fr = (float)rs_acc * (1.0f / 65536.0f);
        yl = rs_prev_l + fr * (rs_cur_l - rs_prev_l);
        yr = rs_prev_r + fr * (rs_cur_r - rs_prev_r);
        yl = bq_run(&out_lp[0], yl); yl = bq_run(&out_lp[1], yl);
        yl = bq_run(&out_lp[2], yl); yl = bq_run(&out_lp[3], yl);
        yl = bq_run(&out_lp[4], yl);
        yr = bq_run(&out_lp[5], yr); yr = bq_run(&out_lp[6], yr);
        yr = bq_run(&out_lp[7], yr); yr = bq_run(&out_lp[8], yr);
        yr = bq_run(&out_lp[9], yr);
        master_now += (target < master_now ? 0.04f : 0.01f) * (target - master_now);   /* faster cut down (panic), gentle rise */
        if (bad_float(yl) || bad_float(yr) || bad_float(master_now)) {
            watchdog_events++;
            nimb_engine_reset();
            if (dst_i) memset(dst_i + 2u * i, 0, (size_t)(n - i) * 2u * sizeof(int32_t));
            if (dst_f) memset(dst_f + 2u * i, 0, (size_t)(n - i) * 2u * sizeof(float));
            return;
        }
        if (dst_i) {
            dst_i[2u * i]     = to_q23(yl * master_now * 256.0f * NIMB_MONITOR_MAKEUP);
            dst_i[2u * i + 1u] = to_q23(yr * master_now * 256.0f * NIMB_MONITOR_MAKEUP);
        } else {
            float gl = yl * master_now * (256.0f * NIMB_MONITOR_MAKEUP / 8388608.0f);
            float gr = yr * master_now * (256.0f * NIMB_MONITOR_MAKEUP / 8388608.0f);
            dst_f[2u * i]     = gl < -1.0f ? -1.0f : (gl > 1.0f ? 1.0f : gl);
            dst_f[2u * i + 1u] = gr < -1.0f ? -1.0f : (gr > 1.0f ? 1.0f : gr);
        }
    }
}

void nimb_engine_render(int32_t *lr, uint32_t n, uint32_t master_q12)
{
    render_core(NULL, lr, n, (float)master_q12 / 4096.0f);
}

/* Vibe FM: float stereo out (-1..1, interleaved), master is a plain 0..1
 * gain.  The host delivers its input block via nimb_engine_set_input()
 * before each call. */
void nimb_engine_render_f(float *lr, uint32_t n, float master)
{
    render_core(lr, NULL, n, master);
}
