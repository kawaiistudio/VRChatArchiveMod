#pragma once
#include "gcref.hpp"
#include "module.hpp"

#include <string>

namespace VRCA {

    // CLICK-TELEPORT -- hold right mouse, tap left, and you stand where you were aiming.
    //
    // A raycast down the camera's forward (the crosshair) finds the first solid surface and drops
    // the local player just above it. On by default, as the owner wants: it costs nothing until the
    // two-button combo is pressed, and the combo is deliberate enough not to fire by accident.
    //
    // GUARDS. Only when the game window is focused AND the cursor is LOCKED -- that is desktop
    // VRChat's "I am looking around, not in a menu" state, so clicking a menu button never warps
    // you, and a click in another app while alt-tabbed is ignored.
    //
    // NO RANGE LIMIT (3.9.466, owner): the ray goes as far as Physics.Raycast's own default
    // (infinity), so anything you can aim at is reachable. While right mouse is HELD the distance to
    // what the crosshair is on is shown just under it, every frame, so you see where a tap will land.
    //
    // VR (owner, 2026-10-11: "la gachette du coté active le visuel de la ligne pour viser, ensuite la
    // gachette pour TP, tout sur la manette droite"): hold the right GRIP and a beam leaves the right
    // hand with a dot where you will land; pull the right TRIGGER to go. Both read VRChat's SteamVR
    // actions first (Grab / Interact on the right hand), Unity XR second -- XR alone is deaf on PC VR.
    class ClickTpModule : public Module {
    public:
        ClickTpModule();
        void OnUpdate() override;
        // The module switched off (an old card, a saved state) switches Click TP off too, so the card
        // -- bound to m_on since 3.9.560 -- never reads ON over a module that does not run.
        void OnDisable() override;

        bool  m_on          = true;     // owner: enabled by default in the mod

    private:
        void ShowDistance(bool on, float metres);
        void ShowBeam(bool on, float const from[3] = nullptr, float const to[3] = nullptr, bool landing = false);
        void ShowTag(bool on, float const at[3] = nullptr, float const eye[3] = nullptr, float metres = -1.f);

        GcRef       m_beamGo, m_beamLine, m_dotGo;   // the VR aim beam and its landing dot
        bool        m_beamShown = false;
        GcRef       m_tagGo, m_tagText;              // the VR distance tag over the dot
        std::string m_tagStr;
        bool        m_tagShown = false;
        bool        m_leftWas  = false;
        bool        m_rightWas = false;  // aiming last frame (an aim's start lists the far scenery)
        int         m_label    = -1;     // ScreenUI::Label under the crosshair, -1 = none
        unsigned    m_labelGen = 0;      // ScreenUI::Generation() the handle belongs to
        std::string m_labelText;
        bool        m_labelShown = false;
    };
}
