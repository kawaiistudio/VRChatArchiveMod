#pragma once
#include "module.hpp"
#include "player.hpp"

#include <unordered_set>
#include <vector>

namespace VRCA {

    // MOVEMENT -- run / walk / strafe / jump / gravity.
    //
    // Re-applied every frame rather than set once: a world (and every avatar load) writes its own
    // values back, so a one-shot set looks like the feature "stopped working" a minute later.
    // WALK / RUN / STRAFE / JUMP -- your own locomotion, through VRChat's own setters.
    //
    // These are the sanctioned per-player API (VRCPlayerApi.SetWalkSpeed and friends), the same
    // calls a world's Udon uses for a race or for mud. Local player only; nothing is sent.
    //
    // Three rules carried over from the C# module, each one a bug that was paid for:
    //   * PER CHANNEL. A switch that is OFF is left ENTIRELY to the world. Writing a captured
    //     original every frame pinned jump to whatever was read at spawn -- a world that spawns
    //     with jump disabled then made jumping impossible for the session, with the switch off.
    //   * CAPTURE ONCE PER WORLD, and never while our own values are applied. The local api is
    //     briefly null around a respawn; re-capturing then records OUR numbers as the world's.
    //   * ZERO IS "HANDS OFF", NOT "CANNOT JUMP". A jump impulse of 0 is physically valid and the
    //     slider reaches it, so it hands the channel back instead of taking jumping away.
    //
    // Re-applied ten times a second, not every frame: worlds write locomotion back constantly, and
    // at 100+ fps four il2cpp setters per frame measured 180 ms per second in the C# mod.
    class MovementModule : public Module {
    public:
        MovementModule();
        void OnUpdate()  override;
        void OnDisable() override;

        // Per-channel switches and their values, all bound into the client's settings registry.
        bool  m_walkOn = false, m_runOn = false, m_jumpOn = false;
        float m_walk = 2.f, m_strafe = 2.f, m_run = 4.f, m_jump = 3.f;   // VRChat's own stock values

        // RESET MOVEMENT: every channel let go, so the next pass hands the world's own values back.
        // Without it a force jump left on re-wrote the impulse ten times a second over the reset.
        static void ReleaseAll();

    private:
        void Capture(void* api);

        bool  m_captured = false;
        // The player object the world's values were learned on. A new one (world change, rejoin) starts
        // with VRChat's stock reset and the new world's own settings: everything is learned again (3.9.613).
        void* m_api = nullptr;
        bool  m_wasWalk = false, m_wasRun = false, m_wasJump = false;
        // READ BACK: what we wrote last pass, and whether the world put its own value back in between.
        // A channel the world fights is re-applied every frame instead of ten times a second.
        float m_wroteWalk = -1.f, m_wroteRun = -1.f, m_wroteJump = -1.f;
        bool  m_fightWalk = false, m_fightRun = false, m_fightJump = false;
        float m_origWalk = 2.f, m_origStrafe = 2.f, m_origRun = 4.f, m_origJump = 3.f;
        double m_nextApply = 0.0;
    };

    // FLY -- the VRChat Archive fly, not a gravity trick.
    //
    // It PINS the VRCPlayer[Local] root transform every frame. Editing world gravity disturbs the
    // whole scene and VRChat fights a velocity push, but the controller follows its transform, so
    // writing the position is what actually flies. With no key held the last position is
    // re-asserted, which is why you float instead of sinking.
    //
    // Three things travel with it, exactly as in the C# module:
    //   * velocity is zeroed every frame, so gravity never accumulates;
    //   * walk / strafe / run are forced to 0 and restored on exit, or VRChat's animator plays
    //     strafe walks that twist the spine into the first-person camera;
    //   * NOCLIP follows fly on and off -- the local non-trigger colliders are disabled and put
    //     back from a ledger, re-asserted each frame because VRChat re-enables them on avatar load.
    //
    // Controls: WASD (ZQSD too) relative to the camera, E up, Q down, Shift boost, Ctrl+F toggles.
    //
    // IN A HEADSET (3.9.653, owner: "en VR c'est horrible ... ca devrait etre link a la tete comme les gogoloco"):
    //   * the spot is NOT re-asserted. VRChat moves the player to follow the head -- every step in the room, every
    //     turn about the head -- and putting the root back each frame undid exactly that, every frame. Only the
    //     ALTITUDE is held; what VRChat does to the floor position is left alone and the sticks add to it;
    //   * nothing may sink between two frames, so the player's own gravity strength is held at 0 (VRChat's
    //     per-player switch, the Rotator's: local to you, the world's physics untouched) and put back on exit;
    //   * the left stick flies where the HEAD points (VrLevel on: level, like a drone), sideways always level;
    //     the right stick climbs only when it is pushed more up/down than sideways (a turn is never perfectly
    //     horizontal, and its stray tilt used to climb), sideways stays VRChat's own turn; a trigger is fast.
    class FlyModule : public Module {
    public:
        FlyModule();
        void OnUpdate()  override;
        void OnEnable()  override;
        void OnDisable() override;

        float m_speed      = 6.f;    // metres per second
        float m_boostSpeed = 18.f;   // with Shift held
        bool  m_noclip     = true;   // noclip follows fly
        bool  m_vrLevel    = false;  // VR: level flight like a drone; off (3.9.653 default): the left stick flies where the head points

    private:
        void SetNoclip(bool on);
        void ReassertNoclip();

        struct HeldCollider { void* collider; bool wasEnabled; };
        std::vector<HeldCollider> m_disabled;

        float m_hold[3]{};
        bool  m_hasHold = false;
        bool  m_hotkeyWasDown = false;
        bool  m_noclipOn = false;
        bool  m_speedsSuppressed = false;
        float m_savedWalk = 2.f, m_savedStrafe = 2.f, m_savedRun = 4.f;
        double m_lastTick = 0.0;
        double m_lastTeleportSaid = -1e9;      // the "teleported while flying" line, at most every 2 s
        // VR: the player's gravity strength held at 0, and what it was
        bool  m_gravityHeld = false;
        float m_savedGravity = 1.f;
        // VR, the first 5 s of a flight: what VRChat itself did to the position between two frames (said once)
        bool   m_vrCheckArm = false, m_vrHasLast = false;
        double m_vrCheckUntil = 0.0;
        float  m_vrLast[3]{}, m_vrMaxSide = 0.f, m_vrMaxDrop = 0.f;
    };

    // JETPACK -- hold jump to rise (owner, 2026-10-09: "ajoute ça dans mon mod, section mouvement").
    //
    // IN A HEADSET (3.9.653): jump is read the way the other VR buttons are (Player::VrJumpHeld), and the right
    // stick pushed UP thrusts too -- VRChat gives that direction nothing to do, and the stick is the one VR input
    // the journal shows this mod reading in every session.
    //
    // While jump is held -- Space on desktop, VRChat's own Jump action in VR -- your upward speed is
    // set to the thrust every frame; what you do sideways stays yours, and gravity takes over again
    // the moment you let go. VRChat's own VRCPlayerApi.SetVelocity on the local player, the call a
    // world's launch pad uses: nothing is sent, the others see you rise the way they see you jump.
    //
    // Space counts only in gameplay: the game window focused AND the cursor locked -- a space typed
    // in VRChat's search field or keyboard (cursor free) must not launch you. It stands down while
    // Fly is on (Fly holds your position itself).
    class JetpackModule : public Module {
    public:
        JetpackModule();
        void OnUpdate() override;

        float m_thrust = 5.f;        // metres per second upward while jump is held
    private:
        Module* m_fly = nullptr;
    };

    // GRAVITY -- turn it off and float.
    //
    // READ THIS BEFORE EXPECTING A PRANK: gravity is simulated by each client for itself. This
    // changes YOUR gravity on YOUR machine. Everyone else keeps falling normally, and on their
    // screens you are simply a player drifting upward. There is no API to set somebody else's.
    //
    // TWO INDEPENDENT SWITCHES, because they break different things:
    //   PLAYER -- VRCPlayerApi.SetGravityStrength on you. Sanctioned SDK call, the same one worlds
    //             use for low-gravity rooms. Reversible, affects nothing but you.
    //   WORLD  -- Physics.gravity, which floats every loose rigidbody on your client. This one can
    //             genuinely break a world FOR YOU: lifts, physics puzzles and doors that rely on
    //             falling stop working. So it is off by default.
    //
    // A FLAG IS ONLY CLEARED ONCE THE RESTORE LANDED. The local api is momentarily null around a
    // respawn -- which is also when VRChat resets gravity -- and dropping the record there left
    // the player floating for the rest of the session with the switch reading OFF.
    class GravityModule : public Module {
    public:
        GravityModule();
        void OnUpdate()  override;
        void OnDisable() override;

        bool m_playerOff = true;
        bool m_worldOff  = false;

    private:
        bool  m_playerApplied = false;
        float m_originalPlayer = 1.f;
        bool  m_worldApplied = false;
        float m_originalWorld[3]{ 0.f, -9.81f, 0.f };
    };

    // SELF HIDE -- your own avatar is not drawn on YOUR screen; everyone else still sees it.
    //
    // NOTHING OF IT SEEN OR HEARD, ON YOUR SIDE ONLY (owner, 2026-10-08: "je dois rien voir, rien
    // entendre de l'avatar" -- "le networked de l'avatar doit pas changer"): its renderers (particles,
    // trails and lines included), audio, lights, cameras, projectors and cloth switched off, its
    // particle systems stopped -- on the avatar, its mirror copy and the first-person shadow copy. Its
    // Animator, Contacts, constraints and PhysBones keep running: the avatar the others see is unchanged.
    //
    // Not "refuse the bundle": refusing your own avatar makes VRChat fall back to the error robot
    // and complain, and what the others see is unaffected either way. The avatar loads normally
    // and its renderers are held off.
    //
    // HELD OFF EVERY FRAME. VRChat writes those flags itself on the local avatar (first-person
    // head hiding, mirrors) and undoes a once-a-second pass between passes, which is exactly how
    // an earlier version could report "823 renderers hidden" with the avatar plainly visible. So
    // every frame each tracked renderer gets enabled = false AND forceRenderingOff = true, and the
    // set is re-collected once a second under the avatar root and under any MirrorClone.
    //
    // A DEAD RENDERER IS FORGOTTEN, A THROWING ONE IS PUT BACK FIRST. The ledger is the only record
    // of what was switched off: dropping a live renderer from it leaves a permanently invisible
    // piece of the avatar that switching the feature off cannot bring back.
    //
    // HELD AGAIN AFTER THE ANIMATOR (3.9.641). The avatar's Animator evaluates after every Update and
    // before the frame renders: a component its animations switch on (measured live 2026-10-22: a 1x1
    // camera re-enabled every frame) was back on for the render whatever OnUpdate had done. A sound or a
    // light animated the same way would have played or lit. The same hold now runs a second time in
    // OnLateUpdate (the engine's PostLateUpdate anchor, after the Animator). Renderers were never at
    // risk: forceRenderingOff is not an animatable property.
    //
    // AN AVATAR CHANGE IS NEVER SEEN OR HEARD (3.9.642; owner, 2026-10-22: "meme le changement d'avatar
    // je dois pas le voir ni le sentir", "le micro delai entre les changements d'avatar je dois meme
    // pas voir ca"). Two gaps closed: (1) the new avatar -- VRChat's loading stand-in first, then the
    // real one, then its mirror and shadow copies -- was only found by the once-a-second scan, so it
    // showed and played its sounds for up to a second; Watch() now compares ForwardDirection's children
    // every frame (both passes) and takes a new one the frame it appears, before it draws. (2) A swap
    // used to RESTORE the old ledger first, which put the outgoing avatar and its copies back on screen
    // for the frames they still lived; the old pieces now stay held until VRChat destroys them (and
    // are restored only when Self Hide is switched off).
    class SelfHideModule : public Module {
    public:
        SelfHideModule();
        void OnUpdate()     override;
        void OnLateUpdate() override;
        void OnDisable()    override;
    private:
        void RestoreAll();
        int  Take(void* rootGameObject);
        int  HoldFrame();                    // every held piece off again; returns how many were back on
        void Watch();                        // every frame: a new avatar / copy is taken the frame it appears
        void NewAvatar(void* root);          // a new ledger owner, WITHOUT restoring the outgoing pieces
        bool m_saidLate = false;             // the late pass's catch is said once per avatar
        void*  m_fwd = nullptr;              // the local player's ForwardDirection transform
        double m_nextFwd = 0.0;              // its lookup is throttled while the player is not there
        std::vector<void*> m_kids;           // ForwardDirection's children seen last frame
        bool   m_kidsKnown = false;

        // kind 0: a Renderer (enabled + forceRenderingOff), 1: a component with an enabled flag
        // (audio, light, camera, projector, cloth, PhysBone), 2: a ParticleSystem (stopped and cleared).
        struct Held { void* renderer; bool wasEnabled; int kind = 0; };
        int    m_count[3] = { 0, 0, 0 };
        std::vector<Held>         m_held;
        std::unordered_set<void*> m_known;   // membership, so a 800-renderer avatar is not O(n^2)
        void*  m_root = nullptr;             // the avatar root the ledger belongs to
        double m_next = 0.0;
    };
}
