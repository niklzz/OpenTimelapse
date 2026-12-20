// Auto exposure on a simulated scene: scene light in EV, the frame median follows t * ISO.
#undef NDEBUG
#include <cassert>
#include <cstdio>

#include "exposure.h"

static const std::vector<int> ISOS = {100, 125, 160, 200, 250, 320, 400, 500, 640, 800, 1000, 1250, 1600, 2000, 2500,
                                      3200, 4000, 5000, 6400};

static double srgb(double l) { return l <= 0.0031308 ? l * 12.92 : 1.055 * std::pow(l, 1 / 2.4) - 0.055; }
// median of a frame: scene light (EV, 0 = a mid frame at 1 s ISO 100) times exposure
static double shot(double scene, Exposure e) { return srgb(std::min(1.0, 0.18 * std::exp2(scene) * e.t * e.iso / 100)); }
static double ev(Exposure e) { return std::log2(e.t * e.iso); }

// runs frames over a scene curve; returns the worst brightness error (EV) after the reference is set
template <class F> static double run(Ae& a, Exposure& e, int frames, F scene, int* changes = nullptr) {
    double ref = 0, worst = 0;
    for (int i = 0; i < frames; i++) {
        double m = shot(scene(i), e);
        Exposure n = ae::step(a, m, e, ISOS);
        if (changes && (n.t != e.t || n.iso != e.iso)) ++*changes;
        if (i == ae::REF_FRAMES - 1) ref = scene(i) + ev(e);
        if (i >= ae::REF_FRAMES) worst = std::max(worst, std::fabs(scene(i) + ev(e) - ref));
        assert(n.t >= a.smin * 0.999 || n.t == e.t);  // never steps outside the limits
        assert(n.iso <= a.imax || n.iso == e.iso);
        e = n;
    }
    return worst;
}

int main() {
    {  // steady night with measurement noise: no flicker at all
        Ae a{0.5, 8, 100, 1600};
        Exposure e{2.5, 1600};
        int changes = 0;
        run(a, e, 500, [](int i) { return -4.0 + 0.08 * ((i * 7919) % 5 - 2) / 2; }, &changes);
        assert(changes == 0);
    }
    {  // dawn: +8 EV over 600 frames (decision 002: peak 0.13 EV/min; at 5 s that is 0.011 EV per frame)
        Ae a{1 / 4000., 8, 100, 1600};
        Exposure e{2.5, 1600};
        double worst = run(a, e, 600, [](int i) { return -4.0 + 8.0 * i / 600; });
        std::printf("dawn: worst error %.2f EV, ends at %g s ISO %d\n", worst, e.t, e.iso);
        assert(worst < 0.6);
        assert(e.iso == 100);  // ISO went down first, all the way
    }
    {  // dusk: the shutter grows to its limit, then the ISO, then it stops at both limits
        Ae a{1 / 4000., 8, 100, 1600};
        Exposure e{1 / 100., 100};
        run(a, e, 1500, [](int i) { return 4.0 - 14.0 * std::min(i, 900) / 900; });
        assert(e.t == 8 && e.iso == 1600);
    }
    {  // a white (clipped) frame still steps down
        Ae a{1 / 4000., 8, 100, 1600};
        a.seen = ae::REF_FRAMES;
        a.ref = std::log2(0.18);
        Exposure e{2.5, 400}, n = ae::step(a, 1.0, e, ISOS);
        n = ae::step(a, 1.0, n, ISOS);
        assert(ev(n) < ev(e));
    }
    std::printf("exposure: ok\n");
}
