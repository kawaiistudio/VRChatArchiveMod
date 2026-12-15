#pragma once
#include "module.hpp"

#include <string>
#include <unordered_map>
#include <vector>

namespace VRCA {

    // THE TWO, SIDE BY SIDE (3.9.654 -- the owner: "le force grab et force pickup devraient etre clairs"):
    //
    //   FORCE PICKUP   a switch. Every pickup the world locked becomes grabbable BY YOU, with VRChat's own grab.
    //                  It changes your game's copy of three fields and sends nothing: the other players keep
    //                  using every object exactly as before.
    //   FORCE GRAB     a press. It takes the ONE object you aim at into your hand -- also out of another player's
    //                  hand -- and nothing else: no object you are not aiming at is ever touched, and a press with
    //                  nothing under the aim does nothing at all.

    // FORCE PICKUP -- make a world's LOCKED pickups grabbable again, so you pick them up with your
    // own hands the way the world intended.
    //
    // A pickup is locked in one of three ordinary ways, all plain fields on VRC_Pickup:
    //   pickupable = false     grabbing was switched off outright
    //   proximity  = tiny      you must be unrealistically close before VRChat offers the grab
    //   DisallowTheft = true   it cannot be taken while somebody else holds it
    //
    // So this flips those fields and moves nothing. After that VRChat's own pickup system does the
    // work, with the world's Udon running exactly as it does for anyone else. Every value is
    // REMEMBERED and put back, so a world is never left permanently altered. The fields are looked at
    // again on every sweep: a pickup the world's own script locks again is unlocked again.
    //
    // DisallowTheft is only relaxed on request (AllowTheft), and even then it only lets YOUR OWN grab
    // take what another player holds: nothing is taken on its own.
    //
    // NETWORK OWNERSHIP IS NOT PART OF IT ANY MORE (the rules and what went wrong: pickuprules.hpp).
    // TakeOwnership is a setting, off by default, and never asks for an item somebody is holding.
    class ForcePickupModule : public Module {
    public:
        ForcePickupModule();
        void OnUpdate()  override;
        void OnDisable() override;

        float m_proximity = 100.f;   // what a normal world uses
        bool  m_allowTheft = false;
        bool  m_takeOwnership = false;  // network ownership of every loose networked item: a setting, off (3.9.654)
        int   m_owned = 0;              // items ours after the last sweep

    private:
        struct Unlocked {
            bool  pickupable;        // the three values the world had, put back when the module goes off
            float proximity;
            bool  disallowTheft;
            bool  theftLifted;       // DisallowTheft is currently lifted by us (AllowTheft)
        };
        struct Asked { int times = 0; double again = 0.0; };
        std::unordered_map<void*, Unlocked> m_unlocked;     // only the pickups something was changed on
        std::unordered_map<void*, Asked>    m_asked;        // ownership asked for and not obtained yet
        double                    m_next = 0.0;
        int                       m_relocked = 0;           // times a pickup had to be unlocked AGAIN
        double                    m_relockSay = 0.0;
        // 3.9.533: the sweep's ownership requests (still 25 per sweep at most), sent a few per frame
        // instead of all in the sweep's frame -- each one can wake the world's own scripts.
        std::vector<void*>        m_ownQueue;
    };

    // FORCE GRAB -- aim at an object, take it, carry it, let it go.
    //
    // VRCSDKBase exposes only getters -- IsHeld, currentPlayer -- and no "grab this", because the real
    // hold lives inside the game's own pickup system. So while it is taken the object is carried along
    // your aim every frame, yours on the network, and let go on a second press.
    //
    // ONE RULE, AND IT IS THE ONE THAT MATTERS: ONLY WHAT YOU AIM AT. The aim has to pass through the
    // object's own box, or within a small allowance of it (the Aim setting): the arithmetic is
    // grabmath.hpp. With nothing under the aim a press does nothing -- no object taken, nothing on
    // screen. An object in another player's hand IS taken when it is the one aimed at (the owner,
    // 2026-11-10: "quand je selectionne un objet dans la main des autres joueurs, ce qui est correct");
    // the FromHands setting switches that off.
    //
    // Two triggers: a physical press while the module is on (middle click in the game's window; in VR
    // the right stick's click), and the client's button (action "forceGrab"), which takes or drops
    // directly and reports "forceGrab" = holding.
    class ForceGrabModule : public Module {
    public:
        ForceGrabModule();
        void OnUpdate()  override;
        void OnDisable() override;

        float m_reach    = 30.f;    // how far the aim looks
        float m_distance = 0.75f;   // how far in front of the camera it is carried
        float m_throw    = 1.f;     // velocity kept when it is let go (0 = it just drops)
        float m_aim      = 2.f;     // degrees the aim may pass off an object and still take it
        bool  m_fromHands = true;   // an object another player holds is taken too, when it is the one aimed at

    private:
        bool Take();                 // false: nothing under the aim
        void Drop();
        [[nodiscard]] bool Holding() const;

        void* m_held = nullptr;      // the Transform being carried
        void* m_body = nullptr;      // its Rigidbody, if it has one
        bool  m_wasKinematic = false;
        bool  m_pressWas = false;
        // 3.9.516: ours on the network while carried (everyone sees it), and thrown with the hand's speed.
        bool  m_networked = false;
        double m_nextOwn = 0.0;
        float m_lastPos[3] = { 0.f, 0.f, 0.f };
        float m_vel[3] = { 0.f, 0.f, 0.f };
        double m_lastAt = -1.0;
        bool  m_autoOn = false;      // switched on by the client's button, not by the user's switch
        double m_missSay = 0.0;      // the journal's "nothing under the aim" line, not more than once in 3 s
        std::string m_heldName;
    };
}
