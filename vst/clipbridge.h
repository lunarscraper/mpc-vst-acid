/* =============================================================================
 * clipbridge.h - write a rendered pattern into the MPC/Force clip that is selected on the device,
 * through mpc-clip-bridge (LD_PRELOAD addin, socket /run/mpc-ext.sock, protocol 2).
 *
 * Shell-independent (no VST, no ALSA): the plugin renders its notes, calls ClipBridge::send(),
 * and shows ClipBridge::status() somewhere. All socket I/O runs on ClipBridge's own worker thread,
 * never on the host's audio or UI thread (the bridge serves requests on MPC's UI thread, so a
 * synchronous call from a host callback could deadlock MPC).
 *
 * One send() = one job (send_parts(): several tracks at once, see below):
 *   HELLO           -> ready, epoch, selected column/row
 *   TRACKS          -> refuse audio tracks (no note events there)
 *   SET_LEN         -> clip loop length = the rendered length (creates an empty clip if the slot is empty)
 *   REPLACE         -> delete every note in [0, len) and insert the first <= 512 notes (one MPC undo step)
 *   WRITE_BATCH ... -> the rest, in chunks of 512 (only for very dense, long patterns)
 * Every mutating command carries if_epoch=, so a project loaded in between is never written to.
 * Only Clip Matrix rows (row >= 1) are written; the Main/sequence row is refused on purpose.
 *
 * send_parts(): one part per track, each with a column offset from the selected track (0 = the selected track,
 * 1 = the next one, ...), all into the selected row (scene). Every target is checked (exists, holds notes)
 * before the first note is written, so a multi-track job either writes all parts or none.
 * Copied unchanged into every lunarscraper sequencer plugin (DrumGen, Matrix, Acid, Euclidier, Cadenza, V-Filter,
 * Rattler, Bombard): keep the copies identical (CLIPBRIDGE_VERSION).
 *
 * MPC_EXT_SOCK overrides the socket path (host tests).
 * ========================================================================== */
#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define CLIPBRIDGE_VERSION 2

struct ClipNote {
    int note;        /* 0..127 */
    long long tick;  /* 960 PPQ, from the clip start */
    int vel;         /* 1..127 */
    long long len;   /* ticks, >= 1 */
};

class ClipBridge {
public:
    enum State { IDLE = 0, BUSY = 1, DONE = 2, FAILED = 3 };

    ClipBridge() { worker_ = std::thread([this] { run(); }); }
    ~ClipBridge() {
        {
            std::lock_guard<std::mutex> lk(mx_);
            quit_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }
    ClipBridge(const ClipBridge &) = delete;
    ClipBridge &operator=(const ClipBridge &) = delete;

    struct Part {
        int col_off = 0;                /* track offset from the selected track */
        std::vector<ClipNote> notes;
    };

    /* Queue a job (cheap, safe from the audio thread: one copy under a short lock, no I/O).
     * Returns false while the previous job is still running. */
    bool send(const std::vector<ClipNote> &notes, long long len_ticks) {
        std::vector<Part> p(1);
        p[0].notes = notes;
        return send_parts(p, len_ticks);
    }
    bool send_parts(const std::vector<Part> &parts, long long len_ticks) {
        std::lock_guard<std::mutex> lk(mx_);
        if (pending_ || state_.load() == BUSY || parts.empty()) return false;
        job_parts_ = parts;
        job_len_ = len_ticks;
        pending_ = true;
        state_.store(BUSY);
        set_status_locked("CLIP: sending ...");
        cv_.notify_all();
        return true;
    }
    State state() const { return (State)state_.load(); }
    /* bumps on every status change: a shell can flip a text param when this changes */
    unsigned revision() const { return rev_.load(); }
    std::string status() const {
        std::lock_guard<std::mutex> lk(mx_);
        return status_;
    }
    void set_status(const std::string &s) {
        std::lock_guard<std::mutex> lk(mx_);
        set_status_locked(s);
    }

    /* ---- pure helpers (also used by the host tests) ---------------------------------- */
    struct Hello {
        bool ok = false, ready = false, seq_mode = false;
        unsigned epoch = 0;
        int cols = 0, rows = 0, sel_col = -1, sel_row = -1;
    };
    static bool field(const std::string &line, const char *key, std::string *out) {
        std::string k = std::string(" ") + key + "=";
        std::string l = " " + line;
        size_t p = l.find(k);
        if (p == std::string::npos) return false;
        p += k.size();
        size_t e = p;
        if (e < l.size() && l[e] == '"') {
            size_t q = l.find('"', e + 1);
            *out = l.substr(e + 1, q == std::string::npos ? std::string::npos : q - e - 1);
            return true;
        }
        while (e < l.size() && l[e] != ' ') e++;
        *out = l.substr(p, e - p);
        return true;
    }
    static long long ifield(const std::string &line, const char *key, long long dflt) {
        std::string v;
        if (!field(line, key, &v) || v.empty()) return dflt;
        return std::strtoll(v.c_str(), nullptr, 10);
    }
    static Hello parse_hello(const std::string &line) {
        Hello h;
        h.ok = line.compare(0, 3, "OK ") == 0;
        if (!h.ok) return h;
        h.ready = ifield(line, "ready", 0) == 1;
        h.epoch = (unsigned)ifield(line, "epoch", 0);
        h.cols = (int)ifield(line, "cols", 0);
        h.rows = (int)ifield(line, "rows", 0);
        h.sel_col = (int)ifield(line, "sel_col", -1);
        h.sel_row = (int)ifield(line, "sel_row", -1);
        h.seq_mode = ifield(line, "seq_mode", 0) != 0;
        return h;
    }
    /* German status line for the MPC screen (the readout is ~48 chars) */
    static std::string where(int col, int row) {
        char b[48];
        std::snprintf(b, sizeof b, "Spur %d / Clip %d", col + 1, row);
        return b;
    }

private:
    /* ---- one socket connection with line I/O and timeouts --------------------------- */
    struct Conn {
        int fd = -1;
        std::string buf;
        ~Conn() { if (fd >= 0) ::close(fd); }
        bool open() {
            const char *path = std::getenv("MPC_EXT_SOCK");
            if (!path || !*path) path = "/run/mpc-ext.sock";
            fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd < 0) return false;
            sockaddr_un a;
            std::memset(&a, 0, sizeof a);
            a.sun_family = AF_UNIX;
            std::snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
            if (::connect(fd, (sockaddr *)&a, sizeof a) != 0) { ::close(fd); fd = -1; return false; }
            return true;
        }
        bool write_all(const std::string &s) {
            size_t off = 0;
            while (off < s.size()) {
                ssize_t n = ::send(fd, s.data() + off, s.size() - off, MSG_NOSIGNAL);
                if (n <= 0) return false;
                off += (size_t)n;
            }
            return true;
        }
        /* one line without '\n'; false on timeout / EOF */
        bool read_line(std::string *line, int timeout_ms = 4000) {
            for (;;) {
                size_t nl = buf.find('\n');
                if (nl != std::string::npos) {
                    *line = buf.substr(0, nl);
                    buf.erase(0, nl + 1);
                    if (!line->empty() && line->back() == '\r') line->pop_back();
                    return true;
                }
                pollfd p = {fd, POLLIN, 0};
                if (::poll(&p, 1, timeout_ms) <= 0) return false;
                char tmp[4096];
                ssize_t n = ::recv(fd, tmp, sizeof tmp, 0);
                if (n <= 0) return false;
                buf.append(tmp, (size_t)n);
            }
        }
        /* single-line command -> its reply */
        bool call(const std::string &cmd, std::string *reply) {
            return write_all(cmd + "\n") && read_line(reply);
        }
    };

    void set_status_locked(const std::string &s) {
        status_ = s;
        rev_.fetch_add(1);
    }
    void finish(State st, const std::string &msg) {
        std::lock_guard<std::mutex> lk(mx_);
        set_status_locked(msg);
        state_.store(st);
    }
    static std::string note_line(const ClipNote &n) {
        char b[96];
        std::snprintf(b, sizeof b, "%d %lld %d %lld 100\n", n.note, n.tick, n.vel, n.len);
        return b;
    }

    void run() {
        for (;;) {
            std::vector<Part> parts;
            long long len = 0;
            {
                std::unique_lock<std::mutex> lk(mx_);
                cv_.wait(lk, [this] { return quit_ || pending_; });
                if (quit_) return;
                parts.swap(job_parts_);
                len = job_len_;
                pending_ = false;
            }
            do_job(parts, len);
        }
    }

    /* SET_LEN + REPLACE (+ WRITE_BATCH) of one part; false (and finish(FAILED)) on an error */
    bool write_part(Conn &c, int col, int row, long long len, const char *ep, std::vector<ClipNote> &notes,
                    long long *added) {
        std::string r;
        char cmd[160];
        std::snprintf(cmd, sizeof cmd, "SET_LEN %d %d %lld%s", col, row, len, ep);
        if (!c.call(cmd, &r) || r.compare(0, 2, "OK")) { finish(FAILED, "CLIP: Laenge: " + r); return false; }

        std::sort(notes.begin(), notes.end(), [](const ClipNote &a, const ClipNote &b) {
            return a.tick != b.tick ? a.tick < b.tick : a.note < b.note;
        });
        const size_t CHUNK = 512;
        size_t first = std::min(notes.size(), CHUNK);
        std::string msg;
        std::snprintf(cmd, sizeof cmd, "REPLACE %d %d -1 0 %lld %zu%s\n", col, row, len, first, ep);
        msg = cmd;
        for (size_t i = 0; i < first; i++) msg += note_line(notes[i]);
        if (!c.write_all(msg) || !c.read_line(&r) || r.compare(0, 2, "OK")) {
            finish(FAILED, "CLIP: Schreiben: " + r);
            return false;
        }
        *added += ifield(r, "added", (long long)first);
        for (size_t at = first; at < notes.size(); at += CHUNK) {
            size_t n = std::min(CHUNK, notes.size() - at);
            std::snprintf(cmd, sizeof cmd, "WRITE_BATCH %d %d %zu%s\n", col, row, n, ep);
            msg = cmd;
            for (size_t i = at; i < at + n; i++) msg += note_line(notes[i]);
            if (!c.write_all(msg) || !c.read_line(&r) || r.compare(0, 2, "OK")) {
                finish(FAILED, "CLIP: Schreiben: " + r);
                return false;
            }
            *added += ifield(r, "written", (long long)n);
        }
        return true;
    }

    void do_job(std::vector<Part> &parts, long long len) {
        Conn c;
        if (!c.open()) { finish(FAILED, "CLIP: Clip Bridge nicht installiert"); return; }
        std::string r;
        if (!c.call("HELLO", &r)) { finish(FAILED, "CLIP: keine Antwort"); return; }
        Hello h = parse_hello(r);
        if (!h.ok) { finish(FAILED, "CLIP: " + r); return; }
        if (!h.ready) { finish(FAILED, "CLIP: kein Projekt geladen"); return; }
        if (h.seq_mode || h.sel_row < 1 || h.sel_col < 0) {
            finish(FAILED, "CLIP: bitte einen Clip in der Matrix waehlen");
            return;
        }
        const int col = h.sel_col, row = h.sel_row;

        /* every target track must exist and hold notes */
        if (!c.write_all("TRACKS\n")) { finish(FAILED, "CLIP: Verbindung verloren"); return; }
        std::vector<std::string> types;
        for (;;) {
            if (!c.read_line(&r)) { finish(FAILED, "CLIP: keine Antwort (TRACKS)"); return; }
            if (r.compare(0, 3, "END") == 0) break;
            if (r.compare(0, 4, "ERR ") == 0) { finish(FAILED, "CLIP: " + r.substr(4)); return; }
            const long long tc = ifield(r, "col", -1);
            if (tc < 0 || tc > 4096) continue;
            if ((size_t)tc >= types.size()) types.resize((size_t)tc + 1);
            field(r, "type", &types[(size_t)tc]);
        }
        int maxoff = 0;
        for (const Part &p : parts) maxoff = std::max(maxoff, p.col_off);
        for (const Part &p : parts) {
            const int tc = col + p.col_off;
            if (p.col_off > 0 && (size_t)tc >= types.size()) {
                char b[64];
                std::snprintf(b, sizeof b, "CLIP: zu wenig Spuren (brauche %d ab Spur %d)", maxoff + 1, col + 1);
                finish(FAILED, b);
                return;
            }
            if ((size_t)tc < types.size() && types[(size_t)tc] == "audio") {
                finish(FAILED, "CLIP: " + where(tc, row) + " ist eine Audiospur");
                return;
            }
        }

        char ep[32];
        std::snprintf(ep, sizeof ep, " if_epoch=%u", h.epoch);
        long long added = 0;
        for (Part &p : parts)
            if (!write_part(c, col + p.col_off, row, len, ep, p.notes, &added)) return;
        char done[96];
        if (parts.size() == 1 && parts[0].col_off == 0)
            std::snprintf(done, sizeof done, "CLIP: %s - %lld Noten, %lld Takt%s", where(col, row).c_str(), added,
                          len / 3840, len / 3840 == 1 ? "" : "e");
        else
            std::snprintf(done, sizeof done, "CLIP: Spur %d-%d / Clip %d - %lld Noten, %lld Takt%s", col + 1,
                          col + maxoff + 1, row, added, len / 3840, len / 3840 == 1 ? "" : "e");
        finish(DONE, done);
    }

    mutable std::mutex mx_;
    std::condition_variable cv_;
    std::thread worker_;
    bool quit_ = false, pending_ = false;
    std::vector<Part> job_parts_;
    long long job_len_ = 0;
    std::atomic<int> state_{IDLE};
    std::atomic<unsigned> rev_{0};
    std::string status_ = "CLIP: bereit";
};
