/* SPDX-License-Identifier: MPL-2.0
 * NIMB-101: the no-input feedback engine.
 *
 * The strips run at 32 kHz (NIMB_SRATE; all laws are SRATE-relative so
 * heard timescales are identical at any rate -- 32 kHz chosen for CPU
 * headroom in browser hosts, where 48 kHz crackled on slower machines);
 * the main output stays at the
 * 44.1 kHz output rate (NIMB_RATE) via linear interpolation in the render
 * loop.  All loop state is quantised to signed 16-bit Q15 with dither and
 * first-order noise shaping, then scaled into signed Q23.
 */
#pragma once
#include <stdint.h>

#define NIMB_CH        4u
#define NIMB_SLOTS     4u
#define NIMB_RATE      44100u   /* main output rate */
#define NIMB_SRATE     32000u   /* strip processing rate (32k: CPU headroom in browser hosts) */
#define NIMB_Q15_MAX   32767
#define NIMB_Q15_MIN   (-32768)
#define NIMB_FX_PARAMS 8u

/* Evidence-backed catalogue.  IDs are explicit and append-only so a removed
 * model never moves a saved patch.  SWEDE, BROWN, VH4, BENDER and LP1 had no
 * defensible real-hardware counterpart and are retired: they stay in the ID
 * space only so old settings can be migrated safely.  Mode selectors that are
 * real hardware modes get their own append-only ID; function/range switches
 * stay stored parameters. */
enum {
    NIMB_FX_NONE       =  0,
    NIMB_FX_CLEAN      =  1,   /* MXR M133 Micro Amp */
    NIMB_FX_TREBLE     =  2,   /* Dallas Rangemaster */
    NIMB_FX_SCREAM     =  3,   /* Ibanez TS808 */
    NIMB_FX_PONY       =  4,   /* original Klon Centaur */
    NIMB_FX_RODENT     =  5,   /* Pro Co RAT2 */
    NIMB_FX_DS1        =  6,   /* Boss DS-1 */
    NIMB_FX_DISTP      =  7,   /* MXR M104 Distortion+ */
    NIMB_FX_OD250      =  8,   /* DOD Overdrive Preamp 250 */
    NIMB_FX_OCD        =  9,   /* Fulltone OCD V2 */
    NIMB_FX_HM1        = 10,   /* Boss HM-2W Standard */
    /* ID 11 deleted (was SWEDE, HM-2 preset only): reserved gap, migrates to HM1 all-max */
    NIMB_FX_METAL      = 12,   /* Boss MT-2 */
    /* IDs 13 (BROWN) and 14 (VH4) deleted: generic amp models, no analogue unit */
    NIMB_FX_PUFF       = 15,   /* Triangle / V1 Big Muff Pi */
    NIMB_FX_FF         = 16,   /* original Arbiter germanium Fuzz Face */
    /* IDs 17 (BENDER) and 18 (SUBFUZZ) deleted: undocumented / FZ-2 clipper
     * with no divider; 18 migrates to BLUEBOX (109) */
    NIMB_FX_PHASE      = 19,   /* MXR M101 Phase 90, internal LFO */
    /* ID 20 deleted (was LP1, generic one-pole filter): reserved gap */
    NIMB_FX_DLY        = 21,   /* Boss DM-2-style analogue BBD delay */
    NIMB_FX_PERC       = 22,   /* Interfax HP-1 Harmonic Percolator */
    NIMB_FX_OPUFF      = 23,   /* current V5-style op-amp Big Muff Pi */
    NIMB_FX_OCTFUZZ    = 24,   /* fOXX Tone Machine */
    NIMB_FX_GOLD       = 25,   /* EarthQuaker Acapulco Gold */

    /* Boss RV-6: MODE is consumed by the slot. */
    NIMB_FX_RV6HALL    = 26,
    NIMB_FX_RV6PLATE   = 27,
    NIMB_FX_RV6ROOM    = 28,
    NIMB_FX_RV6SPRING  = 29,
    NIMB_FX_RV6MOD     = 30,
    NIMB_FX_RV6DELAY   = 31,
    NIMB_FX_RV6SHIMMER = 32,
    NIMB_FX_RV6DYN     = 33,

    /* TC Electronic Hall of Fame 2. */
    NIMB_FX_HOF2ROOM   = 34,
    NIMB_FX_HOF2HALL   = 35,
    NIMB_FX_HOF2SPRING = 36,
    NIMB_FX_HOF2PLATE  = 37,
    NIMB_FX_HOF2CHURCH = 38,
    NIMB_FX_HOF2MOD    = 39,
    NIMB_FX_HOF2LOFI   = 40,

    /* Red Panda Context. */
    NIMB_FX_CTXROOM    = 41,
    NIMB_FX_CTXHALL    = 42,
    NIMB_FX_CTXCATH    = 43,
    NIMB_FX_CTXGATED   = 44,
    NIMB_FX_CTXPLATE   = 45,
    NIMB_FX_CTXDELAY   = 46,

    /* Line 6 Verbzilla. */
    NIMB_FX_VZ63SPRING = 47,
    NIMB_FX_VZSPRING   = 48,
    NIMB_FX_VZPLATE    = 49,
    NIMB_FX_VZROOM     = 50,
    NIMB_FX_VZCHAMBER  = 51,
    NIMB_FX_VZHALL     = 52,
    NIMB_FX_VZDUCKING  = 53,
    NIMB_FX_VZOCTO     = 54,
    NIMB_FX_VZCAVE     = 55,
    NIMB_FX_VZTILE     = 56,
    NIMB_FX_VZECHO     = 57,

    /* Boss PH-3 STAGE modes. */
    NIMB_FX_PH3_4      = 58,
    NIMB_FX_PH3_8      = 59,
    NIMB_FX_PH3_10     = 60,
    NIMB_FX_PH3_12     = 61,
    NIMB_FX_PH3_FALL   = 62,
    NIMB_FX_PH3_RISE   = 63,
    NIMB_FX_PH3_STEP   = 64,

    /* Boss BF-3 MODE slots; MOMENTARY is a performance function, not a mode. */
    NIMB_FX_BF3_STD    = 65,
    NIMB_FX_BF3_ULTRA  = 66,
    NIMB_FX_BF3_GATEPAN= 67,

    /* Line 6 M13 v2.0 modulation models, unified Rev B control table. */
    NIMB_FX_L6_BARBER  = 68,
    NIMB_FX_L6_PATTERN = 69,
    NIMB_FX_L6_TRICHR  = 70,
    NIMB_FX_L6_RING    = 71,
    NIMB_FX_L6_FREQSH  = 72,
    NIMB_FX_L6_ROTDUM  = 73,
    NIMB_FX_L6_ROTHRN  = 74,
    NIMB_FX_L6_DIM     = 75,

    /* Ring modulation: waveform/range switches stay stored controls. */
    NIMB_FX_RM102      = 76,
    NIMB_FX_RMRR       = 77,

    /* Additional named analogue / digital hardware slots. */
    NIMB_FX_CS3        = 78,
    NIMB_FX_GCB95      = 79,
    NIMB_FX_CE2        = 80,
    NIMB_FX_DEM        = 81,
    NIMB_FX_UV1        = 82,
    NIMB_FX_JHW3       = 83,
    NIMB_FX_OC2        = 84,
    NIMB_FX_NS2RED     = 85,
    /* ID 86 deleted (was NS2MUTE): reserved gap, migrates to NS2RED */
    NIMB_FX_F6G15      = 87,   /* stable ID; display is Fender '63 Reverb / 6G15 */
    NIMB_FX_CE5        = 88,
    NIMB_FX_PH45       = 89,
    NIMB_FX_PH100      = 90,
    NIMB_FX_PN2        = 91,
    NIMB_FX_TR2        = 92,
    NIMB_FX_VB2STD     = 93,
    NIMB_FX_VB2CUS     = 94,
    NIMB_FX_TSPRSHORT  = 95,
    NIMB_FX_TSPRLONG   = 96,
    /* ID 97 deleted (was TSPRTANK): reserved gap, migrates to TSPRSHORT */
    NIMB_FX_DD8GLT     = 98,

    /* Append-only evidence-gated entries.  The count target is 101 real effects
     * plus NONE; IDs remain stable even if a later catalogue is revised. */
    NIMB_FX_SL2SLICER  = 99,   /* Boss SL-2 Slicer */
    NIMB_FX_SG1SLOWGEAR=100,   /* Boss SG-1 Slow Gear */
    NIMB_FX_SWATER     =101,   /* Fairfield Circuitry Shallow Water */
    NIMB_FX_MUTRON3    =102,   /* original Musitronics Mu-Tron III */
    NIMB_FX_AW2        =103,   /* Boss AW-2 Auto Wah */
    NIMB_FX_SMALLSTONE =104,   /* Electro-Harmonix Small Stone reissue */
    NIMB_FX_PH2        =105,   /* Boss PH-2 Super Phaser */
    NIMB_FX_CE1        =106,   /* Boss CE-1 Chorus Ensemble */
    NIMB_FX_DD5REV     =107,   /* Boss DD-5 Mode 6 REVERSE */
    NIMB_FX_RV7REV     =108,   /* DigiTech HardWire RV-7 TYPE=REVERSE */
    NIMB_FX_BLUEBOX    =109,   /* MXR M103 Blue Box octave-down fuzz */
    /* NIMB-Vibe native additions (not in the FM-1 catalogue): */
    NIMB_FX_GRANREV    =110,   /* granular reverberation */
    NIMB_FX_MODFLT     =111,   /* LFO-modulated resonant filter */
    NIMB_FX_N
};

/* 102 selectable entries: NONE, 19 of the original 20 named effects and 82
 * appended evidence-backed modes/effects.  Eight deleted IDs (11, 13, 14,
 * 17, 18, 20, 86, 97) remain as reserved numeric gaps in the append-only
 * space: their effects and code are gone, the numbers are never reused. */
#define NIMB_FX_ACTIVE_N 104u

/* The saved layout grew four times.  NIM2 added loop lengths, drift, unit
 * noise and the clipper switch; NIM3 doubled the stored loop lengths for the
 * 32 kHz tick; NIM4 widens every insert to eight real/NO-OP control slots. */
#define NIMB_SETTINGS_MAGIC_V2 0x4E494D32u /* "NIM2" */
#define NIMB_SETTINGS_MAGIC_V3 0x4E494D33u /* "NIM3" */
#define NIMB_SETTINGS_MAGIC_V4 0x4E494D34u /* "NIM4" */
#define NIMB_SETTINGS_MAGIC    NIMB_SETTINGS_MAGIC_V4
#define NIMB_SETTINGS_LEGACY_BYTES 164u

/* The loop delay is the digital equivalent of a real desk's limiter look-ahead:
 * short lines give high whistles, long lines low drones.  At 44.1 kHz, 44
 * samples are 1 ms and 2,205 samples put the lowest comb at 20 Hz. */
#define NIMB_LOOP_MIN       32u
#define NIMB_LOOP_LIMIT     3072u

/* Drift rates are indices so the UI can step them without float maths.  The
 * first-boot patch uses the slow 0.5 Hz stochastic walk; 50/60 Hz mains remain
 * available as real interference sources, not the default musical movement. */
#define NIMB_DRIFT_RATES_N  9u
#define NIMB_DRIFT_HUM      0u
#define NIMB_DRIFT_OU       1u
#define NIMB_DRIFT_RATE_DEFAULT 7u      /* index 7 = 50 Hz */

typedef struct {
    uint32_t magic;
    uint16_t bpm;
    int8_t matrix[NIMB_CH][NIMB_CH];       /* -127..127, from -> to */
    struct {
        int8_t  gain, low, mid, high, out, pan;
        uint8_t mute;
        uint8_t fxtype[NIMB_SLOTS];
        int8_t  fxparam[NIMB_SLOTS][NIMB_FX_PARAMS];
        uint8_t bypass[NIMB_SLOTS];
    } ch[NIMB_CH];
    uint16_t loop[NIMB_CH];                /* feedback-path delay, samples */
    uint8_t drift_depth;                   /* 0..100 %, 0 = perfectly stable */
    uint8_t drift_rate;                    /* index into the rate table */
    uint8_t drift_mode;                    /* NIMB_DRIFT_HUM or NIMB_DRIFT_OU */
    uint8_t unit_noise;                    /* 0..100 %, per-insert hiss */
    uint8_t os_enable;                     /* 2x oversampled hard clippers */
    uint8_t rsv[3];
} nimb_settings_t;

void nimb_engine_defaults(nimb_settings_t *s);
int  nimb_engine_valid(const nimb_settings_t *s);
int  nimb_engine_migrate_legacy(const uint8_t raw[NIMB_SETTINGS_LEGACY_BYTES],
                                nimb_settings_t *out);
int  nimb_engine_migrate_v2(nimb_settings_t *s);
void nimb_engine_apply(const nimb_settings_t *s);
void nimb_engine_reset(void);
void nimb_engine_tap(uint32_t ms);
void nimb_engine_inject(uint32_t ch, uint32_t vel);
void nimb_engine_toggle_mute(uint32_t ch);
void nimb_engine_render(int32_t *lr, uint32_t n, uint32_t master_q12);
void nimb_engine_render_f(float *lr, uint32_t n, float master); /* Vibe: float -1..1 */
void nimb_engine_set_output_rate(uint32_t r);                    /* host rate (Vibe) */
void nimb_engine_set_input(const float *in, int frames);         /* interleaved stereo, one host block */
float nimb_engine_fx_gain(uint32_t ch);                          /* 0 = feedback, 1 = FX board */
void nimb_engine_set_seed(uint32_t seed);          /* deterministic renders */
uint32_t nimb_engine_growth(uint32_t ch);         /* 0 hiss, 1 edge, 2 singing */
void nimb_engine_debug(float *out);                /* measurement hook, 16 floats: 4 per channel */

/* the effect catalogue, for the UI */
extern const uint8_t NIMB_FX_ORDER[NIMB_FX_ACTIVE_N];
uint8_t nimb_fx_supported(uint8_t type);       /* selectable, evidence-backed only */
uint8_t nimb_fx_migrate_type(uint8_t type);    /* retired ID -> safe stored type */
uint8_t nimb_fx_is_drive(uint8_t type);
const char *nimb_fx_name(uint8_t type);
const char *nimb_fx_speech_name(uint8_t type);             /* unambiguous screen-reader word */
const char *nimb_fx_param_name(uint8_t type, uint32_t i);   /* "NO-OP" when absent */
uint32_t nimb_fx_param_count(uint8_t type);                /* real controls only */
uint32_t nimb_fx_param_index(uint8_t type, uint32_t cursor);/* absolute index, skipping NO-OPs */
void nimb_fx_defaults(uint8_t type, int8_t p[NIMB_FX_PARAMS]);

/* Player-facing effect types (genre), shown in the UI and used by the
 * SELECT-knob family browser.  Derived from each model's DSP topology with
 * a few genre overrides (e.g. DS-1 is distortion though its DSP topology is
 * soft).  FILTER covers the wah/envelope-filter models, which fit none of
 * the other eight types. */
enum {
    NIMB_FXC_NONE = 0,
    NIMB_FXC_DRIVE,        /* boosts and overdrives */
    NIMB_FXC_DISTORTION,
    NIMB_FXC_FUZZ,
    NIMB_FXC_REVERB,
    NIMB_FXC_DELAY,
    NIMB_FXC_TIMEMOD,      /* chorus, flanger, phaser, tremolo, vibrato, rotary, slicer */
    NIMB_FXC_PITCHMOD,     /* octave/pitch effects */
    NIMB_FXC_FREQMOD,      /* ring modulation, frequency shifting */
    NIMB_FXC_DYNAMICS,     /* compressor, gate, slow-attack swell */
    NIMB_FXC_FILTER,       /* wah and envelope filters */
    NIMB_FXC_N
};
uint8_t nimb_fx_class(uint8_t type);            /* NIMB_FXC_* */
const char *nimb_fx_class_name(uint8_t type);   /* short LCD word, e.g. "FUZZ" */

uint32_t nimb_engine_bpm(void);
uint32_t nimb_engine_watchdog(void);       /* non-finite events since boot */
uint32_t nimb_engine_mem_free(void);       /* free 256-byte pool blocks */
