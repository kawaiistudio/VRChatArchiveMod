#pragma once
#include "module.hpp"

namespace VRCA {

    // RADAR -- the GodClient top-down minimap (RadarModule), ported from ImGui to VRChat's own UI.
    //
    // A panel in a corner of the HUD canvas: a header ("RADAR", range and player count), range rings
    // with their distances, a rotating sweep, your view cone, one blip per player (their name beside
    // it, coloured by trust rank, gold for friends, the rainbow for Archive Legendary), a chevron for
    // players on another floor, and your position underneath. It turns with your camera, so your
    // facing is always up (or stays north-up when asked).
    //
    // BUILT ONCE, MOVED EVERY FRAME. Every sprite is generated in code when the layout changes; a
    // frame only writes the transforms that moved (one call per blip, one for the sweep). Players
    // are sampled at 10 Hz and glide in between; names and ranks are resolved a few players at a time
    // and re-checked every ten seconds -- the roster is never read whole per frame.
    //
    // Optional world map (off by default): an orthographic camera parked above you renders the world,
    // north-up, into a RenderTexture under the blips a few times a second; between renders the image
    // is turned and slid with you, so it stays smooth at a low refresh. It is the one part that costs
    // frames, and it is torn down on a world change and whenever it is switched off.
    class RadarModule : public Module {
    public:
        RadarModule();
        void OnUpdate()     override;   // the world-map camera (and drawing when there is no late phase)
        void OnLateUpdate() override;   // drawing, once the camera has moved
        void OnDisable()    override;

        // ---- settings (section "Radar"), GodClient's defaults
        float m_range       = 40.f;     // metres from the centre to the outer ring
        float m_size        = 0.f;      // pixels; 0 = 30% of the HUD height, 240-460
        int   m_corner      = 3;        // 0 top left, 1 top right, 2 bottom left, 3 bottom right
        float m_offsetX     = 16.f;
        float m_offsetY     = 40.f;
        float m_opacity     = 1.f;      // the whole panel
        bool  m_names       = true;
        int   m_nameMaxLen  = 14;
        bool  m_northUp     = false;
        bool  m_heightTint  = true;     // fade and mark players above or below you
        bool  m_rankColors  = true;
        bool  m_friendGold  = true;
        float m_blipSize    = 4.5f;
        bool  m_grid        = true;     // range rings, spokes and the sweep
        bool  m_header      = true;
        bool  m_position    = true;     // the X/Y/Z readout under the panel

        bool  m_worldMap    = true;     // owner: "la caméra que j'avais avant pour le radar du mod C#"
        // Standing still (within 25 cm of the last render), the camera would draw the same view: renders
        // then come this often, which only refreshes what moves in the world. 0 = always MapRefresh.
        int   m_mapStillRefresh = 2;
        int   m_mapRefresh  = 8;        // renders per second (15 cost up to 13 ms a render in a big world, measured 2026-10-07; it slides between)
        int   m_mapRes      = 256;      // texture size in pixels (the C#'s)
        float m_mapHeight   = 60.f;     // camera height above you, metres
        float m_mapOpacity  = 0.75f;    // the C#'s: the blips stay the loudest thing
    };
}
