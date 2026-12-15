#pragma once
#include "module.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace VRCA {

    // VOICE MIMIC -- your outgoing voice BECOMES the target's voice stream, at the packet level.
    //
    // THE MODEL (the one the owner asked for): "my voice should be the copied stream". Every voice
    // packet the target sends reaches us as Photon event 1; we hand the same bytes to VRChat's own
    // voice sender on OUR USpeaker, so they leave exactly the way our microphone's packets do.
    // Nothing is decoded and no avatar, bone or position is touched.
    //
    // WHY VRCHAT'S OWN SENDER. Read off the live build with the inspector: USpeaker's
    // USpeakOnSerializeAudio(byte[] data, int len) wraps the bytes as they are and raises event 1
    // with USpeaker's own static SendOptions -- it adds no header and no timestamp, so what a
    // listener receives is exactly what was passed in. Calling it with the target's received bytes
    // is therefore the relay, with VRChat choosing the channel, the reliability and the receivers.
    // (The first build sent through PhotonPeer.SendOperation with zeroed options -- a guess.)
    //
    // CAPTURE runs in the Photon OnEvent detour (photon.hpp's tap): raw reads only, nothing kept.
    // YOUR OWN MIC: while the relay runs, USpeakOnSerializeAudio is hooked and our microphone's own
    // calls are answered "sent" without sending (MuteSelf, on by default), so the two streams never
    // interleave -- listeners drop out-of-order voice packets.
    //
    // WIRED TO THE CLIENT. Actions voiceMimic / voiceMimicStop (value = target userId); state key
    // voiceMimicTarget. The client's "Mimic their voice" switch drives it.
    class VoiceMimicModule : public Module {
    public:
        VoiceMimicModule();
        void OnUpdate()  override;
        void OnDisable() override;

        void Start(std::string const& userId);
        void Stop();

        [[nodiscard]] std::string const& Target() const { return m_target; }

    private:
        bool  Relay(std::vector<std::uint8_t> const& bytes);
        void* LocalSpeaker();
        void  Report(double now);

        std::string m_target;        // target userId; empty = off
        int    m_targetActor = -1;   // target's Photon actor number (VRCPlayerApi.playerId)
        int    m_code        = 1;    // the event code voice rides (config, default 1)
        bool   m_muteSelf    = true;
        void*  m_speaker     = nullptr;
        double m_nextResolve = 0.0;
        double m_nextReport  = 0.0;

        long long m_relayed = 0, m_unsent = 0;
        bool   m_firstLogged = false;
        bool   m_warned      = false;
    };
}
