/* clip_test.cpp - offline test of TO CLIP (1.3.0) against a fake mpc-clip-bridge (fake_bridge.h, MPC_EXT_SOCK).
 * Built with -DNO_ALSA (test.sh): the live line is counted by the wrapper's NO_ALSA send path.
 *   - the render of a fixed sequence has as many note-ons as the live line plays over the same bars,
 *     on the same 16th grid, all inside the clip, velocities 1..127
 *   - TO CLIP sends SET_LEN + REPLACE for the selected clip; CLIP shows the result; CLIP LEN changes the length
 *   - the live instance keeps playing where it was (the render runs on a private copy) */
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include "acid_core.h"
}
#include "params.h"
#include "clipbridge.h"
#include "fake_bridge.h"

struct AEffect;
typedef intptr_t (*audioMasterCallback)(AEffect *, int32_t, int32_t, intptr_t, void *, float);
struct AEffect {
    int32_t magic;
    intptr_t (*dispatcher)(AEffect *, int32_t, int32_t, intptr_t, void *, float);
    void *process;
    void (*setParameter)(AEffect *, int32_t, float);
    float (*getParameter)(AEffect *, int32_t);
    int32_t numPrograms, numParams, numInputs, numOutputs, flags;
    intptr_t r1, r2;
    int32_t initialDelay, a, b;
    float io;
    void *object, *user;
    int32_t uid, ver;
    void (*processReplacing)(AEffect *, float **, float **, int32_t);
    void *pdr;
    char f[56];
};
struct TI {
    double samplePos, sampleRate, nanoSeconds, ppqPos, tempo, barStartPos, cycleStartPos, cycleEndPos;
    int32_t num, den, smpte, smpteRate, toNext, flags;
};
extern "C" AEffect *VSTPluginMain(audioMasterCallback);
extern "C" long acid_dbg_noteons(AEffect *);
int acid_render_notes(void *inst, int bars, float bpm, std::vector<ClipNote> *out);

static TI g_ti;
static intptr_t master(AEffect *, int32_t op, int32_t, intptr_t, void *, float) {
    if (op == 7) return (intptr_t)&g_ti;
    return 0;
}
static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { fails++; std::printf("FAIL: "); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)
static int pidx(const char *k) {
    for (int i = 0; i < NPARAMS; i++) if (!std::strcmp(PARAMS[i].key, k)) return i;
    std::printf("no param %s\nFAILED\n", k);
    std::exit(1);
}
static std::string disp(AEffect *e, int i) {
    char b[64] = "";
    e->dispatcher(e, 7, i, 0, b, 0);
    return b;
}
static void set_opt(AEffect *e, const char *k, int opt) {
    const int i = pidx(k);
    e->setParameter(e, i, PARAMS[i].nopts > 1 ? (float)opt / (PARAMS[i].nopts - 1) : (float)opt);
}
static void set_val(AEffect *e, const char *k, float v) {
    const int i = pidx(k);
    e->setParameter(e, i, (v - PARAMS[i].min) / (PARAMS[i].max - PARAMS[i].min));
}
static void press(AEffect *e, const char *k) {
    const int i = pidx(k);
    e->setParameter(e, i, 1.0f);
    e->setParameter(e, i, 0.0f);
}
/* plays `bars` bars at 120 BPM from the song start, 256-frame blocks */
static void play(AEffect *e, int bars, bool from_start) {
    float l[256], r[256];
    float *o[2] = {l, r}, *in[2] = {l, r};
    static double ppq = 0;
    if (from_start) {
        ppq = 0;
        g_ti.flags = 0;
        e->processReplacing(e, in, o, 256);
    }
    g_ti.tempo = 120.0;
    g_ti.sampleRate = 44100.0;
    const double per = 256.0 / 44100.0 * 2.0;   /* beats per block at 120 */
    const double end = ppq + bars * 4.0;
    while (ppq < end - 1e-9) {
        g_ti.ppqPos = ppq;
        g_ti.flags = (1 << 1) | (1 << 9) | (1 << 10);
        e->processReplacing(e, in, o, 256);
        ppq += per;
    }
}
static std::string wait_clip(AEffect *e, int st) {
    std::string s;
    for (int i = 0; i < 300; i++) {
        s = disp(e, st);
        if (s.compare(0, 5, "CLIP:") == 0 && s.find("sending") == std::string::npos && s.find("bereit") == std::string::npos) return s;
        usleep(10000);
    }
    return s;
}

int main() {
    setenv("MPC_EXT_SOCK", "/tmp/acid_clip_test.sock", 1);
    setenv("ACID_PRESETS", "/tmp/acid_clip_test_presets.txt", 1);
    FakeBridge fb;
    fb.start("/tmp/acid_clip_test.sock");
    AEffect *e = VSTPluginMain(master);
    CHECK(e != nullptr, "instance");
    const int st = pidx("clip_status");
    CHECK(disp(e, st) == "CLIP: bereit", "idle '%s'", disp(e, st).c_str());

    /* a fixed, busy line: density high, length 16, no LFO; B blended out */
    set_val(e, "a_density", 0.9f);
    set_val(e, "a_length", 16);
    set_val(e, "blend", -63);
    press(e, "a_generate");

    /* live: 4 bars from the song start */
    long before = acid_dbg_noteons(e);
    play(e, 4, true);
    long live = acid_dbg_noteons(e) - before;

    /* the same 4 bars rendered */
    set_opt(e, "clip_bars", 2);   /* 4 BARS */
    CHECK(disp(e, pidx("clip_bars")) == "4 BARS", "clip len '%s'", disp(e, pidx("clip_bars")).c_str());
    press(e, "to_clip");
    std::string s = wait_clip(e, st);
    CHECK(s.find("Spur 3 / Clip 3") != std::string::npos && s.find("4 Takte") != std::string::npos, "status '%s'", s.c_str());
    CHECK(fb.count("SET_LEN 2 3 15360") == 1 && fb.count("REPLACE 2 3 -1 0 15360") == 1, "commands");
    long ons = (long)fb.notes.size();
    std::printf("live note-ons %ld, rendered notes %ld\n", live, ons);
    CHECK(live > 20 && std::labs(ons - live) <= 2, "render matches live (%ld vs %ld)", ons, live);
    int bad = 0, offgrid = 0;
    for (auto &nl : fb.notes) {
        int note, vel, prob;
        long long tick, len;
        if (std::sscanf(nl.c_str(), "%d %lld %d %lld %d", &note, &tick, &vel, &len, &prob) != 5) { bad++; continue; }
        if (note < 0 || note > 127 || vel < 1 || vel > 127 || tick < 0 || tick >= 15360 || len < 1 || tick + len > 15360) bad++;
        if (tick % 240) offgrid++;   /* no swing: every note on a 16th */
    }
    CHECK(bad == 0 && offgrid == 0, "notes in range (%d bad, %d off the 16th grid)", bad, offgrid);
    {   /* slides: the old note reaches 10 ticks into the next one */
        int slides = 0;
        for (auto &nl : fb.notes) { int n, v, p; long long t, l; if (std::sscanf(nl.c_str(), "%d %lld %d %lld %d", &n, &t, &v, &l, &p) == 5 && l % 240 == 10) slides++; }
        std::printf("slides (overlapping by 10 ticks): %d\n", slides);
        CHECK(slides > 0, "slides overlap");
    }

    /* longer clip, live line untouched */
    fb.clear();
    set_opt(e, "clip_bars", 3);
    long b2 = acid_dbg_noteons(e);
    press(e, "to_clip");
    s = wait_clip(e, st);
    CHECK(s.find("8 Takte") != std::string::npos && fb.count("SET_LEN 2 3 30720") == 1, "8 bars '%s'", s.c_str());
    CHECK(acid_dbg_noteons(e) == b2, "render sent nothing live");
    CHECK(std::labs((long)fb.notes.size() - 2 * ons) <= 4, "8 bars = twice 4 bars (%zu vs %ld)", fb.notes.size(), ons);

    /* project chunk keeps CLIP LEN, a preset slot doesn't need it */
    void *chunk = nullptr;
    long n = (long)e->dispatcher(e, 23, 0, 0, &chunk, 0);
    CHECK(n > 0 && std::strstr((const char *)chunk, "clip_bars=3;"), "chunk has clip_bars");

    /* no bridge: a clear message */
    fb.finish();
    press(e, "to_clip");
    s = wait_clip(e, st);
    CHECK(s.find("nicht installiert") != std::string::npos, "no bridge '%s'", s.c_str());

    e->dispatcher(e, 1, 0, 0, nullptr, 0);
    std::printf(fails ? "FAILED\n" : "PASSED\n");
    return fails ? 1 : 0;
}
