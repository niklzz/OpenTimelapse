#pragma once
// Auto exposure during a run: hold the brightness of the first frames, one 1/3-EV notch per frame at most.
// Scene gets darker: longer shutter first, then ISO; brighter: ISO down first, then shorter. Pure, no camera here:
// the caller measures each frame (median, sRGB 0..1) and applies what comes back.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

struct Exposure { double t; int iso; };

struct Ae {                    // kept in NVS with the run, so a reboot does not lose the reference
    float smin, smax;          // shutter limits, s
    int32_t imin, imax;        // ISO limits
    float ref = 0;             // log2 linear brightness to hold (mean of the first REF_FRAMES frames)
    float err = 0;             // smoothed error, EV; > 0 = frames too dark
    int32_t seen = 0;          // frames measured so far
};

namespace ae {
const int REF_FRAMES = 3;
const double DEADBAND = 0.25;  // EV; more than half a notch, or it hunts between two notches
const double SMOOTH = 0.4;     // weight of the newest frame (cars, planes, a cloud passing)

// 1/3-stop shutter series, long to short (the camera's own list differs only in rounding)
inline const std::vector<double>& shutters() {
    static const std::vector<double> s = {30, 25, 20, 15, 13, 10, 8, 6, 5, 4, 3.2, 2.5, 2, 1.6, 1.3, 1, 0.8, 0.6, 0.5,
        0.4, 1 / 3., 1 / 4., 1 / 5., 1 / 6., 1 / 8., 1 / 10., 1 / 13., 1 / 15., 1 / 20., 1 / 25., 1 / 30., 1 / 40., 1 / 50.,
        1 / 60., 1 / 80., 1 / 100., 1 / 125., 1 / 160., 1 / 200., 1 / 250., 1 / 320., 1 / 400., 1 / 500., 1 / 640.,
        1 / 800., 1 / 1000., 1 / 1250., 1 / 1600., 1 / 2000., 1 / 2500., 1 / 3200., 1 / 4000.};
    return s;
}

inline double lin(double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); }  // sRGB -> linear

template <class T> size_t nearest(const std::vector<T>& v, double x) {
    size_t b = 0;
    for (size_t i = 1; i < v.size(); i++)
        if (std::fabs(std::log(v[i] / x)) < std::fabs(std::log(v[b] / x))) b = i;
    return b;
}

// median: sRGB 0..1 of the frame just taken with `cur`. isos: what the camera offers, ascending.
inline Exposure step(Ae& a, double median, Exposure cur, std::vector<int> isos) {
    isos.erase(std::remove_if(isos.begin(), isos.end(), [](int i) { return i <= 0; }), isos.end());  // no Auto
    std::sort(isos.begin(), isos.end());
    double y = std::log2(std::max(lin(std::clamp(median, 0.0, 1.0)), 1e-4));
    if (a.seen < REF_FRAMES) {
        a.ref = (a.ref * a.seen + y) / (a.seen + 1);
        a.seen++;
        return cur;
    }
    a.seen++;
    double e = std::clamp(a.ref - y, -3.0, 3.0);
    if (median > 0.98) e = std::min(e, -1.0);  // clipped: the real error is bigger than it measures
    if (median < 0.02) e = std::max(e, 1.0);
    a.err = float(a.err * (1 - SMOOTH) + e * SMOOTH);
    if (std::fabs(a.err) < DEADBAND || isos.empty()) return cur;

    const auto& S = shutters();  // index up = shorter
    size_t si = nearest(S, cur.t), ii = nearest(isos, cur.iso);
    Exposure n = cur;
    if (a.err > 0) {  // brighter: longer shutter first (cleaner), then ISO
        if (si > 0 && S[si - 1] <= a.smax * 1.001) n.t = S[si - 1];
        else if (ii + 1 < isos.size() && isos[ii + 1] <= a.imax) n.iso = isos[ii + 1];
    } else {  // darker: drop the ISO first, then shorten
        if (ii > 0 && isos[ii - 1] >= a.imin) n.iso = isos[ii - 1];
        else if (si + 1 < S.size() && S[si + 1] >= a.smin * 0.999) n.t = S[si + 1];
    }
    a.err -= float(std::log2(n.t * n.iso / (cur.t * cur.iso)));  // the step already answers that much of the error
    return n;
}
}  // namespace ae
