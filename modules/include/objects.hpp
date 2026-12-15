#pragma once
#include "gcref.hpp"
#include "module.hpp"

#include <string>
#include <vector>

namespace VRCA {

    // THE HELD-OBJECT LEDGER, shared by every feature that moves the world's props.
    //
    // Taking a prop means changing it: its rigidbody is frozen kinematic so physics stops fighting
    // the per-frame writes, and its position is driven. ALL OF THAT IS RECORDED, because the ledger
    // is the only thing that can put the world back.
    //
    // TWO RULES PAID FOR IN THE C# MODULES:
    //   * A dead object is dropped, but a LIVE one that merely threw is RESTORED FIRST. Dropping a
    //     live prop from the ledger leaves it permanently kinematic, re-parented and wherever the
    //     feature had moved it, with nothing left that could ever put it back.
    //   * Objects are moved through the RIGIDBODY (MovePosition) when they have one. Writing
    //     transform.position on a kinematic body leaves its velocity at zero, VRChat serialises
    //     that zero, and remote clients have nothing to extrapolate -- they see a stutter of
    //     samples instead of motion.
    struct HeldObject {
        void* transform = nullptr;
        void* gameObject = nullptr;
        void* body = nullptr;          // Rigidbody, or null
        bool  addedBody = false;       // we created it, so we destroy it again
        bool  wasKinematic = false;
        int   wasInterpolation = 0;
        bool  wasGravity = true;
        float pos[3]{};
        float rot[4]{};
        float phase = 0.f;             // its place in the ring
        float tilt = 0.f;
        float ox = 0.f, oz = 0.f;      // its fixed spot on the platform disc
        void* collider = nullptr;      // forced solid by the elevator (null = untouched)
        bool  colWasEnabled = true;
        bool  colWasTrigger = false;
    };

    // NETWORK OWNERSHIP, shared by every feature that moves props for everyone (the Elevator, Float
    // Objects, Object Orbit, the Mark and its object clips).
    //
    // NETWORKED OBJECTS ONLY. Networking.SetOwner -- and IsOwner -- on plain world geometry makes
    // VRChat dereference network state that was never allocated and the process dies; no handler
    // can catch it. A VRC_Pickup or a VRCObjectSync on the object itself is what makes it ownable,
    // so every call below proves that first. Game thread only.
    namespace Ownership {
        // A Pickup or an ObjectSync component on the GameObject itself.
        [[nodiscard]] bool IsNetworked(void* gameObject);
        // True when the local player owns it. False for a non-networked object (never asked).
        // `knownNetworked` skips the component walk when the caller already proved it.
        [[nodiscard]] bool IsMine(void* gameObject, bool knownNetworked = false);
        // Networking.SetOwner(local player, go) unless we already own it. True when it is ours (now
        // or already); false for a non-networked object, which is never touched.
        bool Take(void* gameObject);
    }

    // OBJECT ORBIT -- the world's loose props spun in a ring around someone, or around a point in
    // the world (the Mark's anchor).
    class ObjectOrbitModule : public Module {
    public:
        ObjectOrbitModule();
        void OnUpdate()  override;
        void OnDisable() override;
        [[nodiscard]] std::string const& Target() const { return m_target; }

        // TRANSFORM CENTRE: orbit around a world object rather than a player -- the Mark hands its
        // anchor here. The ring follows the transform while it lives and stops (objects put back)
        // the moment it is destroyed: a cleared mark or a world change. `label` is what the client's
        // objectOrbitCenter reads ("mark"). `synced` = owned and moved for everyone (networkable
        // pickups only, capped at 40: each owned object is its own ObjectSync stream).
        void StartAround(void* centerTransform, std::string const& label, bool synced);
        // The transform being orbited, or null when the centre is a player (or nothing).
        [[nodiscard]] void* CenterTransform() const { return m_centerT.Get(); }

        float m_radius = 2.5f;
        float m_height = 1.f;
        float m_speed  = 90.f;
        float m_range  = 30.f;
        int   m_count  = 0;            // 0 = as many as the world has
        bool  m_spin   = true;

    private:
        void Start(std::string const& userId);
        void Stop(char const* why);
        bool Center(float out3[3]) const;

        std::vector<HeldObject> m_held;
        std::string             m_target;
        GcRef                   m_centerT;          // set = transform centre (m_target empty)
        std::string             m_centerLabel;
        bool                    m_synced = false;
        double                  m_nextOwn = 0.0;
        float                   m_angle = 0.f;
        double                  m_lastTick = 0.0;
    };

    // ELEVATOR -- the C# ElevatorModule: the world's loose props gathered into a PLATFORM under a
    // player and driven straight up. It only ever moves OBJECTS: VRChat lets no client move another
    // player's avatar, and this does not try to. Whoever stands on the platform rides it the way they
    // ride any world lift -- their own client's physics carries them.
    //
    // SYNCED (default): the props are real VRC_Pickups taken with the SDK's Networking.SetOwner, so
    // VRChat broadcasts them and the RIDER SEES the platform under their feet -- without that the
    // platform exists on your screen only and the person you target has nothing to stand on.
    // LOCAL: any loose prop, your screen only.
    //
    // The ride: the platform appears StartDepth under the feet, SITS STILL for SettleSeconds (time for
    // the ownership and the positions to reach everyone and for the rider to land on it), then rises
    // at ClimbSpeed up to MaxHeight, always kept under the rider in X/Z. AutoCorrect is the predictive
    // glue: it leads the rider's movement, noses the plane just above their predicted feet and catches
    // a fall the same tick.
    class ElevatorModule : public Module {
    public:
        ElevatorModule();
        void OnUpdate()  override;
        void OnDisable() override;
        // The rider's user id while a platform runs (the QuickMenu user card's ON state).
        [[nodiscard]] std::string const& Target() const { return m_target; }

        int   m_count       = 0;       // 0 = all (local up to 400, synced up to 40)
        float m_range       = 0.f;     // 0 = the whole world
        float m_climbSpeed  = 1.5f;
        float m_maxHeight   = 15.f;    // 0 = keep rising
        float m_radius      = 0.f;     // 0 = every prop on one point: one solid block under the feet
        float m_startDepth  = 0.1f;
        bool  m_autoCorrect = false;
        float m_lead        = 0.2f;
        float m_settle      = 2.f;
        bool  m_synced      = true;
        // The client's number boxes on the PLAYERS page. 0 = use the setting above.
        float m_speedOverride  = 0.f;
        float m_heightOverride = 0.f;

    private:
        void  Start(std::string const& userId);
        void  Stop(char const* why);
        float ClimbSpeed() const;
        float MaxHeight() const;

        std::vector<HeldObject> m_held;
        std::string m_target, m_targetName;
        void*  m_api = nullptr;        // the rider, checked against the live player list every tick
        bool   m_isSynced = false;
        int    m_owned = 0;
        float  m_platformY = 0.f, m_startY = 0.f;
        float  m_base[3]{}, m_prev[3]{};
        bool   m_prevValid = false;
        double m_startTime = 0.0, m_nextOwn = 0.0, m_lastTick = 0.0;
    };

    // FLOAT OBJECTS -- gravity removed from every pickup in the world, per object.
    //
    // Rigidbody.useGravity = false on each body, never global Physics gravity: that would also stop
    // lifts, doors and physics puzzles for you. Re-swept every two seconds so pickups that appear
    // later float too, and every body's own flag is put back when it is switched off.
    class FloatObjectsModule : public Module {
    public:
        FloatObjectsModule();
        void OnUpdate()  override;
        void OnDisable() override;

        float m_range = 100000.f;      // the whole world by default
        bool  m_synced = true;         // FloatObjects/Synced: take ownership so everyone sees it float

    private:
        struct Floated { GcRef body; bool wasGravity = true; };
        std::vector<Floated> m_bodies;
        double               m_next = 0.0, m_nextReassert = 0.0;
    };
}
