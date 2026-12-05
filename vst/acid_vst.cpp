/* =============================================================================
 * acid_vst.cpp - Acid as a VST2 MIDI generator for the MPC OS plugin host
 * (see https://github.com/sd88me/mpc-vst-plugins). Links src/acid_core.c
 * directly, the same generator src/host_shim.cpp drives on MockbaMod, and
 * plays the same "chain host" role host_shim.cpp plays there -- but inside
 * MPC's own JUCE plugin host instead of a standalone process:
 *
 *   host_shim.cpp (MockbaMod)              acid_vst.cpp (MPC plugin)
 *   ------------------------------------   ---------------------------------
 *   RtMidi virtual port, physical clock    audioMasterGetTime (ppqPos/tempo)
 *   in from Force transport                synthesises the same 24-PPQN
 *                                           0xF8/0xFA/0xFC stream from it
 *   CC on a control channel -> set_param   VST parameters (params.h) -> set_param
 *   RtMidi virtual port out                ALSA seq port out (MPC OS ignores a
 *                                           plugin's VST MIDI output -- see
 *                                           mpc-vst-plugins docs/NOTES.md)
 *
 * MPC's transport is a single shared clock, so host_get_bpm/host_get_clock_status
 * (acid_core.h) stay process-wide globals same as host_shim.cpp's -- every
 * instance's process_midi/tick calls still go through its own acid_inst_t.
 *
 * TWO VARIANTS from this one file (params.h decides, see ../vst-fx/vst.json "effect": true):
 *   Acid      instrument (IsSynth, 0 in / 2 out, writes silence) -> takes one of the 8 plugin
 *             instrument slots; ALSA client "Acid", "Acid 2", ...
 *   Acid FX   insert effect (PLUG_EFFECT: 2 in / 2 out, audio passed through untouched, category
 *             Effect, own UID, own .so, own ALSA client "Acid FX", "Acid FX 2", ...) -> takes NO
 *             instrument slot; put it as an insert on any track, or on the master.
 * Both use the same preset file (acid_presets.txt next to the plugin folders) and read it again
 * before every LOAD/SAVE, so a slot saved in one variant loads in the other.
 *
 * CONTROL BY MIDI (both variants): each Acid client also has a port "Control In" that subscribes
 * itself to every hardware MIDI input (also ones plugged in later) and that a MIDI track can pick as
 * its output port. Only messages on the channel set with "Control Ch" (OFF, 1..16; default 16; saved
 * with the project, not in preset slots) are used, so several Acids can share one controller:
 *   note on            live transpose relative to C4 (as notes into the instrument's track)
 *   CC base+k, base = 20 for SEQ A, 40 for SEQ B, k =
 *                      0 generate, 1 mutate, 2 density, 3 accent, 4 slide, 5 octaves, 6 algo,
 *                      7 length, 8 gate, 9 offset, 10 dir, 11 regen, 12 midi ch, 13 hold,
 *                      14 shift, 15 vel rand;  CC 56 = B tune offset
 *   CC 70..78          scale, root, swing, jitter, reset all, blend mode, blend a>b, cv mode, mute
 *   CC 80..87          LFO 1: shape, rate, sync, div, dest 1, amount 1, dest 2, amount 2 (MOD page)
 *   CC 88..95          LFO 2: the same
 *   CC 100..102        preset slot, load, save
 *   CC 103 / 104       TO CLIP (>= 64) / CLIP LEN
 * Triggers (generate, mutate, load, save) fire when the value rises past 64. 0..127 is spread over
 * the parameter's range; selectors pick their option directly.
 *
 * TO CLIP (1.3.0, lunarscraper): renders CLIP LEN bars of what Acid plays (both lines as blended, accents as
 * velocity, slides and HOLD as overlapping/long notes, LFOs and REGEN as they run) into the clip selected on the
 * Force, through mpc-clip-bridge (clipbridge.h, its own worker thread). The render runs on a private copy of
 * the core instance (state as a preset slot, "render_start" = free-running from step 1), so the live line is
 * not touched. CLIP shows the result. Without the bridge: "Clip Bridge nicht installiert".
 * ========================================================================== */
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

#ifndef NO_ALSA
#include <alsa/asoundlib.h>
#endif

extern "C" {
#include "acid_core.h"
}
#include "params.h"
#include "popup.h"    /* mpc-vst-plugins wrapper/popup.h, copied into build/ by build.sh */
#include "clipbridge.h" /* TO CLIP: mpc-clip-bridge client (own worker thread, no I/O on host threads) */
#include <memory>
#include <vector>

#ifdef PLUG_EFFECT
#define SO_FILE  "/acid_fx.so"
#define LOG_FILE "/tmp/acid_fx_vst.log"
#else
#define SO_FILE  "/acid.so"
#define LOG_FILE "/tmp/acid_vst.log"
#endif

/* ---- VST2 ABI (hand-written; no Steinberg SDK) ---------------------------- */
struct AEffect;
typedef intptr_t (*audioMasterCallback)(AEffect *, int32_t, int32_t, intptr_t, void *, float);
struct AEffect {
    int32_t magic;
    intptr_t (*dispatcher)(AEffect *, int32_t, int32_t, intptr_t, void *, float);
    void (*process)(AEffect *, float **, float **, int32_t);
    void (*setParameter)(AEffect *, int32_t, float);
    float (*getParameter)(AEffect *, int32_t);
    int32_t numPrograms, numParams, numInputs, numOutputs, flags;
    intptr_t resvd1, resvd2;
    int32_t initialDelay, realQualities, offQualities;
    float ioRatio;
    void *object, *user;
    int32_t uniqueID, version;
    void (*processReplacing)(AEffect *, float **, float **, int32_t);
    void (*processDoubleReplacing)(AEffect *, double **, double **, int32_t);
    char future[56];
};
typedef struct { int32_t type, byteSize, deltaFrames, flags; char data[16]; } VstEvent;
typedef struct {
    int32_t type, byteSize, deltaFrames, flags, noteLength, noteOffset;
    unsigned char midiData[4];
    char detune, noteOffVelocity, reserved1, reserved2;
} VstMidiEvent;
typedef struct { int32_t numEvents; intptr_t reserved; VstEvent *events[64]; } VstEvents;
typedef struct {
    double samplePos, sampleRate, nanoSeconds, ppqPos, tempo, barStartPos, cycleStartPos, cycleEndPos;
    int32_t timeSigNumerator, timeSigDenominator, smpteOffset, smpteFrameRate, samplesToNextClock, flags;
} VstTimeInfo;

enum {
    effOpen = 0, effClose = 1, effSetProgram = 2, effGetProgram = 3, effSetProgramName = 4,
    effGetProgramName = 5, effGetProgramNameIndexed = 29, effGetParamLabel = 6, effGetParamDisplay = 7, effGetParamName = 8,
    effSetSampleRate = 10, effSetBlockSize = 11, effMainsChanged = 12, effGetChunk = 23,
    effSetChunk = 24, effProcessEvents = 25, effCanBeAutomated = 26, effGetPlugCategory = 35,
    effGetEffectName = 45, effGetVendorString = 47, effGetProductString = 48,
    effGetVendorVersion = 49, effCanDo = 51, effGetVstVersion = 58,
};
enum { audioMasterAutomate = 0, audioMasterGetTime = 7, audioMasterUpdateDisplay = 42 };
enum { kVstTransportPlaying = 1 << 1, kVstPpqPosValid = 1 << 9, kVstTempoValid = 1 << 10 };
enum { effFlagsCanReplacing = 1 << 4, effFlagsProgramChunks = 1 << 5, effFlagsIsSynth = 1 << 8 };

/* ---------------------------------------------------------------------------
 * Process-wide host callbacks -- MPC has one transport for every track/plugin,
 * same simplification host_shim.cpp makes (acid_core.h's host_api_v1_t takes
 * no instance argument). Updated from whichever instance's process() runs
 * most recently; every instance sees the same MPC playhead anyway.
 * ------------------------------------------------------------------------- */
static std::atomic<float> g_bpm{120.0f};
static std::atomic<int>   g_clock_status{MOVE_CLOCK_STATUS_STOPPED};
static float host_get_bpm(void) { return g_bpm.load(); }
static int   host_get_clock_status(void) { return g_clock_status.load(); }
static const host_api_v1_t g_host = { host_get_bpm, host_get_clock_status };
static midi_fx_api_v1_t *g_api = nullptr;
static std::mutex g_api_init_lock;
/* Port names by lowest free slot, given back on close. A plain counter never went down, so
 * an instance the host re-created (removing and re-adding the plugin, possibly loading a
 * preset) came back as "Acid 2" and the synth track listening on "Acid" went silent. */
static std::mutex g_slot_lock;
static bool g_slot_used[32];
static FILE *g_log;
#define LOG(...) do { if (g_log) { std::fprintf(g_log, __VA_ARGS__); std::fflush(g_log); } } while (0)

/* ---------------------------------------------------------------------------
 * PpqClock: host ppqPos -> 24-PPQN pulses by ABSOLUTE pulse index.
 *
 * The first version fed "every pulse inside this block's own window
 * [ppqPos, ppqPos + block length)". That is only exact-once if every callback's
 * ppqPos advances by precisely frames*tempo/60/sr. When it doesn't (host splits
 * or repeats a block, reports ppqPos late, re-derives it on a tempo change,
 * restarts without dropping the playing flag) windows overlap or leave holes:
 * pulses get fed twice or never, and since both engines COUNT pulses, every
 * such pulse shifts the pattern against the MPC grid for good -> audible as an
 * unstable tempo.
 *
 * Here pulse N simply IS ppq N/24. We remember the last index fed and feed
 * (sent, last-in-this-block]: an overlap feeds nothing twice, a small hole is
 * caught up at once, and a real jump (loop, locate, restart) is detected and
 * re-anchored instead of silently drifting.
 * ------------------------------------------------------------------------- */
struct PpqClock {
    long long sent = 0;        /* absolute index of the last pulse fed */
    bool resync = true;        /* next block re-anchors (transport start) */
    bool wait = false;         /* phase_mod only: holding until the old phase comes round again */
    int phase = 0;
    long pulses = 0, gaps = 0, dups = 0, jumps = 0;   /* diagnostics */
};
static const long long PPQ_JUMP_TOL = 12;   /* pulses (half a beat): beyond this it's a locate, not jitter */
static inline long long ppq_mod(long long a, long long m) { long long r = a % m; return r < 0 ? r + m : r; }

/* One audio block. Returns true and sets [*from, *to] (inclusive pulse indices) if pulses are due.
 * phase_mod 0: caller can place the engine at any index (Euclidier sets its tick = index).
 * phase_mod N: the engine only counts pulses (Acid, 6 per step, 12 per swing pair); after a jump
 *              that isn't a multiple of N, hold until the index is back in the old phase, so the
 *              pattern carries on ON the MPC grid instead of beside it. */
static inline bool ppq_clock_block(PpqClock *c, double ppq, double tempo, double sr, int frames,
                                   int phase_mod, long long *from, long long *to, bool *jumped) {
    double end = ppq + frames * (tempo / 60.0) / sr;
    long long first = (long long)std::ceil(ppq * 24.0 - 1e-6);       /* first pulse at/after block start */
    long long last = (long long)std::ceil(end * 24.0 - 1e-6) - 1;    /* last pulse before block end */
    *jumped = false;
    if (c->resync) {
        c->sent = first - 1; c->resync = false; c->wait = false;
    } else if (!c->wait && (first > c->sent + 1 + PPQ_JUMP_TOL || last < c->sent - PPQ_JUMP_TOL)) {
        *jumped = true; c->jumps++;
        if (phase_mod > 0 && ppq_mod(first - (c->sent + 1), phase_mod) != 0) {
            c->wait = true; c->phase = (int)ppq_mod(c->sent + 1, phase_mod);
        } else c->sent = first - 1;
    }
    if (c->wait) {
        long long k = first + ppq_mod(c->phase - first, phase_mod);   /* next index in the old phase */
        if (k > last) return false;
        c->sent = k - 1; c->wait = false;
    }
    if (first > c->sent + 1) c->gaps += first - (c->sent + 1);                       /* hole: caught up now */
    else if (first <= c->sent) c->dups += (last < c->sent ? last : c->sent) - first + 1;   /* overlap: not fed twice */
    if (last <= c->sent) return false;
    *from = c->sent + 1; *to = last;
    c->pulses += last - c->sent;
    c->sent = last;
    return true;
}

#define BUILD_ID "to-clip-2026-12-05"

/* ---------------------------------------------------------------------------
 * Preset bank: NSLOTS slots shared by every Acid instance and every project,
 * kept in one text file on the SD card (one line per used slot:
 * "index<TAB>name<TAB>chunk"). A slot holds the same "key=value;" chunk a
 * project saves: all knobs plus both sequences. The slots are also the
 * plugin's VST programs, so the host's PRESET list shows and selects them;
 * the PRESET knob + LOAD/SAVE buttons on the GLOBAL page do the same from
 * the skin, whatever the host does with programs.
 * ------------------------------------------------------------------------- */
#define NSLOTS 32
static std::mutex g_bank_lock;
static bool g_bank_loaded;
static std::string g_slot_chunk[NSLOTS], g_slot_name[NSLOTS], g_bank_path;

/* Next to the plugin's own folder rather than inside it, so reinstalling the plugin folder
 * doesn't take the presets with it; inside it if the parent can't be written. No dladdr
 * (would need -ldl on the older glibc this is built against): /proc/self/maps has the path. */
static std::string so_dir() {
    std::string dir;
    if (FILE *f = std::fopen("/proc/self/maps", "r")) {
        char line[1024];
        while (std::fgets(line, sizeof line, f)) {
            char *p = std::strstr(line, SO_FILE);
            char *start = std::strchr(line, '/');
            if (!p || !start || start > p) continue;
            dir.assign(start, (size_t)(p - start));
            break;
        }
        std::fclose(f);
    }
    return dir;
}
static void bank_load_locked() {
    if (g_bank_loaded) return;
    g_bank_loaded = true;
    std::string dir = so_dir(), cand[2];
    if (dir.empty()) dir = "/tmp";
    size_t cut = dir.rfind('/');
    cand[0] = (cut != std::string::npos && cut > 0 ? dir.substr(0, cut) : dir) + "/acid_presets.txt";
    cand[1] = dir + "/acid_presets.txt";
    g_bank_path.clear();
    for (const std::string &c : cand)             /* an existing file wins ... */
        if (FILE *f = std::fopen(c.c_str(), "r")) { std::fclose(f); g_bank_path = c; break; }
    for (int i = 0; i < 2 && g_bank_path.empty(); i++)   /* ... else the first place we may write */
        if (FILE *f = std::fopen(cand[i].c_str(), "a")) { std::fclose(f); g_bank_path = cand[i]; }
    if (g_bank_path.empty()) { LOG("[acid_vst] presets: no writable place near %s\n", dir.c_str()); return; }
    int used = 0;
    if (FILE *f = std::fopen(g_bank_path.c_str(), "r")) {
        static char line[9000];
        while (std::fgets(line, sizeof line, f)) {
            line[std::strcspn(line, "\r\n")] = 0;
            char *t1 = std::strchr(line, '\t');
            char *t2 = t1 ? std::strchr(t1 + 1, '\t') : nullptr;
            int idx = std::atoi(line);
            if (!t2 || idx < 1 || idx > NSLOTS) continue;
            *t1 = *t2 = 0;
            g_slot_name[idx - 1] = t1 + 1;
            g_slot_chunk[idx - 1] = t2 + 1;
            used++;
        }
        std::fclose(f);
    }
    LOG("[acid_vst] presets: %s, %d of %d slots used\n", g_bank_path.c_str(), used, NSLOTS);
}
/* The other variant (Acid <-> Acid FX) is a separate .so with its own copy of the bank in memory but
 * the same file: read it again before a LOAD or SAVE so neither overwrites what the other saved. */
static void bank_reload_locked() {
    for (int i = 0; i < NSLOTS; i++) { g_slot_chunk[i].clear(); g_slot_name[i].clear(); }
    g_bank_loaded = false;
    bank_load_locked();
}
static bool bank_write_locked() {   /* whole file, via a temp file so a power cut can't leave half a bank */
    if (g_bank_path.empty()) return false;
    std::string tmp = g_bank_path + ".tmp";
    FILE *f = std::fopen(tmp.c_str(), "w");
    if (!f) { LOG("[acid_vst] presets: cannot write %s\n", tmp.c_str()); return false; }
    for (int i = 0; i < NSLOTS; i++)
        if (!g_slot_chunk[i].empty())
            std::fprintf(f, "%d\t%s\t%s\n", i + 1, g_slot_name[i].c_str(), g_slot_chunk[i].c_str());
    bool ok = std::fclose(f) == 0 && std::rename(tmp.c_str(), g_bank_path.c_str()) == 0;
    if (!ok) LOG("[acid_vst] presets: write to %s failed\n", g_bank_path.c_str());
    return ok;
}
static std::string slot_title(int i) {
    std::lock_guard<std::mutex> lk(g_bank_lock);
    char buf[32];
    if (g_slot_chunk[i].empty()) { std::snprintf(buf, sizeof buf, "%02d (empty)", i + 1); return buf; }
    if (!g_slot_name[i].empty()) return g_slot_name[i];
    std::snprintf(buf, sizeof buf, "Acid %02d", i + 1);
    return buf;
}

/* ---------------------------------------------------------------------------
 * Per-instance state
 * ------------------------------------------------------------------------- */
struct Plugin {
    AEffect fx;
    audioMasterCallback master;
    void *inst = nullptr;
    std::mutex lock;               /* serialises every call into the core */
    volatile int release[NPARAMS] = {0};
    bool held[NPARAMS] = {false};  /* momentary params: host currently reports them pressed */
    float open[NPARAMS] = {0};     /* popup "open" flags (popup.h): wrapper-only, not saved */
    float told[NPARAMS];           /* EDIT-page cells: the value the host was last told (-1: nothing yet) */
    int edit_scan = 0;
    double last_ppq = 0.0;
    bool was_playing = false;
    PpqClock clk;                  /* lunarscraper clock fix: pulses by absolute ppq index (see PpqClock) */
    int jump_logs = 0, param_logs = 0;   /* log budget, refilled with every 5 s stats line */
    long pulses_fed = 0;   /* 24-PPQN pulses fed to the core since the instance was made (host_test only) */
#ifndef NO_ALSA
    snd_seq_t *seq = nullptr;
#endif
    int seq_port = -1;
    int ctl_port = -1;             /* "Control In": notes/CCs from controllers and MIDI tracks */
    int cc_ch = 16;                /* Control Ch: 0 = OFF, 1..16 (wrapper-only, saved in the project chunk) */
    bool cc_high[128] = {false};   /* trigger CCs: value was >= 64 last time (fire on the rising edge only) */
    long cc_seen = 0, cc_used = 0; /* diagnostics, 5 s log line */
    long dbg_sent = 0, dbg_noteons = 0; int dbg_vel_min = 127, dbg_vel_max = 0;   /* NO_ALSA test build only */
    int cur = 0;                   /* selected preset slot, 0-based */
    int slot = -1;                 /* ALSA port name slot: 0 = "Acid", 1 = "Acid 2", ... */
    char chunk[8192] = {0};        /* params + both sequences (a_dice/b_dice, ~1.5 kB each) + locks */
    /* diagnostics: per-callback timing, logged periodically and on slow callbacks */
    double t_max = 0, t_sum = 0, t_last_log = 0;
    long blocks = 0, slow = 0;
    int32_t block_min = 1 << 30, block_max = 0;
    /* loop guard: MPC record-arm/input-monitor can route this plugin's own
       ALSA output straight back in as VstMidiEvents (effProcessEvents), and
       the core's "pass everything else through" branch echoes it straight
       back out -- a self-sustaining feedback loop, audio-thread only so no
       lock needed. Remember the last few bytes we actually sent and drop an
       incoming event that matches one, once, instead of re-feeding it. */
    uint8_t sent_ring[16][3] = {{0}};
    int sent_len = 0, sent_pos = 0;
    /* TO CLIP */
    std::unique_ptr<ClipBridge> clip;
    int clip_bars = 2;                     /* CLIP LEN option: 0..3 = 1/2/4/8 bars (project chunk, not slots) */
    unsigned clip_rev = 0;                 /* last ClipBridge::revision() the host was told about */
};
static bool was_just_sent(Plugin *w, const uint8_t *m) {
    /* Match on status+data1 only, NOT velocity (data2): verified 2026-09-27
     * that MPC's record-arm loopback doesn't return our own output byte-exact
     * -- velocity gets quantized in transit (e.g. sent 72 comes back as 71,
     * a note-off's velocity 0 comes back as 64), so an exact 3-byte compare
     * missed most echoes and let them fall through as "real" transpose
     * input, continuously re-transposing the live pattern off its own
     * output. A genuine human keypress landing on the exact same note
     * number as the sequencer's own output, in the very same instant, isn't
     * a realistic collision to worry about. */
    for (int i = 0; i < w->sent_len; i++) {
        int idx = (w->sent_pos - 1 - i + 16) % 16;
        if (w->sent_ring[idx][0] == m[0] && w->sent_ring[idx][1] == m[1]) {
            w->sent_ring[idx][0] = 0xFF;   /* consume: don't match it again */
            return true;
        }
    }
    return false;
}
static double now_ms() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

static void copy_str(void *dst, const std::string &s, size_t max) {
    std::strncpy((char *)dst, s.c_str(), max - 1);
    ((char *)dst)[max - 1] = 0;
}

/* normalized 0..1 <-> core value string, same convention as wrapper/vst2_wrap.c */
static void norm_to_str(const param_t *p, float n, char *buf, int len) {
    if (p->nopts) std::snprintf(buf, len, "%d", (int)std::lround(clamp01(n) * (p->nopts - 1)));
    else std::snprintf(buf, len, "%g", p->min + (p->max - p->min) * clamp01(n));
}
static float str_to_norm(const param_t *p, const char *s) {
    if (p->nopts) {
        int idx = std::atoi(s);
        if (idx < 0) idx = 0;
        if (idx > p->nopts - 1) idx = p->nopts - 1;
        return p->nopts > 1 ? (float)idx / (p->nopts - 1) : 0.0f;
    }
    return p->max > p->min ? clamp01((float)((std::atof(s) - p->min) / (p->max - p->min))) : 0.0f;
}
static int g_i_slot = -1, g_i_load = -1, g_i_save = -1;   /* wrapper-only params (module.json: slot/load/save) */
static int g_i_cc = -1, g_i_mute = -1;                     /* wrapper-only cc_ch; mute (not saved in slots) */
static int g_i_toclip = -1, g_i_clipbars = -1, g_i_clipst = -1;   /* wrapper-only TO CLIP, CLIP LEN, CLIP (readout) */
static bool is_clip_param(int i) { return i >= 0 && (i == g_i_toclip || i == g_i_clipbars || i == g_i_clipst); }
/* EDIT-page params ("a_e3_note", "b_edit_bar", "a_run" ...) mirror the pattern, which the engine changes behind
 * the host's back (Generate, Mutate, knobs, LFOs, the bar switch). They are derived state: pushed to the host from
 * processReplacing and left out of the project chunk and the preset slots (the locks are saved as "a_locks"). */
static bool g_edit[NPARAMS], g_run[NPARAMS];
static bool is_edit_param(int i) { return g_edit[i]; }
static bool is_run_param(int i) { return g_run[i]; }
static void find_preset_params() {
    for (int i = 0; i < NPARAMS; i++) {
        const char *k = PARAMS[i].key;
        bool seq = (k[0] == 'a' || k[0] == 'b') && k[1] == '_';
        g_run[i] = seq && !std::strcmp(k + 2, "run");
        g_edit[i] = seq && ((k[2] == 'e' && k[3] >= '0' && k[3] <= '9') || !std::strcmp(k + 2, "edit_bar") || g_run[i]);
        if (!std::strcmp(PARAMS[i].key, "slot")) g_i_slot = i;
        else if (!std::strcmp(PARAMS[i].key, "load")) g_i_load = i;
        else if (!std::strcmp(PARAMS[i].key, "save")) g_i_save = i;
        else if (!std::strcmp(PARAMS[i].key, "cc_ch")) g_i_cc = i;
        else if (!std::strcmp(PARAMS[i].key, "mute")) g_i_mute = i;
        else if (!std::strcmp(PARAMS[i].key, "to_clip")) g_i_toclip = i;
        else if (!std::strcmp(PARAMS[i].key, "clip_bars")) g_i_clipbars = i;
        else if (!std::strcmp(PARAMS[i].key, "clip_status")) g_i_clipst = i;
    }
}
static int param_index(const char *key) {
    for (int i = 0; i < NPARAMS; i++) if (!std::strcmp(PARAMS[i].key, key)) return i;
    return -1;
}
static float get_norm(Plugin *w, int i) {
    char buf[64];
    int n;
    if (i == g_i_slot) return (float)w->cur / (NSLOTS - 1);
    if (i == g_i_cc) return PARAMS[i].nopts > 1 ? (float)w->cc_ch / (PARAMS[i].nopts - 1) : 0.0f;
    if (i == g_i_clipbars) return PARAMS[i].nopts > 1 ? (float)w->clip_bars / (PARAMS[i].nopts - 1) : 0.0f;
    if (i == g_i_toclip || i == g_i_clipst) return 0.0f;
    if (is_run_param(i)) {   /* running light: 1..16 = the playing step's column in the bar shown, 0 = none */
        int run = 0, bar = 0;
        char key[16], b2[16];
        if (w->was_playing) {
            std::lock_guard<std::mutex> lk(w->lock);
            std::snprintf(key, sizeof key, "%c_run", PARAMS[i].key[0]);
            if (g_api->get_param(w->inst, key, b2, sizeof b2) > 0) run = std::atoi(b2);
            std::snprintf(key, sizeof key, "%c_edit_bar", PARAMS[i].key[0]);
            if (g_api->get_param(w->inst, key, b2, sizeof b2) > 0) bar = std::atoi(b2);
        }
        int col = run > 0 && (run - 1) / 16 == bar ? (run - 1) % 16 + 1 : 0;
        return str_to_norm(&PARAMS[i], std::to_string(col).c_str());
    }
    if (popup_is(i)) return w->open[i];
    if (PARAMS[i].momentary) return 0.0f;   /* triggers always read released, or the host echoes the press back */
    { std::lock_guard<std::mutex> lk(w->lock); n = g_api->get_param(w->inst, PARAMS[i].key, buf, sizeof buf); }
    return n > 0 ? str_to_norm(&PARAMS[i], buf) : PARAMS[i].def;
}

/* ---------------------------------------------------------------------------
 * ALSA seq output -- MPC OS ignores a plugin's VST MIDI output (mpc-vst-plugins
 * docs/NOTES.md), so notes go out a real ALSA sequencer port instead, exactly
 * as poc/midiport.c verified. MPC hot-detects the port with no restart; the
 * user routes a track's MIDI input from it, one per Acid instance.
 * ------------------------------------------------------------------------- */
/* Lowest free port-name slot: 0 = "Acid" / "Acid FX", 1 = "... 2", ... (given back on close) */
static int slot_take(Plugin *w) {
    std::lock_guard<std::mutex> lk(g_slot_lock);
    int n = 0;
    while (n < 31 && g_slot_used[n]) n++;
    g_slot_used[n] = true;
    w->slot = n;
    return n;
}
static void slot_give(Plugin *w) {
    std::lock_guard<std::mutex> lk(g_slot_lock);
    if (w->slot >= 0) { g_slot_used[w->slot] = false; w->slot = -1; }
}
static void sent_remember(Plugin *w, const uint8_t (*msgs)[3], const int *lens, int n) {
    for (int i = 0; i < n; i++) {
        if (lens[i] < 2) continue;
        w->sent_ring[w->sent_pos][0] = msgs[i][0];
        w->sent_ring[w->sent_pos][1] = msgs[i][1];
        w->sent_ring[w->sent_pos][2] = lens[i] > 2 ? msgs[i][2] : 0;
        w->sent_pos = (w->sent_pos + 1) % 16;
        if (w->sent_len < 16) w->sent_len++;
    }
}
static bool is_muted(Plugin *w) {
    char mb[8] = {0};
    { std::lock_guard<std::mutex> lk(w->lock); g_api->get_param(w->inst, "mute", mb, sizeof mb); }
    return std::atoi(mb) != 0;   /* muted: swallow note-ons, keep note-offs so nothing hangs */
}
static void control_in(Plugin *w, uint8_t status, uint8_t d1, uint8_t d2);   /* below */

#ifndef NO_ALSA
/* Subscribe Control In to one hardware MIDI input (a USB controller, the DIN input) -- the same
 * rule Euclidier uses: readable, exported, HARDWARE type (so not other plugins' virtual ports). */
static void ctl_subscribe(Plugin *w, int client, int port) {
    if (client == snd_seq_client_id(w->seq) || client == SND_SEQ_CLIENT_SYSTEM) return;
    snd_seq_port_info_t *pi;
    snd_seq_port_info_alloca(&pi);
    if (snd_seq_get_any_port_info(w->seq, client, port, pi) < 0) return;
    unsigned cap = snd_seq_port_info_get_capability(pi), type = snd_seq_port_info_get_type(pi);
    if ((cap & (SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ)) != (SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ)) return;
    if (cap & SND_SEQ_PORT_CAP_NO_EXPORT) return;
    if (!(type & SND_SEQ_PORT_TYPE_HARDWARE)) return;
    int rc = snd_seq_connect_from(w->seq, w->ctl_port, client, port);
    LOG("[acid_vst] control in <- %d:%d '%s'%s\n", client, port, snd_seq_port_info_get_name(pi),
        rc < 0 ? " (already connected or refused)" : "");
}
static void ctl_subscribe_all(Plugin *w) {
    snd_seq_client_info_t *ci;
    snd_seq_port_info_t *pi;
    snd_seq_client_info_alloca(&ci);
    snd_seq_port_info_alloca(&pi);
    snd_seq_client_info_set_client(ci, -1);
    while (snd_seq_query_next_client(w->seq, ci) >= 0) {
        int c = snd_seq_client_info_get_client(ci);
        snd_seq_port_info_set_client(pi, c);
        snd_seq_port_info_set_port(pi, -1);
        while (snd_seq_query_next_port(w->seq, pi) >= 0) ctl_subscribe(w, c, snd_seq_port_info_get_port(pi));
    }
}
static void alsa_open(Plugin *w) {
    if (snd_seq_open(&w->seq, "default", SND_SEQ_OPEN_DUPLEX, SND_SEQ_NONBLOCK) < 0) {
        w->seq = nullptr; LOG("[acid_vst] snd_seq_open failed\n"); return;
    }
    snd_seq_set_client_pool_output(w->seq, 2048);   /* headroom so a slow subscriber never stalls the audio thread */
    int n = slot_take(w);
    char name[32];
    if (n == 0) std::snprintf(name, sizeof name, "%s", PLUG_NAME);
    else std::snprintf(name, sizeof name, "%s %d", PLUG_NAME, n + 1);
    snd_seq_set_client_name(w->seq, name);
    w->seq_port = snd_seq_create_simple_port(w->seq, "MIDI Out",
        SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ,
        SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
    w->ctl_port = snd_seq_create_simple_port(w->seq, "Control In",
        SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE,
        SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
    LOG("[acid_vst] ALSA client '%s' (%d) out port %d, control in port %d\n", name, snd_seq_client_id(w->seq),
        w->seq_port, w->ctl_port);
    if (w->ctl_port < 0) return;
    /* hot-plug: the system announce port reports ports that appear later */
    snd_seq_connect_from(w->seq, w->ctl_port, SND_SEQ_CLIENT_SYSTEM, SND_SEQ_PORT_SYSTEM_ANNOUNCE);
    ctl_subscribe_all(w);
}
/* audio thread: drain Control In (non-blocking, bounded) */
static void alsa_poll(Plugin *w) {
    if (!w->seq || w->ctl_port < 0) return;
    snd_seq_event_t *ev = nullptr;
    for (int guard = 0; guard < 256 && snd_seq_event_input_pending(w->seq, 1) > 0; guard++) {
        if (snd_seq_event_input(w->seq, &ev) < 0 || !ev) break;
        switch (ev->type) {
        case SND_SEQ_EVENT_CONTROLLER:
            control_in(w, (uint8_t)(0xB0 | (ev->data.control.channel & 0x0F)), (uint8_t)(ev->data.control.param & 0x7F),
                       (uint8_t)(ev->data.control.value < 0 ? 0 : ev->data.control.value > 127 ? 127 : ev->data.control.value));
            break;
        case SND_SEQ_EVENT_NOTEON:
            control_in(w, (uint8_t)(0x90 | (ev->data.note.channel & 0x0F)), ev->data.note.note & 0x7F, ev->data.note.velocity & 0x7F);
            break;
        case SND_SEQ_EVENT_PORT_START:
            ctl_subscribe(w, ev->data.addr.client, ev->data.addr.port);
            break;
        default: break;
        }
    }
}
static void alsa_send(Plugin *w, const uint8_t (*msgs)[3], const int *lens, int n) {
    if (n <= 0) return;
    sent_remember(w, msgs, lens, n);
    if (!w->seq || w->seq_port < 0) return;
    bool muted = is_muted(w);
    for (int i = 0; i < n; i++) {
        const uint8_t *m = msgs[i];
        int len = lens[i];
        if (len < 2) continue;
        if (muted && (m[0] & 0xF0) == 0x90 && len >= 3 && m[2] > 0) continue;
        snd_seq_event_t ev;
        snd_seq_ev_clear(&ev);
        snd_seq_ev_set_source(&ev, w->seq_port);
        snd_seq_ev_set_subs(&ev);
        snd_seq_ev_set_direct(&ev);
        uint8_t type = m[0] & 0xF0, ch = m[0] & 0x0F;
        if (type == 0x90 && len >= 3 && m[2] > 0) snd_seq_ev_set_noteon(&ev, ch, m[1], m[2]);
        else if (type == 0x80 || (type == 0x90 && len >= 3)) snd_seq_ev_set_noteoff(&ev, ch, m[1], 0);
        else if (type == 0xB0 && len >= 3) snd_seq_ev_set_controller(&ev, ch, m[1], m[2]);
        else continue;
        snd_seq_event_output(w->seq, &ev);   /* buffered, non-blocking: drops instead of hanging */
    }
    snd_seq_drain_output(w->seq);
}
static void alsa_close(Plugin *w) {
    if (w->seq) {
        for (int ch = 0; ch < 16; ch++)
            for (int note = 0; note < 128; note++) {
                snd_seq_event_t ev;
                snd_seq_ev_clear(&ev);
                snd_seq_ev_set_source(&ev, w->seq_port);
                snd_seq_ev_set_subs(&ev);
                snd_seq_ev_set_direct(&ev);
                snd_seq_ev_set_noteoff(&ev, ch, note, 0);
                snd_seq_event_output_direct(w->seq, &ev);
            }
        snd_seq_close(w->seq);
        w->seq = nullptr;
    }
    slot_give(w);
}
#else
/* Offline test build (host_test.c): no ALSA. ACID_TRACE=1 prints every outgoing message. */
static void alsa_open(Plugin *w) { slot_take(w); }
static void alsa_poll(Plugin *) {}
static void alsa_send(Plugin *w, const uint8_t (*msgs)[3], const int *lens, int n) {
    if (n <= 0) return;
    sent_remember(w, msgs, lens, n);
    static int trace = std::getenv("ACID_TRACE") ? 1 : 0;
    bool muted = is_muted(w);
    for (int i = 0; i < n; i++) {
        if (lens[i] < 2) continue;
        if (muted && (msgs[i][0] & 0xF0) == 0x90 && lens[i] >= 3 && msgs[i][2] > 0) continue;
        w->dbg_sent++;
        if ((msgs[i][0] & 0xF0) == 0x90 && lens[i] >= 3 && msgs[i][2] > 0) {
            w->dbg_noteons++;
            if (msgs[i][2] < w->dbg_vel_min) w->dbg_vel_min = msgs[i][2];
            if (msgs[i][2] > w->dbg_vel_max) w->dbg_vel_max = msgs[i][2];
        }
        if (trace) std::printf("MIDI %02x %02x %02x\n", msgs[i][0], msgs[i][1], lens[i] > 2 ? msgs[i][2] : 0);
    }
}
static void alsa_close(Plugin *w) { slot_give(w); }
#endif

/* ---------------------------------------------------------------------------
 * Transport / clock synthesis: audioMasterGetTime -> synthetic 24-PPQN clock,
 * the same byte stream host_shim.cpp fed acid_core.c from real MIDI clock.
 * Runs once per audio block (unlocked call into process_midi per pulse).
 * ------------------------------------------------------------------------- */
static void feed_transport(Plugin *w, int32_t frames) {
    VstTimeInfo *ti = (VstTimeInfo *)w->master(&w->fx, audioMasterGetTime, 0,
                                                kVstTempoValid | kVstPpqPosValid, 0, 0);
    bool playing = ti && (ti->flags & kVstTransportPlaying);
    if (ti && (ti->flags & kVstTempoValid) && ti->tempo > 0) g_bpm.store((float)ti->tempo);

    uint8_t out[MIDI_FX_MAX_OUT_MSGS][3];
    int olen[MIDI_FX_MAX_OUT_MSGS];
    uint8_t msg[1];

    if (playing && !w->was_playing) {
        g_clock_status.store(MOVE_CLOCK_STATUS_RUNNING);
        w->last_ppq = ti->ppqPos;
        w->clk.resync = true;   /* anchor the pulse index on this block */
        msg[0] = 0xFA;
        int n;
        { std::lock_guard<std::mutex> lk(w->lock); n = g_api->process_midi(w->inst, msg, 1, out, olen, MIDI_FX_MAX_OUT_MSGS); }
        alsa_send(w, out, olen, n);
    } else if (!playing && w->was_playing) {
        g_clock_status.store(MOVE_CLOCK_STATUS_STOPPED);
        msg[0] = 0xFC;
        int n;
        { std::lock_guard<std::mutex> lk(w->lock); n = g_api->process_midi(w->inst, msg, 1, out, olen, MIDI_FX_MAX_OUT_MSGS); }
        alsa_send(w, out, olen, n);
    }
    w->was_playing = playing;

    if (playing && ti && ti->tempo > 0) {
        /* Pulses by absolute index (PpqClock above): exact-once whatever the host does with
         * ppqPos between callbacks. 12 = one swing pair of 16ths in 24-PPQN pulses; the core
         * only counts pulses, so after a jump its phase has to be carried over. */
        double sr = (ti->sampleRate > 0) ? ti->sampleRate : (double)MOVE_SAMPLE_RATE;
        long long from = 0, to = -1;
        bool jumped = false;
        long long before = w->clk.sent;
        bool due = ppq_clock_block(&w->clk, ti->ppqPos, ti->tempo, sr, frames, 12, &from, &to, &jumped);
        if (jumped && w->jump_logs < 20) {
            w->jump_logs++;
            LOG("[acid_vst] ppq jump: last pulse %lld -> ppq %.4f (pulse %.2f), bpm %.2f, block %d%s\n",
                before, ti->ppqPos, ti->ppqPos * 24.0, ti->tempo, frames, w->clk.wait ? ", re-phasing" : "");
        }
        for (long long idx = from; due && idx <= to; idx++) {
            msg[0] = 0xF8;
            int n;
            { std::lock_guard<std::mutex> lk(w->lock); n = g_api->process_midi(w->inst, msg, 1, out, olen, MIDI_FX_MAX_OUT_MSGS); }
            alsa_send(w, out, olen, n);
            w->pulses_fed++;
        }
        w->last_ppq = ti->ppqPos;
    }

    int n;
    { std::lock_guard<std::mutex> lk(w->lock); n = g_api->tick(w->inst, frames, MOVE_SAMPLE_RATE, out, olen, MIDI_FX_MAX_OUT_MSGS); }
    alsa_send(w, out, olen, n);
}

/* test hook (host_test.c): 16th-note step boundaries sent to the core; hidden in the release build */
extern "C" long acid_dbg_pulses(AEffect *e) { return ((Plugin *)e->object)->pulses_fed; }
extern "C" float acid_dbg_bpm(void) { return g_bpm.load(); }
extern "C" long acid_dbg_noteons(AEffect *e) { return ((Plugin *)e->object)->dbg_noteons; }
extern "C" int acid_dbg_vel_span(AEffect *e) { Plugin *w = (Plugin *)e->object; return w->dbg_vel_max - w->dbg_vel_min; }
extern "C" void acid_dbg_vel_reset(AEffect *e) { Plugin *w = (Plugin *)e->object; w->dbg_vel_min = 127; w->dbg_vel_max = 0; w->dbg_noteons = 0; }
extern "C" void acid_dbg_control(AEffect *e, int status, int d1, int d2) {   /* as if it came in on Control In */
    control_in((Plugin *)e->object, (uint8_t)status, (uint8_t)d1, (uint8_t)d2);
}
extern "C" int acid_dbg_pos(AEffect *e) {
    char b[16] = {0};
    Plugin *w = (Plugin *)e->object;
    std::lock_guard<std::mutex> lk(w->lock);
    g_api->get_param(w->inst, "a_pos", b, sizeof b);
    return std::atoi(b);
}

/* ---------------------------------------------------------------------------
 * State as text: "key=value;" for every knob, then both sequences. Used for the
 * project/preset chunk and for the preset slots alike.
 * ------------------------------------------------------------------------- */
/* for_slot: a preset slot holds the sound (knobs + sequences) but not MUTE or Control Ch, which belong
 * to the project and the controller setup -- loading a slot must not mute Acid or deafen it to CCs. */
static std::string build_state(Plugin *w, bool for_slot) {
    std::string s;
    for (int i = 0; i < NPARAMS; i++) {
        if (PARAMS[i].momentary || popup_is(i) || i == g_i_slot || is_edit_param(i)) continue;
        if (is_clip_param(i)) {
            if (i == g_i_clipbars && !for_slot) { s += "clip_bars="; s += std::to_string(w->clip_bars); s += ';'; }
            continue;
        }
        if (i == g_i_cc) {
            if (!for_slot) { s += "cc_ch="; s += std::to_string(w->cc_ch); s += ';'; }
            continue;
        }
        if (for_slot && i == g_i_mute) continue;
        char buf[32];
        int n;
        { std::lock_guard<std::mutex> lk(w->lock); n = g_api->get_param(w->inst, PARAMS[i].key, buf, sizeof buf); }
        if (n <= 0) continue;
        buf[n < (int)sizeof buf ? n : (int)sizeof buf - 1] = 0;
        s += PARAMS[i].key; s += '='; s += buf; s += ';';
    }
    /* the sequences themselves, after the knobs so they are restored last */
    for (const char *key : {"a_dice", "b_dice"}) {
        char big[2048];
        int n;
        { std::lock_guard<std::mutex> lk(w->lock); n = g_api->get_param(w->inst, key, big, sizeof big); }
        if (n > 0) { s += key; s += '='; s += big; s += ';'; }
    }
    for (const char *key : {"a_locks", "b_locks"}) {   /* hand-edited steps, after the dice (which clear them) */
        char big[640];
        int n;
        { std::lock_guard<std::mutex> lk(w->lock); n = g_api->get_param(w->inst, key, big, sizeof big); }
        if (n > 0) { s += key; s += '='; s += big; s += ';'; }
    }
    return s;
}
static void apply_state(Plugin *w, std::string s, bool with_slot) {   /* by value: strtok_r cuts it up */
    std::lock_guard<std::mutex> lk(w->lock);
    char *save = nullptr;
    for (char *tok = strtok_r(&s[0], ";", &save); tok; tok = strtok_r(nullptr, ";", &save)) {
        char *eq = std::strchr(tok, '=');
        if (!eq) continue;
        *eq = 0;
        if (!std::strcmp(tok, "prog")) {   /* which slot a project had selected; never loads the slot */
            int v = std::atoi(eq + 1);
            if (with_slot && v >= 0 && v < NSLOTS) w->cur = v;
            continue;
        }
        if (!std::strcmp(tok, "clip_bars")) {   /* wrapper-only, project only */
            int v = std::atoi(eq + 1);
            if (v >= 0 && v <= 3) w->clip_bars = v;
            continue;
        }
        if (!std::strcmp(tok, "cc_ch")) {   /* wrapper-only; slots never carry it (see build_state) */
            int v = std::atoi(eq + 1);
            if (v >= 0 && v <= 16) w->cc_ch = v;
            continue;
        }
        g_api->set_param(w->inst, tok, eq + 1);
    }
}
/* Knobs added after the first presets/projects were saved: a state without them gets their defaults
 * (put first, so a state that has them overrides), not whatever the last sound had. */
static const char *const NEW_KNOB_DEFAULTS = "a_hold=0;a_shift=0;a_velrand=0;b_hold=0;b_shift=0;b_velrand=0;"
    "lfo1_shape=0;lfo1_rate=40;lfo1_sync=0;lfo1_div=2;lfo1_d1=0;lfo1_a1=0;lfo1_d2=0;lfo1_a2=0;"   /* MOD (1.2.0): a */
    "lfo2_shape=0;lfo2_rate=40;lfo2_sync=0;lfo2_div=2;lfo2_d1=0;lfo2_a1=0;lfo2_d2=0;lfo2_a2=0;";  /* slot from before is unmodulated */
static void slot_load(Plugin *w) {
    std::string c;
    { std::lock_guard<std::mutex> lk(g_bank_lock); bank_reload_locked(); c = g_slot_chunk[w->cur]; }
    LOG("[acid_vst] %p load preset %d (%zu bytes)\n", (void *)w, w->cur + 1, c.size());
    if (!c.empty()) apply_state(w, NEW_KNOB_DEFAULTS + c, false);   /* an empty slot leaves the current state alone */
}
static void slot_save(Plugin *w) {
    std::string c = build_state(w, true);
    bool ok;
    { std::lock_guard<std::mutex> lk(g_bank_lock); bank_reload_locked(); g_slot_chunk[w->cur] = c; ok = bank_write_locked(); }
    LOG("[acid_vst] %p save preset %d (%zu bytes) %s\n", (void *)w, w->cur + 1, c.size(), ok ? "ok" : "FAILED");
}

/* ---------------------------------------------------------------------------
 * TO CLIP: render CLIP LEN bars on a private copy of the core, send them to the selected clip
 * ------------------------------------------------------------------------- */
static const int CLIP_BARS[4] = {1, 2, 4, 8};
/* state -> a fresh instance (same keys as apply_state, no slot/cc handling) */
static void state_into(void *inst, std::string s) {
    char *save = nullptr;
    for (char *tok = strtok_r(&s[0], ";", &save); tok; tok = strtok_r(nullptr, ";", &save)) {
        char *eq = std::strchr(tok, '=');
        if (!eq) continue;
        *eq = 0;
        if (!std::strcmp(tok, "prog") || !std::strcmp(tok, "cc_ch") || !std::strcmp(tok, "clip_bars")) continue;
        g_api->set_param(inst, tok, eq + 1);
    }
}
/* the core's output as clip notes: 24-PPQN pulses (40 ticks at 960 PPQ), four tick() slices per pulse for the
 * gate ends; a note-on of a pitch still sounding ends it there. A slide (the core sends the next note-on, then the
 * old note's off, at the same tick) keeps SLIDE_OVERLAP ticks of overlap in the clip, so the synth glides. */
static const long long SLIDE_OVERLAP = 10;
extern "C" int acid_render_notes(void *inst, int bars, float bpm, std::vector<ClipNote> *out);
int acid_render_notes(void *inst, int bars, float bpm, std::vector<ClipNote> *out) {
    if (bpm < 20.0f || bpm > 400.0f) bpm = 120.0f;
    const long long total = (long long)bars * 96;              /* pulses */
    const long long len_ticks = total * 40;
    const double spp = MOVE_SAMPLE_RATE * 60.0 / (bpm * 24.0); /* samples per pulse */
    long long on_tick[16][128];
    int on_vel[16][128];
    long long last_on_t[16];
    int last_on_n[16];
    for (int c = 0; c < 16; c++) { last_on_t[c] = -1; last_on_n[c] = -1; }
    for (auto &r : on_tick) for (long long &x : r) x = -1;
    uint8_t m[MIDI_FX_MAX_OUT_MSGS][3];
    int ml[MIDI_FX_MAX_OUT_MSGS];
    auto take = [&](int n, long long tick) {
        for (int k = 0; k < n; k++) {
            const int st = m[k][0] & 0xF0, ch = m[k][0] & 0x0F, nt = m[k][1] & 0x7F, vel = m[k][2];
            const bool on = st == 0x90 && vel > 0, off = st == 0x80 || (st == 0x90 && vel == 0);
            if (!on && !off) continue;
            if (on_tick[ch][nt] >= 0) {   /* ends here: a note-off, or the same pitch again */
                const bool slide = off && last_on_t[ch] == tick && last_on_n[ch] != nt;
                const long long end = slide ? std::min(len_ticks, tick + SLIDE_OVERLAP) : tick;
                out->push_back({nt, on_tick[ch][nt], on_vel[ch][nt], std::max(1LL, end - on_tick[ch][nt])});
                on_tick[ch][nt] = -1;
            }
            if (on && tick < len_ticks) {
                on_tick[ch][nt] = tick; on_vel[ch][nt] = std::max(1, std::min(127, vel));
                last_on_t[ch] = tick; last_on_n[ch] = nt;
            }
        }
    };
    const uint8_t clk = 0xF8;
    double acc = 0.0;
    for (long long p = 0; p < total; p++) {
        take(g_api->process_midi(inst, &clk, 1, m, ml, MIDI_FX_MAX_OUT_MSGS), p * 40);
        for (int q = 0; q < 4; q++) {
            acc += spp / 4.0;
            const int fr = (int)acc;
            acc -= fr;
            take(g_api->tick(inst, fr, MOVE_SAMPLE_RATE, m, ml, MIDI_FX_MAX_OUT_MSGS), p * 40 + (q + 1) * 10);
        }
    }
    for (int ch = 0; ch < 16; ch++)   /* still sounding at the end: up to the clip's end */
        for (int nt = 0; nt < 128; nt++)
            if (on_tick[ch][nt] >= 0) out->push_back({nt, on_tick[ch][nt], on_vel[ch][nt], std::max(1LL, len_ticks - on_tick[ch][nt])});
    return (int)out->size();
}
static void to_clip(Plugin *w) {
    if (!w->clip) return;
    const int bars = CLIP_BARS[std::max(0, std::min(3, w->clip_bars))];
    std::string st = std::string(NEW_KNOB_DEFAULTS) + build_state(w, true);
    void *t = g_api->create_instance(".", nullptr);
    if (!t) { w->clip->set_status("CLIP: Fehler (Kopie)"); return; }
    state_into(t, st);
    g_api->set_param(t, "mute", "0");
    g_api->set_param(t, "render_start", "1");
    std::vector<ClipNote> notes;
    acid_render_notes(t, bars, g_bpm.load(), &notes);
    g_api->destroy_instance(t);
    LOG("[acid_vst] %p TO CLIP: %zu notes, %d bars\n", (void *)w, notes.size(), bars);
    if (!w->clip->send(notes, (long long)bars * 3840)) w->clip->set_status("CLIP: laeuft noch ...");
}

/* ---------------------------------------------------------------------------
 * Control by MIDI (see the header): Control In port, and CCs/notes the host
 * hands the plugin as VST events. Audio thread; takes w->lock per core call.
 * ------------------------------------------------------------------------- */
static const char *cc_key(int cc, char *buf, size_t max) {
    static const char *const SEQ[16] = {"generate", "mutate", "density", "accent", "slide", "octaves", "algo",
                                        "length", "gate", "offset", "dir", "auto_gen", "channel", "hold", "shift", "velrand"};
    static const char *const GLOB[9] = {"scale", "root", "swing", "jitter", "reset_bars", "blend_mode", "blend", "cv_mode", "mute"};
    static const char *const PRE[3] = {"slot", "load", "save"};
    static const char *const LFO[8] = {"shape", "rate", "sync", "div", "d1", "a1", "d2", "a2"};
    if (cc >= 20 && cc <= 35) { std::snprintf(buf, max, "a_%s", SEQ[cc - 20]); return buf; }
    if (cc >= 40 && cc <= 55) { std::snprintf(buf, max, "b_%s", SEQ[cc - 40]); return buf; }
    if (cc == 56) return "b_tune";
    if (cc >= 70 && cc <= 78) return GLOB[cc - 70];
    if (cc >= 80 && cc <= 95) { std::snprintf(buf, max, "lfo%d_%s", cc < 88 ? 1 : 2, LFO[(cc - 80) % 8]); return buf; }
    if (cc >= 100 && cc <= 102) return PRE[cc - 100];
    if (cc == 103) return "to_clip";
    if (cc == 104) return "clip_bars";
    return nullptr;
}
static void control_in(Plugin *w, uint8_t status, uint8_t d1, uint8_t d2) {
    uint8_t type = status & 0xF0, ch = status & 0x0F;
    if (type == 0xB0) w->cc_seen++;
    if (w->cc_ch == 0 || ch != w->cc_ch - 1) return;
    if (type == 0x90 && d2 > 0) {   /* live transpose, exactly as a note into the instrument's track */
        uint8_t m[3] = {status, d1, d2};
        if (was_just_sent(w, m)) return;   /* our own output routed back in: not a transpose */
        uint8_t out[MIDI_FX_MAX_OUT_MSGS][3];
        int olen[MIDI_FX_MAX_OUT_MSGS], n;
        { std::lock_guard<std::mutex> lk(w->lock); n = g_api->process_midi(w->inst, m, 3, out, olen, MIDI_FX_MAX_OUT_MSGS); }
        alsa_send(w, out, olen, n);
        return;
    }
    if (type != 0xB0) return;
    char kb[24];
    const char *key = cc_key(d1, kb, sizeof kb);
    int i = key ? param_index(key) : -1;
    if (i < 0) return;
    w->cc_used++;
    const param_t *p = &PARAMS[i];
    bool high = d2 >= 64, rising = high && !w->cc_high[d1];
    w->cc_high[d1] = high;
    if (i == g_i_load || i == g_i_save) {
        if (rising) { if (i == g_i_load) slot_load(w); else slot_save(w); w->master(&w->fx, audioMasterUpdateDisplay, 0, 0, 0, 0.0f); }
        return;
    }
    if (i == g_i_toclip) { if (rising) to_clip(w); return; }
    if (i == g_i_clipbars) {
        w->clip_bars = (int)std::lround(d2 / 127.0f * 3);
        w->master(&w->fx, audioMasterAutomate, i, 0, 0, w->clip_bars / 3.0f);
        return;
    }
    if (p->momentary) {
        if (rising) { std::lock_guard<std::mutex> lk(w->lock); g_api->set_param(w->inst, p->key, "go"); }
        return;
    }
    float norm = d2 / 127.0f;
    if (p->nopts > 1) norm = (float)std::lround(norm * (p->nopts - 1)) / (p->nopts - 1);   /* an exact option */
    if (i == g_i_slot) {
        w->cur = (int)std::lround(norm * (NSLOTS - 1));
    } else {
        char buf[32];
        norm_to_str(p, norm, buf, sizeof buf);
        std::lock_guard<std::mutex> lk(w->lock);
        g_api->set_param(w->inst, p->key, buf);
    }
    w->master(&w->fx, audioMasterAutomate, i, 0, 0, norm);   /* the skin's knob follows */
}

/* ---------------------------------------------------------------------------
 * VST callbacks
 * ------------------------------------------------------------------------- */
static void processReplacing(AEffect *e, float **in, float **out, int32_t n) {
    Plugin *w = (Plugin *)e->object;
    double t0 = now_ms();
#ifdef PLUG_EFFECT
    /* insert effect: the track's audio goes through untouched (the host may hand us in == out) */
    for (int ch = 0; ch < 2; ch++) {
        if (in && in[ch]) { if (out[ch] != in[ch]) std::memmove(out[ch], in[ch], (size_t)n * sizeof(float)); }
        else std::memset(out[ch], 0, (size_t)n * sizeof(float));
    }
#else
    (void)in;
    for (int32_t i = 0; i < n; i++) out[0][i] = out[1][i] = 0.0f;   /* MIDI generator: no audio */
#endif
    alsa_poll(w);   /* Control In first, so a transpose or knob move lands on this block's steps */
    if (w->clip && w->clip->revision() != w->clip_rev) {   /* TO CLIP finished or moved on: redraw CLIP */
        w->clip_rev = w->clip->revision();
        w->master(&w->fx, audioMasterUpdateDisplay, 0, 0, 0, 0.0f);
    }
    feed_transport(w, n);
    for (int i = 0; i < NPARAMS; i++)
        if (w->release[i]) { w->release[i] = 0; w->held[i] = false; w->master(&w->fx, audioMasterAutomate, i, 0, 0, 0.0f); }
    if ((++w->edit_scan & 3) == 0) {   /* every 4th block: tell the host which EDIT cells changed (bounded per pass) */
        int budget = 24;
        for (int i = 0; i < NPARAMS; i++) {   /* the running lights first: they move every step */
            if (!is_run_param(i)) continue;
            float v = get_norm(w, i);
            if (v != w->told[i]) { w->told[i] = v; w->master(&w->fx, audioMasterAutomate, i, 0, 0, v); }
        }
        for (int i = 0; i < NPARAMS && budget > 0; i++) {
            if (!is_edit_param(i) || is_run_param(i)) continue;
            float v = get_norm(w, i);
            if (v != w->told[i]) { w->told[i] = v; w->master(&w->fx, audioMasterAutomate, i, 0, 0, v); budget--; }
        }
    }

    double t1 = now_ms(), dt = t1 - t0;
    w->blocks++; w->t_sum += dt;
    if (dt > w->t_max) w->t_max = dt;
    if (n < w->block_min) w->block_min = n;
    if (n > w->block_max) w->block_max = n;
    if (dt > 2.0) { w->slow++; LOG("[acid_vst] SLOW callback %.2f ms (block %d, ppq %.3f)\n", dt, n, w->last_ppq); }
    if (t1 - w->t_last_log > 5000.0) {
        if (w->t_last_log > 0)
            LOG("[acid_vst] %ld blocks, size %d..%d, avg %.3f ms, max %.2f ms, slow %ld, playing %d, ppq %.3f, bpm %.2f"
                " | clock: %ld pulses, %ld caught up, %ld overlapped, %ld jumps"
                " | control ch %d: %ld cc seen, %ld used\n",
                w->blocks, w->block_min, w->block_max, w->t_sum / w->blocks, w->t_max, w->slow,
                (int)w->was_playing, w->last_ppq, g_bpm.load(),
                w->clk.pulses, w->clk.gaps, w->clk.dups, w->clk.jumps,
                w->cc_ch, w->cc_seen, w->cc_used);
        w->clk.pulses = w->clk.gaps = w->clk.dups = w->clk.jumps = 0;
        w->jump_logs = w->param_logs = 0;
        w->cc_seen = w->cc_used = 0;
        w->t_last_log = t1; w->t_max = w->t_sum = 0; w->blocks = w->slow = 0;
        w->block_min = 1 << 30; w->block_max = 0;
    }
}

static void setParameter(AEffect *e, int32_t i, float n) {
    Plugin *w = (Plugin *)e->object;
    if (i < 0 || i >= NPARAMS) return;
    const param_t *p = &PARAMS[i];
    if (w->param_logs < 40) {   /* diagnostics: does the host's control change reach this instance at all? */
        w->param_logs++;
        LOG("[acid_vst] %p setParameter %d (%s) = %.3f\n", (void *)w, i, p->key, n);
    }
    if (popup_set(w->open, i, n)) return;
    if (i == g_i_slot) {   /* browsing only: LOAD loads, so turning the knob can't wipe what is playing */
        int v = (int)std::lround(clamp01(n) * (NSLOTS - 1));
        if (v != w->cur) { w->cur = v; w->master(&w->fx, audioMasterUpdateDisplay, 0, 0, 0, 0.0f); }
        return;
    }
    if (i == g_i_toclip) {
        bool down = n > 0.5f;
        bool rising = down && !w->held[i];
        w->held[i] = down;
        if (rising) { to_clip(w); w->release[i] = 1; }
        return;
    }
    if (i == g_i_clipst) return;   /* readout */
    if (i == g_i_load || i == g_i_save) {
        bool down = n > 0.5f;
        bool rising = down && !w->held[i];
        w->held[i] = down;
        if (rising) {
            if (i == g_i_load) slot_load(w); else slot_save(w);
            w->release[i] = 1;
            w->master(&w->fx, audioMasterUpdateDisplay, 0, 0, 0, 0.0f);
        }
        return;
    }
    if (p->momentary) {
        bool down = n > 0.5f;
        bool rising = down && !w->held[i];   /* an echo of our own automate must not re-fire the trigger */
        w->held[i] = down;
        if (rising) {
            std::lock_guard<std::mutex> lk(w->lock);
            g_api->set_param(w->inst, p->key, "go");
            w->release[i] = 1;
        }
        return;
    }
    char buf[32];
    bool nudge = false;
    if (p->nopts > 1) {
        /* An exact option value selects it; anything between options is a
         * Q-Link/encoder nudge from the current one -- step one option that
         * way, same convention as wrapper/vst2_wrap.c. */
        float pos = clamp01(n) * (p->nopts - 1);
        if (std::fabs(pos - std::round(pos)) > 0.001f) {
            float cur = get_norm(w, i) * (p->nopts - 1);
            int idx = (int)std::lround(cur) + (pos > cur ? 1 : -1);
            if (idx < 0) idx = 0;
            if (idx > p->nopts - 1) idx = p->nopts - 1;
            n = (float)idx / (p->nopts - 1);
            nudge = true;
        }
    }
    if (i == g_i_clipbars) {   /* CLIP LEN: wrapper only */
        w->clip_bars = (int)std::lround(clamp01(n) * (p->nopts - 1));
        if (!nudge) popup_picked(w->open, w->release, i);
        return;
    }
    if (i == g_i_cc) {   /* Control Ch: wrapper only, the core doesn't know the key */
        w->cc_ch = (int)std::lround(clamp01(n) * (p->nopts - 1));
        return;
    }
    if (is_run_param(i)) return;   /* display only */
    if (is_edit_param(i)) {   /* a write that doesn't change the cell (a host restoring values, a tap on the same
                               * value) must not lock the step */
        char cur[32];
        int cn;
        { std::lock_guard<std::mutex> lk(w->lock); cn = g_api->get_param(w->inst, p->key, cur, sizeof cur); }
        long nv = p->nopts ? std::lround(clamp01(n) * (p->nopts - 1)) : std::lround(p->min + (p->max - p->min) * clamp01(n));
        if (cn > 0 && std::lround(std::atof(cur)) == nv) { w->told[i] = n; return; }
    }
    norm_to_str(p, n, buf, sizeof buf);
    {
        std::lock_guard<std::mutex> lk(w->lock);
        g_api->set_param(w->inst, p->key, buf);
    }
    if (is_edit_param(i)) w->told[i] = n;   /* the host already has this value: don't echo it back */
    if (!nudge) popup_picked(w->open, w->release, i);   /* a list pick closes it; a Q-Link nudge doesn't */
}

static float getParameter(AEffect *e, int32_t i) { return get_norm((Plugin *)e->object, i); }

static intptr_t dispatcher(AEffect *e, int32_t op, int32_t idx, intptr_t v, void *p, float o) {
    Plugin *w = (Plugin *)e->object;
    (void)o;
    switch (op) {
    case effOpen: return 1;
    case effClose:
        LOG("[acid_vst] closed, instance %p\n", (void *)w);
        alsa_close(w);
        g_api->destroy_instance(w->inst);
        delete w;
        return 1;
    case effSetProgram:
        if (v >= 0 && v < NSLOTS) {
            w->cur = (int)v;
            slot_load(w);
            w->master(&w->fx, audioMasterUpdateDisplay, 0, 0, 0, 0.0f);
        }
        return 0;
    case effGetProgram: return w->cur;
    case effGetProgramName: copy_str(p, slot_title(w->cur), 24); return 0;
    case effGetProgramNameIndexed:
        if (idx < 0 || idx >= NSLOTS) return 0;
        copy_str(p, slot_title(idx), 24);
        return 1;
    case effSetProgramName: {   /* only a used slot has a line in the file to carry the name */
        std::lock_guard<std::mutex> lk(g_bank_lock);
        if (!p || g_slot_chunk[w->cur].empty()) return 0;
        std::string nm((const char *)p);
        for (char &c : nm) if (c == '\t' || c == '\n' || c == '\r') c = ' ';
        g_slot_name[w->cur] = nm.substr(0, 23);
        bank_write_locked();
        return 0;
    }
#ifdef PLUG_EFFECT
    case effGetPlugCategory: return 1; /* kPlugCategEffect */
#else
    case effGetPlugCategory: return 2; /* kPlugCategSynth */
#endif
    case effGetEffectName:
    case effGetProductString: copy_str(p, PLUG_NAME, 32); return 1;
    case effGetVendorString: copy_str(p, PLUG_VENDOR, 32); return 1;
    case effGetVendorVersion: return PLUG_VERSION;
    case effGetVstVersion: return 2400;
    case effCanBeAutomated: return idx >= 0 && idx < NPARAMS;
    case effGetParamName:
        if (idx >= 0 && idx < NPARAMS) copy_str(p, PARAMS[idx].name, 32);
        return 1;
    case effGetParamLabel:
        if (idx >= 0 && idx < NPARAMS) copy_str(p, PARAMS[idx].unit, 8);
        return 1;
    case effGetParamDisplay: {
        if (idx < 0 || idx >= NPARAMS) return 0;
        const param_t *pp = &PARAMS[idx];
        if (pp->momentary) { copy_str(p, "", 24); return 1; }
        if (idx == g_i_slot) { copy_str(p, slot_title(w->cur), 24); return 1; }
        if (idx == g_i_clipst) { copy_str(p, w->clip ? w->clip->status() : std::string("-"), 48); return 1; }
        if (pp->nopts) {
            int k = (int)std::lround(get_norm(w, idx) * (pp->nopts - 1));
            copy_str(p, pp->opts[k], 24);
        } else {
            char buf[32];
            int n;
            { std::lock_guard<std::mutex> lk(w->lock); n = g_api->get_param(w->inst, pp->key, buf, sizeof buf); }
            if (n > 0) {
                /* always show a whole number: a small physical range (density/accent/slide/gate/
                 * jitter, 0..1-ish) reads as its 0-100 percentage instead of a raw decimal; a wide
                 * range (channel, algo, octaves, length, offset, swing, ...) just rounds. */
                float raw = (float)std::atof(buf), range = pp->max - pp->min;
                long show = std::lround(range > 0 && range <= 2.0f ? (raw - pp->min) / range * 100.0f : raw);
                char disp[32];
                std::snprintf(disp, sizeof disp, "%ld", show);
                copy_str(p, disp, 24);
            }
        }
        return 1;
    }
    case effSetSampleRate: case effSetBlockSize: case effMainsChanged: return 1;
    case effProcessEvents: {
        VstEvents *ev = (VstEvents *)p;
        uint8_t out[MIDI_FX_MAX_OUT_MSGS][3];
        int olen[MIDI_FX_MAX_OUT_MSGS];
        for (int i = 0; i < ev->numEvents; i++) {
            if (ev->events[i]->type != 1) continue;
            VstMidiEvent *m = (VstMidiEvent *)ev->events[i];
            /* MPC's record-arm input monitor loops this plugin's own ALSA
             * output straight back in as VstMidiEvents -- for note-on/off
             * that's not just a no-op echo (the core always swallows note
             * in/out, never re-emits it): it silently re-sets live_transpose
             * from whatever pitch the echoed note carries, permanently
             * detuning the live pattern (verified 2026-09-27). Channel-based
             * filtering (treat any note on a_channel/b_channel as always our
             * own) is too broad -- the user's real transpose input arrives
             * on that same channel (both default to 1), so it silently ate
             * every real transpose press too. Byte-exact match against what
             * Acid actually just sent is the correct discriminator: an echo
             * of our own output matches status+note+velocity exactly, while
             * a human keypress almost never lands on Acid's own fixed
             * generator velocities (72/118 normal, 1/127 CV mode). */
            if (was_just_sent(w, m->midiData)) continue;
            /* a CC on the Control Ch steers Acid like one from the Control In port */
            if ((m->midiData[0] & 0xF0) == 0xB0 && w->cc_ch > 0 && (m->midiData[0] & 0x0F) == w->cc_ch - 1) {
                control_in(w, m->midiData[0], m->midiData[1] & 0x7F, m->midiData[2] & 0x7F);
                continue;
            }
            int n;
            { std::lock_guard<std::mutex> lk(w->lock);
              n = g_api->process_midi(w->inst, m->midiData, 3, out, olen, MIDI_FX_MAX_OUT_MSGS); }
            alsa_send(w, out, olen, n);
        }
        return 1;
    }
    case effCanDo:
        return (!std::strcmp((char *)p, "receiveVstEvents") || !std::strcmp((char *)p, "receiveVstMidiEvent") ||
                !std::strcmp((char *)p, "receiveVstTimeInfo")) ? 1 : -1;
    case effGetChunk: {
        std::string st = build_state(w, false);
        char prog[24];
        std::snprintf(prog, sizeof prog, "prog=%d;", w->cur);
        st += prog;
        copy_str(w->chunk, st, sizeof w->chunk);
        *(void **)p = w->chunk;
        LOG("[acid_vst] %p getChunk %zu bytes\n", (void *)w, std::strlen(w->chunk) + 1);
        return (intptr_t)std::strlen(w->chunk) + 1;
    }
    case effSetChunk: {
        if (v <= 0 || (size_t)v >= sizeof w->chunk || !p) return 0;
        LOG("[acid_vst] %p setChunk %ld bytes\n", (void *)w, (long)v);
        std::string st((const char *)p, (size_t)v);
        st.resize(std::strlen(st.c_str()));   /* stop at a NUL the host may have included */
        apply_state(w, NEW_KNOB_DEFAULTS + st, true);
        return 1;
    }
    default: return 0;
    }
}

extern "C" __attribute__((visibility("default"))) AEffect *VSTPluginMain(audioMasterCallback master) {
    if (!g_log) g_log = std::fopen(LOG_FILE, "a");
    {
        std::lock_guard<std::mutex> lk(g_api_init_lock);
        if (!g_api) {
            g_api = move_midi_fx_init(&g_host);
            if (!g_api || g_api->api_version != MIDI_FX_API_VERSION) { LOG("[acid_vst] core init failed\n"); g_api = nullptr; return nullptr; }
        }
    }
    Plugin *w = new Plugin();
    w->master = master;
    for (int i = 0; i < NPARAMS; i++) w->told[i] = -1.0f;
    {
        std::lock_guard<std::mutex> lk(g_bank_lock);
        if (g_i_slot < 0) find_preset_params();
        bank_load_locked();
    }
    w->inst = g_api->create_instance(".", nullptr);
    if (!w->inst) { LOG("[acid_vst] create_instance failed\n"); delete w; return nullptr; }
    alsa_open(w);
    w->clip.reset(new ClipBridge());

    AEffect *e = &w->fx;
    std::memset(e, 0, sizeof *e);
    e->magic = 0x56737450; /* 'VstP' */
    e->dispatcher = dispatcher;
    e->setParameter = setParameter;
    e->getParameter = getParameter;
    e->processReplacing = processReplacing;
    e->numParams = NPARAMS;
    e->numPrograms = NSLOTS;
#ifdef PLUG_EFFECT
    e->numInputs = 2;
    e->numOutputs = 2;
    e->flags = effFlagsCanReplacing | effFlagsProgramChunks;
#else
    e->numInputs = 0;
    e->numOutputs = 2;
    e->flags = effFlagsCanReplacing | effFlagsIsSynth | effFlagsProgramChunks;
#endif
    e->uniqueID = PLUG_UID;
    e->version = PLUG_VERSION;
    e->object = w;
    LOG("[acid_vst] up (" BUILD_ID "), %d params, instance %p\n", NPARAMS, (void *)w);
    return e;
}
