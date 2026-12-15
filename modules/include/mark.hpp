#pragma once
#include "gcref.hpp"
#include "module.hpp"
#include "objectclips.hpp"

#include <array>
#include <string>
#include <vector>

namespace VRCA {

    // MARK -- an anchor you place with your aim, then use for the world's loose objects: teleport
    // them around it, orbit them, arrange them into SHAPES, or play an OBJECT CLIP with them as
    // pixels (objectclips.hpp).
    //
    // The anchor is a small sphere with no collider, so it never blocks anything and never becomes
    // something a world can interact with. It is placed where you are LOOKING: a ray out of the
    // camera, ignoring triggers and the player layers, falling back to three metres ahead when it
    // hits nothing. It belongs to the world it was placed in: a world change destroys it, and the
    // mark is then gone -- not a stale position in a world you already left.
    //
    // TWO MODES for shapes, teleport and orbit (the client's NETWORK switch):
    //   local  -- only on your screen; the objects' ObjectSync is switched off while they are
    //             arranged, so nothing we move leaves this client even when we own the object.
    //   vrchat -- owned and moved for everyone: networkable pickups only, ownership handed over 20
    //             per 100 ms, every target re-sent once the hand-over lands (a write made before we
    //             own an object is overridden by its previous owner), and a keep-alive that asks
    //             back anything somebody grabbed. 50 networked objects redrawn every frame is the
    //             ObjectSync flood that disconnects you, so a shape is placed once and HELD, never
    //             streamed.
    //
    // EVERY OBJECT MOVED IS REMEMBERED: pose, body flags and ObjectSync state go back exactly as
    // they were found on CLEAR, on a new arrangement and when the module is switched off.
    class MarkModule : public Module {
    public:
        MarkModule();
        void OnUpdate()  override;
        void OnDisable() override;

        void Put();
        void Clear();
        void TeleportObjects();
        void OrbitObjects();
        void Shape(std::string const& kind);
        void SetMode(std::string const& mode);
        // The client's PLAY / STOP: "local" | "vrchat", optionally "<mode>:<clip>". Starts the clip
        // or, when one is playing or still putting objects back, stops it.
        void ToggleClip(std::string const& value);

        float m_range = 60.f;        // how far out loose objects are gathered (shapes / teleport)
        float m_artSize = 0.f;       // shape / picture width; 0 = sized from the objects
        int   m_count = 0;           // 0 = every loose object (shapes / teleport)
        bool  m_music = true;        // Mark/BadAppleMusic: the clip's soundtrack, in sync
        float m_musicVolume = 0.7f;  // Mark/BadAppleMusicVolume
        float m_netBudget = 120.f;   // Mark/NetBudget: vrchat-mode clip moves per second
        // Mark/Networked (3.9.528, the QuickMenu's SHOWCASE: "tout en network"): shapes, TP, orbit and
        // object clips owned and moved for everyone -- the "vrchat" mode -- unless switched off.
        bool  m_networked = true;

        // An object clip is playing (or still putting its objects back) -- the SHOWCASE card's state.
        [[nodiscard]] bool ClipRunning() const { return m_clips.Playing() || m_clips.Restoring(); }

    private:
        [[nodiscard]] bool HasMark() const;
        [[nodiscard]] bool Networked() const { return m_mode == "vrchat"; }
        // VR PLACEMENT (3.9.528): Put() in VR arms it -- the mark follows where the RIGHT controller
        // points and the right trigger sets it (or any SHOWCASE action takes it where it stands).
        void  VrPlaceTick(double now);
        void  VrPlaceLock(char const* how);
        bool   m_vrArmed = false;
        bool   m_vrTrigWas = true;        // the trigger must be let go first: the tap that armed it
        double m_vrArmedAt = 0.0;
        [[nodiscard]] ObjectClipPlayer::Settings ClipSettings() const;
        void  SetMark(float const pos[3]);
        void  RestoreArt();
        void  StopMarkOrbit();
        void  ForgetWorld(char const* why);
        void  Place(void* transform, float const pos[3], bool freeze, bool pin);
        void  Target(ArtObject& a, float const pos[3], bool pin);
        void  ReapplyTargets();
        void  ShapeKeepAlive(double now);
        // The gammadion ("911") stands up in the vertical plane facing where the player placed it
        // and spins on itself. Shape() fills m_spin* once; this re-poses every object every frame
        // (local) or every 100 ms (networked, so the ObjectSync stream never floods).
        void  AnimateSpinningShape(double now);
        [[nodiscard]] std::vector<void*> Gather() const;
        [[nodiscard]] std::string ClipsJson();

        GcRef  m_marker;
        bool   m_placed = false;          // a mark was placed and not cleared (to notice it dying)
        std::string m_worldKey;           // the world it was placed in
        double m_placedAt = 0.0;
        float  m_pos[3]{};
        std::string m_mode = "vrchat";      // follows m_networked
        std::vector<ArtObject> m_art;     // shapes and teleported objects
        OwnQueue m_ownQ;
        bool   m_reapplyAfterDrain = false;
        double m_nextKeepAlive = 0.0, m_nextKeepAliveLog = 0.0;
        ObjectClipPlayer m_clips;
        std::string m_clipsJson = "[\"badapple\"]";
        double m_nextClipsScan = 0.0;
        // When the live shape is one that spins on its own axis (today only "911"), the per-object
        // 2D offsets in that shape's plane, the plane axes stored at placement time, the clock the
        // spin started on and the next frame it is allowed to redraw at. Cleared with the ledger.
        std::string m_spinKind;
        double m_spinStart = 0.0;
        double m_spinNextRedraw = 0.0;
        float  m_spinRight[3]{1.f, 0.f, 0.f};
        float  m_spinUp[3]{0.f, 1.f, 0.f};
        std::vector<std::array<float, 2>> m_spinUV;
    };
}
