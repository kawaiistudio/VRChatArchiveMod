#pragma once
#include "module.hpp"

#include <string>
#include <vector>

namespace VRCA {

    // BAD APPLE IN THE CHATBOX.
    //
    // The frames are pre-baked from the video into a plain text file: a header line of
    // "<width> <height> <intervalMs> <flags>", then one line per frame of width*height base-36 digits,
    // the grey LEVEL of each cell (0 = lightest .. v = 31). A level is drawn with a glyph of a ramp
    // of real hanzi ordered by measured ink (badapple.charset), so a frame reads like a block of
    // Chinese text -- the "Bad Apple in Chinese characters" trick the C# mod played. flags "0" means
    // no newline between rows: the bubble's own wrap at the bake's width lays the rows out.
    //
    // BepInEx/VRChatArchive/badapple.frames is used when it is there (a re-bake can be dropped in);
    // otherwise the bake EMBEDDED in this DLL is, so the show runs out of the box.
    //
    // DELIVERY IS PLAIN OSC to VRChat's own local input port, /chatbox/input on UDP 9000, with
    // ",sTF": send now without opening the keyboard, and no notification sound every frame. No
    // il2cpp at all, so playback runs on its own thread and cannot stall the game.
    //
    // OSC MUST BE ON IN THE GAME (radial menu, Options, OSC). Nothing here can switch it on, so a
    // run that produces silence says that rather than looking broken.
    class BadAppleModule : public Module {
    public:
        BadAppleModule();
        ~BadAppleModule() override;
        void OnUpdate()  override;
        void OnDisable() override;

        void Toggle();
        // Playing in the chatbox right now (the QuickMenu's BAD APPLE CHATBOX card shows it).
        [[nodiscard]] bool Playing() const { return m_playing; }

        // How often a frame is actually SENT; the bake is denser than this. 2 (500 ms) is the C# mod's
        // cadence validated in game: the chatbox spam filter is enforced by the RECEIVING clients, and
        // much faster than ~450 ms may get the bubble muted for viewers.
        int m_fps = 2;

    private:
        bool Load();
        void Worker();
        std::string Render(std::string const& digits) const;

        std::vector<std::string> m_frames;
        std::vector<std::string> m_glyphs;    // the ramp, one UTF-8 glyph per level, lightest first
        int  m_w = 0, m_h = 0, m_bakedIntervalMs = 50;
        bool m_newlines = true;               // header flags != "0": rows separated by '\n'
        bool m_loaded = false;
        volatile bool m_playing = false;
    };
}
