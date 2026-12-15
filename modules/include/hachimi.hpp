#pragma once
#include "module.hpp"

#include <string>

namespace VRCA {

    // HACHIMI ORBIT (owner, 2026-10-10) -- one toggle on a player, from the QuickMenu's selected-user page
    // or the client's PLAYERS page, that does three things at once:
    //   * Orbit around them (OrbitModule) and spin the world's objects around them (ObjectOrbitModule);
    //   * plays "Mambo & Hachimi x Interstellar" for you, on a looping track of its own;
    //   * and sends the same song OUT THROUGH YOUR MICROPHONE, so the whole instance hears it from you.
    //
    // THE MIC PART. USpeaker hands every captured microphone frame (float[] samples, ushort, bool) to its
    // encoder channel through one of two identical methods (their names are scrambled; found by shape,
    // like VoiceMimic's sender). A detour on both writes the song into that frame -- mixed over your
    // voice, or in place of it -- before VRChat encodes and sends it. Nothing new is sent and nothing
    // il2cpp is called from there: it runs on the capture thread and only touches the frame's floats.
    // So the song goes out only while your microphone sends: unmuted (and push-to-talk held).
    //
    // The song is embedded (HACHIMI_SONG, 24 kHz mono PCM). The mic's sample rate is measured from the
    // frames themselves and the song resampled to it; the frames follow the local track's clock, so what
    // they hear stays with what you hear.
    class HachimiModule : public Module {
    public:
        HachimiModule();
        void OnUpdate()  override;
        void OnDisable() override;

        void Toggle(std::string const& userId);
        void Start(std::string const& userId);
        void Stop(char const* why);
        [[nodiscard]] std::string const& Target() const { return m_target; }
        [[nodiscard]] bool On(std::string const& userId) const { return !m_target.empty() && m_target == userId; }

        float m_voiceVolume = 0.55f;   // Hachimi/VoiceVolume: the song in your mic, 0..1
        float m_localVolume = 1.0f;    // Hachimi/LocalVolume: the song for you (0.6 until 3.9.538: owner wanted it louder)
        bool  m_keepVoice   = true;    // Hachimi/KeepMyVoice: your voice stays under the song
        bool  m_orbit       = true;    // Hachimi/Orbit: orbit them too
        bool  m_objects     = true;    // Hachimi/Objects: spin the objects around them too
        // Hachimi/AutoUnmute (3.9.566, owner: "le hachimi doit unmute self automatiquement sinon le son passe
        // pas"): a muted mic sends no frames, so no song. When nothing goes out 1.5 s after the start,
        // VRChat's own mic button is pressed -- a REAL unmute, the others see your mic on -- and pressed
        // again at the stop to mute you back. If frames still do not come (push-to-talk), it is put back
        // at once and the usual "unmute your mic" message shows.
        bool  m_autoUnmute  = true;

    private:
        int         m_unmute = 0;          // 0 not tried, 1 pressed and waiting, 2 unmuted by us, 3 gave up
        double      m_unmuteAt = 0.0;
        std::string m_target;
        std::string m_name;
        double      m_nextCheck = 0.0;
        double      m_startedAt = 0.0;
        bool        m_toldMic = false;
        bool        m_reported = false;
        bool        m_objectsToElevator = false;   // the elevator has the objects; we kept the rest
        [[nodiscard]] bool ElevatorHasObjects() const;
    };
}
