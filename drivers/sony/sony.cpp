#include "sony.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <thread>

namespace {
// Sony SDIO operations
enum : uint16_t {
    OP_GET_DEVICE_INFO = 0x1001, OP_GET_OBJECT_INFO = 0x1008, OP_GET_OBJECT = 0x1009,
    OP_SDIO_CONNECT = 0x9201, OP_GET_EXT_DEVICE_INFO = 0x9202,
    OP_SET_VALUE = 0x9205,    // absolute value (protocol 3.00 cameras)
    OP_CONTROL = 0x9207,      // buttons and +/- steps
    OP_GET_ALL_PROPS = 0x9209,
};
// Properties (codes match libgphoto2 and the gphoto2 --summary of a ZV-E10)
enum : uint16_t {
    P_COMPRESSION = 0x5004, P_FNUMBER = 0x5007, P_FOCUS_MODE = 0x500A, P_PROGRAM = 0x500E,
    P_SHUTTER = 0xD20D, P_OBJECTS = 0xD215, P_BATTERY = 0xD218, P_ISO = 0xD21E,
    P_SHOTS_LEFT = 0xD249, P_OVERHEAT = 0xD251, P_FILE_FORMAT = 0xD253, P_PRIORITY = 0xD25A,
    P_HALF_PRESS = 0xD2C1, P_RELEASE = 0xD2C2,
    P_SAVE_DEST = 0xD222,     // 0x01 PC only, 0x10 card only, 0x11 PC + card (libgphoto2 "capturetarget")
    P_PC_IMAGE_SIZE = 0xD268, // 1 original, 2 = 2M
    P_WB = 0x5005,            // 2 auto, 4 daylight, 0x8012 color temperature, ...
    P_MAGNIFIER = 0xD254,     // focus magnifier, see live_view()
};
const int64_t WB_AUTO = 2, WB_DAYLIGHT = 4;
// Sony SDIO protocol: 0xC8 = "before 2020" (+/- steps only), 0x12C = "2020 and later" (absolute values)
const uint32_t SONY_PROTOCOL_3 = 0x12C;
// libgphoto2: ZV-E10, ZV-1, A7R4... ignore the shutter for ~3 s after the session opens
const int STARTUP_MS = 3000;
const uint32_t CAPTURED_OBJECT = 0xFFFFC001;
const uint32_t LIVE_VIEW = 0xFFFFC002;  // 1024x680 JPEG after a Sony header
const uint32_t ISO_AUTO = 0xFFFFFF;
const uint16_t FORMAT_JPEG = 0x3801;

void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
long long now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// shutter property: (numerator << 16) | denominator, 0 = Bulb
double shutter_seconds(int64_t v) {
    if (v == 0) return INFINITY;
    uint32_t den = v & 0xFFFF;
    return den ? double((v >> 16) & 0xFFFF) / den : -1;
}
// ISO property: ISO number, high byte = multi-frame NR flags, 0xFFFFFF = Auto (sorts below everything)
double iso_value(int64_t v) {
    uint32_t n = v & 0xFFFFFF;
    return n == ISO_AUTO ? 0 : n;
}
bool same_exposure(double a, double b) {
    if (std::isinf(a) || std::isinf(b)) return std::isinf(a) && std::isinf(b);
    return std::fabs(a - b) <= 0.03 * b;
}

int type_size(uint16_t t) {
    switch (t & 0x0FFF) {
        case 1: case 2: return 1;
        case 3: case 4: return 2;
        case 5: case 6: return 4;
        case 7: case 8: return 8;
        case 9: case 10: return 16;
    }
    return -1;
}

// Reads one value of PTP type t at d[i]. Integers go to v, strings to s.
bool read_value(const std::vector<uint8_t>& d, size_t& i, uint16_t t, int64_t& v, std::string& s) {
    if (t == 0xFFFF) {  // PTP string: u8 char count incl. NUL, UTF-16LE
        if (i >= d.size()) return false;
        size_t n = d[i++];
        if (i + 2 * n > d.size()) return false;
        s.clear();
        for (size_t k = 0; k + 1 < n; k++) s += char(d[i + 2 * k]);  // ASCII is enough here
        i += 2 * n;
        return true;
    }
    if (t & 0x4000) {  // array: u32 count + elements, not needed -> skip
        int es = type_size(t);
        if (es < 0 || i + 4 > d.size()) return false;
        uint32_t n;
        memcpy(&n, &d[i], 4);
        i += 4 + size_t(n) * es;
        return i <= d.size();
    }
    int sz = type_size(t);
    if (sz < 0 || i + sz > d.size()) return false;
    uint64_t u = 0;
    memcpy(&u, &d[i], sz > 8 ? 8 : sz);
    i += sz;
    bool is_signed = (t & 1) && t <= 7;
    if (is_signed && sz < 8 && (u >> (8 * sz - 1)) & 1) u |= ~0ULL << (8 * sz);  // sign-extend
    v = int64_t(u);
    return true;
}
}  // namespace

bool sony_parse_props(const std::vector<uint8_t>& d, std::map<uint16_t, SonyProp>& out, bool protocol3) {
    // count (u64), then per property: code u16, type u16, get/set u8, is-enabled u8,
    // factory default, current value, form flag u8 (1 range: min max step, 2 enum: u16 n + values).
    // Protocol 3.00 enums carry two lists: all supported values, then the ones settable right now.
    if (d.size() < 8) return false;
    uint32_t count;
    memcpy(&count, d.data(), 4);
    size_t i = 8;
    out.clear();
    for (uint32_t n = 0; n < count; n++) {
        if (i + 6 > d.size()) return false;
        uint16_t code, type;
        memcpy(&code, &d[i], 2);
        memcpy(&type, &d[i + 2], 2);
        SonyProp p;
        p.type = type;
        p.writable = d[i + 4] == 1;
        i += 6;
        int64_t v;
        std::string s;
        if (!read_value(d, i, type, v, s)) return false;           // factory default
        if (!read_value(d, i, type, p.value, p.text)) return false;  // current
        if (i >= d.size()) return false;
        uint8_t form = d[i++];
        if (form == 1) {
            for (int k = 0; k < 3; k++) if (!read_value(d, i, type, v, s)) return false;
        } else if (form == 2) {
            if (i + 2 > d.size()) return false;
            uint16_t m;
            memcpy(&m, &d[i], 2);
            i += 2;
            for (uint16_t k = 0; k < m; k++) {
                if (!read_value(d, i, type, v, s)) return false;
                p.values.push_back(v);
            }
            if (protocol3) {  // keep the settable list
                if (i + 2 > d.size()) return false;
                memcpy(&m, &d[i], 2);
                i += 2;
                p.values.clear();
                for (uint16_t k = 0; k < m; k++) {
                    if (!read_value(d, i, type, v, s)) return false;
                    p.values.push_back(v);
                }
            }
        }
        out[code] = std::move(p);
    }
    return i == d.size();  // every byte accounted for, or the format guess is wrong
}

bool SonyCamera::fail(const std::string& what) {
    error_ = what;
    if (!ptp_.error.empty()) error_ += ": " + ptp_.error;
    return false;
}

bool SonyCamera::connect() {
    error_.clear();
    if (!ptp_.open(ip_, guid_.data(), name_)) return fail("connect");
    std::vector<uint8_t> info;
    // Sony "SDIO connect" handshake, same order as libgphoto2 (fixup_cached_deviceinfo)
    bool ok = ptp_.op(OP_GET_DEVICE_INFO, {}, nullptr, &info) == 0x2001 &&
              ptp_.op(OP_SDIO_CONNECT, {1, 0, 0}, nullptr, &info) == 0x2001 &&
              ptp_.op(OP_SDIO_CONNECT, {2, 0, 0}, nullptr, &info) == 0x2001;
    // Ask for protocol 3.00; older cameras answer with their own version. Retry while the reply is empty.
    for (int tries = 0; ok && tries < 20; tries++) {
        ok = ptp_.op(OP_GET_EXT_DEVICE_INFO, {SONY_PROTOCOL_3, 1}, nullptr, &info) == 0x2001;
        if (info.size() >= 2) break;
    }
    if (ok) protocol_ = info.size() >= 2 ? (info[0] | info[1] << 8) : 0;
    ok = ok && ptp_.op(OP_SDIO_CONNECT, {3, 0, 0}, nullptr, &info) == 0x2001;
    if (!ok) { disconnect(); return fail("Sony handshake"); }
    control(OP_SET_VALUE, P_PRIORITY, 1, 1);  // remote app has priority over camera controls
    // Not sent: libgphoto2's PTP/IP 0x9280/0x9281 init -- the ZV-E10 hangs on it (tested 2026-12-03).
    connected_at_ = now_ms();
    return refresh() && prepare();
}

// A timelapse needs still-photo M and MF (in AF the camera won't fire when focus can't lock),
// RAW+JPEG on the card and a small 2M JPEG for us (an original JPEG does not fit the box's memory).
// The ZV-E10 has no mode dial: movie, S&Q and auto are just values of the program property.
bool SonyCamera::prepare() {
    const struct { uint16_t code; int64_t want; const char* what; } need[] = {
        {P_PROGRAM, 1, "exposure mode M"},  // set first: movie mode has its own focus settings
        {P_FOCUS_MODE, 1, "manual focus"},
        {P_FILE_FORMAT, 2, "RAW+JPEG"},  // 0xD253: 1 RAW, 2 RAW+JPEG, 3 JPEG (libgphoto2)
        {P_SAVE_DEST, 0x11, "saving to PC + camera"},
        {P_PC_IMAGE_SIZE, 2, "2M image size for PC"},
    };
    for (auto& n : need) {
        if (prop(n.code) == n.want) continue;
        auto* list = choices(n.code);
        if (list && std::find(list->begin(), list->end(), n.want) == list->end()) {
            char b[80];
            snprintf(b, sizeof b, "camera does not offer %s now (current 0x%llX)", n.what, (long long)prop(n.code));
            return fail(b);
        }
        if (!set_absolute(n.code, n.want, n.what)) return false;
    }
    // Auto white balance changes colour from frame to frame (flicker in the video): fix it, but keep a WB
    // the user picked on purpose. RAW keeps the choice open anyway.
    if (prop(P_WB) == WB_AUTO) {
        auto* list = choices(P_WB);
        if (list && std::find(list->begin(), list->end(), WB_DAYLIGHT) != list->end() &&
            !set_absolute(P_WB, WB_DAYLIGHT, "fixed white balance"))
            return false;
    }
    return true;
}


CameraCaps SonyCamera::caps() const {
    CameraCaps c;
    c.set_iso = c.set_shutter = c.bulb = c.frame = true;
    return c;  // focus drive and clock: not available over PC Remote on ZV-E10 (tested)
}

bool SonyCamera::refresh() {
    std::vector<uint8_t> d;
    if (ptp_.op(OP_GET_ALL_PROPS, {}, nullptr, &d) != 0x2001) return fail("read properties");
    if (!sony_parse_props(d, props_, protocol_ == SONY_PROTOCOL_3)) return fail("parse properties");
    return true;
}

int64_t SonyCamera::prop(uint16_t code, int64_t fallback) const {
    auto it = props_.find(code);
    return it == props_.end() ? fallback : it->second.value;
}

bool SonyCamera::control(uint16_t op, uint16_t code, int64_t value, int size) {
    std::vector<uint8_t> d(size);
    for (int k = 0; k < size; k++) d[k] = uint8_t(uint64_t(value) >> (8 * k));
    return ptp_.op(op, {code}, &d) == 0x2001;
}

bool SonyCamera::wait_change(uint16_t code, int64_t old, int timeout_ms) {
    // Sony applies changes asynchronously (~0.2-2 s); poll until the value moves.
    for (long long end = now_ms() + timeout_ms; now_ms() < end; sleep_ms(100)) {
        if (!refresh()) return false;
        if (prop(code) != old) return true;
    }
    return false;
}

bool SonyCamera::read(CameraState& s) {
    if (!refresh()) return false;
    s = CameraState{};
    double sh = shutter_seconds(prop(P_SHUTTER));
    s.shutter_s = std::isinf(sh) ? 0 : sh;
    int64_t iso = prop(P_ISO);
    s.iso = iso < 0 ? -1 : (iso & 0xFFFFFF) == ISO_AUTO ? 0 : int(iso & 0xFFFFFF);  // high byte = NR flags
    auto it = props_.find(P_ISO);
    if (it != props_.end())
        for (int64_t v : it->second.values)
            if (v > 0 && v < 0x1000000 && v != ISO_AUTO) s.iso_values.push_back(int(v));  // plain ISO only
    int64_t f = prop(P_FNUMBER);
    s.aperture = (f > 0 && f < 0xFFFE) ? f / 100.0 : -1;
    if (auto* list = choices(P_FNUMBER))
        for (int64_t v : *list) if (v > 0 && v < 0xFFFE) s.apertures.push_back(v / 100.0);
    s.battery_pct = int(prop(P_BATTERY));
    s.shots_left = long(prop(P_SHOTS_LEFT));
    s.manual_mode = prop(P_PROGRAM) == 1;
    s.manual_focus = prop(P_FOCUS_MODE) == 1;
    // protocol 2.00: compression 0x5004 has bit 0x10 for RAW; 3.00: still file format 0xD253.
    // D253: 1 RAW, 2 RAW+JPEG, 3 JPEG
    int64_t fmt = prop(P_FILE_FORMAT, 0);
    s.raw = fmt ? (fmt == 1 || fmt == 2) : (prop(P_COMPRESSION, 0) & 0x10) != 0;
    s.overheating = prop(P_OVERHEAT, 0) > 0;
    return true;
}

bool SonyCamera::step_to(uint16_t code, double (*metric)(int64_t), double target, int& sign, const char* what) {
    // Over Wi-Fi the ZV-E10 offers no value lists for ISO/shutter, only +/- one stop per command,
    // and drops steps sent back to back: one step, wait until applied, repeat.
    bool flipped = false;
    for (int guard = 0; guard < 80; guard++) {
        if (!refresh()) return false;
        int64_t raw = prop(code);
        double cur = metric(raw);
        if (same_exposure(cur, target)) return true;
        bool up = target > cur;
        if (!control(OP_CONTROL, code, (up ? sign : -sign) & 0xFF, 1)) return fail(std::string("step ") + what);
        // ISO steps land 1.5-3 s later over Wi-Fi; a second step sent meanwhile would be applied too
        if (!wait_change(code, raw, 5000)) return fail(std::string(what) + " does not respond");
        // The new value shows up before the camera accepts the next step: a step sent right away is lost.
        sleep_ms(settle_ms_);
        double now = metric(prop(code));
        if ((now > cur) != up) {  // went the wrong way: learn the sign once
            if (flipped) return fail(std::string(what) + " steps the wrong way");
            sign = -sign;
            flipped = true;
        } else if ((up ? now > target : now < target) && !same_exposure(now, target)) {
            return fail(std::string("no such ") + what + " on this camera");
        }
    }
    return fail(std::string(what) + ": too many steps");
}

bool SonyCamera::set_absolute(uint16_t code, int64_t target, const char* what) {
    if (!refresh()) return false;
    if (prop(code) == target) return true;
    int size = type_size(props_[code].type);  // the camera wants the property's own width
    if (size <= 0) size = 4;
    // The camera sometimes drops a set right after another change (busy): resend, up to 3 times.
    for (int attempt = 0; attempt < 3; attempt++) {
        if (!control(OP_SET_VALUE, code, target, size)) return fail(std::string("set ") + what);
        for (long long end = now_ms() + 1500; now_ms() < end; sleep_ms(100)) {
            if (!refresh()) return false;
            if (prop(code) == target) return true;
        }
    }
    return fail(std::string(what) + " not applied");
}

const std::vector<int64_t>* SonyCamera::choices(uint16_t code) const {
    auto it = props_.find(code);
    return it != props_.end() && !it->second.values.empty() ? &it->second.values : nullptr;
}

bool SonyCamera::set_iso(int iso) {
    int64_t target = iso <= 0 ? ISO_AUTO : iso;
    if (auto* list = choices(P_ISO)) {  // protocol 3.00: the camera lists values, set directly
        for (int64_t v : *list) if (v == target) return set_absolute(P_ISO, target, "ISO");
        return fail("ISO " + std::to_string(iso) + " is not offered by the camera");
    }
    if (iso <= 0) return fail("Auto ISO needs protocol 3.00");
    return step_to(P_ISO, iso_value, iso, iso_sign_, "ISO");
}

bool SonyCamera::set_shutter(double seconds) {
    double target = seconds <= 0 ? INFINITY : seconds;
    if (auto* list = choices(P_SHUTTER)) {
        for (int64_t v : *list)
            if (same_exposure(shutter_seconds(v), target)) return set_absolute(P_SHUTTER, v, "shutter speed");
        return fail("no such shutter speed on this camera");
    }
    return step_to(P_SHUTTER, shutter_seconds, target, shutter_sign_, "shutter speed");
}

bool SonyCamera::set_aperture(double f) {
    auto* list = choices(P_FNUMBER);  // hundredths: f/1.4 = 140
    if (!list) return fail("the lens offers no aperture control");
    int64_t best = -1;
    for (int64_t v : *list)
        if (v > 0 && v < 0xFFFE && (best < 0 || std::fabs(v - f * 100) < std::fabs(best - f * 100))) best = v;
    if (best < 0) return fail("the lens offers no aperture control");
    return set_absolute(P_FNUMBER, best, "aperture");
}

bool SonyCamera::capture(double bulb_s, Frame* out) {
    long long since = now_ms() - connected_at_;
    if (since < STARTUP_MS) sleep_ms(int(STARTUP_MS - since));
    if (!refresh()) return false;
    double exposure = shutter_seconds(prop(P_SHUTTER));
    bool bulb = std::isinf(exposure);
    // half press -> full press -> (hold for bulb) -> release
    long long pressed = now_ms();
    if (!control(OP_CONTROL, P_HALF_PRESS, 2, 2) || !control(OP_CONTROL, P_RELEASE, 2, 2))
        return fail("press shutter");
    if (bulb) sleep_ms(int(bulb_s * 1000));
    if (!control(OP_CONTROL, P_RELEASE, 1, 2) || !control(OP_CONTROL, P_HALF_PRESS, 1, 2))
        return fail("release shutter");

    // Wait for the camera to offer the shot (bit 15 of "objects in memory").
    long long wait = 30000 + (bulb ? 0 : (long long)(exposure * 1000));
    bool ready = false;
    for (long long end = now_ms() + wait; now_ms() < end && !ready; sleep_ms(200)) {
        if (!refresh()) return false;
        ready = prop(P_OBJECTS, 0) & 0x8000;
    }
    if (!ready) return fail("no image from camera (AF could not lock? use MF)");
    if (out) out->busy_s = (now_ms() - pressed) / 1000.0;

    // Download what the camera offers (over Wi-Fi: one reduced JPEG; the card keeps the original).
    // Always drain, or the camera keeps the buffer busy.
    for (int k = 0; k < 4 && (prop(P_OBJECTS, 0) & 0x8000); k++) {
        std::vector<uint8_t> info, data;
        if (ptp_.op(OP_GET_OBJECT_INFO, {CAPTURED_OBJECT}, nullptr, &info) != 0x2001 ||
            ptp_.op(OP_GET_OBJECT, {CAPTURED_OBJECT}, nullptr, &data) != 0x2001)
            return fail("download image");
        uint16_t format = info.size() >= 6 ? uint16_t(info[4] | info[5] << 8) : 0;
        if (out && format == FORMAT_JPEG) out->jpeg = std::move(data);
        if (!refresh()) return false;
    }
    return true;
}

bool SonyCamera::live_view(std::vector<uint8_t>& jpeg, double zoom, double x, double y) {
    if (zoom > 1) {
        // Focus magnifier 0xD254: magnification x10 << 32 | centre x << 16 | y on a 640x480 grid.
        // It switches itself off 2-3 s later, so it is set again before every frame.
        int64_t m = std::lround(zoom * 10), best = m;
        if (auto* list = choices(P_MAGNIFIER))
            for (int64_t v : *list)
                if ((v >> 32) > 10 && std::llabs((v >> 32) - m) < std::llabs(best - m)) best = v >> 32;
        auto at = [](double f, int n) { return int64_t(std::lround(std::min(1.0, std::max(0.0, f)) * n)); };
        uint64_t v = uint64_t(best) << 32 | at(x, 640) << 16 | at(y, 480);
        if (!control(OP_SET_VALUE, P_MAGNIFIER, int64_t(v), 8)) return fail("focus magnifier");
        if (v != magnifier_) sleep_ms(300);  // a new area: let the camera draw it before the frame is taken
        magnifier_ = v;
    } else {
        magnifier_ = 0;  // ponytail: a magnified view lingers 2-3 s; turning it off (0xFFFFFFFF) drops the session
    }
    std::vector<uint8_t> d;
    if (ptp_.op(OP_GET_OBJECT, {LIVE_VIEW}, nullptr, &d) != 0x2001) return fail("live view");
    for (size_t i = 0; i + 1 < d.size(); i++)  // a Sony header comes first, the JPEG starts at FF D8
        if (d[i] == 0xFF && d[i + 1] == 0xD8) return jpeg.assign(d.begin() + i, d.end()), true;
    return fail("live view: no JPEG");
}
