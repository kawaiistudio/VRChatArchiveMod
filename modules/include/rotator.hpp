#pragma once
#include "module.hpp"

namespace VRCA {

    // PLAYER ROTATOR -- your whole player turns, capsule, avatar AND view, any way round: upside down,
    // on your side, smoothly, from the arrow keys (owner, 2026-10-09, after PlayerRotater by Psychloor).
    //
    // MEASURED LIVE (3.9.486-487, 2026-10-09):
    //   * VRChat checks the player root every frame and stands it back up, saying so in its own log:
    //     "Player transform is not aligned with the XZ plane. Correcting!" (23,770 lines in 4 minutes
    //     of 3.9.487). A tilt VRChat can SEE is a tilt it fights.
    //   * The camera is _Application/TrackingVolume/TrackingSteam2(Clone)/SteamCamera/[CameraRig]/Neck/
    //     Camera. VRChat turns TrackingVolume itself (mouse yaw) and Neck (mouse pitch); the nodes in
    //     between keep an identity local pose -- VRChat never writes them.
    //   3.9.487 wrote the turn into TrackingVolume and only took it back on the next Update: VRChat
    //   built its own yaw on top of the tilted volume, the turn stacked frame after frame, and the
    //   view spun faster and faster.
    //
    // SO THE TURN EXISTS ONLY WHILE THE FRAME IS DRAWN, where no VRChat logic runs:
    //   * LATE PHASE (Canvas.SendWillRenderCanvases, after every LateUpdate, before the skinned meshes
    //     are updated): the player root is turned by D about the hips -- the avatar is skinned turned.
    //   * Camera.FireOnPreCull(main camera): TrackingSteam2(Clone) -- the volume's child above the
    //     camera, a node VRChat never writes -- gets the same D about the same pivot.
    //   * Camera.FireOnPostRender(main camera): both are put back EXACTLY (stored poses, no guessing).
    //   VRChat's Update/LateUpdate only ever see an upright player: nothing to correct, nothing to stack.
    //   The turn itself lives in m_tilt (body-local), driven by the keys.
    //   * WHILE ON: gravity 0 + velocity 0, the walk speeds parked, the CharacterController off on
    //     desktop, locomotion immobilised in VR, the root held at an anchor only the rotator's own flight
    //     (WASD / E / Q along where you look) or a teleport moves. Fly is switched off.
    //
    // TWO WAYS TO FLY IT (owner, 2026-10-10: "créer ROTATION DRONE comme ça on a les deux, le rotation fix
    // et drone"). The ROTATOR card is the rotator as it was before 3.9.528 -- the one the owner calls fixed:
    //   DESKTOP: Up/Down pitch, Left/Right lean sideways (the drone's roll -- owner 2026-10-11; was a turn
    //            about your own up axis), no Ctrl; the mouse still turns you round,
    //            WASD + E/Q fly where you look, LShift doubles, RShift+Backspace levels you.
    //   VR:      right stick pitch/turn, left stick flies, right trigger + left stick up/down along your
    //            body, left stick click levels you. No momentum: let go and you stay put.
    // The ROTATION DRONE card (Rotator/Drone) switches the same module to DRONE CONTROLS (3.9.528), Mode 2:
    //   VR:      LEFT stick up/down = throttle, left/right = yaw; RIGHT stick up/down = pitch (push = nose
    //            down), left/right = roll. Right trigger boosts, left stick click levels you.
    //   DESKTOP: W/S throttle, A/D yaw, Up/Down pitch, Left/Right roll; LShift boosts, RShift+Backspace levels.
    // It FLIES like one: lift along your body's up (throttle in the middle hovers you when level), gravity,
    // air drag; tilt and the lift carries you that way.
    class RotatorModule : public Module {
    public:
        // Unity's convention exactly: (x, y, z, w), and a * b meaning "b first, then a".
        struct Quat { float x = 0, y = 0, z = 0, w = 1; };

        RotatorModule();

        void OnUpdate()     override;
        void OnLateUpdate() override;
        void OnEnable()     override;
        void OnDisable()    override;

        // Back to level, animated, WITHOUT switching off -- the keys stay live.
        void ResetUpright();

        // Called from the Camera.FireOnPreCull / FireOnPostRender detours (game thread, while drawing).
        void CamPreCull(void* cam);
        void CamPostRender(void* cam);
        // A mirror's nested render re-posed the camera: the lean goes back on (see rotator.cpp).
        void ReassertView();
        // Just before the main camera draws: make Unity draw from the leaned camera (see rotator.cpp).
        void CamPreRender(void* cam);
        // Right after onPreCull, where a mirror has just rendered: the fix + what Unity holds (see rotator.cpp).
        void AfterPreCull();
        // Right after VRChat rendered one mirror for one camera (see rotator.cpp).
        void AfterMirror(void* cam);

        float m_turnSpeed   = 90.f;    // degrees per second on the arrow keys / full stick
        float m_flySpeed    = 5.f;     // metres per second flying (the drone: its top speed, tilted on its side)
        bool  m_noclip      = true;    // desktop: CharacterController off while rotating
        bool  m_invertPitch = false;
        bool  m_drone       = false;   // Rotator/Drone: the ROTATION DRONE card

    private:
        void  Engage(void* root, void* api);
        void  Disengage();
        void  RestoreAll();            // body and view back to exactly what VRChat had
        void* ViewNode();
        bool  FindNeckPitch();         // VRChat's own up/down look stop, found by shape
        void  HoldLookLimit();         // hold it open while we are on, so the view can loop like an FPV drone
        void  RestoreLookLimit();      // and give the player their own numbers back
        bool  HipsLocal(void* root, float out3[3]);
        void  HoldState(void* api);
        void  EnsureCameraHooks();

        bool   m_engaged = false;
        void*  m_root = nullptr;
        void*  m_api = nullptr;
        bool   m_vr = false;
        void*  m_cc = nullptr;             // the CharacterController we switched off (desktop)
        bool   m_gravityHeld = false;
        float  m_gravityOriginal = 1.f;
        bool   m_speedsHeld = false;
        float  m_savedWalk = 2.f, m_savedStrafe = 2.f, m_savedRun = 4.f;

        Quat   m_tilt;                     // body-local turn away from VRChat's upright body
        Quat   m_D;                        // this frame's turn in world space (late phase -> camera)
        Quat   m_lastD;                    // the last non-identity frame's (aims the flight)
        float  m_pivot[3] = { 0, 0, 0 };   // this frame's pivot (the hips, world)
        float  m_anchor[3] = { 0, 0, 0 };  // the upright root's position, ours while rotating
        float  m_hipsLocal[3] = { 0, 1, 0 };   // the pivot in root-local space, taken upright
        void*  m_hipsAvatar = nullptr;     // the avatar the pivot was taken from

        bool   m_bodyOn = false;           // the root is turned right now
        Quat   m_bodyBase;                 // its rotation before the turn
        bool   m_viewOn = false;           // the camera is ours right now (this drawn frame)
        void*  m_view = nullptr;           // TrackingVolume's child above the camera
        void*  m_camXf = nullptr;          // the main camera's transform -- the view we drive
        Quat   m_viewLocalRot;             // the camera's local rotation before we took it
        float  m_viewLocalPos[3] = { 0, 0, 0 };
        // VRChat aims the view itself; we only open its up/down stop while the rotator is on.
        void*  m_neckComp = nullptr;       // the neck behaviour that owns the desktop look
        int    m_pitchLimOff = -1;         // its up/down stop, found by shape (names change per build)
        float  m_pitchLimSaved[2] = { 0.f, 0.f };
        bool   m_pitchLimHeld = false;
        void*  m_mainCam = nullptr;        // Camera.main (component), the camera that gets the turn
        int    m_viewHits = 0;             // frames the view was turned (said once, checked once)
        Quat   m_viewSetRot;               // the leaned rotation the camera was given this frame
        float  m_viewSetPos[3] = { 0, 0, 0 };   // ...and where the eye was put
        bool   m_viewMovedEye = false;     // the eye was moved this frame (a lean > 0)
        int    m_viewReposed = 0;          // times a mirror's render re-posed the camera (said once)
        bool   m_mirrorThisFrame = false;  // another camera (a mirror) rendered inside this frame
        int    m_diagMirror = 4;           // frames WITH a mirror still to measure into the journal
        int    m_diagPlain = 2;            // frames WITHOUT one, for comparison
        int    m_mirrorFixes = 0;          // frames the mirror fix ran (said once)
        int    m_diagDrawMirror = 4;       // frames WITH a mirror: what the draw really used
        int    m_diagDrawPlain = 2;        // ...and without one
        int    m_mirrorIn = 0;             // mirror renders seen INSIDE our lean window (census)
        int    m_mirrorOut = 0;            // ...and outside it
        int    m_mirrorReposed = 0;        // ...after which the camera had lost the lean
        double m_censusAt = 0.0;           // next census line
        double m_engagedAt = 0.0;
        bool   m_hookWarned = false;

        float  m_av[3] = { 0, 0, 0 };      // smoothed pitch / yaw / roll rates, deg/s
        float  m_vel[3] = { 0, 0, 0 };     // the drone's velocity, m/s (world)
        bool   m_droneWas = false;         // the mode last ticked (a switch starts the drone at rest)
        bool   m_leveling = false;
        double m_lastTick = 0.0;
    };
}
