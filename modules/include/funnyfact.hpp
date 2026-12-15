#pragma once
#include "gcref.hpp"
#include "module.hpp"

#include <string>

namespace VRCA {

    // FUNNY FACT (owner, 2026-10-09: "ajoute un bouton dans mon mod qui fait jouer cette vidéo en plein
    // milieu"). One tap on the QuickMenu's FUNNY FACT card (EXTRAS) plays the clip embedded in this DLL --
    // Agnes Tachyon teaching the first battles of the Revolutionary War, 34 s, 720x1280, with its sound --
    // in the middle of your view; a second tap, or the clip's end, takes it away.
    //
    // THE CLIP is RCDATA FUNNY_FACT_VIDEO, written next to the engine on first use (a VideoPlayer wants a
    // file) and played by Unity's own VideoPlayer into a RenderTexture -- encoded OpenH264 Constrained
    // Baseline, the only H.264 this build's VideoPlayer decodes reliably (vrca-il2cpp-lessons). Its sound
    // goes through an AudioSource of its own (2D), so VRChat's volume applies.
    //
    // WHERE IT SHOWS: on desktop the mod's own overlay canvas (ScreenUI::OverlayHost, over every menu);
    // in VR VRChat's HUD (camera space), the only canvas the headset sees -- the radar's rule. The
    // player lives on its own object, so the picture can wait hidden until the first frame is decoded.
    //
    // VR SCREEN (owner, 2026-10-11, 3.9.562): in a headset the clip plays on a screen placed exactly where the
    // owner's KSScreenShader material puts it (15 m x 1.25 ahead, 1.5 m down, 18 m tall, over everything) --
    // a quad on the main camera drawn by VRChat's own UI/Default with ZTest Always, no bundle (VRChat's build
    // keeps no AssetBundle.LoadFrom*). Desktop keeps the overlay picture ("en desktop marche parfait"). The
    // HUD picture is the fallback when the screen cannot be built or is not drawn.
    class FunnyFactModule : public Module {
    public:
        FunnyFactModule();
        void OnUpdate()  override;
        void OnDisable() override;
        void Toggle();

    private:
        bool Start();
        bool BuildPanel(void* host, bool onHud, void* rt, float& w, float& h);
        void Stop(char const* why);

        GcRef  m_playerGo, m_player, m_rt, m_panel, m_screenMat, m_fallbackHost;
        bool   m_vrScreen = false, m_visChecked = false, m_fallbackOnHud = false;
        double m_shownAt = 0.0;
        bool   m_waiting = false;          // tapped in VR while the KS screen was still loading
        double m_waitUntil = 0.0, m_preloadAt = 0.0;
        std::string m_path;
        bool   m_playing = false, m_shown = false;
        double m_startedAt = 0.0, m_lastFrameAt = 0.0, m_next = 0.0;
        long long m_lastFrame = -1;
        int    m_kicks = 0;
    };
}
