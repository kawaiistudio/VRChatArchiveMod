#pragma once
#include "module.hpp"

#include <string>

namespace VRCA {

    // PLAYER FREEZE -- the C# mod's PlayerFreezeModule, natively (owner, 2026-10-10: "ajoute ça aussi
    // dans le menu user"). A FREEZE PLAYER card on VRChat's selected-user page stops that player ON
    // YOUR SCREEN ONLY, and a second tap lets them go:
    //   * what they send stops reaching you: every event from their Photon actor below the room-state
    //     codes (movement, voice, avatar parameters, their Udon traffic) is dropped in the Photon
    //     detour (photon.cpp). Room events -- their join, their leave, the room's own state -- still
    //     pass, so a frozen player who leaves is gone for you too, not a ghost;
    //   * their player root is pinned where it stood (LateUpdate), so nothing extrapolates them away;
    //   * their avatar's Animator is paused (speed 0) and given its speed back on release;
    //   * a FROZEN tag sits over their nameplate (nametags.cpp).
    // Nobody else sees anything: nothing is sent. Session only -- a world change releases everyone.
    class PlayerFreezeModule : public Module {
    public:
        PlayerFreezeModule();
        void OnUpdate()     override;
        void OnLateUpdate() override;
        void OnDisable()    override;

        [[nodiscard]] static bool IsFrozen(std::string const& userId);
        static void Toggle(std::string const& userId);

        // FORCE MIC OFF (3.9.529): that player's voice stops playing on YOUR side only, like VRChat's own
        // local mute -- their voice events are not played by this client. VRCPlayerApi.SetVoiceGain, the
        // first way, did nothing on this build (owner). Session only.
        [[nodiscard]] static bool IsVoiceMuted(std::string const& userId);
        static void ToggleVoiceMute(std::string const& userId);

        bool m_dropNetwork   = true;   // PlayerFreeze/DropNetwork
        bool m_pauseAnimator = true;   // PlayerFreeze/PauseAnimator
    };
}
