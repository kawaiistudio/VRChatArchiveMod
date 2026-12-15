#pragma once
// The rules of Force Pickup (3.9.654), on their own so they can be run outside the game: nothing here knows VRChat.
//
// WHAT WENT WRONG UNTIL 3.9.653 (journal + config of 2026-11-10). Force Pickup also asked for the network ownership
// of every pickup of the world, again every two seconds -- and with AllowTheft switched on, of the ones other
// players were HOLDING. A pickup whose ownership leaves its holder drops out of their hand: nobody else could keep
// anything in hand while the module was on. The owner: "force pickup devrait marcher peu importe mais pas empecher
// les autres d'utiliser les objets".
//
// THE RULE NOW. Force Pickup changes YOUR game's copy of three fields and nothing else; nothing is sent to anyone.
// Ownership moves only when you actually grab something, by VRChat's own grab. The world-wide ownership is a
// setting, off by default, and it never asks for an item somebody is holding -- whatever AllowTheft says.
namespace VRCA::PickupRules {

// A pickup's three locks, as plain values (VRC_Pickup's own fields).
struct Locks {
    bool  pickupable    = true;
    float proximity     = 0.f;
    bool  disallowTheft = false;
};

// What Force Pickup makes of them; true when something has to be written.
//   pickupable     always on;
//   proximity      raised to the setting, never lowered;
//   DisallowTheft  lifted only with AllowTheft: then YOUR OWN grab may take what another player holds.
inline bool Unlock(Locks const& now, float proximity, bool allowTheft, Locks& want) {
    want = now;
    want.pickupable = true;
    if (want.proximity < proximity) want.proximity = proximity;
    if (allowTheft) want.disallowTheft = false;
    return want.pickupable != now.pickupable || want.proximity != now.proximity
        || want.disallowTheft != now.disallowTheft;
}

// May the ownership sweep (the TakeOwnership setting) ask for this item? Never one somebody is holding.
inline bool MayOwn(bool networked, bool mine, bool held) { return networked && !mine && !held; }

// What 3.9.653 asked for -- kept so the test shows the difference on the same inputs.
inline bool MayOwn653(bool networked, bool mine, bool held, bool allowTheft) {
    return networked && !mine && (allowTheft || !held);
}

// Seconds before an item that was asked for and still is not ours is asked for again: 2, 4, 8 ... 60 at most.
// (The journal of 2026-11-10: the same item asked for 409 sweeps in a row, every two seconds, never obtained.)
inline double AskAgainIn(int timesAsked) {
    double s = 2.0;
    for (int i = 1; i < timesAsked && s < 60.0; ++i) s *= 2.0;
    return s > 60.0 ? 60.0 : s;
}

}
