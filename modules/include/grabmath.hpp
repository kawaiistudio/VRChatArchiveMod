#pragma once
// The arithmetic of Force Grab's aim (3.9.654), on its own so it can be run outside the game: nothing here knows
// VRChat. ForceGrabModule::Take feeds it the aim ray and each object's box; the test (scratchpad grabtest) feeds it
// scenes laid out by hand.
//
// WHAT "AIMED AT" MEANS. Until 3.9.653 the object taken was the one closest to the line of sight inside a 25-degree
// cone, 30 metres deep: a press with the crosshair on nothing still took something. Now the aim has to pass THROUGH
// the object's own box, or within a small allowance of it (a shaking hand, a pen 20 metres away). Otherwise nothing
// is aimed at, and nothing is taken.
#include <cmath>

namespace VRCA::GrabMath {

// Where a ray (origin o, unit direction d) enters a box (centre c, half-size e, grown by `grow` on every side):
// metres along the ray, 0 when the ray starts inside it, negative when it misses or the box is behind.
inline float RayBox(float const o[3], float const d[3], float const c[3], float const e[3], float grow) {
    float t0 = 0.f, t1 = 3.4e38f;
    for (int i = 0; i < 3; ++i) {
        float lo = c[i] - e[i] - grow - o[i], hi = c[i] + e[i] + grow - o[i];
        if (std::fabs(d[i]) < 1e-6f) {
            if (lo > 0.f || hi < 0.f) return -1.f;      // parallel to this pair of faces, and outside them
            continue;
        }
        float a = lo / d[i], b = hi / d[i];
        if (a > b) { float s = a; a = b; b = s; }
        if (a > t0) t0 = a;
        if (b < t1) t1 = b;
        if (t0 > t1) return -1.f;
    }
    return t0;
}

struct Aim {
    bool  aimed  = false;   // the aim passes through the object, or within the allowance
    bool  direct = false;   // through the object itself
    bool  inside = false;   // the aim STARTS inside the object's box: never aimed at (see Judge)
    float along  = 0.f;     // metres along the aim to where it meets the object (its grown box for a near miss)
    float off    = 0.f;     // degrees the aim passes off the object; 0 through it
    float size   = 0.f;     // the object's half-diagonal, in metres
};

// One object against the aim. c / e: its box (e all zero = a point at c). minHalf: the half-size the smallest object
// is given, so a pen -- or an object with no mesh at all -- can still be aimed at. slackDeg: how far off the object
// the aim may pass and still count. reach: how far the aim looks.
inline Aim Judge(float const o[3], float const d[3], float const c[3], float const e[3],
                 float reach, float slackDeg, float minHalf) {
    Aim a;
    float h[3];
    for (int i = 0; i < 3; ++i) h[i] = e[i] > minHalf ? e[i] : minHalf;
    a.size = std::sqrt(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]);

    // THE BOX YOU ARE INSIDE IS NOT AIMED AT. A moving platform, a vehicle, a room-sized prop: its box holds the
    // aim's own origin, so every aim "passes through" it -- a press with nothing under the crosshair would take
    // the platform you stand on. Being inside something is not pointing at it.
    if (std::fabs(o[0] - c[0]) <= h[0] && std::fabs(o[1] - c[1]) <= h[1] && std::fabs(o[2] - c[2]) <= h[2]) {
        a.inside = true;
        return a;
    }

    float t = RayBox(o, d, c, h, 0.f);
    if (t >= 0.f) {
        if (t > reach) return a;
        a.aimed = a.direct = true;
        a.along = t;
        return a;
    }
    float depth = (c[0] - o[0]) * d[0] + (c[1] - o[1]) * d[1] + (c[2] - o[2]) * d[2];
    if (depth <= 0.f || slackDeg <= 0.f) return a;
    float maxGrow = depth * std::tan(slackDeg * 3.14159265f / 180.f);
    t = RayBox(o, d, c, h, maxGrow);
    if (t < 0.f || t > reach) return a;
    // how far off: the smallest growth of the box the aim still meets
    float lo = 0.f, hi = maxGrow;
    for (int i = 0; i < 14; ++i) {
        float mid = (lo + hi) * 0.5f;
        if (RayBox(o, d, c, h, mid) >= 0.f) hi = mid; else lo = mid;
    }
    a.aimed = true;
    a.along = t;
    a.off = std::atan2(hi, depth) * 180.f / 3.14159265f;
    return a;
}

// Which of the judged objects is the one aimed at; -1 when none is.
//   * An object the aim passes THROUGH always wins over one it only passes near.
//   * Among those it passes through, the SMALL ones win over the big ones -- a cup on a crate, not the crate; a ball
//     on a moving platform whose box holds the whole room, not the platform -- and of the small ones (anything up
//     to one and a half times the smallest), the NEAREST: of two balls in a line, the first.
//   * Among near misses, the one the aim passes closest to, as an angle.
inline int Pick(Aim const* a, int n) {
    float smallest = -1.f;
    for (int i = 0; i < n; ++i)
        if (a[i].aimed && a[i].direct && (smallest < 0.f || a[i].size < smallest)) smallest = a[i].size;
    int best = -1;
    if (smallest >= 0.f) {
        for (int i = 0; i < n; ++i) {
            if (!a[i].aimed || !a[i].direct || a[i].size > smallest * 1.5f) continue;
            if (best < 0 || a[i].along < a[best].along) best = i;
        }
        return best;
    }
    for (int i = 0; i < n; ++i) {
        if (!a[i].aimed) continue;
        if (best < 0 || a[i].off < a[best].off) best = i;
    }
    return best;
}

// The angle, in degrees, between the aim and a point: what the journal reports when nothing was aimed at.
// 180 for a point at the origin of the aim.
inline float OffAngle(float const o[3], float const d[3], float const p[3]) {
    float v[3] = { p[0] - o[0], p[1] - o[1], p[2] - o[2] };
    float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (len < 1e-4f) return 180.f;
    float dot = (v[0] * d[0] + v[1] * d[1] + v[2] * d[2]) / len;
    if (dot > 1.f) dot = 1.f;
    if (dot < -1.f) dot = -1.f;
    return std::acos(dot) * 180.f / 3.14159265f;
}

// Two boxes made one (centre / half-size, in place in c / e): an object built of several meshes is aimed at as a whole.
inline void Union(float c[3], float e[3], float const c2[3], float const e2[3]) {
    for (int i = 0; i < 3; ++i) {
        float lo = (c[i] - e[i]) < (c2[i] - e2[i]) ? (c[i] - e[i]) : (c2[i] - e2[i]);
        float hi = (c[i] + e[i]) > (c2[i] + e2[i]) ? (c[i] + e[i]) : (c2[i] + e2[i]);
        c[i] = (lo + hi) * 0.5f;
        e[i] = (hi - lo) * 0.5f;
    }
}

}
