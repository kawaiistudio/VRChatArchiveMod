#pragma once
#include "gcref.hpp"
#include "module.hpp"

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace VRCA {

    // PLAYER GRAB -- mod users grab and throw EACH OTHER (the C# PlayerGrabModule, ported).
    //
    // VRChat lets no client move another player's avatar, so this is COOPERATIVE: the player being
    // held moves THEMSELVES -- their own client, VRChat's own VRCPlayerApi.SetVelocity -- to follow
    // the grabber's hand. Nothing is streamed: the held client reads the grabber's hand BONE locally,
    // because VRChat already syncs everyone's avatar bones and gestures to everyone.
    //
    // TWO WAYS IN, as in C#:
    //   * LOCAL DETECTION (no network at all): while YOUR switch is on, your client watches the other
    //     players' hands. A hand near one of your bones holding a FIST (VRChat's gesture 1, read off
    //     their avatar's animator) grabs you; the fist is the heartbeat, opening it throws you.
    //     Proximity alone is never used: anyone brushing past would take you with them.
    //   * THE RELAY (a handshake through the Archive server, /api/grab/send + a long poll on
    //     /api/grab/poll, carried by the desktop client's /va-post so it rides the client's own
    //     session): GRAB PLAYER YOU AIM AT on desktop, or a VR grip (your own fist gesture in VR)
    //     near another mod user's body, asks them; their client answers ack / nack and follows your
    //     hand while your "hold" heartbeat arrives; "release" throws them.
    //
    // CONSENT: your client only ever follows someone while YOUR switch is on. Nothing can move you
    // while it is off, mod on the other side or not. WASD / the stick breaks free (AllowEscape).
    // ON BY DEFAULT since 3.9.513 (owner), its on/off kept between sessions; the local detection (any
    // player's fist, mod or not) is a separate setting, off by default -- by default only mod users
    // grab you, through the relay, and the server binds each usr_ to the account polling it.
    //
    // The throw: the held player's velocity over the last two frames x ThrowForce, and the horizontal
    // part is kept alive for Inertia seconds so VRChat's ground friction does not kill the flight.
    class PlayerGrabModule : public Module {
    public:
        PlayerGrabModule();
        ~PlayerGrabModule() override;
        void OnUpdate()  override;
        void OnEnable()  override;
        void OnDisable() override;

        // Desktop: grab the mod user under the crosshair, or release the one being held.
        void GrabOrReleaseAimed();

        float m_follow      = 1.f;     // how hard the held player is pulled to the hand (0.2..3)
        float m_throwForce  = 3.f;     // throw velocity multiplier (0..8)
        float m_inertia     = 0.8f;    // seconds the throw's horizontal momentum is kept (0..4)
        float m_reach       = 0.35f;   // VR grip: how close the hand must be to a body bone (m)
        float m_aimRange    = 12.f;    // desktop aim: how far the crosshair reaches (m)
        bool  m_allowEscape = true;    // WASD / stick breaks free
        // Local fist detection (3.9.513: off by default). It reacts to ANY player's fist near you, mod or
        // not -- with Player Grab now ON by default that would be strangers' handshakes lifting you.
        bool  m_anyoneCanGrab = false;

        struct Relay;                  // the HTTP side, shared with its worker threads

    private:
        struct Person { void* api = nullptr; std::string userId, name; bool local = false; };

        void TurnOff(char const* why);
        void TryStart();               // the relay starts once the local user id is readable (ON by default)
        bool m_started = false, m_announce = false;
        void Say(std::string const& status);
        void RefreshRoster(double now, bool force = false);
        Person const* FindEntry(std::string const& uid) const;
        [[nodiscard]] bool ApiLive(void* api) const;

        void Send(std::string const& to, char const* kind, std::string const& hand);
        void PumpInbox();
        void HandleEvent(std::string const& from, std::string const& kind, std::string const& hand);

        void PollVrGrips();
        void OnGripPressed(char const* hand);
        void BeginGrab(Person const& target, char const* hand);
        void ReleaseHeld();
        Person const* NearestByBones(float const handPos[3], float reach) const;
        Person const* NearestToCrosshair(float range) const;

        void LocalDetect(double now);
        void OnGrabRequest(std::string const& from, std::string const& hand);
        void BeginHeld(Person const& who, std::string const& hand, char const* how);
        void HeldUpdate(double now);
        void OnReleased();
        void InertiaUpdate(double now);
        void ReleaseSelf(bool zeroVelocity);
        [[nodiscard]] bool WantsToEscape();
        int  GestureOf(void* api, std::string const& hand);

        std::shared_ptr<Relay> m_relay;

        // roster, refreshed every two seconds (Player::All resolves far more than this needs)
        std::vector<Person> m_roster;
        std::vector<void*>  m_liveApis;
        double m_rosterAt = -10.0;
        void*  m_localApi = nullptr;
        std::string m_me;

        // humanoid animators, per player api, re-found every two seconds (an avatar swap rebuilds them)
        struct Anim { GcRef animator; double at = -10.0; };
        std::unordered_map<void*, Anim> m_anims;

        // grabber side
        std::string m_pendingUid, m_pendingName, m_holdingUid, m_holdingName, m_holdingHand = "R";
        double m_pendingAt = 0.0, m_nextHold = 0.0;
        bool   m_gripL = false, m_gripR = false;

        // held side
        std::string m_heldByUid, m_heldByName, m_heldHand;
        void*  m_holderApi = nullptr;
        bool   m_heldLocal = false;
        float  m_startHand[3]{}, m_startMe[3]{}, m_p1[3]{}, m_p2[3]{};
        float  m_dt1 = 0.016f;
        double m_lastHoldAt = 0.0, m_handMissingSince = 0.0;
        float  m_inertiaVel[3]{};
        double m_inertiaUntil = 0.0;
        float  m_inertiaTotal = 0.f;
        double m_nextDetect = 0.0;
        bool   m_saidNoGesture = false;

        double m_lastTick = 0.0;
        float  m_dt = 0.016f;

    public:
        // "", "holding X" or "held by X" -- the client's GRAB PLAYERS card reads it.
        std::string m_stateText;
    };
}
