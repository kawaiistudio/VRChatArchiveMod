#pragma once
#include <string>

namespace VRCA {

    // YOUTUBE LOADING SCREEN (3.9.633, owner: "une URL video youtube et le mod la joue pendant le loading screen,
    // une option custom loading screen video based"): while a world loads, a YouTube video plays on a screen in front
    // of you (desktop and VR), over the loading sky, instead of the loading song.
    //
    // HOW: the URL (setting "OG Loading Screen/VideoUrl", the owner's playlist by default) is turned into a direct
    // stream by yt-dlp on a worker thread -- VRChat's own copy first (%LOCALAPPDATA%Low\VRChat\VRChat\Tools\yt-dlp.exe,
    // the one its worlds use; a VRCVideoCacher stub there answers the same), then any real yt-dlp on the machine.
    // A playlist is listed with a real yt-dlp (VRChat's cut-down build cannot) and one entry is picked at random, a
    // different one each time; without one, the video of the URL itself. The next video is resolved AHEAD of the
    // next load (at session start, then right after each load), so a load starts its video at once; a direct
    // stream older than four hours is resolved again (YouTube's links expire).
    // PLAYBACK: a Unity VideoPlayer (URL source, like the Funny Fact's clip) into a RenderTexture, on a 16:9 quad
    // parented to the main camera 15 m ahead (an ordinary unlit material, a normal depth test: VRChat's own loading
    // panel stays in front of it in VR, and its overlay canvas on desktop), its sound on a 2D AudioSource at the
    // loading song's volume. No resolved video at load time -> the loading song plays as before.
    namespace LoadingVideo {
        // Between loads: keeps a fresh direct stream ready when the option is on (cheap when nothing to do).
        void Prepare(bool on, std::string const& url);
        // A load started: true when a video is ready and now playing (the song must then stay off).
        bool Start(float volume);
        // Every frame of the load: the screen follows the camera, the fade follows the loading fade.
        void Tick(float fade, float volume);
        // The load ended: the player stops, the screen hides, the next video is resolved.
        void Stop();
        // The module is switched off: everything destroyed.
        void Drop();
        char const* State();   // "idle" / "resolving" / "ready" / "playing" / "failed" (journal)
    }
}
