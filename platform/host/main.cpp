// Host (macOS/Linux) CLI: drive a camera through the same driver the ESP32 firmware uses.
//   lapse <camera-ip> info
//   lapse <camera-ip> iso <N|auto>
//   lapse <camera-ip> shutter <1/250|10|bulb>
//   lapse <camera-ip> capture [bulb-seconds] [-o frame.jpg]
//   lapse <camera-ip> interval <seconds> [--hours H] [--bulb S] [--bracket 1/2:200,1/30:100] [-d dir]
//       shoot every N s (start to start), save frames + log.csv, reconnect on errors; Ctrl-C stops cleanly.
//       --bracket: several shutter:ISO exposures per slot (scene brightness over a whole night for later tuning)
// Pairing identity: 32 hex chars in $LAPSE_GUID_FILE (default v01_out/ptpip_guid.txt).
#include <chrono>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <thread>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>

#include "sony/sony.h"

static bool load_guid(const char* path, std::array<uint8_t, 16>& g) {
    std::ifstream f(path);
    std::string hex;
    if (!(f >> hex) || hex.size() != 32) return false;
    for (int i = 0; i < 16; i++) g[i] = uint8_t(std::stoul(hex.substr(2 * i, 2), nullptr, 16));
    return true;
}

static double parse_shutter(const char* s) {
    if (!strcmp(s, "bulb")) return 0;
    if (const char* slash = strchr(s, '/')) return atof(s) / atof(slash + 1);
    return atof(s);
}

static void print_state(const CameraState& s) {
    printf("program   %s\n", s.manual_mode ? "M" : "not M");
    printf("shutter   %s\n", s.shutter_s == 0 ? "Bulb" : s.shutter_s >= 0.3 ? (std::to_string(s.shutter_s) + " s").c_str()
                                                         : ("1/" + std::to_string(int(1 / s.shutter_s + 0.5))).c_str());
    printf("iso       %s\n", s.iso == 0 ? "Auto" : std::to_string(s.iso).c_str());
    printf("aperture  f/%.1f\n", s.aperture);
    printf("focus     %s\n", s.manual_focus ? "MF" : "AF");
    printf("raw       %s\n", s.raw ? "yes" : "no");
    printf("battery   %d%%\n", s.battery_pct);
    printf("shots     %ld left\n", s.shots_left);
    printf("overheat  %s\n", s.overheating ? "YES" : "no");
    printf("iso list ");
    for (int v : s.iso_values) printf(" %d", v);
    printf("\n");
}

static volatile sig_atomic_t g_stop = 0;

static std::string wall_time() {
    time_t t = time(nullptr);
    char b[32];
    strftime(b, sizeof b, "%Y-%m-%d %H:%M:%S", localtime(&t));
    return b;
}

// Long unattended session: one connection, reconnect on failure, every frame logged.
// ponytail: fixed exposure, no analysis -- this is the data-collection / stability run; core/ will drive exposure
static int run_interval(SonyCamera& cam, int argc, char** argv) {
    double interval = atof(argv[3]), hours = 8, bulb = 0;
    std::string dir = "frames";
    std::vector<std::pair<double, int>> bracket;  // shutter s, ISO; empty = keep camera settings
    for (int i = 4; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--hours")) hours = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "--bulb")) bulb = atof(argv[i + 1]);
        else if (!strcmp(argv[i], "-d")) dir = argv[i + 1];
        else if (!strcmp(argv[i], "--bracket")) {
            std::string list = argv[i + 1];
            for (size_t a = 0; a < list.size();) {
                size_t b = list.find(',', a);
                std::string item = list.substr(a, b == std::string::npos ? std::string::npos : b - a);
                size_t c = item.find(':');
                if (c == std::string::npos) { fprintf(stderr, "bad bracket item %s\n", item.c_str()); return 2; }
                bracket.push_back({parse_shutter(item.substr(0, c).c_str()), atoi(item.c_str() + c + 1)});
                if (b == std::string::npos) break;
                a = b + 1;
            }
        }
    }
    if (interval <= 0) { fprintf(stderr, "interval must be > 0\n"); return 2; }
    std::string mk = "mkdir -p '" + dir + "'";
    if (system(mk.c_str()) != 0) return 2;
    FILE* log = fopen((dir + "/log.csv").c_str(), "a");
    if (!log) { perror("log.csv"); return 2; }
    fprintf(log, "n,b,time,ok,ms,bytes,shutter_s,iso,shots_left,overheat,error\n");
    signal(SIGINT, [](int) { g_stop = 1; });
    signal(SIGTERM, [](int) { g_stop = 1; });

    using clk = std::chrono::steady_clock;
    auto start = clk::now(), end = start + std::chrono::seconds(long(hours * 3600));
    bool connected = false;
    int n = 0, fails = 0, reconnects = 0;
    for (long slot = 0; !g_stop && clk::now() < end; slot++) {
        auto due = start + std::chrono::milliseconds(long(slot * interval * 1000));
        if (due < clk::now() - std::chrono::milliseconds(long(interval * 1000))) continue;  // overran: skip slot
        while (!g_stop && clk::now() < due) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (g_stop) break;

        if (!connected) {
            connected = cam.connect();
            if (!connected) {
                fprintf(log, "%d,,%s,0,0,0,,,,,\"connect: %s\"\n", n, wall_time().c_str(), cam.error().c_str());
                fflush(log);
                fails++;
                continue;  // try again next slot
            }
            if (slot) reconnects++;
            CameraState st;
            if (cam.read(st) && !st.manual_focus)
                printf("\nWARNING: camera is in AF -- in the dark it won't fire. Switch to MF.\n");
        }
        bool ok = true;
        size_t shots = bracket.empty() ? 1 : bracket.size();
        for (size_t b = 0; b < shots && ok && !g_stop; b++) {
            auto t0 = clk::now();
            Frame fr;
            CameraState st;
            if (!bracket.empty())
                ok = cam.set_shutter(bracket[b].first) && cam.set_iso(bracket[b].second);
            ok = ok && cam.capture(bulb, &fr) && cam.read(st);
            long ms = (long)std::chrono::duration_cast<std::chrono::milliseconds>(clk::now() - t0).count();
            if (ok && !fr.jpeg.empty()) {
                char name[64];
                snprintf(name, sizeof name, "/frame_%05d_b%zu.jpg", n, b);
                std::ofstream(dir + name, std::ios::binary).write((const char*)fr.jpeg.data(), fr.jpeg.size());
            }
            fprintf(log, "%d,%zu,%s,%d,%ld,%zu,%g,%d,%ld,%d,\"%s\"\n", n, b, wall_time().c_str(), ok, ms,
                    fr.jpeg.size(), st.shutter_s, st.iso, st.shots_left, st.overheating, ok ? "" : cam.error().c_str());
            fflush(log);
            printf("\r%s slot %d shot %zu %s %ldms  fails %d reconnects %d   ", wall_time().c_str(), n, b,
                   ok ? "ok " : "ERR", ms, fails, reconnects);
            fflush(stdout);
        }
        n++;
        if (!ok) {  // drop the session; the camera may need a fresh one
            fails++;
            cam.disconnect();
            connected = false;
        }
    }
    cam.disconnect();
    fclose(log);
    printf("\nstopped: %d frames, %d failures, %d reconnects; log %s/log.csv\n", n, fails, reconnects, dir.c_str());
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: lapse <camera-ip> info | iso <N|auto> | shutter <1/250|10|bulb> | capture [bulb_s] [-o file.jpg]\n"
                        "       lapse <camera-ip> interval <seconds> [--hours H] [--bulb S] [-d dir]\n");
        return 2;
    }
    const char* guid_path = getenv("LAPSE_GUID_FILE") ? getenv("LAPSE_GUID_FILE") : "v01_out/ptpip_guid.txt";
    std::array<uint8_t, 16> guid;
    if (!load_guid(guid_path, guid)) { fprintf(stderr, "no pairing GUID in %s\n", guid_path); return 2; }

    SonyCamera cam(argv[1], guid, "astrohelper");
    if (!strcmp(argv[2], "interval") && argc > 3) return run_interval(cam, argc, argv);
    auto t0 = std::chrono::steady_clock::now();
    auto ms = [&] { return (long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count(); };
    if (!cam.connect()) { fprintf(stderr, "error: %s\n", cam.error().c_str()); return 1; }
    printf("connected in %ld ms, Sony protocol 0x%x\n", ms(), cam.protocol());

    std::string cmd = argv[2];
    bool ok = true;
    CameraState s;
    if (cmd == "info") {
        ok = cam.read(s);
        if (ok) print_state(s);
    } else if (cmd == "iso" && argc > 3) {
        ok = cam.set_iso(strcmp(argv[3], "auto") ? atoi(argv[3]) : 0);
    } else if (cmd == "shutter" && argc > 3) {
        ok = cam.set_shutter(parse_shutter(argv[3]));
    } else if (cmd == "capture") {
        double bulb = 0;
        const char* outp = nullptr;
        for (int i = 3; i < argc; i++) {
            if (!strcmp(argv[i], "-o") && i + 1 < argc) outp = argv[++i];
            else bulb = atof(argv[i]);
        }
        Frame fr;
        ok = cam.capture(bulb, &fr);
        if (ok) printf("frame: %zu bytes JPEG\n", fr.jpeg.size());
        if (ok && outp && !fr.jpeg.empty()) std::ofstream(outp, std::ios::binary).write((const char*)fr.jpeg.data(), fr.jpeg.size());
    } else {
        fprintf(stderr, "unknown command\n");
        ok = false;
    }
    if (ok && cmd != "info" && cam.read(s)) print_state(s);
    if (!ok) fprintf(stderr, "error: %s\n", cam.error().c_str());
    printf("done in %ld ms\n", ms());
    cam.disconnect();
    return ok ? 0 : 1;
}
