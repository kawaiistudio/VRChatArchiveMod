#pragma once
#include "module.hpp"

namespace VRCA {

    // SPAWN STINGER -- "The Spawn Dark Squad", once each time you finish loading into an instance.
    // The C# mod's SpawnSoundModule: strictly local, 2D, on its own audio source (so switching it off
    // cuts it without cutting any other sound); nothing is sent anywhere and no game object is touched.
    //
    // THE SPAWN MOMENT is the RISING EDGE of the local player existing: the local VRCPlayer is torn
    // down with the old world and a new one appears in the next. The reference can blink null for a
    // frame or two mid-session (avatar swap, respawn), so only an absence of two seconds or more
    // counts -- without that, every blink fired the stinger.
    class SpawnSoundModule : public Module {
    public:
        SpawnSoundModule();
        void OnUpdate()  override;
        void OnDisable() override;

        bool  m_on = true;        // SpawnSound/Enabled -- the universal spawn sound (owner); the loading
                                  // song is cut when it plays, so the two never overlap
        float m_volume = 0.6f;    // SpawnSound/Volume

    private:
        void Play();

        bool   m_inWorld = false;
        double m_goneSince = -1.0;   // < 0: never seen yet, so the first appearance is a spawn
        double m_next = 0.0;
        bool   m_wasOn = true;
        bool   m_warmed = false;     // the clip was decoded ahead of the first spawn
    };
}
