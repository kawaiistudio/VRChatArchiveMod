#pragma once
#include "module.hpp"

namespace VRCA {

    // IDENTITY SPOOFS (owner, 2026-10-16: the isekai client's IDENTITY section, in our mod).
    //
    // What THIS client -- and the worlds running on it -- reads about you, each behind its own switch,
    // all OFF by default:
    //   Identity/Master         VRCPlayerApi.isMaster and Networking.IsMaster answer yes for you
    //   Identity/Moderator      VRCPlayerApi.isModerator answers yes for you
    //   Identity/InstanceOwner  VRCPlayerApi.isInstanceOwner and Networking.IsInstanceOwner answer yes
    //   Identity/Super          VRCPlayerApi.isSuper answers yes for you
    //   Identity/VrLocal        VRCPlayerApi.IsUserInVR answers yes for you (worlds treat you as a VR user)
    // and ONE thing everyone else sees:
    //   Identity/VrNetwork      your Photon player carries inVRMode = true (the VR icon next to your
    //                           name on other clients), re-sent every 10 s while on; the real value
    //                           is sent once when switched off.
    //
    // Local reads are detoured the way the VRC+ spoof does it (vrcplus.cpp): a getter's compiled body
    // may be shared by unrelated getters (identical-code folding), so an instance getter answers only
    // for YOUR VRCPlayerApi object, and a static one is hooked only when nothing else shares its code.
    // Nothing of the API user record is written: no ApiModel can carry a spoof back to VRChat.
    class IdentityModule : public Module {
    public:
        IdentityModule();
        void OnUpdate() override;
        void OnDisable() override;

        // THE REAL "IN VR" for your player, past VR SPOOF (LOCAL) (3.9.611): the mod's own VR autodetection
        // (Click TP, Fly, Rotator) must never believe the spoof -- a desktop player with it on was handed the
        // VR controls and Click TP stopped answering the mouse. False when the getter is not hooked: the
        // caller then asks VRChat as usual.
        [[nodiscard]] static bool RealLocalVr(void* api, bool& inVr);

    private:
        void Discover();
        double m_next = 0.0;
        double m_nextDiscover = 0.0;
        int    m_tries = 0;
    };
}
