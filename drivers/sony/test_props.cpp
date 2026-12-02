// Offline check of the Sony property parser against real ZV-E10 replies (make test).
#include <cassert>
#include <cstdio>
#include <fstream>
#include <iterator>

#include "sony.h"

static std::vector<uint8_t> load(const char* path) {
    std::ifstream f(path, std::ios::binary);
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), {});
    assert(!d.empty() && "test data missing");
    return d;
}

static bool has(const std::vector<int64_t>& v, int64_t x) {
    for (auto e : v) if (e == x) return true;
    return false;
}

int main() {
    std::map<uint16_t, SonyProp> p;

    // Protocol 2.00 (asked with 0xC8): no ISO/shutter lists, only +/- steps
    auto v2 = load("drivers/sony/testdata/props_zv-e10_v2.bin");
    assert(sony_parse_props(v2, p, false));
    assert(p.size() == 80);
    assert(p[0x5007].value == 140);               // f/1.4 (Sigma 16mm)
    assert(p[0x5005].value == 2 && p[0x5005].values.size() == 15);  // WB auto, 15 choices
    assert(p[0x500E].value == 1);                 // exposure program M
    assert(p[0xD21E].value == 200 && p[0xD21E].values.empty());
    assert(p[0xD20D].value == ((1 << 16) | 25));  // 1/25 s
    assert(p[0xD249].value == 5187);              // shots left on the card

    // Protocol 3.00 (asked with 0x12C): two enum lists per property, ISO/shutter/aperture settable
    auto v3 = load("drivers/sony/testdata/props_zv-e10_v3.bin");
    assert(!sony_parse_props(v3, p, false));      // wrong format guess must be detected
    assert(sony_parse_props(v3, p, true));
    assert(p.size() == 95);
    assert(p[0x5007].value == 140 && has(p[0x5007].values, 1600));  // f/1.4 .. f/16 settable
    assert(has(p[0xD21E].values, 3200));
    assert(!p[0xD20D].values.empty());
    assert(p[0xD253].value == 2);                 // still file format RAW+JPEG (camera screen: RAW FINE)

    // truncated input must fail, not crash
    std::vector<uint8_t> cut(v3.begin(), v3.begin() + v3.size() / 2);
    assert(!sony_parse_props(cut, p, true));
    puts("sony props: ok");
}
