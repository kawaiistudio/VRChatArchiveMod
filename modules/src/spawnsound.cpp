#include "spawnsound.hpp"
#include "obf.hpp"
#include "audio.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "log.hpp"
#include "oldloading.hpp"
#include "player.hpp"

#include <string>

namespace VRCA {

namespace {
    constexpr double kAwaySeconds = 2.0;    // shorter than this is a blink, not a world load

    // Its own source: a 50 s stinger must be stoppable without cutting the soundboard. Leaked on
    // purpose, like Audio's own state (no GC handle freed after il2cpp shut down).
    Audio::Track& Stinger() {
        static auto* t = new Audio::Track("VRCA_Spawn");
        return *t;
    }

    // THE SPAWN SOUND IS THE SOUNDBOARD'S "Re:Zero -- Respawn" (owner, 2026-10-07: "remplace le son
    // du spawn par ce son, non désactivable"): the very clip SB_RESPAWN the soundboard plays, so it
    // is embedded once and sounds the same from both.
    void* Clip() { return Audio::ClipFromResource("SB_RESPAWN", "ArchiveSpawnSound"); }
}

SpawnSoundModule::SpawnSoundModule()
    : Module("Spawn Sound", "a short stinger when you finish loading into an instance")
{
    // BUILT IN (owner, 2026-10-07): the spawn sound plays for everyone, every time -- no switch in
    // the app, the QuickMenu or the saved settings. Only the volume stays a setting (the C# mod's
    // own section, so the client's SOUND page still lists "SpawnSound").
    Config::Float("SpawnSound", "Volume", "Volume of the spawn sound (Re:Zero -- Respawn), 0 to 1.", &m_volume, 0.f, 1.f);
    m_on = true;
    m_enabled = true;      // a pointer check four times a second, nothing more
    m_locked = true;
}

void SpawnSoundModule::OnDisable() {
    Stinger().Stop();
    m_inWorld = false;
    m_goneSince = -1.0;
}

void SpawnSoundModule::OnUpdate() {
    double now = Engine::Time();
    if (now < m_next) return;
    m_next = now + 0.25;      // plenty against a two second threshold; LocalApi walks the players

    Audio::SelfTest();

    // SWITCHED OFF, NOTHING TO TRACK -- and a stinger still playing is cut at once. The state is reset
    // so the next enable treats the first appearance as a fresh spawn, as the C# mod did.
    if (!m_on) {
        if (m_wasOn) { m_wasOn = false; Stinger().Stop(); }
        m_inWorld = false;
        m_goneSince = -1.0;
        return;
    }
    m_wasOn = true;

    // Decoded ahead of the first spawn rather than on it: 2.2 MB of PCM is a hitch nobody needs on
    // the very frame the world appears.
    if (!m_warmed && now >= 5.0) { m_warmed = true; Clip(); }

    void* local = Player::LocalApi();
    if (!local) {
        if (m_goneSince < 0.0) m_goneSince = now;        // start counting the absence
        m_inWorld = false;
        return;
    }
    if (m_inWorld) return;

    // Present again. Only a LONG absence means a real instance load; anything shorter is a blink.
    bool realSpawn = m_goneSince < 0.0 || now - m_goneSince >= kAwaySeconds;
    m_inWorld = true;
    m_goneSince = -1.0;
    if (!realSpawn) return;

    Play();
}

void SpawnSoundModule::Play() {
    void* clip = Clip();
    if (!clip) {
        static bool said = false;
        if (!said) { said = true; Log::Warn(OBF("[SpawnSound] no playable stinger (see the [Audio] line above).")); }
        return;
    }
    // THE LOADING SONG GIVES WAY: it was still fading out when the stinger started, and the two played
    // over each other. And like it, the stinger is heard past VRChat's listener volume, which is still
    // 0 for a few seconds after you appear (measured live).
    OgLoadingScreenModule::CutSong();
    Stinger().IgnoreListenerVolume(true);
    bool ok = Stinger().Play(clip, m_volume);
    Log::Writef(ok ? "Info" : "Warning", OBF("[SpawnSound] spawn stinger %s."), ok ? "played" : "refused");
}

}
