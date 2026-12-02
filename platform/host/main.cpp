// Host (macOS/Linux) CLI: drive a camera through the same driver the ESP32 firmware uses.
//   lapse <camera-ip> info
//   lapse <camera-ip> iso <N|auto>
//   lapse <camera-ip> shutter <1/250|10|bulb>
//   lapse <camera-ip> capture [bulb-seconds] [-o frame.jpg]
// Pairing identity: 32 hex chars in $LAPSE_GUID_FILE (default v01_out/ptpip_guid.txt).
#include <chrono>
#include <cstdio>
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

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: lapse <camera-ip> info | iso <N|auto> | shutter <1/250|10|bulb> | capture [bulb_s] [-o file.jpg]\n");
        return 2;
    }
    const char* guid_path = getenv("LAPSE_GUID_FILE") ? getenv("LAPSE_GUID_FILE") : "v01_out/ptpip_guid.txt";
    std::array<uint8_t, 16> guid;
    if (!load_guid(guid_path, guid)) { fprintf(stderr, "no pairing GUID in %s\n", guid_path); return 2; }

    SonyCamera cam(argv[1], guid, "astrohelper");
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
