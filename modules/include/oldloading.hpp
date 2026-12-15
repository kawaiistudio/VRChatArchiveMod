#pragma once
#include "module.hpp"
#include <string>

namespace VRCA {

    // OG LOADING SCREEN -- GodClient's OldLoadingScreenModule: the classic VRChat warp tunnel over the
    // whole screen while a world loads. Deep-space gradient, a nebula wash behind the tunnel mouth,
    // 160 star streaks stretching past you, 16 perspective rings rushing out of the centre, a pulsing
    // core, "LOADING" with a shimmer running across its letters, and a sliding progress bar.
    //
    // Drawn with VRChat's own UI on a canvas of its own (Screen Space Overlay, on top of everything,
    // kept across scene loads), every texture generated in code once; a frame only moves pieces.
    //
    // WHEN: GodClient listened to scene loads. Natively the two signals are your own player and
    // VRChat's log: the overlay comes up when your player has been gone for half a second (you left
    // the world) or when the log says VRChat is joining another world, and fades out once your player
    // has been back for OGLoading/HoldSeconds. It never stays up longer than OGLoading/MaxSeconds.
    class OgLoadingScreenModule : public Module {
    public:
        OgLoadingScreenModule();
        void OnUpdate()  override;
        void OnDisable() override;
        void Tick();                    // the frame itself; OnUpdate runs it under a fault guard
        // The spawn sound is about to play: the loading song stops now (no overlap) and the dancer
        // fades out.
        static void CutSong();

        // ---- fixed values: the loading screen is BUILT IN (always on, no settings, cannot be switched
        // off -- the owner's call), so none of these is offered to the app.
        bool  m_showText   = true;     // "LOADING" and the progress bar
        float m_speed      = 1.f;      // tunnel speed
        float m_hold       = 1.5f;     // seconds your player must be back before it fades out
        float m_maxSeconds = 60.f;     // never covers the game longer than this
        bool  m_preview    = false;    // (kept for development: shows it for 4 seconds)
        // While it is up: the loading song in a loop instead of VRChat's loading music (every other
        // sound that plays is muted, and given back after), and the dancer in the bottom-right corner.
        bool  m_music       = true;
        float m_musicVolume = 0.5f;    // owner, 2026-10-09: "trop fort, mets à 50%" (was 0.8)
        bool  m_muteOthers  = true;
        bool  m_dancer      = true;    // setting "OG Loading Screen/Dancer" (FUNNY card LOADING DANCER, 3.9.631)
        // (The galaxy sky of 3.9.632-634 -- loadingsky.cpp, setting OG Loading Screen/Sky -- was dropped by the owner on
        // 2026-10-22; its shader lives in a separate Unity project.)
        // THE YOUTUBE LOADING SCREEN (3.9.633, owner: "custom loading screen video based"): off by default (the
        // VRChat Archive loading screen), on = a YouTube video on a screen in front of you instead of the loading
        // song; the URL (a video or a playlist) is edited in the app. loadingvideo.cpp.
        bool        m_video    = false;   // setting "OG Loading Screen/Video" (FUNNY card LOADING VIDEO)
        std::string m_videoUrl = "https://youtu.be/JXLs2sEqCh0";   // setting "OG Loading Screen/VideoUrl" (one video, owner 2026-10-22: "pas la playlist")
    };
}
