#pragma once
#include "module.hpp"

#include <string>

namespace VRCA {

    // ESP -- the C# mod's whole ESP family, ported as one module with the same switches.
    //
    //   ESP/Enabled     the 2D screen ESP: a box around each remote player in their rank colour,
    //                   with the name above and the distance below, and optionally a bone-to-bone
    //                   skeleton. Drawn with VRChat's own UI (pooled HUD quads and cloned texts),
    //                   after the camera has moved, so it never trails a frame behind.
    //   ESP/Highlight   the outline of each player's real avatar mesh, lit with VRChat's own
    //                   highlight post-effect (HighlightsFX -- the "Hold to Grab" glow).
    //   ESP/Capsule     a glowing 3D capsule around each player: a clone of VRChat's own
    //                   SelectRegion, invisible on its own, outlined by the same effect.
    //   ESP/Portals     the same glow on every open portal.
    //   ESP/Items       the same glow on every grabbable pickup (lit incrementally, never in one
    //                   burst: a 1000-pickup world lights up over a second with no hitch).
    //   ESP/NameplateEsp  VRChat's nameplates drawn through walls.
    //
    // Every switch is independent and OFF MEANS OFF, THIS FRAME: whatever a switch lit is
    // un-lit on the frame it goes off, before anything else can return early -- the defence
    // against the "ghost glow" that outlived its switch in the C# mod's early versions.
    //
    // The module itself is the master switch and is on by default; each feature waits for its
    // own setting, exactly as the C# mod's did (they all default to off).
    class EspModule : public Module {
    public:
        EspModule();
        void OnUpdate()     override;   // glows, capsules, camera guard, nameplates
        void OnLateUpdate() override;   // the 2D overlay, once the camera has moved
        void OnDisable()    override;

        // ---- settings (section "ESP", same keys as the C# mod)
        // Every type is its own switch: none needs another one on to draw. The player ESPs start ON
        // (owner's choice); what the owner switches afterwards is kept in mod_config.json.
        bool  m_screen       = true;    // ESP/Enabled -- the 2D box
        bool  m_skeleton     = true;    // ESP/Skeleton
        bool  m_names        = true;    // ESP/Names
        bool  m_distances    = true;    // ESP/Distances
        bool  m_capsule      = true;    // ESP/Capsule -- the capsule body (the glow inside, the rainbow shell)
        bool  m_capsuleEdge  = true;    // ESP/CapsuleEdge -- the outline round it (HighlightsFX); its own switch (owner, 2026-10-07)
        float m_capsuleFill  = 0.10f;   // the light glow inside the capsule (0 = outline only); 0.30 read as a solid fill
        // A THIN, CLEAN GLOW: 6 / 3 passes / 1.8 drew a fat halo around every capsule and avatar that
        // swallowed the box and the skeleton (owner: "tout est weird").
        float m_glowWidth    = 3.5f;    // HighlightsFX blurSize while a glow ESP is on (VRChat's own: 3)
        int   m_glowPasses   = 2;       // HighlightsFX blurIterations (VRChat's own: 2)
        float m_glowIntensity = 1.25f;  // colour multiplier of every ESP glow (above 1 = brighter)
        // The avatar outline starts OFF: on top of the capsule it doubled every halo, and it is the
        // costly one (up to 24 renderers per avatar). Its own card switches it on.
        bool  m_highlight    = false;
        bool  m_portals      = false;
        bool  m_items        = false;
        bool  m_throughWalls = true;
        // ESP/World3D: box, skeleton, names and distances drawn IN THE WORLD instead of on the screen. Always so
        // in VR, where a flat overlay never reaches the headset; this switch shows the same thing on desktop.
        bool  m_world3d      = false;
        bool  m_hideFromCam  = false;
        bool  m_nameplates   = false;   // withdrawn: TMP overlay mode turned nameplates into white blobs
        bool  m_legendary    = true;    // ESP/LegendaryRainbow
        float m_maxDistance  = 0.f;     // 0 = unlimited (2D box and capsule)
        float m_rainbowSpeed = 0.35f;   // full loops per second
        int   m_playerColor  = 0;       // 0 = trust rank (default), 1-8 = the palette
        int   m_itemColor    = 0;
        int   m_portalColor  = 0;
        std::string m_rainbowUsers;     // comma-separated usr_ ids drawn with the rainbow
    };

    // VRChat's own outline effect (HighlightsFX, the "Hold to Grab" glow) for one renderer, for features
    // outside the ESP (the F7 explorer's selection outline). Lighting again recolours. Game thread.
    namespace Glow {
        bool Light(void* renderer, float r, float g, float b, float a);
        void Unlight(void* renderer);
    }
}
