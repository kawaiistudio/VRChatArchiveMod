#pragma once
// The arithmetic of the VR fly (3.9.653), on its own so it can be run outside the game: nothing here knows VRChat.
// FlyModule::OnUpdate feeds it the sticks and the position it read; the test (scratchpad flytest) feeds it the
// readings the journal recorded in a headset.
#include <cmath>

namespace VRCA::FlyMath {

// A thumbstick with a ROUND dead zone; past it, the rest of the travel is the whole range, so the speed starts from
// nothing at the edge of the dead zone instead of stepping up. out is in[] scaled; (0, 0) inside the dead zone.
inline void Stick(float const in[2], float dead, float out[2]) {
    float l = std::sqrt(in[0] * in[0] + in[1] * in[1]);
    if (l <= dead) { out[0] = out[1] = 0.f; return; }
    float k = ((l > 1.f ? 1.f : l) - dead) / (1.f - dead) / l;
    out[0] = in[0] * k;
    out[1] = in[1] * k;
}

// The turning stick's ALTITUDE: its up/down travel, -1..1 -- only when the stick is pushed MORE up/down than
// sideways. Sideways is VRChat's own turn; a turn is never perfectly horizontal (a full one read -0.98 / 0.20 in the
// journal of 2026-11-08), and with a plain dead zone that 0.20 climbed during every turn.
inline float Climb(float const turn[2], float dead) {
    float y = std::fabs(turn[1]);
    if (y <= dead || y <= std::fabs(turn[0])) return 0.f;
    float c = ((y > 1.f ? 1.f : y) - dead) / (1.f - dead);
    return turn[1] < 0.f ? -c : c;
}

// A direction with its height removed and its length restored: level flight, and the sideways slide of every mode.
inline void Flat(float const v[3], float out[3]) {
    float l = std::sqrt(v[0] * v[0] + v[2] * v[2]);
    if (l > 0.001f) { out[0] = v[0] / l; out[1] = 0.f; out[2] = v[2] / l; }
    else            { out[0] = out[1] = out[2] = 0.f; }
}

// The flight's direction from the two sticks and the head. headFwd / headRight are the head's own axes.
//   move[1]  forward / back along the head's forward (level: that forward flattened);
//   move[0]  sideways along the head's right, always flattened;
//   climb    straight up / down.
inline void Direction(float const move[2], float climb, float const headFwd[3], float const headRight[3], bool level, float out[3]) {
    float f[3] = { headFwd[0], headFwd[1], headFwd[2] }, r[3];
    if (level) Flat(headFwd, f);
    Flat(headRight, r);
    out[0] = f[0] * move[1] + r[0] * move[0];
    out[1] = f[1] * move[1] + r[1] * move[0] + climb;
    out[2] = f[2] * move[1] + r[2] * move[0];
}

// VR: where the player's root goes this frame. `cur` is where VRChat left it -- it keeps the player under the head,
// so cur carries every step taken in the room and every turn about the head since the last frame. Only the ALTITUDE
// is ours (holdY); the floor position is cur's, plus the flight. Returns true when the transform has to be written:
// there is a flight to add, or something moved the height. (Re-asserting the whole spot each frame, as the desktop
// branch does, undid VRChat's own moves every frame: that fight is what a headset showed.)
inline bool VrStep(float const cur[3], float holdY, float const dir[3], float step, bool flying, float out[3]) {
    out[0] = cur[0] + dir[0] * step;
    out[1] = holdY  + dir[1] * step;
    out[2] = cur[2] + dir[2] * step;
    return flying || std::fabs(cur[1] - holdY) > 0.0005f;
}

}
