/* fake_bridge.h - test only: a fake mpc-clip-bridge for the host tests of the lunarscraper sequencer plugins.
 * Serves HELLO / TRACKS / SET_LEN / REPLACE / WRITE_BATCH on a Unix socket (point MPC_EXT_SOCK at it) and records
 * what it got: the command lines (cmds) and every note line with the column it was written to (notes, note_col).
 * Copied unchanged next to clipbridge.h in each plugin repo. */
#pragma once
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

struct FakeBridge {
    std::string path;
    int fd = -1;
    std::thread th;
    std::atomic<bool> stop{false};
    int sel_row = 3, sel_col = 2;
    /* TRACKS reply; default: col 0 audio, cols 1..8 plugin/drum tracks */
    std::string tracks = "TRACK col=0 type=audio name=\"Loop\" plugin=\"\"\n"
                         "TRACK col=1 type=plugin name=\"T2\" plugin=\"\"\nTRACK col=2 type=drum name=\"Kit\" plugin=\"\"\n"
                         "TRACK col=3 type=plugin name=\"T4\" plugin=\"\"\nTRACK col=4 type=plugin name=\"T5\" plugin=\"\"\n"
                         "TRACK col=5 type=plugin name=\"T6\" plugin=\"\"\nTRACK col=6 type=plugin name=\"T7\" plugin=\"\"\n"
                         "TRACK col=7 type=plugin name=\"T8\" plugin=\"\"\nTRACK col=8 type=midi name=\"T9\" plugin=\"\"\n"
                         "END count=9\n";
    std::vector<std::string> cmds;   /* header lines */
    std::vector<std::string> notes;  /* note lines of REPLACE/WRITE_BATCH: "note tick vel len prob" */
    std::vector<int> note_col;       /* the column each note line went to */
    std::mutex mx;

    void start(const char *p) {
        path = p;
        unlink(p);
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un a;
        std::memset(&a, 0, sizeof a);
        a.sun_family = AF_UNIX;
        std::snprintf(a.sun_path, sizeof a.sun_path, "%s", p);
        bind(fd, (sockaddr *)&a, sizeof a);
        listen(fd, 4);
        th = std::thread([this] { serve(); });
    }
    void clear() {
        std::lock_guard<std::mutex> lk(mx);
        cmds.clear();
        notes.clear();
        note_col.clear();
    }
    size_t count(const char *prefix) {
        std::lock_guard<std::mutex> lk(mx);
        size_t n = 0;
        for (auto &c : cmds) n += !c.compare(0, std::strlen(prefix), prefix);
        return n;
    }
    static bool rd(int c, std::string &buf, std::string *line) {
        for (;;) {
            size_t nl = buf.find('\n');
            if (nl != std::string::npos) {
                *line = buf.substr(0, nl);
                buf.erase(0, nl + 1);
                return true;
            }
            char t[4096];
            ssize_t n = recv(c, t, sizeof t, 0);
            if (n <= 0) return false;
            buf.append(t, (size_t)n);
        }
    }
    void serve() {
        while (!stop) {
            int c = accept(fd, nullptr, nullptr);
            if (c < 0) return;
            std::string buf, l;
            while (rd(c, buf, &l)) {
                std::string out;
                { std::lock_guard<std::mutex> lk(mx); cmds.push_back(l); }
                if (l == "HELLO") {
                    char b[200];
                    std::snprintf(b, sizeof b,
                                  "OK proto=2 fw=3.10.1.12 caps=x epoch=5 rev=1 ready=1 cols=9 rows=9 sel_col=%d sel_row=%d seq_mode=0\n",
                                  sel_col, sel_row);
                    out = b;
                } else if (l == "TRACKS") {
                    out = tracks;
                } else if (!l.compare(0, 8, "SET_LEN ")) {
                    long long n = 0;
                    std::sscanf(l.c_str(), "SET_LEN %*d %*d %lld", &n);
                    out = "OK len=" + std::to_string(n) + "\n";
                } else if (!l.compare(0, 8, "REPLACE ") || !l.compare(0, 12, "WRITE_BATCH ")) {
                    int n = 0, col = -1;
                    const bool rep = l[0] == 'R';
                    if (rep) std::sscanf(l.c_str(), "REPLACE %d %*d %*d %*d %*d %d", &col, &n);
                    else std::sscanf(l.c_str(), "WRITE_BATCH %d %*d %d", &col, &n);
                    std::string nl;
                    for (int i = 0; i < n && rd(c, buf, &nl); i++) {
                        std::lock_guard<std::mutex> lk(mx);
                        notes.push_back(nl);
                        note_col.push_back(col);
                    }
                    out = (rep ? "OK removed=0 added=" : "OK written=") + std::to_string(n) + "\n";
                } else {
                    out = "ERR unknown command\n";
                }
                send(c, out.data(), out.size(), MSG_NOSIGNAL);
            }
            close(c);
        }
    }
    void finish() {
        stop = true;
        shutdown(fd, SHUT_RDWR);
        close(fd);
        if (th.joinable()) th.join();
        unlink(path.c_str());
    }
};
