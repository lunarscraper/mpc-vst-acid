/* Acid -- dual generative acid-bassline sequencer, slot MIDI FX for Schwung.
 *
 * Two independent 8..32-step generators (Seq A / Seq B) free-run off Move's
 * transport, sharing one Root/Scale. Each sequencer's own "Algo" knob (1-16)
 * blends a primary generator (density/accent/slide/octave probabilistic
 * model, ported from schwung-tb3po / the Phazerville TB_3PO applet) with a
 * secondary generator (Sting.amxd-inspired: urn-style non-repeating pitch
 * draw, a density-modulated bounded random walk for gate/rest, and a fixed
 * permutation ("VelPyra") accent shape instead of independent per-step
 * accent rolls). Algo=1 is 100% primary -- byte-for-byte the same generation
 * behaviour as tb3po's model. Algo=16 is mostly secondary.
 *
 * Because a MIDI FX slot forwards process_midi/tick output to exactly ONE
 * synth on ONE channel (chain_midi.c overwrites the channel byte with the
 * slot's recv channel regardless of what we send), Seq A and Seq B are not
 * routed to separate synths the way tb3po's two Tool slots are. Instead
 * both merge into the single output stream, mixed by a bipolar Blend knob
 * (-63..64) that crossfades the two by scaling each side's own velocity:
 * -63 = A only @127, 0 = both @100, +64 = B only @127.
 *
 * Blend doubles as Seq B's on/off -- at -63 it mutes B outright -- so the
 * knob that would otherwise be a B enable is Tune B instead: B's interval
 * from A in semitones (+/-24), layered on top of Root and live transpose.
 *
 * Swing (50-75%, MPC-style 16th) is shared by both sequencers off one
 * clock, so they always stay swung together regardless of Reset Both or
 * differing lengths -- see swing_delay_frac()/swing_gap_mult() for the
 * timing math.
 *
 * No banks, no undo, no persistence in this version -- Generate/Mutate only.
 * An incoming note-on transposes both sequencers live, relative to C4
 * (hybrid trigger model) -- the Root knob is left untouched, and Tune B's
 * interval rides along, so A and B stay locked at the interval you set.
 * Sequencing itself keeps running regardless of note input.
 *
 * ---------------------------------------------------------------------
 * Ported to the Akai Force (MockbaMod): verbatim from schwung-acid except
 * for one addition, marked FORCE-ONLY throughout. Move's chain host forces
 * every MIDI FX slot onto one output channel (see above) -- Force's host
 * (src/host_shim.cpp, a standalone RtMidi process, not a chain slot) has no
 * such restriction, so tb3po's original two-separate-outputs design becomes
 * possible again: each sequencer gets its own independently selectable
 * output channel (a_channel/b_channel). Blend is unchanged and still applies
 * on top -- splitting to two channels doesn't retire it, it just means the
 * two sides can *also* land on separate instrument tracks. Search
 * FORCE-ONLY for every touch point; see DESIGN.md for the rest of the
 * Move/Force delta list.
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>
#include "acid_core.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MAX_STEPS   32
#define MIN_LENGTH  2
#define NUM_SEQS    2
#define SEQ_A       0
#define SEQ_B       1
#define OUT_CH      0   /* FORCE-ONLY: compile-time default for acid_seq_t.out_ch
                         * (0 = MIDI channel 1). Upstream's OUT_CH was a fixed
                         * channel baked into every emitted message; here it's
                         * only the calloc-matching default -- the live value
                         * per sequencer is out_ch (a_channel/b_channel). */
#define ACID_ANCHOR_NOTE 60  /* incoming note that means "no transpose" (C4, like tb3po-lite) */
#define ACID_MAX_TUNE 24     /* Seq B's interval from Seq A, +/- two octaves */
#define ACID_MAX_TRANSPOSE 48

/* STEP_ACCSLIDE (4) is both flags on one step, as on a real 303 (from upstream 2.0). The generators here still
 * roll accent and slide as before (slide wins), so existing patterns sound the same; only the EDIT pages can set
 * both on one step. */
typedef enum { STEP_REST = 0, STEP_NOTE = 1, STEP_ACCENT = 2, STEP_SLIDE = 3, STEP_ACCSLIDE = 4 } step_kind_t;
#define STEP_IS_ACCENT(k) ((k) == STEP_ACCENT || (k) == STEP_ACCSLIDE)
#define STEP_IS_SLIDE(k)  ((k) == STEP_SLIDE  || (k) == STEP_ACCSLIDE)
static uint8_t step_kind_of(int acc, int sld) { return (uint8_t)(acc && sld ? STEP_ACCSLIDE : acc ? STEP_ACCENT : sld ? STEP_SLIDE : STEP_NOTE); }
static uint8_t step_drop_slide(uint8_t k) { return k == STEP_ACCSLIDE ? STEP_ACCENT : k == STEP_SLIDE ? STEP_NOTE : k; }

/* EDIT pages: the NOTE slider's range in scale steps from the root (one scale octave below, five above) */
#define EDIT_NOTE_MIN (-7)
#define EDIT_NOTE_MAX 35

/* Scale degrees in semitones from root -- ported verbatim from tb3po. */
typedef struct { const char *name; int degrees[12]; int len; } scale_t;
static const scale_t SCALES[] = {
    { "Minor",     {0, 2, 3, 5, 7, 8, 10},         7 },
    { "Phrygian",  {0, 1, 3, 5, 7, 8, 10},         7 },
    { "HarmMinor", {0, 2, 3, 5, 7, 8, 11},         7 },
    { "MinPent",   {0, 3, 5, 7, 10, 0, 0},         5 },
    { "Dorian",    {0, 2, 3, 5, 7, 9, 10},         7 },
    { "Major",     {0, 2, 4, 5, 7, 9, 11},         7 },
    /* Appended for v1.1 -- a curated acid/techno-leaning set, not an attempt
     * at completeness. Order matters: these must stay at indices 6..11 so any
     * stored/automated `scale` value <= 5 keeps its meaning. note_for_step(),
     * gen_primary(), gen_secondary() and mutate_pattern() all read SCALES[]
     * generically, and NUM_SCALES is sizeof-derived, so nothing else changes
     * with the list. Chromatic (len 12) is the one that functionally answers
     * "scale defeat" without a second code path -- degrees[12]/len already
     * supports it. */
    { "PhrygDom",  {0, 1, 4, 5, 7, 8, 10},         7 },  /* Phrygian Dominant / Spanish */
    { "Locrian",   {0, 1, 3, 5, 6, 8, 10},         7 },
    { "WholeTone", {0, 2, 4, 6, 8, 10},            6 },
    { "HungMinor", {0, 2, 3, 6, 7, 8, 11},         7 },  /* Hungarian / Gypsy Minor */
    { "MinBlues",  {0, 3, 5, 6, 7, 10},            6 },
    { "Chromatic", {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}, 12 }
};
#define NUM_SCALES ((int)(sizeof(SCALES) / sizeof(SCALES[0])))

/* Sting.amxd's "VelPyra" fixed permutation -- an evenly-spread-but-irregular
 * accent order (used by the secondary generator instead of independent
 * per-step accent rolls). Values 0-15, taken directly from the patch --
 * kept deliberately for now (v1: match/learn the reference's actual feel on
 * hardware before designing an original replacement for final release; see
 * the design doc and README credit for the license/attribution status of
 * this specific table). */
static const uint8_t VEL_PYRAMID[16] = {0, 14, 15, 6, 1, 2, 10, 3, 12, 13, 11, 5, 4, 8, 7, 9};

/* Bar-length lookup for the Reset Both control: index -> 16th-notes per bar
 * boundary (index 4 = "Off", handled separately, never indexes this). */
static const int BAR_STEPS[4] = {16, 32, 64, 128};

/* Auto Regen (Advanced page) bar-boundary lookup: index 1..6 -> 16th-notes per
 * automatic-regenerate boundary; index 0 = "Off", handled separately and
 * never indexes this. Kept separate from BAR_STEPS[] on purpose -- Auto Regen's
 * enum puts "Off" first and reaches further (up to 32 bars) than Reset Both. */
static const int AUTO_GEN_BAR_STEPS[6] = {16, 32, 64, 128, 256, 512};

/* FORCE-ONLY: fixed per-step duration for the Export dump player (see
 * acid_seq_t's dump_* fields), in milliseconds -- deliberately independent
 * of tempo/rate so exporting never needs the live transport running. 60ms
 * is short enough that a 32-step dump finishes in well under 2 seconds,
 * long enough that a MIDI listener can cleanly tell consecutive
 * note-on/off pairs apart. */
#define DUMP_STEP_MS 60

/* FORCE-ONLY: the dump player emits on a fixed channel rather than the
 * seq's own out_ch, so an export capture can't be corrupted by live
 * playback happening concurrently on the same channel (the whole point of
 * a separate dump state machine). Reuses host_shim.cpp's FEEDBACK_CHANNEL
 * (also 15, 0-based -- MIDI channel 16), which is already established as
 * a side-channel that never carries live note output, only CC feedback --
 * safe to also carry the dump's note-on/off/CC65 stream. */
#define DUMP_CHANNEL 15

#define HOLD_MAX_TIE 3     /* a held note lasts up to 1 + 3 sixteenths */
#define SHIFT_MAX    7     /* scale degrees */
#define VELRAND_MAX  48    /* velocity steps at VEL RAND 100% */

typedef struct {
    /* PRNG -- xorshift32. `rng` is the live, ever-advancing generator state
     * (mutate consumes from wherever it currently sits); `seed` is the last
     * value a full Generate was seeded with, kept for reference/debugging. */
    uint32_t rng;
    uint32_t seed;

    /* Pattern */
    uint8_t steps[MAX_STEPS];
    uint8_t degrees[MAX_STEPS];
    int8_t octaves[MAX_STEPS];   /* signed: the EDIT page can go below the root */
    /* EDIT pages (after upstream 2.0): a locked step keeps its stored note/kind whenever derive_pattern() re-reads
     * the dice (knob moves, LFOs, Mutate, Scale). Hand edits lock a step; Generate/Regen/a loaded sequence clear. */
    uint8_t locked[MAX_STEPS];
    int edit_bar;       /* which 16 steps the EDIT page's cells show (0 or 1) */

    /* VST port -- LIVE KNOBS. Generate no longer bakes Density/Accent/Slide/
     * Octaves/Algo into the pattern; it only rolls the dice below, one set per
     * step for all MAX_STEPS, and derive_pattern() turns dice + the knobs'
     * CURRENT values into steps[]/degrees[]/octaves[]. Re-running it whenever
     * one of those knobs (or Length/Scale) moves reshapes the playing pattern
     * on the spot, and reversibly: each die is compared against a threshold,
     * so turning Density up only ever adds notes and turning it back down
     * removes exactly those again. Mutate re-rolls ~25% of the dice. */
    float d_gate[MAX_STEPS], d_root[MAX_STEPS], d_deg[MAX_STEPS], d_oct[MAX_STEPS];
    float d_acc[MAX_STEPS], d_slide[MAX_STEPS];           /* primary generator */
    int8_t x_walk[MAX_STEPS];                             /* secondary: density walk delta -1/0/+1 */
    float x_deg[MAX_STEPS], x_oct[MAX_STEPS], x_slide[MAX_STEPS];
    float d_mix[MAX_STEPS];                               /* primary/secondary pick (Algo) */
    float d_hold[MAX_STEPS];                              /* HOLD: a note is held through the rests after it */
    int length;
    int position;

    /* Knobs */
    float density, accent, slide;
    int octave_range;   /* 1..5 */
    float gate;         /* 0.05..1.0, fraction of a step */
    int algo;           /* 1..16 */
    /* VST port -- after the NGEN ACDGEN's Hold Prob / Shift / Random Vel (own code, not a port):
     *   hold     0..1  chance that a note is held on through the rests that follow it (up to
     *                  HOLD_MAX_TIE steps, so up to a quarter note) instead of stopping after Gate;
     *                  live, read per step from d_hold[] like the other knobs read their dice
     *   shift    -7..7 diatonic transpose: moves every note by whole scale degrees, so the line
     *                  stays in the scale (with Chromatic it is plain semitones)
     *   velrand  0..1  random deviation of each note's velocity, up to +/-VELRAND_MAX at 1 */
    float hold;
    int shift;
    float velrand;
    int tie_left;       /* rest steps the current held note may still be tied through */

    /* Advanced page -- per-sequencer playback modifiers. Offset is read-side
     * only (rotates which stored step plays, never touches steps[]/degrees[]/
     * octaves[]); Direction changes how `position` advances each tick. */
    int offset;         /* 0..length-1 rotation applied when reading a step */
    int dir;            /* 0=Fwd, 1=Rev, 2=Pendulum */
    int pendulum_fwd;   /* dir==2 only: 1 = currently travelling forward */

    /* Playback */
    int tune;           /* semitone offset from the shared key; Seq A is always
                         * 0, Seq B is the user's A->B interval. Applied on top
                         * of root + live_transpose, so MIDI transposition moves
                         * both sequencers and preserves the interval. */
    int out_ch;         /* FORCE-ONLY: 0-based output MIDI channel for this
                         * sequencer's note-on/off + slide CC65 stream
                         * (a_channel/b_channel). No Move equivalent. Defaults
                         * to 0 (channel 1) via calloc, matching the old
                         * single-channel behaviour until set otherwise. */
    int last_note_on;   /* -1 = none */
    int portamento_on;
    long gate_samples_remaining;

    /* FORCE-ONLY: independent per-seq Auto Regen, not a Move/upstream param
     * (upstream/original had one shared Auto Gen for both sequencers -- see
     * acid_inst_t's history / a_channel comment above for the same pattern).
     * idx: 0=Off, 1..6 -> {1,2,4,8,16,32} bars, own counter so A and B free-run
     * independently instead of sharing one bar-boundary. */
    int auto_gen_idx;
    long auto_gen_step_count;

    /* FORCE-ONLY: one-shot "Export as MIDI Clip" dump player -- entirely
     * separate from the live position/last_note_on/portamento_on state
     * above, so triggering a dump never disturbs whatever this sequencer
     * (or the other one) is currently playing live. Ticks on its own fixed,
     * tempo-independent cadence (DUMP_STEP_SAMPLES) driven straight off
     * acid_tick()'s own sample-rate clock, so it runs even while
     * t->running is 0 -- see process_dump_for_seq(). */
    int dump_active;            /* 1 while a dump is in progress */
    int dump_pos;               /* which step is about to fire, 0..length-1 */
    long dump_sample_accum;     /* accumulator toward the next dump step */
    int dump_last_note;         /* -1 = none; last dump note-on, for note-off */
    int dump_portamento_on;     /* separate from the live portamento_on */
    uint32_t mod_sig;           /* MOD: signature of the modulated knob values the pattern is derived for (0 = the user's own) */
} acid_seq_t;

typedef struct {
    acid_seq_t seq[NUM_SEQS];

    int root;             /* 0-11, knob/preset only -- never written by MIDI in */
    int live_transpose;   /* semitones from incoming notes, anchored at C4; kept
                           * separate from `root` so playing notes (or an echo of
                           * our own output) never moves the Root knob/field */
    int scale;            /* index into SCALES */
    int blend;             /* -63..64, A<->B; meaning depends on blend_mode */
    int chain_side;        /* Chain mode: 0 = A's phrase, 1 = B's */
    int chain_pass;        /* passes completed on the current side */
    int chain_step;        /* steps played in the current pass */
    int chain_fresh;       /* 1 = next tick begins the chain from the top */
    int blend_mode;        /* BM_* -- see blend_pick(); 0 = Layer (the original) */
    int reset_bars_idx;   /* 0..3 -> {1,2,4,8} bars, 4 = Off */
    /* FORCE-ONLY: CV Mode -- retargets both sequencers' output for a Force CV
     * track feeding external CV/Gate/Accent/Slide hardware (e.g. a Behringer
     * TD-3-MO) instead of a MIDI synth. No Move equivalent. See
     * emit_step_for_seq()'s own comment for exactly what changes. */
    int cv_mode;
    long song_step;        /* VST: absolute 16th index of the step about to fire (set before each 0xF9), -1 = count steps */
    int mute;              /* VST: the host wrapper drops note-ons while set (sequence keeps running in time) */
    uint32_t vel_rng;      /* VST: VEL RAND's own PRNG, so it never changes what Generate/Mutate/Jitter draw */
    int swing_pct;         /* 50-75, MPC-style 16th swing; 50 = straight.
                           * Whole percent, but the chain_param below is
                           * declared "float" (like Length A/B) so the knob
                           * rides the range-normalised curve instead of
                           * one-step-per-detent -- an int chain_param over
                           * this same 50-75 span felt too twitchy. */
    long swing_pulse_idx;  /* count of 16th pulses fired since Start -- pulse 0
                            * is always exactly on the grid, odd pulses land
                            * late and the following even pulse lands early by
                            * the same amount, so tempo never drifts. Shared
                            * between the internal free-run clock and the
                            * external 24 PPQN follow so swing survives a
                            * hand-off between the two. */

    /* Shared clock -- ported from tb3po's dual-slot clock handling. */
    float bpm;
    int running;
    int follow_transport;
    int clock_pulses;
    int grid_driven;       /* 1 once the host sent a 0xF9 step boundary: 0xF8 then only keeps sync alive */
    double samples_per_step;
    double sample_accum;
    int pulse_sync_active;
    long blocks_since_last_pulse;
    int poll_counter;
    float host_bpm;
    int host_clock_status;
    int clock_stable_count;

    long bar_step_count;  /* 16th-notes advanced since the last bar-reset */

    /* Advanced page -- shared across both sequencers. Per-seq Auto Regen
     * (a_auto_gen/b_auto_gen) lives on acid_seq_t instead -- see its comment
     * there. */
    float jitter;              /* 0.0..1.0: per-tick chance of perturbing WHICH
                               * step plays (not WHEN -- kept clear of swing) */
    /* MOD page (taken over from upstream sd88me/mpc-vst-acid 2.0): two basic LFOs, each with two matrix slots
     * (destination + amount). Modulation is applied around each 16th step on top of the user's own knob values,
     * which are never changed (see advance_all), so knobs, presets and the saved project keep the user's settings. */
    struct {
        int shape;         /* 0 Sine 1 Tri 2 Saw 3 Square 4 S&H */
        int rate;          /* 0-100: free rate 0.05..20 Hz, exponential */
        int sync;          /* 1 = cycle length from the div, locked to the song's 16ths */
        int div;           /* 0-6: cycle of 4, 8, 16, 32, 64, 128, 256 steps */
        int dest[2];       /* 0 off, 1-7 A (density accent slide octaves length gate offset), 8-14 B, 15 blend */
        int amt[2];        /* -100..100 */
        double phase;      /* free-running cycles */
        long cyc;          /* current cycle, to pick a new S&H value */
        float sh;          /* S&H value, -1..1 */
        float value;       /* last output, -1..1 */
    } lfo[2];
    uint32_t lfo_rng;      /* S&H's own PRNG, so the LFOs never change what Generate/Mutate/Jitter draw */
} acid_inst_t;

static const host_api_v1_t *g_host = NULL;

/* ---------------------------------------------------------------------- */
/* PRNG                                                                    */
/* ---------------------------------------------------------------------- */

static uint32_t rng_next_u32(uint32_t *rng) {
    uint32_t x = *rng;
    if (x == 0) x = 1;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *rng = x;
    return x;
}

static float rng_next_f(uint32_t *rng) {
    return (float)(rng_next_u32(rng) & 0xFFFFFF) / (float)0x1000000;
}

/* ---------------------------------------------------------------------- */
/* Generators -- VST port: split into "roll the dice" (Generate/Mutate) and */
/* "read the dice through the knobs" (derive_pattern), see acid_seq_t.      */
/* The decisions are tb3po's / Sting's as before; only WHEN the knobs are   */
/* read has changed (now, instead of at the last Generate).                 */
/* ---------------------------------------------------------------------- */

static int die_index(float d, int n) {   /* 0..1 die -> 0..n-1 */
    int k = (int)(d * (float)n);
    if (k >= n) k = n - 1;
    if (k < 0) k = 0;
    return k;
}

/* Slide-into-rest is a no-op -- demote to a plain note; and never all-rest. */
static void tidy_steps(const acid_seq_t *s, uint8_t *st, uint8_t *deg, uint8_t *oct) {
    for (int i = 0; i < s->length; i++) {
        int nxt = (i + 1) % s->length;
        if (STEP_IS_SLIDE(st[i]) && st[nxt] == STEP_REST) st[i] = step_drop_slide(st[i]);
    }
    int any = 0;
    for (int i = 0; i < s->length; i++) if (st[i] != STEP_REST) { any = 1; break; }
    if (!any) { st[0] = STEP_NOTE; deg[0] = 0; oct[0] = 0; }
}

/* Primary -- tb3po's density/accent/slide/octave model. */
static void derive_primary(const acid_seq_t *s, int scale_idx,
                           uint8_t *out_steps, uint8_t *out_deg, uint8_t *out_oct) {
    const scale_t *sc = &SCALES[scale_idx];
    for (int i = 0; i < s->length; i++) {
        out_deg[i] = (uint8_t)((i % 4 == 0 && s->d_root[i] < 0.35f) ? 0 : die_index(s->d_deg[i], sc->len));
        out_oct[i] = (uint8_t)die_index(s->d_oct[i], s->octave_range);
        if (s->d_gate[i] > s->density) { out_steps[i] = STEP_REST; continue; }
        int kind = STEP_NOTE;
        if (s->d_acc[i] < s->accent) kind = STEP_ACCENT;
        if (s->d_slide[i] < s->slide) kind = STEP_SLIDE;
        out_steps[i] = (uint8_t)kind;
    }
    tidy_steps(s, out_steps, out_deg, out_oct);
}

/* Secondary -- Sting.amxd-inspired: "CakeWalk" (a bounded random walk drives
 * gate/rest; Density sets where it starts and roughly idles), "Classic"
 * (degrees drawn from a bag without repeats, rolled at Generate) and
 * "VelPyra" (the first N pyramid slots, N from the Accent knob, are accented). */
static void derive_secondary(const acid_seq_t *s, int scale_idx,
                             uint8_t *out_steps, uint8_t *out_deg, uint8_t *out_oct) {
    const scale_t *sc = &SCALES[scale_idx];
    int walk = (int)(s->density * 8.0f);
    if (walk < 0) walk = 0;
    if (walk > 8) walk = 8;

    int accent_count = (int)(s->accent * 16.0f + 0.5f);
    if (accent_count > 16) accent_count = 16;
    uint8_t accented[MAX_STEPS];
    memset(accented, 0, sizeof(accented));
    for (int k = 0; k < accent_count; k++) accented[VEL_PYRAMID[k] % s->length] = 1;

    for (int i = 0; i < s->length; i++) {
        walk += s->x_walk[i];
        if (walk < 0) walk = 0;
        if (walk > 8) walk = 8;
        out_deg[i] = (uint8_t)die_index(s->x_deg[i], sc->len);
        out_oct[i] = (uint8_t)die_index(s->x_oct[i], s->octave_range);
        if (walk < 2) { out_steps[i] = STEP_REST; continue; }
        int kind = accented[i] ? STEP_ACCENT : STEP_NOTE;
        if (s->x_slide[i] < s->slide) kind = STEP_SLIDE;
        out_steps[i] = (uint8_t)kind;
    }
    tidy_steps(s, out_steps, out_deg, out_oct);
}

/* Dice + current knobs -> the pattern that plays. Algo (1-16) sets the
 * per-step substitution weight of secondary into primary: 1 = 100% primary
 * (tb3po's behaviour), 16 = all secondary. Cheap (a few compares per step),
 * called from set_param under the same lock as playback. */
static void derive_pattern(acid_seq_t *s, int scale_idx) {
    s->mod_sig = 0;   /* derived from the knobs as they are; advance_all() re-derives if an LFO moves them */
    uint8_t p_steps[MAX_STEPS], p_deg[MAX_STEPS], p_oct[MAX_STEPS];
    uint8_t x_steps[MAX_STEPS], x_deg[MAX_STEPS], x_oct[MAX_STEPS];
    memset(p_steps, 0, sizeof p_steps); memset(p_deg, 0, sizeof p_deg); memset(p_oct, 0, sizeof p_oct);
    memset(x_steps, 0, sizeof x_steps); memset(x_deg, 0, sizeof x_deg); memset(x_oct, 0, sizeof x_oct);
    derive_primary(s, scale_idx, p_steps, p_deg, p_oct);
    float weight = (float)(s->algo - 1) / 15.0f;
    if (weight > 0.0f) derive_secondary(s, scale_idx, x_steps, x_deg, x_oct);
    for (int i = 0; i < MAX_STEPS; i++) {
        if (s->locked[i]) continue;   /* a hand-edited step keeps what the EDIT page set */
        if (weight > 0.0f && s->d_mix[i] < weight) {
            s->steps[i] = x_steps[i]; s->degrees[i] = x_deg[i]; s->octaves[i] = (int8_t)x_oct[i];
        } else {
            s->steps[i] = p_steps[i]; s->degrees[i] = p_deg[i]; s->octaves[i] = (int8_t)p_oct[i];
        }
    }
    /* a generated slide into a locked rest is a no-op too */
    for (int i = 0; i < s->length; i++) {
        int nxt = (i + 1) % s->length;
        if (!s->locked[i] && STEP_IS_SLIDE(s->steps[i]) && s->steps[nxt] == STEP_REST) s->steps[i] = step_drop_slide(s->steps[i]);
    }
}

/* Generate: roll a fresh set of dice for every step from `seed`, then derive.
 * The PRNG's final state is persisted so a later Mutate keeps evolving from
 * here rather than repeating itself. */
static void regenerate_pattern(acid_seq_t *s, int scale_idx, uint32_t seed) {
    const scale_t *sc = &SCALES[scale_idx];
    uint32_t rng = seed ? seed : 1;
    s->seed = seed;

    uint8_t bag[12];
    int bag_n = 0;
    for (int i = 0; i < MAX_STEPS; i++) {
        s->d_gate[i] = rng_next_f(&rng);
        s->d_root[i] = rng_next_f(&rng);
        s->d_deg[i] = rng_next_f(&rng);
        s->d_oct[i] = rng_next_f(&rng);
        s->d_acc[i] = rng_next_f(&rng);
        s->d_slide[i] = rng_next_f(&rng);

        s->x_walk[i] = (int8_t)((int)(rng_next_f(&rng) * 3.0f) - 1); /* -1, 0, +1 */
        if (bag_n == 0) {   /* scale degrees without repeat until the bag is empty, then refill */
            bag_n = sc->len;
            for (int k = 0; k < bag_n; k++) bag[k] = (uint8_t)k;
        }
        int idx = die_index(rng_next_f(&rng), bag_n);
        int degree = bag[idx];
        bag[idx] = bag[--bag_n];
        s->x_deg[i] = ((float)degree + 0.5f) / (float)sc->len;   /* as a die, so a Scale change re-reads it */
        s->x_oct[i] = rng_next_f(&rng);
        s->x_slide[i] = rng_next_f(&rng);

        s->d_mix[i] = rng_next_f(&rng);
    }
    s->rng = rng;
    uint32_t hr = (seed ? seed : 1) * 2654435761u ^ 0x5bd1e995u;   /* HOLD dice: own stream, see acid_seq_t */
    for (int i = 0; i < MAX_STEPS; i++) s->d_hold[i] = rng_next_f(&hr);
    derive_pattern(s, scale_idx);
}

/* Nudge ~25% of steps -- after tb3po's mutate_pattern: half of them get new
 * rhythm dice (rest/note, accent, slide), the other half new pitch dice. */
static void mutate_pattern(acid_seq_t *s, int scale_idx) {
    uint32_t rng = s->rng;
    for (int i = 0; i < MAX_STEPS; i++) {
        if (rng_next_f(&rng) >= 0.25f) continue;
        if (rng_next_f(&rng) < 0.5f) {
            s->d_gate[i] = rng_next_f(&rng);
            s->d_acc[i] = rng_next_f(&rng);
            s->d_slide[i] = rng_next_f(&rng);
            s->x_walk[i] = (int8_t)((int)(rng_next_f(&rng) * 3.0f) - 1);
            s->x_slide[i] = rng_next_f(&rng);
            s->d_hold[i] = rng_next_f(&rng);
        } else {
            s->d_root[i] = 1.0f;   /* a mutated downbeat takes its new pitch, not the root again */
            s->d_deg[i] = rng_next_f(&rng);
            s->d_oct[i] = rng_next_f(&rng);
            s->x_deg[i] = rng_next_f(&rng);
            s->x_oct[i] = rng_next_f(&rng);
        }
    }
    s->rng = rng;
    derive_pattern(s, scale_idx);
}

/* VST port -- the sequence itself as text, for the project/preset chunk
 * (get_param/set_param "a_dice"/"b_dice"). Without it only the knob values
 * were saved and a reloaded project or preset came back with the default
 * pattern. "D1" + rng + seed (8 hex each), then per step ten dice as 16-bit
 * hex and the walk delta as one digit. Hex only, so it can't collide with the
 * chunk's "key=value;" separators. */
#define DICE_STR_LEN_D1 (2 + 16 + MAX_STEPS * 41)
#define DICE_STR_LEN    (2 + 16 + MAX_STEPS * 45)   /* D2: an 11th die per step (HOLD) */
static int dice_to_str(const acid_seq_t *s, char *buf, int buf_len) {
    if (buf_len < DICE_STR_LEN + 1) return -1;
    char *w = buf;
    w += sprintf(w, "D2%08x%08x", (unsigned)s->rng, (unsigned)s->seed);
    for (int i = 0; i < MAX_STEPS; i++) {
        const float d[11] = { s->d_gate[i], s->d_root[i], s->d_deg[i], s->d_oct[i], s->d_acc[i],
                              s->d_slide[i], s->x_deg[i], s->x_oct[i], s->x_slide[i], s->d_mix[i], s->d_hold[i] };
        for (int k = 0; k < 11; k++) {
            float v = d[k] < 0.0f ? 0.0f : d[k] > 1.0f ? 1.0f : d[k];
            w += sprintf(w, "%04x", (unsigned)(v * 65535.0f + 0.5f));
        }
        *w++ = (char)('1' + s->x_walk[i]);   /* '0','1','2' = -1, 0, +1 */
    }
    *w = 0;
    return (int)(w - buf);
}
static int hex_n(const char *p, int n, unsigned *out) {
    unsigned v = 0;
    for (int i = 0; i < n; i++) {
        char c = p[i];
        int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 :
                (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
        if (d < 0) return 0;
        v = (v << 4) | (unsigned)d;
    }
    *out = v;
    return 1;
}
static int dice_from_str(acid_seq_t *s, const char *str) {   /* all or nothing; D1 (before HOLD) or D2 */
    if (!str || str[0] != 'D') return 0;
    size_t len = strlen(str);
    int nd = (str[1] == '2' && len == DICE_STR_LEN) ? 11 : (str[1] == '1' && len == DICE_STR_LEN_D1) ? 10 : 0;
    if (!nd) return 0;
    acid_seq_t tmp = *s;
    unsigned v;
    const char *p = str + 2;
    if (!hex_n(p, 8, &v)) return 0;
    tmp.rng = v ? v : 1; p += 8;
    if (!hex_n(p, 8, &v)) return 0;
    tmp.seed = v; p += 8;
    for (int i = 0; i < MAX_STEPS; i++) {
        float *d[11] = { &tmp.d_gate[i], &tmp.d_root[i], &tmp.d_deg[i], &tmp.d_oct[i], &tmp.d_acc[i],
                         &tmp.d_slide[i], &tmp.x_deg[i], &tmp.x_oct[i], &tmp.x_slide[i], &tmp.d_mix[i], &tmp.d_hold[i] };
        for (int k = 0; k < nd; k++) {
            if (!hex_n(p, 4, &v)) return 0;
            *d[k] = (float)v / 65535.0f; p += 4;
        }
        if (*p < '0' || *p > '2') return 0;
        tmp.x_walk[i] = (int8_t)(*p++ - '1');
    }
    if (nd == 10) {   /* saved before HOLD existed: give it HOLD dice from the saved seed, as Generate would */
        uint32_t hr = (tmp.seed ? tmp.seed : 1) * 2654435761u ^ 0x5bd1e995u;
        for (int i = 0; i < MAX_STEPS; i++) tmp.d_hold[i] = rng_next_f(&hr);
    }
    *s = tmp;
    return 1;
}

/* ---------------------------------------------------------------------- */
/* Playback                                                                */
/* ---------------------------------------------------------------------- */

/* Offset (Advanced page) is a pure read-side rotation: the stored pattern is
 * never modified, we just index it `offset` steps further along. length >= 2
 * and both operands are non-negative, so the result is always in range. */
static int play_idx(const acid_seq_t *s, int pos) {
    return (pos + s->offset) % s->length;
}

static int note_for_step(const acid_seq_t *s, int scale_idx, int root, int transpose, int step_idx) {
    const scale_t *sc = &SCALES[scale_idx];
    /* Base in the C1 octave, matching tb3po -- keeps the emitted range well
     * clear of Move's pad-LED note range. `transpose` is the live offset from
     * incoming notes (0 = play at the Root knob's key); `s->tune` is this
     * sequencer's own interval on top of that. */
    int base = 24 + root + transpose + s->tune;
    /* SHIFT: whole scale degrees, carrying into the octave (floor division, so -1 from degree 0 is the
     * scale's top degree an octave down) */
    int d = (int)s->degrees[step_idx] + s->shift, oct = s->octaves[step_idx];
    while (d < 0) { d += sc->len; oct--; }
    while (d >= sc->len) { d -= sc->len; oct++; }
    int note = base + sc->degrees[d] + 12 * oct;
    if (note < 0) note = 0;
    if (note > 127) note = 127;
    return note;
}

/* Advance `position` one step per the Direction mode. Pendulum is stateful --
 * it flips pendulum_fwd at each end -- so this takes a mutable pointer rather
 * than staying the pure function it was. Endpoints are turn-around points,
 * not repeated: 0,1,2,..,N-1,N-2,..,1,0,1,.. */
static int next_position(acid_seq_t *s) {
    int n = s->length;
    if (n <= 1) return 0;
    switch (s->dir) {
        case 1: /* Rev */
            return (s->position - 1 + n) % n;
        case 2: /* Pendulum */
            if (s->pendulum_fwd) {
                if (s->position >= n - 1) { s->pendulum_fwd = 0; return n - 2; }
                return s->position + 1;
            }
            if (s->position <= 0) { s->pendulum_fwd = 1; return 1; }
            return s->position - 1;
        default: /* Fwd */
            return (s->position + 1) % n;
    }
}

/* Blend scales each sequencer's OWN velocity by a 0-100%
 * multiplier -- it never substitutes in an absolute target velocity. That
 * keeps each sequence's internal accent/normal ratio (118 vs 72, see
 * emit_step_for_seq) intact; only the relative balance between A and B
 * moves. Full CCW (-63) = A at 100%, B at 0%. Centre (0) = both at 100%.
 * Full CW (+64) = A at 0%, B at 100%. Each side only ever pulls down the
 * OPPOSITE sequence -- the "home" side for a given half stays at 100%
 * throughout that half, ramping linearly from 100% to 0% only as the knob
 * crosses from centre to its far extreme. */
static void compute_blend_velocities(int blend, int *vel_a, int *vel_b) {
    float va, vb;
    if (blend <= 0) {
        float t = (float)(-blend) / 63.0f; /* 0 at centre .. 1 at -63 */
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        va = 127.0f;              /* A stays full on this half */
        vb = 127.0f * (1.0f - t); /* B ramps 100% -> 0% */
    } else {
        float t = (float)blend / 64.0f; /* 0 at centre .. 1 at +64 */
        if (t > 1.0f) t = 1.0f;
        va = 127.0f * (1.0f - t); /* A ramps 100% -> 0% */
        vb = 127.0f;               /* B stays full on this half */
    }
    *vel_a = (int)(va + 0.5f);
    *vel_b = (int)(vb + 0.5f);
    if (*vel_a < 0) *vel_a = 0;
    if (*vel_a > 127) *vel_a = 127;
    if (*vel_b < 0) *vel_b = 0;
    if (*vel_b > 127) *vel_b = 127;
}

/* Blend Mode (ported from schwung-acid v1.2.0). Layer is the original
 * behaviour above -- both sequencers sound at once, Blend crossfading their
 * velocities -- and stays the default: on Force it is what makes per-seq
 * output channels (a_channel/b_channel) and CV Mode's separate hardware
 * useful. Every other mode instead decides, per step, WHICH sequencer is
 * audible (the other is muted, which also kills its ringing note), so the
 * output is a single monophonic line. Blend then sweeps w = 0 (A alone) ..
 * 1 (B alone) using a fixed per-step threshold (a bit-reversed 16-step
 * order) so the hand-over between sources is even and repeatable, never
 * random.
 *   Morph -- each step comes from A or B.
 *   Split -- rhythm (note/rest/slide/accent) always from A; pitch from B
 *            on the steps the threshold hands to B.
 *   Fill  -- OR, A priority: B plays where A rests.
 *   XOR   -- plays where exactly one of A/B has a note.
 *   Lock  -- AND: plays (A's note) only where both have a note.
 *   Chain -- call and response: A plays a full pass, then B, then A...
 *            Blend sets the pass ratio (see chain_counts()). Not per step.
 * The logic modes sweep A -> logic result (centre) -> B. */
enum { BM_LAYER = 0, BM_MORPH, BM_SPLIT, BM_FILL, BM_XOR, BM_LOCK, BM_CHAIN, NUM_BLEND_MODES };

static const uint8_t BLEND_THRESH[16] = { 0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15 };

/* Audible sequencer for this step: 0 = A, 1 = B, -1 = silence. gate_a/gate_b:
 * does that sequencer have a note on this step. *pitch_from_b is set only
 * for Split. Not used in Layer mode. */
static int blend_pick(const acid_inst_t *t, int gate_a, int gate_b, int *pitch_from_b) {
    float w = (float)(t->blend + 63) / 127.0f;
    if (w < 0.0f) w = 0.0f;
    if (w > 1.0f) w = 1.0f;
    float thr = ((float)BLEND_THRESH[t->swing_pulse_idx & 15] + 0.5f) / 16.0f;
    *pitch_from_b = 0;

    if (t->blend_mode == BM_MORPH) return (thr < w) ? 1 : 0;
    if (t->blend_mode == BM_SPLIT) { *pitch_from_b = (thr < w); return 0; }

    /* Logic modes: three-way source A / result / B. */
    int src; /* 0 = A alone, 1 = logic result, 2 = B alone */
    if (w < 0.5f) src = (thr < w * 2.0f) ? 1 : 0;
    else          src = (thr < (w - 0.5f) * 2.0f) ? 2 : 1;
    if (src == 0) return gate_a ? 0 : -1;
    if (src == 2) return gate_b ? 1 : -1;
    switch (t->blend_mode) {
        case BM_FILL: return gate_a ? 0 : (gate_b ? 1 : -1);
        case BM_XOR:  return (gate_a && !gate_b) ? 0 : ((gate_b && !gate_a) ? 1 : -1);
        default:      return (gate_a && gate_b) ? 0 : -1; /* Lock */
    }
}

static void recompute_step_length(acid_inst_t *t, int sample_rate) {
    double sixteenths_per_sec = (double)t->bpm / 60.0 * 4.0;
    if (sixteenths_per_sec <= 0) sixteenths_per_sec = 8.0;
    t->samples_per_step = (double)sample_rate / sixteenths_per_sec;
}

/* Swing -- MPC-style 16th: swing_pct runs 50 (straight) to 75 (the point
 * past which it stops reading as swing and starts reading as a different
 * subdivision, per the classic MPC ceiling), same convention Move's own
 * Groove control approximates -- 0%/100%/beyond map onto 50%/66.7%/75%
 * here. 50% -> 2/3 gives the textbook 8th-note-triplet feel; 75% pushes
 * the off-16th almost onto the next downbeat.
 *
 * Delayed as a fraction of one *pair* of 16th steps: the odd (off-beat)
 * pulse of each pair arrives late by this fraction of a step, and the
 * following even pulse arrives early by the same amount, so every pair
 * still spans exactly two steps and the average tempo never drifts. */
static double swing_delay_frac(const acid_inst_t *t) {
    if (t->swing_pct <= 50) return 0.0;
    double d = (double)(t->swing_pct - 50) / 50.0; /* 0 .. 0.5 at pct=75 */
    if (d > 0.5) d = 0.5;
    return d;
}

/* Multiplier on samples_per_step for the gap leading INTO the next pulse
 * (internal free-run clock). Pulse 0 (first step after Start) is always
 * exactly on the grid. */
static double swing_gap_mult(const acid_inst_t *t) {
    if (t->swing_pulse_idx <= 0) return 1.0;
    double d = swing_delay_frac(t);
    if (d <= 0.0) return 1.0;
    return (t->swing_pulse_idx & 1) ? (1.0 + d) : (1.0 - d);
}

/* Same idea in units of 24-PPQN clock pulses (6 nominal per 16th step),
 * for the external MIDI-clock-follow path. Rounds to whole pulses since
 * that clock can't subdivide further; a pair (e.g. 8+4 at max swing)
 * still sums to the unswung 12. */
static int swing_pulse_target(const acid_inst_t *t) {
    double mult = swing_gap_mult(t);
    int target = (int)(6.0 * mult + 0.5);
    if (target < 1) target = 1;
    return target;
}

static int kill_seq_note(acid_inst_t *t, int seq_idx, uint8_t out_msgs[][3], int out_lens[], int max_out) {
    (void)t;
    acid_seq_t *s = &t->seq[seq_idx];
    if (s->last_note_on < 0 || max_out < 1) return 0;
    out_msgs[0][0] = 0x80 | (uint8_t)s->out_ch;  /* FORCE-ONLY: was "0x80 | OUT_CH" */
    out_msgs[0][1] = (uint8_t)s->last_note_on;
    out_msgs[0][2] = 0;
    out_lens[0] = 3;
    s->last_note_on = -1;
    return 1;
}

static int kill_all_notes(acid_inst_t *t, uint8_t out_msgs[][3], int out_lens[], int max_out) {
    int count = 0;
    for (int i = 0; i < NUM_SEQS && count < max_out; i++) {
        count += kill_seq_note(t, i, &out_msgs[count], &out_lens[count], max_out - count);
    }
    return count;
}

/* Emits (or silences) one sequencer's current step. vel_scale (0-127) is
 * this sequencer's Blend-derived level; the step's own accent/normal
 * velocity is scaled by it, so Blend acts as an overall mix level per
 * generator rather than overriding accent dynamics. vel_scale == 0 mutes
 * the sequencer outright for this step (true "only" semantics at the
 * Blend extremes, not just quiet).
 *
 * FORCE-ONLY: CV Mode (t->cv_mode) retargets both of the above for a Force
 * CV track feeding external CV/Gate/Accent/Slide hardware (e.g. a Behringer
 * TD-3-MO) instead of a MIDI synth:
 *   - accent is carried by velocity ALONE, at the widest possible swing (1
 *     for a normal note, 127 for an accented one) so a Force CV row assigned
 *     to Velocity reads a clean, near-full-scale step between "no accent"
 *     and "full accent" -- the 72/118 pair below is tuned for how a
 *     velocity-sensitive synth's own dynamics respond, not for a linear CV
 *     line, and is far too narrow a swing for that use.
 *   - Blend's vel_scale is deliberately NOT applied to the CV-mode velocity:
 *     Blend crossfades two sequencers sharing ONE audio destination, but CV
 *     Mode is for routing each sequencer to its OWN separate CV/Gate
 *     hardware, so scaling the accent-CV level by an unrelated mix control
 *     would corrupt the reading (a mid-Blend setting would report a full
 *     accent as something less than full-scale).
 *   - slide is sent as CC1 (Mod Wheel) instead of CC65 (Portamento), since
 *     Mod Wheel is the CC a Force CV track's own CV-row assignment menu
 *     expects for a non-pitch/velocity/gate row (see docs/CC-MAP.md). The
 *     on/off semantics (127 on, 0 off) are otherwise unchanged. */
static int emit_step_for_seq(acid_inst_t *t, int seq_idx, int pitch_seq, int prev_pos, int vel_scale, int may_tie,
                              uint8_t out_msgs[][3], int out_lens[], int max_out) {
    acid_seq_t *s = &t->seq[seq_idx];
    int count = 0;
    int pidx = play_idx(s, s->position);
    uint8_t kind = s->steps[pidx];

    /* HOLD: a rest after a held note keeps that note sounding (a tie), up to HOLD_MAX_TIE rests; the
     * last tied step ends it after Gate like any other note. may_tie is 0 when another sequencer is
     * the audible one on this step (Blend modes), so a mono line never gets two notes at once. */
    if (kind == STEP_REST && may_tie && s->tie_left > 0 && s->last_note_on >= 0) {
        s->tie_left--;
        s->gate_samples_remaining = (long)(t->samples_per_step * (s->tie_left > 0 ? 2.0 : (double)s->gate));
        return 0;
    }
    s->tie_left = 0;

    if (kind == STEP_REST || vel_scale <= 0) {
        if (count < max_out) count += kill_seq_note(t, seq_idx, &out_msgs[count], &out_lens[count], max_out - count);
        s->gate_samples_remaining = 0;
        return count;
    }

    /* pitch_seq == seq_idx except in Blend Mode Split, where pitch can come
     * from the other sequencer while rhythm/slide/accent stay this one's. */
    const acid_seq_t *ps = &t->seq[pitch_seq];
    int note = note_for_step(ps, t->scale, t->root, t->live_transpose, play_idx(ps, ps->position));
    int is_accent = STEP_IS_ACCENT(kind);
    int vel;
    if (t->cv_mode) {
        vel = is_accent ? 127 : 1;
    } else {
        int base_vel = is_accent ? 118 : 72;
        vel = (base_vel * vel_scale) / 127;
        if (s->velrand > 0.0f)   /* VEL RAND: +/- up to VELRAND_MAX, on top of accent and Blend */
            vel += (int)((rng_next_f(&t->vel_rng) * 2.0f - 1.0f) * s->velrand * (float)VELRAND_MAX);
        if (vel < 1) vel = 1;
        if (vel > 127) vel = 127;
    }

    uint8_t slide_cc = t->cv_mode ? 1 : 65;   /* FORCE-ONLY: Mod Wheel in CV Mode */

    int was_slide = (prev_pos >= 0 && STEP_IS_SLIDE(s->steps[play_idx(s, prev_pos)]));

    /* FORCE-ONLY: every 0x80/0x90/0xB0 status byte below uses s->out_ch
     * (a_channel/b_channel) instead of upstream's fixed OUT_CH. */
    if (was_slide) {
        if (!s->portamento_on && count < max_out) {
            out_msgs[count][0] = 0xB0 | (uint8_t)s->out_ch; out_msgs[count][1] = slide_cc; out_msgs[count][2] = 127;
            out_lens[count] = 3; count++;
            s->portamento_on = 1;
        }
        if (count < max_out) {
            out_msgs[count][0] = 0x90 | (uint8_t)s->out_ch; out_msgs[count][1] = (uint8_t)note; out_msgs[count][2] = (uint8_t)vel;
            out_lens[count] = 3; count++;
        }
        if (s->last_note_on >= 0 && s->last_note_on != note && count < max_out) {
            out_msgs[count][0] = 0x80 | (uint8_t)s->out_ch; out_msgs[count][1] = (uint8_t)s->last_note_on; out_msgs[count][2] = 0;
            out_lens[count] = 3; count++;
        }
    } else {
        if (s->portamento_on && count < max_out) {
            out_msgs[count][0] = 0xB0 | (uint8_t)s->out_ch; out_msgs[count][1] = slide_cc; out_msgs[count][2] = 0;
            out_lens[count] = 3; count++;
            s->portamento_on = 0;
        }
        if (s->last_note_on >= 0 && count < max_out) {
            count += kill_seq_note(t, seq_idx, &out_msgs[count], &out_lens[count], max_out - count);
        }
        if (count < max_out) {
            out_msgs[count][0] = 0x90 | (uint8_t)s->out_ch; out_msgs[count][1] = (uint8_t)note; out_msgs[count][2] = (uint8_t)vel;
            out_lens[count] = 3; count++;
        }
    }
    s->last_note_on = note;
    s->gate_samples_remaining = (long)(t->samples_per_step * s->gate);
    if (!STEP_IS_SLIDE(kind) && s->hold > 0.0f && s->d_hold[pidx] < s->hold) {
        /* HOLD: tie through the rests that follow (counted in play order by emit, so DIR/Jitter/Offset
         * are respected); held through to the next step boundary rather than cut after Gate */
        s->tie_left = HOLD_MAX_TIE;
        s->gate_samples_remaining = (long)(t->samples_per_step * 2.0);   /* > the longest swung gap (1.5 steps) */
    }
    return count;
}

/* FORCE-ONLY: advances one sequencer's "Export as MIDI Clip" dump player by
 * one call's worth of elapsed samples, firing whichever dump step is due on
 * DUMP_STEP_MS's own fixed cadence. Mirrors emit_step_for_seq()'s note/slide
 * logic but reads/writes the seq's dump_* fields instead of the live
 * position/last_note_on/portamento_on -- so a dump in progress can never
 * disturb (or be disturbed by) live playback of this sequencer or the
 * other one. Deliberately always uses the plain MIDI convention (72/118
 * velocity, CC65 slide) regardless of t->cv_mode, and ignores Blend
 * entirely (this sequencer's own pattern at full strength) -- an exported
 * clip is meant to be a normal, reusable MIDI clip, not tied to whatever
 * live routing/mix mode happened to be active when it was captured.
 *
 * Runs `s->length` steps, then one extra terminal tick that releases
 * whatever note/portamento is still held and sends a distinctive
 * completion marker (CC3=127 on this seq's own channel) before clearing
 * dump_active -- so a listener knows the dump is done without having to
 * guess from elapsed time. */
static int process_dump_for_seq(acid_inst_t *t, int seq_idx, int frames, int sample_rate,
                                 uint8_t out_msgs[][3], int out_lens[], int max_out) {
    acid_seq_t *s = &t->seq[seq_idx];
    if (!s->dump_active) return 0;

    s->dump_sample_accum += frames;
    long step_samples = (long)((double)sample_rate * DUMP_STEP_MS / 1000.0);
    if (s->dump_sample_accum < step_samples) return 0;
    s->dump_sample_accum -= step_samples;

    int count = 0;

    if (s->dump_pos >= s->length) {
        if (s->dump_portamento_on && count < max_out) {
            out_msgs[count][0] = 0xB0 | DUMP_CHANNEL; out_msgs[count][1] = 65; out_msgs[count][2] = 0;
            out_lens[count] = 3; count++;
            s->dump_portamento_on = 0;
        }
        if (s->dump_last_note >= 0 && count < max_out) {
            out_msgs[count][0] = 0x80 | DUMP_CHANNEL; out_msgs[count][1] = (uint8_t)s->dump_last_note; out_msgs[count][2] = 0;
            out_lens[count] = 3; count++;
            s->dump_last_note = -1;
        }
        if (count < max_out) {
            out_msgs[count][0] = 0xB0 | DUMP_CHANNEL; out_msgs[count][1] = 3; out_msgs[count][2] = 127;
            out_lens[count] = 3; count++;
        }
        s->dump_active = 0;
        return count;
    }

    int pidx = play_idx(s, s->dump_pos);
    uint8_t kind = s->steps[pidx];
    int prev_pos = s->dump_pos - 1;   /* -1 on the first step -- no prior step to slide from */
    int was_slide = (prev_pos >= 0 && STEP_IS_SLIDE(s->steps[play_idx(s, prev_pos)]));

    if (kind == STEP_REST) {
        if (s->dump_portamento_on && count < max_out) {
            out_msgs[count][0] = 0xB0 | DUMP_CHANNEL; out_msgs[count][1] = 65; out_msgs[count][2] = 0;
            out_lens[count] = 3; count++;
            s->dump_portamento_on = 0;
        }
        if (s->dump_last_note >= 0 && count < max_out) {
            out_msgs[count][0] = 0x80 | DUMP_CHANNEL; out_msgs[count][1] = (uint8_t)s->dump_last_note; out_msgs[count][2] = 0;
            out_lens[count] = 3; count++;
            s->dump_last_note = -1;
        }
    } else {
        int note = note_for_step(s, t->scale, t->root, t->live_transpose, pidx);
        int is_accent = STEP_IS_ACCENT(kind);
        int vel = is_accent ? 118 : 72;

        if (was_slide) {
            if (!s->dump_portamento_on && count < max_out) {
                out_msgs[count][0] = 0xB0 | DUMP_CHANNEL; out_msgs[count][1] = 65; out_msgs[count][2] = 127;
                out_lens[count] = 3; count++;
                s->dump_portamento_on = 1;
            }
            if (count < max_out) {
                out_msgs[count][0] = 0x90 | DUMP_CHANNEL; out_msgs[count][1] = (uint8_t)note; out_msgs[count][2] = (uint8_t)vel;
                out_lens[count] = 3; count++;
            }
            if (s->dump_last_note >= 0 && s->dump_last_note != note && count < max_out) {
                out_msgs[count][0] = 0x80 | DUMP_CHANNEL; out_msgs[count][1] = (uint8_t)s->dump_last_note; out_msgs[count][2] = 0;
                out_lens[count] = 3; count++;
            }
        } else {
            if (s->dump_portamento_on && count < max_out) {
                out_msgs[count][0] = 0xB0 | DUMP_CHANNEL; out_msgs[count][1] = 65; out_msgs[count][2] = 0;
                out_lens[count] = 3; count++;
                s->dump_portamento_on = 0;
            }
            if (s->dump_last_note >= 0 && count < max_out) {
                out_msgs[count][0] = 0x80 | DUMP_CHANNEL; out_msgs[count][1] = (uint8_t)s->dump_last_note; out_msgs[count][2] = 0;
                out_lens[count] = 3; count++;
            }
            if (count < max_out) {
                out_msgs[count][0] = 0x90 | DUMP_CHANNEL; out_msgs[count][1] = (uint8_t)note; out_msgs[count][2] = (uint8_t)vel;
                out_lens[count] = 3; count++;
            }
        }
        s->dump_last_note = note;
    }

    s->dump_pos++;
    return count;
}

/* Chain mode: passes each side plays before handing over. Blend w (0 = A
 * alone .. 1 = B alone) maps to the B:A ratio r = w/(1-w): centre = 1:1,
 * w = 0.25 -> A x3 : B x1, w = 0.75 -> A x1 : B x3, capped at 8; the far ends
 * are A only / B only. */
static void chain_counts(const acid_inst_t *t, int *na, int *nb) {
    float w = (float)(t->blend + 63) / 127.0f;
    if (w <= 0.02f) { *na = 1; *nb = 0; return; }
    if (w >= 0.98f) { *na = 0; *nb = 1; return; }
    float r = w / (1.0f - w);
    if (r <= 1.0f) { *na = (int)(1.0f / r + 0.5f); *nb = 1; }
    else           { *na = 1; *nb = (int)(r + 0.5f); }
    if (*na > 8) *na = 8;
    if (*nb > 8) *nb = 8;
}

/* Park a sequencer one step before its first step, so the next
 * next_position() lands on it: Fwd -> 0, Rev -> length-1, Pendulum -> 0
 * heading forward. */
static void chain_start_pass(acid_seq_t *s) {
    if (s->dir == 1)      s->position = 0;               /* Rev: next = length-1 */
    else if (s->dir == 2) { s->position = 1; s->pendulum_fwd = 0; } /* next = 0 */
    else                  s->position = s->length - 1;   /* Fwd: next = 0 */
    if (s->dir != 2) s->pendulum_fwd = 1;
}

/* Called at the top of a tick in Chain mode: begin the chain, or finish a
 * pass (one pass = `length` steps) and hand over when the side's count of
 * passes is done. */
static int chain_begin_tick(acid_inst_t *t) {
    int na, nb;
    chain_counts(t, &na, &nb);
    if (t->chain_fresh) {
        t->chain_fresh = 0;
        t->chain_side = (na > 0) ? 0 : 1;
        t->chain_pass = 0;
    } else if (t->chain_step >= t->seq[t->chain_side].length) {
        t->chain_pass++;
        int n = t->chain_side ? nb : na;
        if (t->chain_pass >= n) {
            int other = !t->chain_side;
            if ((other ? nb : na) > 0) t->chain_side = other;
            t->chain_pass = 0;
        }
    } else {
        return 0;   /* mid-pass */
    }
    chain_start_pass(&t->seq[t->chain_side]);
    t->chain_step = 0;
    return 1;
}

/* Advances both sequencers by one 16th-note tick, applies the Reset Both
 * bar-boundary snap when armed, and emits through the Blend crossfade.
 * Each sequencer wraps independently at its own Length every tick -- that
 * independent wrap is what makes differently-lengthed A/B patterns a real
 * polymeter when Reset Both is Off, rather than something that needs
 * explicit polymeter support. */
/* Song-locked position: the step a sequencer plays at song 16th `n` (already folded by Reset All), as a
 * pure function -- so a lost or doubled host step can never shift the pattern. Same orders as next_position(). */
static int song_position(const acid_seq_t *s, long n) {
    int L = s->length;
    if (L <= 1) return 0;
    switch (s->dir) {
        case 1: return L - 1 - (int)(n % L);                       /* Rev */
        case 2: { int p = (int)(n % (2 * L - 2)); return p < L ? p : 2 * L - 2 - p; }   /* Pendulum */
        default: return (int)(n % L);                              /* Fwd */
    }
}

static int advance_all_inner(acid_inst_t *t, uint8_t out_msgs[][3], int out_lens[], int max_out) {
    int count = 0;

    long k = t->song_step;
    t->song_step = -1;
    int locked = k >= 0 && t->blend_mode != BM_CHAIN;   /* Chain takes turns between A and B: stays step-counted */
    if (locked) t->swing_pulse_idx = k;                 /* Blend's per-step pattern follows the song too */
    long n = k;
    if (locked && t->reset_bars_idx != 4) n = k % BAR_STEPS[t->reset_bars_idx];

    int forced_reset = 0;
    if (locked) {
        t->bar_step_count = 0;
    } else if (t->reset_bars_idx != 4) {
        t->bar_step_count++;
        if (t->bar_step_count >= BAR_STEPS[t->reset_bars_idx]) {
            t->bar_step_count = 0;
            forced_reset = 1;
        }
    } else {
        t->bar_step_count = 0;
    }

    /* Auto Regen (Advanced) -- FORCE-ONLY: independent per-seq bar counter
     * (see acid_seq_t's comment), each running against Reset Both's shared
     * counter but not against each other. On its own boundary, re-roll just
     * that sequencer from a fresh seed (the same call the "generate" param
     * makes). Done before the position snap / emit below, so the freshly
     * generated pattern is what plays this tick. If a seq's Auto Regen and
     * Reset Both are set to the same interval they fire on the same tick:
     * regenerate first, then snap to step 0 -- intended. */
    for (int i = 0; i < NUM_SEQS; i++) {
        acid_seq_t *s = &t->seq[i];
        if (s->auto_gen_idx != 0) {
            s->auto_gen_step_count++;
            if (locked ? (k > 0 && k % AUTO_GEN_BAR_STEPS[s->auto_gen_idx - 1] == 0)
                       : s->auto_gen_step_count >= AUTO_GEN_BAR_STEPS[s->auto_gen_idx - 1]) {
                s->auto_gen_step_count = 0;
                memset(s->locked, 0, sizeof s->locked);
                regenerate_pattern(s, t->scale, rng_next_u32(&s->rng));
                if (s->position >= s->length) s->position = s->length - 1;
            }
        } else {
            s->auto_gen_step_count = 0;
        }
    }

    int prev[NUM_SEQS];
    int chain = (t->blend_mode == BM_CHAIN);
    if (chain) {
        if (forced_reset) {
            /* Reset Both: the chain restarts at the top of A's phrase. */
            t->chain_fresh = 0; t->chain_side = 0; t->chain_pass = 0; t->chain_step = 0;
            chain_start_pass(&t->seq[SEQ_A]);
        } else {
            chain_begin_tick(t);
        }
    }
    for (int i = 0; i < NUM_SEQS; i++) {
        acid_seq_t *s = &t->seq[i];
        prev[i] = s->position;
        if (chain && i != t->chain_side) continue;   /* the resting side holds still */
        if (chain && t->chain_step == 0) prev[i] = -1; /* a pass opens cold: no slide in from its parked step */
        if (forced_reset) {
            s->position = 0;
            s->pendulum_fwd = 1;  /* Reset Both is authoritative -- pendulum resumes forward */
        } else {
            int np = locked ? song_position(s, n) : next_position(s);
            /* Jitter (Advanced) -- perturb WHICH step plays, never WHEN, so it
             * stays independent of swing_gap_mult()/swing_delay_frac(). Rolls
             * off the same per-seq PRNG stream Mutate draws from, so it stays
             * deterministic relative to the seed. Three outcomes, split evenly
             * for now: skip an extra step, repeat the step just left, or jump
             * somewhere random. The exact split is an ear-check call -- flagged
             * like the Algo blend curve and the VelPyra table, not settled. */
            if (t->jitter > 0.0f && s->length > 1 &&
                rng_next_f(&s->rng) < t->jitter) {
                switch (rng_next_u32(&s->rng) % 3u) {
                    case 0: np = (np + 1) % s->length; break;
                    case 1: np = prev[i]; break;
                    default: {
                        int r = (int)(rng_next_f(&s->rng) * (float)s->length);
                        if (r >= s->length) r = s->length - 1;
                        np = r;
                    }
                }
            }
            s->position = np;
        }
    }

    if (chain) t->chain_step++;

    if (t->blend_mode == BM_LAYER) {
        int vel_a, vel_b;
        compute_blend_velocities(t->blend, &vel_a, &vel_b);
        for (int i = 0; i < NUM_SEQS; i++) {
            int vel_scale = (i == SEQ_A) ? vel_a : vel_b;
            if (count < max_out) {
                count += emit_step_for_seq(t, i, i, prev[i], vel_scale, 1, &out_msgs[count], &out_lens[count], max_out - count);
            }
        }
        return count;
    }

    /* Both positions are settled, so Blend Mode can see both steps. */
    int gate_a = t->seq[SEQ_A].steps[play_idx(&t->seq[SEQ_A], t->seq[SEQ_A].position)] != STEP_REST;
    int gate_b = t->seq[SEQ_B].steps[play_idx(&t->seq[SEQ_B], t->seq[SEQ_B].position)] != STEP_REST;
    int pitch_from_b;
    int pick = chain ? t->chain_side : blend_pick(t, gate_a, gate_b, &pitch_from_b);
    if (chain) pitch_from_b = 0;

    /* Muted sequencer first, so its note-off can never land after (and cut)
     * the audible sequencer's note-on when both share a pitch. */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < NUM_SEQS; i++) {
            int audible = (i == pick) || (t->blend_mode == BM_SPLIT && i == SEQ_A);
            if ((pass == 0) == audible) continue;
            int pitch_seq = (i == SEQ_A && pitch_from_b) ? SEQ_B : i;
            if (count < max_out) {
                count += emit_step_for_seq(t, i, pitch_seq, prev[i], audible ? 127 : 0, audible || pick < 0,
                                           &out_msgs[count], &out_lens[count], max_out - count);
            }
        }
    }
    return count;
}

/* ---------------------------------------------------------------------- */
/* MOD page: two LFOs (after upstream 2.0's MOD tab, adapted to this fork's  */
/* dice-based live knobs: derive_pattern() instead of rederive_pattern(),   */
/* OCTAVES 1..5)                                                            */
/* ---------------------------------------------------------------------- */

static const int LFO_DIV_STEPS[7] = { 4, 8, 16, 32, 64, 128, 256 };

static float lfo_step(acid_inst_t *t, int n, long step) {
    __typeof__(t->lfo[0]) *l = &t->lfo[n];
    double p;
    long cyc;
    if (l->sync) {
        long N = LFO_DIV_STEPS[l->div < 0 ? 0 : l->div > 6 ? 6 : l->div];
        if (step < 0) step = 0;
        p = (double)(step % N) / (double)N;
        cyc = step / N;
    } else {
        double hz = 0.05 * pow(400.0, l->rate / 100.0);
        l->phase += hz * 60.0 / ((t->bpm > 20.0f ? t->bpm : 120.0f) * 4.0);   /* cycles per 16th */
        if (l->phase > 1e6) l->phase -= 1e6;
        cyc = (long)l->phase;
        p = l->phase - (double)cyc;
    }
    if (cyc != l->cyc) { l->cyc = cyc; l->sh = (float)(rng_next_u32(&t->lfo_rng) >> 8) / (float)(1 << 23) - 1.0f; }
    float v;
    switch (l->shape) {
        case 1:  v = p < 0.5 ? (float)(4 * p - 1) : (float)(3 - 4 * p); break;
        case 2:  v = (float)(2 * p - 1); break;
        case 3:  v = p < 0.5 ? 1.0f : -1.0f; break;
        case 4:  v = l->sh; break;
        default: v = (float)sin(2 * M_PI * p); break;
    }
    l->value = v;
    return v;
}

static float clampf_(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

/* Run the LFOs one step, then play the step with each destination's knob value offset by LFO x amount. The
 * user's values are restored afterwards, so knobs, presets and the saved project never see the modulation; the
 * pattern itself is re-derived from the same dice whenever a modulated value that shapes it moves. */
static int advance_all(acid_inst_t *t, uint8_t out_msgs[][3], int out_lens[], int max_out) {
    int active = 0;
    for (int n = 0; n < 2; n++) for (int j = 0; j < 2; j++) if (t->lfo[n].dest[j] && t->lfo[n].amt[j]) active = 1;
    long step = t->song_step >= 0 ? t->song_step : t->swing_pulse_idx;   /* read before the inner call consumes it */
    float lv[2] = { lfo_step(t, 0, step), lfo_step(t, 1, step) };
    if (!active) {
        for (int q = 0; q < NUM_SEQS; q++)
            if (t->seq[q].mod_sig) derive_pattern(&t->seq[q], t->scale);   /* back to the knobs' own pattern */
        return advance_all_inner(t, out_msgs, out_lens, max_out);
    }
    float d[NUM_SEQS][7] = {{0}};
    float db = 0;
    for (int n = 0; n < 2; n++)
        for (int j = 0; j < 2; j++) {
            int dest = t->lfo[n].dest[j];
            float x = lv[n] * t->lfo[n].amt[j] / 100.0f;
            if (dest >= 1 && dest <= 14) d[(dest - 1) / 7][(dest - 1) % 7] += x;
            else if (dest == 15) db += x;
        }
    struct { float density, accent, slide, gate; int oct, len, off; } user[NUM_SEQS];
    int ublend = t->blend;
    for (int q = 0; q < NUM_SEQS; q++) {
        acid_seq_t *s = &t->seq[q];
        user[q].density = s->density; user[q].accent = s->accent; user[q].slide = s->slide; user[q].gate = s->gate;
        user[q].oct = s->octave_range; user[q].len = s->length; user[q].off = s->offset;
        s->density = clampf_(s->density + d[q][0], 0.0f, 1.0f);
        s->accent = clampf_(s->accent + d[q][1], 0.0f, 1.0f);
        s->slide = clampf_(s->slide + d[q][2], 0.0f, 1.0f);
        s->octave_range = (int)lroundf(clampf_(s->octave_range + d[q][3] * 4.0f, 1.0f, 5.0f));
        s->length = (int)lroundf(clampf_(s->length + d[q][4] * 30.0f, 2.0f, (float)MAX_STEPS));
        s->gate = clampf_(s->gate + d[q][5], 0.05f, 1.0f);
        int off = (int)lroundf(s->offset + d[q][6] * 31.0f);
        s->offset = ((off % s->length) + s->length) % s->length;
        uint32_t sig = ((uint32_t)lroundf(s->density * 255) << 24) ^ ((uint32_t)lroundf(s->accent * 255) << 16) ^
                       ((uint32_t)lroundf(s->slide * 255) << 8) ^ ((uint32_t)s->octave_range << 5) ^ (uint32_t)s->length * 2654435761u;
        sig |= 1;
        if (sig != s->mod_sig) { derive_pattern(s, t->scale); s->mod_sig = sig; }
        if (s->position >= s->length) s->position = s->length - 1;
    }
    t->blend = (int)lroundf(clampf_(t->blend + db * 127.0f, -63.0f, 64.0f));
    int fired = advance_all_inner(t, out_msgs, out_lens, max_out);
    for (int q = 0; q < NUM_SEQS; q++) {
        acid_seq_t *s = &t->seq[q];
        s->density = user[q].density; s->accent = user[q].accent; s->slide = user[q].slide; s->gate = user[q].gate;
        s->octave_range = user[q].oct; s->length = user[q].len; s->offset = user[q].off;
        if (s->position >= s->length) s->position = s->length - 1;
    }
    t->blend = ublend;
    return fired;
}

/* ---------------------------------------------------------------------- */
/* Plugin API surface                                                     */
/* ---------------------------------------------------------------------- */

static void *acid_create_instance(const char *module_dir, const char *config_json) {
    (void)module_dir; (void)config_json;
    acid_inst_t *t = (acid_inst_t *)calloc(1, sizeof(acid_inst_t));
    if (!t) return NULL;

    for (int i = 0; i < NUM_SEQS; i++) {
        acid_seq_t *s = &t->seq[i];
        /* a new instance starts from a fresh random pattern; a saved project restores its own via the chunk's seed */
        {
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            uint32_t r = (uint32_t)ts.tv_nsec * 2654435761u ^ (uint32_t)ts.tv_sec ^ (uint32_t)(uintptr_t)t ^ (0x9E3779B9u * (uint32_t)(i + 1));
            s->rng = r ? r : 0xBEEFu + (uint32_t)i;
        }
        s->seed = s->rng;
        s->length = 16;
        s->density = 0.7f;
        s->accent = 0.4f;
        s->slide = 0.25f;
        s->octave_range = 2;
        s->gate = 0.5f;
        s->algo = 1;
        s->tune = 0;
        s->last_note_on = -1;
        s->dump_last_note = -1;   /* FORCE-ONLY: -1 = none, same sentinel as last_note_on */
        s->pendulum_fwd = 1; /* offset/dir/out_ch default to 0 (Fwd, no rotation, channel 1) via calloc */
    }
    t->root = 9; /* A, matches tb3po's default */
    t->live_transpose = 0;
    t->scale = 0;
    t->blend = -63; /* Seq A alone until Blend is dialled up */
    t->reset_bars_idx = 4; /* Off */
    t->swing_pct = 50; /* straight */
    t->swing_pulse_idx = 0; t->chain_fresh = 1;
    t->bpm = 120.0f;
    t->running = 0;
    t->follow_transport = 1;
    t->song_step = -1;
    t->lfo_rng = 0x2545F491u;
    for (int n = 0; n < 2; n++) { t->lfo[n].rate = 40; t->lfo[n].div = 2; t->lfo[n].cyc = -1; }
    t->vel_rng = t->seq[SEQ_A].rng ^ 0xA5A5A5A5u;
    if (!t->vel_rng) t->vel_rng = 1;

    if (g_host && g_host->get_clock_status) {
        if (g_host->get_clock_status() == MOVE_CLOCK_STATUS_RUNNING) t->running = 1;
    }

    recompute_step_length(t, MOVE_SAMPLE_RATE);

    for (int i = 0; i < NUM_SEQS; i++) {
        regenerate_pattern(&t->seq[i], t->scale, t->seq[i].seed);
        t->seq[i].position = t->seq[i].length - 1; /* first advance lands on 0 */
    }

    return t;
}

static void acid_destroy_instance(void *instance) {
    /* No output channel available here (set_param/destroy_instance carry no
     * out_msgs) to send note-offs -- the chain host is responsible for
     * silencing voices on unload, same as every other midi_fx module. */
    acid_inst_t *t = (acid_inst_t *)instance;
    if (!t) return;
    free(t);
}

static int acid_process_midi(void *instance, const uint8_t *in_msg, int in_len,
                              uint8_t out_msgs[][3], int out_lens[], int max_out) {
    acid_inst_t *t = (acid_inst_t *)instance;
    if (!t || in_len < 1 || max_out < 1) return 0;

    uint8_t status = in_msg[0];
    uint8_t type = status & 0xF0;

    if (status == 0xF8) { /* MIDI clock tick, 24 PPQN */
        t->pulse_sync_active = 1;
        t->blocks_since_last_pulse = 0;
        if (t->running && !t->grid_driven) {
            t->clock_pulses++;
            if (t->clock_pulses >= swing_pulse_target(t)) {
                t->clock_pulses = 0;
                int fired = advance_all(t, out_msgs, out_lens, max_out);
                t->swing_pulse_idx++;
                return fired;
            }
        }
        return 0;
    }
    if (status == 0xF9) { /* step boundary: the host places each 16th on the song-position grid itself
                           * (no pulse counting, so a lost pulse or a mid-song start can't shift the phase) */
        t->grid_driven = 1;
        t->pulse_sync_active = 1;
        t->blocks_since_last_pulse = 0;
        if (!t->running || (in_len >= 2 && in_msg[1] == 1)) return 0;   /* [0xF9, 1] = arm only, no step */
        int fired = advance_all(t, out_msgs, out_lens, max_out);
        t->swing_pulse_idx++;
        return fired;
    }
    if (status == 0xFA) { /* Start */
        if (t->follow_transport) {
            t->running = 1;
            for (int i = 0; i < NUM_SEQS; i++) {
                t->seq[i].position = t->seq[i].length - 1;
                t->seq[i].pendulum_fwd = 1;
                t->seq[i].auto_gen_step_count = 0;
            }
            t->clock_pulses = 5; /* first 0xF8 bumps to 0 -> fires step 0 on the downbeat */
            t->sample_accum = 0;
            t->bar_step_count = 0;
            t->swing_pulse_idx = 0; t->chain_fresh = 1;
        }
        return 0;
    }
    if (status == 0xFB) { /* Continue */
        if (t->follow_transport) t->running = 1;
        return 0;
    }
    if (status == 0xFC) { /* Stop */
        if (t->follow_transport) {
            t->running = 0;
            return kill_all_notes(t, out_msgs, out_lens, max_out);
        }
        return 0;
    }

    /* Hybrid trigger model: an incoming note transposes both sequencers live
     * (relative to C4), leaving the Root knob/field untouched -- so a clip on
     * the track, a stray pad, or an echo of our own output can't drag Root
     * around. Sequencing is not gated by note input. Note-on/off are both
     * swallowed (Acid generates its own stream, it does not pass notes through).
     * Unchanged from upstream -- still applies to BOTH sequencers regardless
     * of their (possibly different) output channels; transpose is a single
     * shared control, not per-channel. */
    if (type == 0x90 && in_len >= 3 && in_msg[2] > 0) {
        int tr = (int)in_msg[1] - ACID_ANCHOR_NOTE;
        if (tr < -ACID_MAX_TRANSPOSE) tr = -ACID_MAX_TRANSPOSE;
        if (tr >  ACID_MAX_TRANSPOSE) tr =  ACID_MAX_TRANSPOSE;
        t->live_transpose = tr;
        return 0;
    }
    if (type == 0x80 || (type == 0x90 && in_len >= 3 && in_msg[2] == 0)) {
        return 0;
    }

    /* Pass everything else (CC, pitch bend, program change...) through --
     * same convention as the built-in arp. FORCE-ONLY: upstream echoes
     * in_msg[0] (the control channel) completely unchanged; on Force that
     * channel usually isn't where a synth is listening once A/B have their
     * own output channels, so channel-voice messages are retargeted to Seq
     * A's channel. Note/CC65 emission from emit_step_for_seq() already
     * carries the correct per-seq channel and is untouched by this. */
    uint8_t st0 = in_msg[0] & 0xF0;
    out_msgs[0][0] = (st0 < 0xF0) ? (uint8_t)(st0 | (uint8_t)t->seq[SEQ_A].out_ch) : in_msg[0];
    out_msgs[0][1] = in_len > 1 ? in_msg[1] : 0;
    out_msgs[0][2] = in_len > 2 ? in_msg[2] : 0;
    out_lens[0] = in_len;
    return 1;
}

static int acid_tick(void *instance, int frames, int sample_rate,
                     uint8_t out_msgs[][3], int out_lens[], int max_out) {
    acid_inst_t *t = (acid_inst_t *)instance;
    if (!t) return 0;
    int count = 0;

    if (t->pulse_sync_active) {
        t->blocks_since_last_pulse++;
        if (t->blocks_since_last_pulse > 200) { /* ~580ms of silence -> fall back to internal timer */
            t->pulse_sync_active = 0;
            t->clock_pulses = 0;
        }
        t->sample_accum = 0;
    }

    if ((++t->poll_counter & 0x1F) == 0 && g_host && g_host->get_bpm) {
        float hb = g_host->get_bpm();
        if (hb > 20.0f && hb < 400.0f && hb != t->host_bpm) {
            t->host_bpm = hb;
            t->bpm = hb;
            recompute_step_length(t, sample_rate);
        }
    }

    if (t->follow_transport && g_host && g_host->get_clock_status && ((t->poll_counter & 0x07) == 0)) {
        int cs = g_host->get_clock_status();
        if (cs == t->host_clock_status) {
            if (t->clock_stable_count < 32) t->clock_stable_count++;
        } else {
            t->host_clock_status = cs;
            t->clock_stable_count = 1;
        }
        if (t->clock_stable_count >= 8) {
            if (cs == MOVE_CLOCK_STATUS_RUNNING && !t->running) {
                t->running = 1;
                for (int i = 0; i < NUM_SEQS; i++) {
                    t->seq[i].position = t->seq[i].length - 1;
                    t->seq[i].pendulum_fwd = 1;
                    t->seq[i].auto_gen_step_count = 0;
                }
                t->clock_pulses = 5;
                t->sample_accum = 0;
                t->bar_step_count = 0;
                t->swing_pulse_idx = 0; t->chain_fresh = 1;
            } else if (cs == MOVE_CLOCK_STATUS_STOPPED && t->running) {
                t->running = 0;
                if (count < max_out) count += kill_all_notes(t, &out_msgs[count], &out_lens[count], max_out - count);
            }
        }
    }

    /* FORCE-ONLY: Export dump players run unconditionally, before the
     * !t->running early-return below -- a dump must complete whether or not
     * the live transport is running, and must never touch (or be touched
     * by) live playback's own advance_all()/position state. */
    for (int i = 0; i < NUM_SEQS && count < max_out; i++) {
        count += process_dump_for_seq(t, i, frames, sample_rate, &out_msgs[count], &out_lens[count], max_out - count);
    }

    if (!t->running) return count;

    if (!t->pulse_sync_active) {
        t->sample_accum += (double)frames;
        while (count < max_out - 4) {
            double gap = t->samples_per_step * swing_gap_mult(t);
            if (t->sample_accum < gap) break;
            t->sample_accum -= gap;
            count += advance_all(t, &out_msgs[count], &out_lens[count], max_out - count);
            t->swing_pulse_idx++;
        }
    }

    /* Gate-off accounting, per sequencer -- unless the next-held step is a
     * slide (slide holds the note until the following note replaces it). */
    for (int i = 0; i < NUM_SEQS; i++) {
        acid_seq_t *s = &t->seq[i];
        if (s->gate_samples_remaining > 0) {
            s->gate_samples_remaining -= frames;
            if (s->gate_samples_remaining <= 0) {
                s->gate_samples_remaining = 0;
                if (!STEP_IS_SLIDE(s->steps[play_idx(s, s->position)]) && count < max_out) {
                    count += kill_seq_note(t, i, &out_msgs[count], &out_lens[count], max_out - count);
                }
            }
        }
    }
    return count;
}

static int parse_int(const char *s, int fallback) {
    if (!s || !*s) return fallback;
    return (int)strtol(s, NULL, 10);
}
static float parse_float(const char *s, float fallback) {
    if (!s || !*s) return fallback;
    return (float)strtod(s, NULL);
}

/* ---------------------------------------------------------------------- */
/* EDIT pages (after upstream 2.0, on this fork's dice model)              */
/* ---------------------------------------------------------------------- */

/* NOTE cell value: scale steps from the root, negative = below it. */
static int edit_note_value(const acid_seq_t *s, int scale_idx, int i) {
    int v = (int)s->octaves[i] * SCALES[scale_idx].len + (int)s->degrees[i];
    return v < EDIT_NOTE_MIN ? EDIT_NOTE_MIN : v > EDIT_NOTE_MAX ? EDIT_NOTE_MAX : v;
}

/* One EDIT-page cell write (cell 0..15 of the bar shown). Touching a step locks it; LOCK off hands the step
 * back to the knobs at once. Cells past Length do nothing. */
static void edit_cell_set(acid_seq_t *s, int scale_idx, int cell, const char *field, int v) {
    int i = s->edit_bar * 16 + cell;
    if (cell < 0 || cell > 15 || i >= s->length) return;
    const scale_t *sc = &SCALES[scale_idx];
    if (strcmp(field, "lock") == 0) {
        if (v) { s->locked[i] = 1; return; }
        if (s->locked[i]) { s->locked[i] = 0; derive_pattern(s, scale_idx); }
        return;
    }
    if (strcmp(field, "gate") == 0) {
        s->steps[i] = v ? (s->steps[i] == STEP_REST ? STEP_NOTE : s->steps[i]) : STEP_REST;   /* a rest keeps its note */
    } else if (strcmp(field, "note") == 0) {
        if (v < EDIT_NOTE_MIN) v = EDIT_NOTE_MIN;
        if (v > EDIT_NOTE_MAX) v = EDIT_NOTE_MAX;
        int deg = ((v % sc->len) + sc->len) % sc->len;
        s->degrees[i] = (uint8_t)deg;
        s->octaves[i] = (int8_t)((v - deg) / sc->len);
    } else if (strcmp(field, "acc") == 0 || strcmp(field, "sld") == 0) {
        if (s->steps[i] == STEP_REST) return;            /* nothing to accent or slide on a rest */
        int acc = STEP_IS_ACCENT(s->steps[i]), sld = STEP_IS_SLIDE(s->steps[i]);
        if (field[0] == 'a') acc = v ? 1 : 0; else sld = v ? 1 : 0;
        s->steps[i] = step_kind_of(acc, sld);
    } else return;
    s->locked[i] = 1;
}

static void acid_set_param(void *instance, const char *key, const char *val) {
    acid_inst_t *t = (acid_inst_t *)instance;
    if (!t || !key) return;

    int seq_idx = -1;
    const char *k = key;
    if (key[0] == 'a' && key[1] == '_') { seq_idx = SEQ_A; k = key + 2; }
    else if (key[0] == 'b' && key[1] == '_') { seq_idx = SEQ_B; k = key + 2; }

    if (seq_idx >= 0) {
        acid_seq_t *s = &t->seq[seq_idx];
        if (k[0] == 'e' && k[1] >= '0' && k[1] <= '9') {          /* EDIT cell: e<n>_gate|note|acc|sld|lock */
            char *us = NULL;
            int cell = (int)strtol(k + 1, &us, 10);
            if (us && *us == '_') edit_cell_set(s, t->scale, cell, us + 1, (int)lroundf(parse_float(val, 0.0f)));
        } else if (strcmp(k, "edit_bar") == 0) {
            s->edit_bar = lroundf(parse_float(val, 0.0f)) ? 1 : 0;
        } else if (strcmp(k, "locks") == 0) {                      /* project/preset: "idx.kind.deg.oct," per locked step */
            memset(s->locked, 0, sizeof s->locked);
            const char *q = val;
            while (q && *q) {
                int i, kd, dg, oc, used = 0;
                if (sscanf(q, "%d.%d.%d.%d,%n", &i, &kd, &dg, &oc, &used) < 4 || !used) break;
                if (i >= 0 && i < MAX_STEPS && kd >= 0 && kd <= 4 && dg >= 0 && dg < 12 && oc >= -8 && oc <= 8) {
                    s->locked[i] = 1; s->steps[i] = (uint8_t)kd; s->degrees[i] = (uint8_t)dg; s->octaves[i] = (int8_t)oc;
                }
                q += used;
            }
            derive_pattern(s, t->scale);
        } else if (strcmp(k, "generate") == 0) {
            uint32_t seed = rng_next_u32(&s->rng);
            memset(s->locked, 0, sizeof s->locked);
            regenerate_pattern(s, t->scale, seed);
            if (s->position >= s->length) s->position = s->length - 1;
        } else if (strcmp(k, "seed") == 0) {   /* project reload: rebuild the pattern a saved Generate made */
            uint32_t seed = (uint32_t)strtoul(val, NULL, 10);
            if (seed) { memset(s->locked, 0, sizeof s->locked); regenerate_pattern(s, t->scale, seed); if (s->position >= s->length) s->position = s->length - 1; }
        } else if (strcmp(k, "mutate") == 0) {
            mutate_pattern(s, t->scale);
        } else if (strcmp(k, "dice") == 0) {
            /* VST port: restore a saved sequence (see dice_to_str) */
            if (dice_from_str(s, val)) { memset(s->locked, 0, sizeof s->locked); derive_pattern(s, t->scale); }   /* locks follow as "locks" */
        } else if (strcmp(k, "dump") == 0) {
            /* FORCE-ONLY: (re)start this seq's Export dump player -- see
             * process_dump_for_seq(). Always restarts from step 0, even if
             * a previous dump was still in progress. */
            s->dump_active = 1;
            s->dump_pos = 0;
            s->dump_sample_accum = 0;
            s->dump_last_note = -1;
            s->dump_portamento_on = 0;
        } else if (strcmp(k, "density") == 0) {
            float v = parse_float(val, 0.7f);
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            s->density = v;
            derive_pattern(s, t->scale);
        } else if (strcmp(k, "accent") == 0) {
            float v = parse_float(val, 0.4f);
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            s->accent = v;
            derive_pattern(s, t->scale);
        } else if (strcmp(k, "slide") == 0) {
            float v = parse_float(val, 0.25f);
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            s->slide = v;
            derive_pattern(s, t->scale);
        } else if (strcmp(k, "octaves") == 0) {
            /* VST port: range widened from 1..3 to 1..5, and rounded rather than
             * truncated -- the VST wrapper sends the knob as a float ("3.6"), which
             * parse_int cut down so the top value was only reachable at the very end
             * of the knob's travel. */
            int v = (int)(parse_float(val, 2.0f) + 0.5f);
            if (v < 1) v = 1;
            if (v > 5) v = 5;
            s->octave_range = v;
            derive_pattern(s, t->scale);
        } else if (strcmp(k, "length") == 0) {
            /* Declared as a float chain_param (min 2, max 32) so the knob rides
             * the range-normalised curve instead of one-step-per-detent -- the
             * wire value arrives like "16.000", so round rather than truncate. */
            int v = (int)(parse_float(val, 16.0f) + 0.5f);
            if (v < MIN_LENGTH) v = MIN_LENGTH;
            if (v > MAX_STEPS) v = MAX_STEPS;
            s->length = v;
            if (s->position >= v) s->position = v - 1;
            if (s->offset >= v) s->offset = v - 1;  /* keep Offset < the new length */
            derive_pattern(s, t->scale);
        } else if (strcmp(k, "gate") == 0) {
            float v = parse_float(val, 0.5f);
            if (v < 0.05f) v = 0.05f;
            if (v > 1.0f) v = 1.0f;
            s->gate = v;
        } else if (strcmp(k, "hold") == 0) {
            float v = parse_float(val, 0.0f);
            s->hold = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
        } else if (strcmp(k, "shift") == 0) {
            float f = parse_float(val, 0.0f);
            int v = (int)(f < 0.0f ? f - 0.5f : f + 0.5f);   /* the wrapper sends "-2.43": round, both signs */
            if (v < -SHIFT_MAX) v = -SHIFT_MAX;
            if (v >  SHIFT_MAX) v =  SHIFT_MAX;
            s->shift = v;
        } else if (strcmp(k, "velrand") == 0) {
            float v = parse_float(val, 0.0f);
            s->velrand = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
        } else if (strcmp(k, "algo") == 0) {
            int v = parse_int(val, 1);
            if (v < 1) v = 1;
            if (v > 16) v = 16;
            s->algo = v;
            derive_pattern(s, t->scale);
        } else if (strcmp(k, "tune") == 0) {
            int v = parse_int(val, 0);
            if (v < -ACID_MAX_TUNE) v = -ACID_MAX_TUNE;
            if (v >  ACID_MAX_TUNE) v =  ACID_MAX_TUNE;
            s->tune = v;
        } else if (strcmp(k, "offset") == 0) {
            /* Declared as a float chain_param (like Length A/B and Swing) so
             * the knob rides the range-normalised curve instead of stepping
             * one-per-detent across the 0..31 span -- the wire value arrives
             * like "7.000", so round rather than truncate. */
            int v = (int)(parse_float(val, 0.0f) + 0.5f);
            if (v < 0) v = 0;
            if (v >= s->length) v = s->length - 1;
            s->offset = v;
        } else if (strcmp(k, "dir") == 0) {
            int v = parse_int(val, 0);
            if (v < 0) v = 0;
            if (v > 2) v = 2;
            if (v == 2 && s->dir != 2) s->pendulum_fwd = 1; /* enter Pendulum travelling forward */
            s->dir = v;
        } else if (strcmp(k, "channel") == 0) {
            /* FORCE-ONLY: no Move equivalent -- see the file header. 1-16 on
             * the wire (matches control_channel/output_channel convention
             * elsewhere), stored 0-based like every other channel byte here. */
            int v = parse_int(val, 1);
            if (v < 1) v = 1;
            if (v > 16) v = 16;
            s->out_ch = v - 1;
        } else if (strcmp(k, "auto_gen") == 0) {
            /* FORCE-ONLY: per-seq Auto Regen (a_auto_gen/b_auto_gen) -- see
             * acid_seq_t's comment. */
            int v = parse_int(val, 0);
            if (v < 0) v = 0;
            if (v > 6) v = 6;
            s->auto_gen_idx = v;
            s->auto_gen_step_count = 0;
        }
        return;
    }

    if (strncmp(key, "lfo", 3) == 0 && (key[3] == '1' || key[3] == '2') && key[4] == '_') {   /* MOD page */
        __typeof__(t->lfo[0]) *l = &t->lfo[key[3] - '1'];
        const char *m = key + 5;
        int v = (int)lroundf(parse_float(val, 0.0f));
        if (strcmp(m, "shape") == 0) l->shape = v < 0 ? 0 : v > 4 ? 4 : v;
        else if (strcmp(m, "rate") == 0) l->rate = v < 0 ? 0 : v > 100 ? 100 : v;
        else if (strcmp(m, "sync") == 0) l->sync = v ? 1 : 0;
        else if (strcmp(m, "div") == 0) l->div = v < 0 ? 0 : v > 6 ? 6 : v;
        else if (m[0] == 'd' && (m[1] == '1' || m[1] == '2') && !m[2]) l->dest[m[1] - '1'] = v < 0 ? 0 : v > 15 ? 15 : v;
        else if (m[0] == 'a' && (m[1] == '1' || m[1] == '2') && !m[2]) l->amt[m[1] - '1'] = v < -100 ? -100 : v > 100 ? 100 : v;
        return;
    }
    if (strcmp(key, "root") == 0) {
        int v = parse_int(val, 9) % 12; if (v < 0) v += 12; t->root = v;
    } else if (strcmp(key, "scale") == 0) {
        int v = parse_int(val, 0); if (v < 0 || v >= NUM_SCALES) v = 0; t->scale = v;
        for (int i = 0; i < NUM_SEQS; i++) derive_pattern(&t->seq[i], t->scale);
    } else if (strcmp(key, "blend") == 0) {
        int v = parse_int(val, 0);
        if (v < -63) v = -63;
        if (v > 64) v = 64;
        t->blend = v;
    } else if (strcmp(key, "blend_mode") == 0) {
        int v = parse_int(val, 0); if (v < 0 || v >= NUM_BLEND_MODES) v = 0;
        if (v == BM_CHAIN && t->blend_mode != BM_CHAIN) t->chain_fresh = 1;
        t->blend_mode = v;
    } else if (strcmp(key, "reset_bars") == 0) {
        int v = parse_int(val, 4); if (v < 0 || v > 4) v = 4;
        t->reset_bars_idx = v;
        t->bar_step_count = 0;
    } else if (strcmp(key, "swing") == 0) {
        /* Declared as a float chain_param for the range-normalised knob
         * curve (see the struct comment) -- the wire value arrives like
         * "62.000", so round rather than truncate, same as Length A/B. */
        int v = (int)(parse_float(val, 50.0f) + 0.5f);
        if (v < 50) v = 50;
        if (v > 75) v = 75;
        t->swing_pct = v;
    } else if (strcmp(key, "jitter") == 0) {
        float v = parse_float(val, 0.0f);
        if (v < 0.0f) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        t->jitter = v;
    } else if (strcmp(key, "cv_mode") == 0) {
        /* FORCE-ONLY: see emit_step_for_seq()'s own comment for what this
         * changes (accent-via-velocity swing, slide CC target). */
        int v = parse_int(val, 0);
        t->cv_mode = v ? 1 : 0;
    } else if (strcmp(key, "song_step") == 0) {
        t->song_step = strtol(val, NULL, 10);
    } else if (strcmp(key, "mute") == 0) {
        t->mute = parse_int(val, 0) ? 1 : 0;
    } else if (strcmp(key, "render_start") == 0) {
        /* FORCE-ONLY (TO CLIP, lunarscraper fork): a private copy of the instance renders a clip offline. It runs
         * on its own pulses whatever the MPC transport does (the live clock status is shared by all instances),
         * from the first step, as a Start would. */
        t->follow_transport = 0;
        t->running = 1;
        for (int i = 0; i < NUM_SEQS; i++) {
            t->seq[i].position = t->seq[i].length - 1;
            t->seq[i].pendulum_fwd = 1;
            t->seq[i].auto_gen_step_count = 0;
        }
        t->clock_pulses = 5;
        t->sample_accum = 0;
        t->bar_step_count = 0;
        t->swing_pulse_idx = 0; t->chain_fresh = 1;
        t->grid_driven = 0;
    }
}

static int acid_get_param(void *instance, const char *key, char *buf, int buf_len) {
    acid_inst_t *t = (acid_inst_t *)instance;
    if (!t || !key || !buf || buf_len < 2) return -1;

    int seq_idx = -1;
    const char *k = key;
    if (key[0] == 'a' && key[1] == '_') { seq_idx = SEQ_A; k = key + 2; }
    else if (key[0] == 'b' && key[1] == '_') { seq_idx = SEQ_B; k = key + 2; }

    int n = -1;

    if (seq_idx >= 0) {
        acid_seq_t *s = &t->seq[seq_idx];
        if (strcmp(k, "dice") == 0) return dice_to_str(s, buf, buf_len);   /* VST port: the sequence itself */
        if (strcmp(k, "density") == 0) n = snprintf(buf, buf_len, "%.3f", s->density);
        else if (strcmp(k, "accent") == 0) n = snprintf(buf, buf_len, "%.3f", s->accent);
        else if (strcmp(k, "slide") == 0) n = snprintf(buf, buf_len, "%.3f", s->slide);
        else if (strcmp(k, "octaves") == 0) n = snprintf(buf, buf_len, "%d", s->octave_range);
        else if (strcmp(k, "length") == 0) n = snprintf(buf, buf_len, "%d", s->length);
        else if (strcmp(k, "gate") == 0) n = snprintf(buf, buf_len, "%.3f", s->gate);
        else if (strcmp(k, "algo") == 0) n = snprintf(buf, buf_len, "%d", s->algo);
        else if (strcmp(k, "hold") == 0) n = snprintf(buf, buf_len, "%.3f", s->hold);
        else if (strcmp(k, "shift") == 0) n = snprintf(buf, buf_len, "%d", s->shift);
        else if (strcmp(k, "velrand") == 0) n = snprintf(buf, buf_len, "%.3f", s->velrand);
        else if (strcmp(k, "tune") == 0) n = snprintf(buf, buf_len, "%d", s->tune);
        else if (strcmp(k, "offset") == 0) n = snprintf(buf, buf_len, "%d", s->offset);
        else if (strcmp(k, "dir") == 0) n = snprintf(buf, buf_len, "%d", s->dir);
        else if (strcmp(k, "pos") == 0) n = snprintf(buf, buf_len, "%d", s->position);   /* test hook */
        else if (strcmp(k, "seed") == 0) n = snprintf(buf, buf_len, "%u", (unsigned)s->seed);
        else if (strcmp(k, "run") == 0) n = snprintf(buf, buf_len, "%d", play_idx(s, s->position) + 1);   /* 1-based step playing now (EDIT page's running light) */
        else if (strcmp(k, "edit_bar") == 0) n = snprintf(buf, buf_len, "%d", s->edit_bar);
        else if (strcmp(k, "locks") == 0) {
            n = 0;
            buf[0] = 0;
            for (int i = 0; i < MAX_STEPS; i++) {
                if (!s->locked[i]) continue;
                int w = snprintf(buf + n, buf_len - n, "%d.%d.%d.%d,", i, s->steps[i], s->degrees[i], s->octaves[i]);
                if (w < 0 || n + w >= buf_len) break;
                n += w;
            }
            return n;
        }
        else if (k[0] == 'e' && k[1] >= '0' && k[1] <= '9') {
            char *us = NULL;
            int cell = (int)strtol(k + 1, &us, 10);
            int i = s->edit_bar * 16 + cell;
            if (!us || *us != '_' || cell < 0 || cell > 15 || i >= MAX_STEPS) return -1;
            const char *f = us + 1;
            int inl = i < s->length;
            if (strcmp(f, "note") == 0) n = snprintf(buf, buf_len, "%d", inl ? edit_note_value(s, t->scale, i) : 0);
            else if (strcmp(f, "gate") == 0) n = snprintf(buf, buf_len, "%d", inl && s->steps[i] != STEP_REST);
            else if (strcmp(f, "acc") == 0) n = snprintf(buf, buf_len, "%d", inl && STEP_IS_ACCENT(s->steps[i]));
            else if (strcmp(f, "sld") == 0) n = snprintf(buf, buf_len, "%d", inl && STEP_IS_SLIDE(s->steps[i]));
            else if (strcmp(f, "lock") == 0) n = snprintf(buf, buf_len, "%d", inl && s->locked[i]);
            else return -1;
        }
        else if (strcmp(k, "channel") == 0) n = snprintf(buf, buf_len, "%d", s->out_ch + 1);  /* FORCE-ONLY */
        else if (strcmp(k, "auto_gen") == 0) n = snprintf(buf, buf_len, "%d", s->auto_gen_idx);  /* FORCE-ONLY */
        else if (strcmp(k, "generate") == 0 || strcmp(k, "mutate") == 0 || strcmp(k, "dump") == 0) n = snprintf(buf, buf_len, "off");
        else return -1;
        if (n < 0) return -1;
        if (n >= buf_len) n = buf_len - 1;
        return n;
    }

    if (strncmp(key, "lfo", 3) == 0 && (key[3] == '1' || key[3] == '2') && key[4] == '_') {   /* MOD page */
        __typeof__(t->lfo[0]) *l = &t->lfo[key[3] - '1'];
        const char *m = key + 5;
        int v;
        if (strcmp(m, "shape") == 0) v = l->shape;
        else if (strcmp(m, "rate") == 0) v = l->rate;
        else if (strcmp(m, "sync") == 0) v = l->sync;
        else if (strcmp(m, "div") == 0) v = l->div;
        else if (m[0] == 'd' && (m[1] == '1' || m[1] == '2') && !m[2]) v = l->dest[m[1] - '1'];
        else if (m[0] == 'a' && (m[1] == '1' || m[1] == '2') && !m[2]) v = l->amt[m[1] - '1'];
        else return -1;
        int n = snprintf(buf, buf_len, "%d", v);
        if (n < 0) return -1;
        return n >= buf_len ? buf_len - 1 : n;
    }
    if (strcmp(key, "root") == 0) n = snprintf(buf, buf_len, "%d", t->root);
    else if (strcmp(key, "scale") == 0) n = snprintf(buf, buf_len, "%d", t->scale);
    else if (strcmp(key, "blend") == 0) n = snprintf(buf, buf_len, "%d", t->blend);
    else if (strcmp(key, "blend_mode") == 0) n = snprintf(buf, buf_len, "%d", t->blend_mode);
    else if (strcmp(key, "reset_bars") == 0) n = snprintf(buf, buf_len, "%d", t->reset_bars_idx);
    else if (strcmp(key, "swing") == 0) n = snprintf(buf, buf_len, "%d", t->swing_pct);
    else if (strcmp(key, "jitter") == 0) n = snprintf(buf, buf_len, "%.3f", t->jitter);
    else if (strcmp(key, "cv_mode") == 0) n = snprintf(buf, buf_len, "%d", t->cv_mode);  /* FORCE-ONLY */
    else if (strcmp(key, "mute") == 0) n = snprintf(buf, buf_len, "%d", t->mute);
    else if (strcmp(key, "chain_params") == 0) {
        /* Not actually consulted for midi_fx loading -- chain_midi.c reads
         * chain_params straight out of module.json on disk (parse_chain_params),
         * falling back to it precisely because our ui_hierarchy params carry
         * only key/short_name, no inline type info. Kept here anyway for
         * parity with the rest of the ecosystem (arp.c does the same) and
         * any other caller that does ask the loaded plugin directly. Must be
         * kept in sync with module.json's chain_params by hand.
         *
         * FORCE-ONLY note: a_channel/b_channel deliberately are NOT added to
         * this string -- it mirrors upstream's own module.json verbatim
         * (Move has no such params), and force-acid's host_shim.cpp never
         * calls get_param("chain_params") anyway. See host_shim.cpp's own
         * PARAMS[] table for the Force-side CC map instead. */
        static const char params[] =
            "["
            "{\"key\":\"a_generate\",\"name\":\"Generate A\",\"type\":\"enum\",\"options\":[\"off\",\"go\"],\"access\":\"write\"},"
            "{\"key\":\"a_mutate\",\"name\":\"Mutate A\",\"type\":\"enum\",\"options\":[\"off\",\"go\"],\"access\":\"write\"},"
            "{\"key\":\"a_density\",\"name\":\"Density A\",\"type\":\"float\",\"min\":0.0,\"max\":1.0,\"step\":0.01,\"default\":0.7,\"unit\":\"%\"},"
            "{\"key\":\"a_accent\",\"name\":\"Accent A\",\"type\":\"float\",\"min\":0.0,\"max\":1.0,\"step\":0.01,\"default\":0.4,\"unit\":\"%\"},"
            "{\"key\":\"a_slide\",\"name\":\"Slide A\",\"type\":\"float\",\"min\":0.0,\"max\":1.0,\"step\":0.01,\"default\":0.25,\"unit\":\"%\"},"
            "{\"key\":\"a_octaves\",\"name\":\"Octaves A\",\"type\":\"int\",\"min\":1,\"max\":5,\"step\":1,\"default\":2},"
            "{\"key\":\"a_length\",\"name\":\"Length A\",\"type\":\"float\",\"min\":2,\"max\":32,\"step\":1,\"default\":16,\"display_format\":\".0f\"},"
            "{\"key\":\"a_gate\",\"name\":\"Gate A\",\"type\":\"float\",\"min\":0.05,\"max\":1.0,\"step\":0.01,\"default\":0.5,\"unit\":\"%\"},"
            "{\"key\":\"b_generate\",\"name\":\"Generate B\",\"type\":\"enum\",\"options\":[\"off\",\"go\"],\"access\":\"write\"},"
            "{\"key\":\"b_mutate\",\"name\":\"Mutate B\",\"type\":\"enum\",\"options\":[\"off\",\"go\"],\"access\":\"write\"},"
            "{\"key\":\"b_density\",\"name\":\"Density B\",\"type\":\"float\",\"min\":0.0,\"max\":1.0,\"step\":0.01,\"default\":0.7,\"unit\":\"%\"},"
            "{\"key\":\"b_accent\",\"name\":\"Accent B\",\"type\":\"float\",\"min\":0.0,\"max\":1.0,\"step\":0.01,\"default\":0.4,\"unit\":\"%\"},"
            "{\"key\":\"b_slide\",\"name\":\"Slide B\",\"type\":\"float\",\"min\":0.0,\"max\":1.0,\"step\":0.01,\"default\":0.25,\"unit\":\"%\"},"
            "{\"key\":\"b_octaves\",\"name\":\"Octaves B\",\"type\":\"int\",\"min\":1,\"max\":5,\"step\":1,\"default\":2},"
            "{\"key\":\"b_length\",\"name\":\"Length B\",\"type\":\"float\",\"min\":2,\"max\":32,\"step\":1,\"default\":16,\"display_format\":\".0f\"},"
            "{\"key\":\"b_gate\",\"name\":\"Gate B\",\"type\":\"float\",\"min\":0.05,\"max\":1.0,\"step\":0.01,\"default\":0.5,\"unit\":\"%\"},"
            "{\"key\":\"scale\",\"name\":\"Scale\",\"type\":\"enum\",\"options\":[\"Minor\",\"Phrygian\",\"HarmMinor\",\"MinPent\",\"Dorian\",\"Major\",\"PhrygDom\",\"Locrian\",\"WholeTone\",\"HungMinor\",\"MinBlues\",\"Chromatic\"],\"default\":0},"
            "{\"key\":\"root\",\"name\":\"Root\",\"type\":\"enum\",\"options\":[\"C\",\"C#\",\"D\",\"D#\",\"E\",\"F\",\"F#\",\"G\",\"G#\",\"A\",\"A#\",\"B\"],\"default\":9},"
            "{\"key\":\"b_tune\",\"name\":\"Tune B\",\"type\":\"int\",\"min\":-24,\"max\":24,\"step\":1,\"default\":0},"
            "{\"key\":\"blend_mode\",\"name\":\"Blend Mode\",\"type\":\"enum\",\"options\":[\"Layer\",\"Morph\",\"Split\",\"Fill\",\"XOR\",\"Lock\",\"Chain\"],\"default\":0},"
            "{\"key\":\"blend\",\"name\":\"Blend\",\"type\":\"int\",\"min\":-63,\"max\":64,\"step\":1,\"default\":-63},"
            "{\"key\":\"a_algo\",\"name\":\"Algo A\",\"type\":\"int\",\"min\":1,\"max\":16,\"step\":1,\"default\":1},"
            "{\"key\":\"b_algo\",\"name\":\"Algo B\",\"type\":\"int\",\"min\":1,\"max\":16,\"step\":1,\"default\":1},"
            "{\"key\":\"reset_bars\",\"name\":\"Reset Both\",\"type\":\"enum\",\"options\":[\"1 bar\",\"2 bars\",\"4 bars\",\"8 bars\",\"Off\"],\"default\":4},"
            "{\"key\":\"swing\",\"name\":\"Swing\",\"type\":\"float\",\"min\":50,\"max\":75,\"step\":1,\"default\":50,\"display_format\":\".0f\"},"
            "{\"key\":\"a_offset\",\"name\":\"Offset A\",\"type\":\"float\",\"min\":0,\"max\":31,\"step\":1,\"default\":0,\"display_format\":\".0f\"},"
            "{\"key\":\"b_offset\",\"name\":\"Offset B\",\"type\":\"float\",\"min\":0,\"max\":31,\"step\":1,\"default\":0,\"display_format\":\".0f\"},"
            "{\"key\":\"a_dir\",\"name\":\"Direction A\",\"type\":\"enum\",\"options\":[\"Fwd\",\"Rev\",\"Pendulum\"],\"default\":0},"
            "{\"key\":\"b_dir\",\"name\":\"Direction B\",\"type\":\"enum\",\"options\":[\"Fwd\",\"Rev\",\"Pendulum\"],\"default\":0},"
            "{\"key\":\"jitter\",\"name\":\"Jitter\",\"type\":\"float\",\"min\":0.0,\"max\":1.0,\"step\":0.01,\"default\":0.0,\"unit\":\"%\"}"
            /* a_auto_gen/b_auto_gen/cv_mode/a_dump/b_dump deliberately
             * omitted -- all FORCE-ONLY, same convention as a_channel/
             * b_channel above (no Move equivalent). */
            "]";
        n = snprintf(buf, buf_len, "%s", params);
    }
    else return -1;

    if (n < 0) return -1;
    if (n >= buf_len) n = buf_len - 1;
    return n;
}

static midi_fx_api_v1_t acid_api_v1 = {
    .api_version      = MIDI_FX_API_VERSION,
    .create_instance  = acid_create_instance,
    .destroy_instance = acid_destroy_instance,
    .process_midi     = acid_process_midi,
    .tick             = acid_tick,
    .set_param        = acid_set_param,
    .get_param        = acid_get_param,
};

midi_fx_api_v1_t *move_midi_fx_init(const host_api_v1_t *host) {
    g_host = host;
    return &acid_api_v1;
}
