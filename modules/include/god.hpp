#pragma once
#include "module.hpp"

namespace VRCA {

    // GOD (PROTECTIONS, owner 2026-10-17: "un mode spécial GOD: bloquer les events photon, les events
    // udon, absolument tout l'udon même sur moi-même -- n'importe quoi que le world fait sur moi est
    // cancel"). Two layers, one switch:
    //
    //  * THE NETWORK: every other player's world traffic -- Udon network events and the synced state of
    //    world objects (Photon::IsWorldTraffic, codes 6, 7, 9-11, 13-17 on this build) -- is dropped
    //    outright (photon.cpp), not rate-limited like Udon Block. Voice, movement, avatars and chat still
    //    pass, so the room stays visible and audible.
    //  * THE WORLD'S SCRIPTS ON YOU: the Udon externs a script uses to act on a player are skipped WHEN THE
    //    PLAYER IS YOU (3.9.608, target read from the Udon heap) -- TeleportTo, SetVelocity, Immobilize,
    //    walk / run / strafe / jump / gravity, UseLegacyLocomotion, Respawn, avatar height and scaling,
    //    combat, haptics, pickups disabled, voice and avatar-audio, being seated or unseated, and Drop on a
    //    pickup YOU hold. The same calls on other players (a world's audio zones) and on idle pickups pass.
    //    What your own click starts (Interact / OnPickupUseDown, 3 s) passes too: a door or chair you pick.
    //    Hooked at the WRAPPERS (3.9.606): on this build the API methods are inlined into them, so hooking
    //    VRCPlayerApi (3.9.604) never saw a world script. VRChat's own menu and this mod's Click TP, Fly and
    //    speeds do not go through the wrappers and pass.
    //
    // World scripts still RUN (doors, mirrors, menus, games keep working); they simply cannot touch you.
    class GodModule : public Module {
    public:
        GodModule();
        void OnUpdate() override;
        void OnEnable() override;
        void OnDisable() override;

    private:
        bool   m_hooked = false;
        int    m_tries = 0;
        double m_nextTry = 0.0, m_nextSay = 0.0, m_nextCodes = 0.0;
        long long m_saidCancelled = 0, m_saidDropped = 0, m_saidOthers = 0, m_saidClick = 0, m_saidBlind = 0;
        long long m_codes[256] = {};
        bool   m_codesSeen = false;
    };
}
