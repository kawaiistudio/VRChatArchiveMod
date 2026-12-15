#include "pickups.hpp"
#include "obf.hpp"
#include "bridge.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "grabmath.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "objects.hpp"
#include "pickuprules.hpp"
#include "player.hpp"
#include "screenui.hpp"
#include "unity.hpp"
#include "worldobjects.hpp"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>

namespace VRCA {

namespace {
    #define kPickup OBF("VRC.SDKBase.VRC_Pickup")

    bool Key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

    // VRC_Pickup's three locks are FIELDS, not properties, on this SDK: reading them through a
    // getter that does not exist would quietly return nothing and the unlock would do nothing.
    int FieldOff(char const* name) {
        void* k = Il2::FindClass(kPickup);
        if (!k) return -1;
        void* it = nullptr;
        while (void* f = Il2::NextField(k, &it)) {
            if (Il2::FieldIsStatic(f)) continue;
            char const* fn = Il2::FieldName(f);
            if (fn && std::strcmp(fn, name) == 0) return Il2::FieldOffsetOf(f);
        }
        return -1;
    }
    int OffPickupable() { static int o = FieldOff("pickupable");    return o; }
    int OffProximity()  { static int o = FieldOff("proximity");     return o; }
    int OffTheft()      { static int o = FieldOff("DisallowTheft"); return o; }

    bool  RdBool (void* o, int off)            { return off > 0 && *reinterpret_cast<unsigned char*>(static_cast<char*>(o) + off) != 0; }
    void  WrBool (void* o, int off, bool v)    { if (off > 0) *reinterpret_cast<unsigned char*>(static_cast<char*>(o) + off) = v ? 1 : 0; }
    float RdFloat(void* o, int off)            { return off > 0 ? *reinterpret_cast<float*>(static_cast<char*>(o) + off) : 0.f; }
    void  WrFloat(void* o, int off, float v)   { if (off > 0) *reinterpret_cast<float*>(static_cast<char*>(o) + off) = v; }

    bool PickupIsHeld(void* pickup) {
        static void* m = nullptr;
        static bool looked = false;
        if (!looked) { looked = true; if (void* k = Il2::FindClass(kPickup)) m = Il2::FindMethodIn(k, OBF("get_IsHeld"), 0); }
        if (!m) return false;
        void* r = Il2::Invoke(m, pickup, nullptr);
        return r && *reinterpret_cast<unsigned char*>(static_cast<char*>(r) + 0x10) != 0;
    }

    // FindObjectsByType(None) when the build has it (3.9.534, perf): the same active objects as
    // FindObjectsOfType, without the sort by instance id that made a pickup scan cost tens of ms. The
    // order does not matter here -- every pickup is visited.
    void* FindByTypeUnsorted() {
        void* k = Il2::FindClass(OBF("UnityEngine.Object"));
        if (!k) return nullptr;
        void* it = nullptr;
        while (void* m = Il2::NextMethod(k, &it)) {
            char const* n = Il2::MethodName(m);
            if (!n || std::strcmp(n, OBF("FindObjectsByType")) != 0 || Il2::MethodParamCount(m) != 2) continue;
            void* p0 = Il2::MethodParamClass(m, 0);
            void* p1 = Il2::MethodParamClass(m, 1);
            char const* n0 = p0 ? Il2::ClassName(p0) : nullptr;
            char const* n1 = p1 ? Il2::ClassName(p1) : nullptr;
            if (n0 && n1 && std::strcmp(n0, "Type") == 0 && std::strcmp(n1, OBF("FindObjectsSortMode")) == 0) return m;
        }
        return nullptr;
    }

    std::vector<void*> AllPickups() {
        std::vector<void*> out;
        static void* byType = FindByTypeUnsorted();
        static void* findAll = Il2::FindMethod(OBF("UnityEngine.Object"), OBF("FindObjectsOfType"), 1);
        void* k = Il2::FindClass(kPickup);
        if ((!byType && !findAll) || !k) return out;
        static void* cgt = Il2::Export("il2cpp_class_get_type");
        static void* tgo = Il2::Export("il2cpp_type_get_object");
        if (!cgt || !tgo) return out;
        using CGT = void*(*)(void*); using TGO = void*(*)(void*);
        void* ty = reinterpret_cast<CGT>(cgt)(k);
        void* sysType = ty ? reinterpret_cast<TGO>(tgo)(ty) : nullptr;
        if (!sysType) return out;
        void* arr = nullptr;
        if (byType) {
            int none = 0;
            void* a[2] = { sysType, &none };
            arr = Il2::Invoke(byType, nullptr, a);
        } else {
            void* a[1] = { sysType };
            arr = Il2::Invoke(findAll, nullptr, a);
        }
        int n = Il2::ArrayLength(arr);
        for (int i = 0; i < n; ++i) if (void* p = Il2::ArrayAt(arr, i)) out.push_back(p);
        return out;
    }

    // WHO HOLDS IT: 0 nobody, 1 you (VRChat's own grab), 2 somebody else. When the build does not say who
    // (no currentPlayer), a held pickup counts as somebody else's: the careful answer.
    int PickupHeldBy(void* pickup) {
        if (!PickupIsHeld(pickup)) return 0;
        static void* m = nullptr;
        static bool looked = false;
        if (!looked) { looked = true; if (void* k = Il2::FindClass(kPickup)) m = Il2::FindMethodIn(k, OBF("get_currentPlayer"), 0); }
        if (!m) return 2;
        void* who = Il2::Invoke(m, pickup, nullptr);
        if (!who) return 2;
        // VRCPlayerApi says itself whether it is you (its isLocal field); the same object as yours otherwise.
        static int offLocal = -2;
        if (offLocal == -2) {
            offLocal = -1;
            if (void* k = Il2::FindClass(OBF("VRC.SDKBase.VRCPlayerApi"))) {
                void* it = nullptr;
                while (void* f = Il2::NextField(k, &it)) {
                    if (Il2::FieldIsStatic(f)) continue;
                    char const* fn = Il2::FieldName(f);
                    if (fn && std::strcmp(fn, "isLocal") == 0) { offLocal = Il2::FieldOffsetOf(f); break; }
                }
            }
        }
        if (offLocal > 0) return RdBool(who, offLocal) ? 1 : 2;
        void* me = Player::LocalApi();
        return (me && who == me) ? 1 : 2;
    }

    // The game's own window is the one in front. GetAsyncKeyState hears the whole desktop: without this a
    // middle click in a browser took or dropped an object in the game.
    bool GameHasFocus() {
        DWORD pid = 0;
        if (HWND w = GetForegroundWindow()) GetWindowThreadProcessId(w, &pid);
        return pid == GetCurrentProcessId();
    }

    // A boxed UnityEngine.Bounds read out: { Vector3 center; Vector3 extents }. False for a box that says
    // nothing -- no size at all, or not a number.
    bool ReadBounds(void* boxed, float c[3], float e[3]) {
        if (!boxed) return false;
        auto const* f = reinterpret_cast<float const*>(static_cast<char*>(boxed) + 0x10);
        for (int i = 0; i < 6; ++i) if (!std::isfinite(f[i])) return false;
        if (f[3] <= 0.f && f[4] <= 0.f && f[5] <= 0.f) return false;
        for (int i = 0; i < 3; ++i) { c[i] = f[i]; e[i] = f[3 + i] < 0.f ? 0.f : f[3 + i]; }
        return true;
    }

    // THE OBJECT'S BOX IN THE WORLD: all its meshes together -- an object built of several is aimed at as a
    // whole -- and its colliders when it shows no mesh. Particle, trail and line renderers are left out: their
    // box is the effect's, not the object's. False when it has neither: the caller then aims at its pivot.
    bool BoxOf(void* transform, float c[3], float e[3]) {
        static void* rBounds = Il2::FindMethod(OBF("UnityEngine.Renderer"), OBF("get_bounds"), 0);
        static void* cBounds = Il2::FindMethod(OBF("UnityEngine.Collider"), OBF("get_bounds"), 0);
        void* go = Unity::GameObjectOf(transform);
        if (!go) return false;
        bool any = false;
        float bc[3], be[3];
        auto add = [&]() {
            if (!any) { for (int i = 0; i < 3; ++i) { c[i] = bc[i]; e[i] = be[i]; } any = true; }
            else GrabMath::Union(c, e, bc, be);
        };
        if (rBounds) {
            for (void* r : Unity::ComponentsInChildren(go, OBF("UnityEngine.Renderer"), false)) {
                if (!Unity::IsAlive(r)) continue;
                void* k = Il2::ClassOfObject(r);
                char const* n = k ? Il2::ClassName(k) : nullptr;
                if (!n || (std::strcmp(n, "MeshRenderer") != 0 && std::strcmp(n, "SkinnedMeshRenderer") != 0)) continue;
                if (ReadBounds(Il2::Invoke(rBounds, r, nullptr), bc, be)) add();
            }
        }
        if (!any && cBounds) {
            for (void* col : Unity::ComponentsInChildren(go, OBF("UnityEngine.Collider"), false)) {
                if (!Unity::IsAlive(col)) continue;
                if (ReadBounds(Il2::Invoke(cBounds, col, nullptr), bc, be)) add();
            }
        }
        return any;
    }

    // The half-size the smallest object is given: a pen, or an object with no mesh at all, is a 12 cm box.
    constexpr float kMinHalf = 0.06f;

    bool CameraRay(float origin[3], float dir[3]) {
        static void* mainCam = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_main"), 0);
        static void* getTr   = Il2::FindMethod(OBF("UnityEngine.Component"), OBF("get_transform"), 0);
        static void* getFwd  = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("get_forward"), 0);
        if (!mainCam || !getTr || !getFwd) return false;
        void* cam = Il2::Invoke(mainCam, nullptr, nullptr);
        if (!Unity::IsAlive(cam)) return false;
        void* tr = Il2::Invoke(getTr, cam, nullptr);
        if (!tr || !Unity::GetPosition(tr, origin)) return false;
        void* f = Il2::Invoke(getFwd, tr, nullptr);
        if (!f) return false;
        auto const* ff = reinterpret_cast<float const*>(static_cast<char*>(f) + 0x10);
        dir[0] = ff[0]; dir[1] = ff[1]; dir[2] = ff[2];
        return true;
    }
}

// ============================================================================= FORCE PICKUP

ForcePickupModule::ForcePickupModule()
    : Module("Force Pickup", "unlock the pickups the world has locked, so YOU can grab them the normal way -- "
                             "nothing changes for the other players")
{
    Config::Float("Force Pickup", "Proximity",
                  "distance at which the game offers the pickup", &m_proximity, 1.f, 1000.f);
    Config::Bool ("Force Pickup", "AllowTheft",
                  "let your own grab take an object out of another player's hand (the world's no-theft rule is "
                  "lifted on your side). Only what you actually grab: nothing is taken on its own", &m_allowTheft);
    Config::Bool ("Force Pickup", "TakeOwnership",
                  "also become the network owner of every loose networked item (as the Udon tools' Take Ownership). "
                  "OFF by default: owning an item changes it for everyone. Never an item somebody is holding; "
                  "25 requests every 2 s at most", &m_takeOwnership);

    Actions::Register("forcePickup", [](std::string const&, void* u) {
        auto* m = static_cast<ForcePickupModule*>(u);
        m->SetEnabled(!m->Enabled());
    }, this);

    Actions::RegisterState([](std::string& out, void* u) {
        auto* m = static_cast<ForcePickupModule*>(u);
        out += ",\"forcePickup\":"      + Json::Bool(m->Enabled());
        out += ",\"forcePickupCount\":" + Json::Int(static_cast<long long>(m->m_unlocked.size()));
        out += ",\"forcePickupOwned\":" + Json::Int(m->Enabled() ? m->m_owned : 0);
    }, this);
}

void ForcePickupModule::OnDisable() {
    int n = 0;
    for (auto const& kv : m_unlocked) {
        void* p = kv.first;
        if (!Unity::IsAlive(p)) continue;
        WrBool (p, OffPickupable(), kv.second.pickupable);
        WrFloat(p, OffProximity(),  kv.second.proximity);
        WrBool (p, OffTheft(),      kv.second.disallowTheft);
        ++n;
    }
    m_unlocked.clear();
    m_asked.clear();
    m_ownQueue.clear();
    m_next = 0.0;
    m_relocked = 0;
    m_relockSay = 0.0;
    m_owned = 0;
    if (n) Log::Writef("Info", OBF("[ForcePickup] off -- %d object(s) locked again as before."), n);
}

void ForcePickupModule::OnUpdate() {
    double now = Engine::Time();
    // The ownership sweep's requests (the TakeOwnership setting), three a frame.
    if (!m_ownQueue.empty()) {
        int sent = 0;
        while (!m_ownQueue.empty() && sent < 3) {
            void* p = m_ownQueue.back();
            m_ownQueue.pop_back();
            if (!Unity::IsAlive(p)) continue;
            if (PickupIsHeld(p)) continue;      // grabbed by someone since the sweep: it is theirs
            void* go = Unity::GameObjectOf(p);
            if (Ownership::Take(go)) ++m_owned;
            ++sent;
        }
    }
    if (now < m_next && now > m_next - 5.0) return;
    const bool first = m_next == 0.0;
    m_next = now + 2.0;    // re-swept so pickups spawned later are unlocked too

    if (OffPickupable() <= 0) {
        Log::Warn(OBF("[ForcePickup] VRC_Pickup does not expose 'pickupable' on this build -- inactive."));
        SetEnabled(false);
        return;
    }
    if (first)
        Log::Writef("Info", OBF("[ForcePickup] on -- the locked pickups are unlocked on YOUR side only, nothing is sent to anyone "
                                "(AllowTheft %s; world-wide ownership %s)."),
                    m_allowTheft ? "on: your own grab may take what a player holds" : "off",
                    m_takeOwnership ? "ON: every loose item is asked for, never one somebody holds" : "off");

    // Drop anything that died rather than keeping a dangling pointer in the undo ledger.
    for (auto it = m_unlocked.begin(); it != m_unlocked.end(); )
        it = Unity::IsAlive(it->first) ? std::next(it) : m_unlocked.erase(it);
    if (!m_takeOwnership) m_asked.clear();
    for (auto it = m_asked.begin(); it != m_asked.end(); )
        it = Unity::IsAlive(it->first) ? std::next(it) : m_asked.erase(it);

    int added = 0, again = 0, theftBack = 0, owned = 0, asked = 0;
    m_ownQueue.clear();                  // a request the last sweep had no time to send is asked again below
    for (void* p : AllPickups()) {
        if (!Unity::IsAlive(p)) continue;

        // THE THREE LOCKS, LOOKED AT ON EVERY SWEEP (3.9.654 -- they were only looked at the first time a pickup
        // was seen, so one the world's own script locked again stayed locked, and AllowTheft switched on later did
        // nothing). The rules are PickupRules'; all of it is this game's copy of three fields -- nothing is sent.
        PickupRules::Locks cur, want;
        cur.pickupable    = RdBool(p, OffPickupable());
        cur.proximity     = OffProximity() > 0 ? RdFloat(p, OffProximity()) : m_proximity;
        cur.disallowTheft = RdBool(p, OffTheft());
        auto led = m_unlocked.find(p);
        if (PickupRules::Unlock(cur, m_proximity, m_allowTheft, want)) {
            if (led == m_unlocked.end()) {
                led = m_unlocked.emplace(p, Unlocked{ cur.pickupable, cur.proximity, cur.disallowTheft, false }).first;
                ++added;
            } else {
                ++again;             // unlocked before, locked since: the world's own script, or a setting changed
            }
            if (want.pickupable != cur.pickupable) WrBool (p, OffPickupable(), want.pickupable);
            if (want.proximity  != cur.proximity)  WrFloat(p, OffProximity(),  want.proximity);
            if (want.disallowTheft != cur.disallowTheft) { WrBool(p, OffTheft(), false); led->second.theftLifted = true; }
        }
        // AllowTheft switched off since: the world's no-theft rule is back at once, not when the module goes off.
        if (!m_allowTheft && led != m_unlocked.end() && led->second.theftLifted) {
            WrBool(p, OffTheft(), led->second.disallowTheft);
            led->second.theftLifted = false;
            ++theftBack;
        }

        // WORLD-WIDE OWNERSHIP IS A SETTING, OFF BY DEFAULT (3.9.654). It was on for everyone, and with AllowTheft
        // it also asked for what other players were HOLDING, every two seconds: a pickup whose ownership leaves
        // its holder drops out of their hand (the journal of 2026-11-10: asked on 472 sweeps in 22 minutes).
        // Switched on, it is what the Udon tools' Take Ownership does -- only networked items (SetOwner on
        // anything else kills the process), NEVER one somebody is holding whatever AllowTheft says, at most 25
        // requests a sweep, and an item that does not become ours is asked for less and less often.
        if (!m_takeOwnership) continue;
        void* go = Unity::GameObjectOf(p);
        const bool net = Ownership::IsNetworked(go);
        if (net && Ownership::IsMine(go, true)) { ++owned; m_asked.erase(p); continue; }
        if (!net || asked >= 25) continue;
        auto was = m_asked.find(p);
        if (was != m_asked.end() && now < was->second.again && now > was->second.again - 120.0) continue;
        if (!PickupRules::MayOwn(net, false, PickupIsHeld(p))) continue;
        Asked& a = m_asked[p];
        a.again = now + PickupRules::AskAgainIn(++a.times);
        ++asked;
        m_ownQueue.push_back(p);         // sent over the next frames, three at a time
    }
    if (added > 0)
        Log::Writef("Info", OBF("[ForcePickup] %zu object(s) unlocked (+%d)."), m_unlocked.size(), added);
    if (again > 0) {
        m_relocked += again;
        m_next = now + 0.5;              // something keeps locking them: looked at four times as often while it lasts
        if (now >= m_relockSay || now < m_relockSay - 60.0) {
            m_relockSay = now + 30.0;
            Log::Writef("Info", OBF("[ForcePickup] %d object(s) had been locked again (the world's own script, or a setting "
                                    "changed) -- unlocked again; %d time(s) so far."), again, m_relocked);
        }
    }
    if (theftBack > 0)
        Log::Writef("Info", OBF("[ForcePickup] AllowTheft is off: the world's no-theft rule is back on %d object(s)."), theftBack);
    m_owned = owned;
    if (asked > 0)
        Log::Writef("Info", OBF("[ForcePickup] ownership: %d item(s) yours (%d asked this sweep)."), owned, asked);
}

// ============================================================================== FORCE GRAB

ForceGrabModule::ForceGrabModule()
    : Module("Force Grab", "take the ONE object you aim at into your hand, even out of another player's hand "
                           "(middle click; VR: right stick click)")
{
    Config::Float("Force Grab", "Reach",    "how far the aim looks, in metres", &m_reach, 1.f, 200.f);
    Config::Float("Force Grab", "Aim",      "how far off an object the aim may pass and still take it, in degrees "
                                            "(0 = the aim has to pass through the object itself)", &m_aim, 0.f, 15.f);
    Config::Bool ("Force Grab", "FromHands", "an object another player is holding is taken too, when it is the one "
                                             "you aim at (off: those are left alone)", &m_fromHands);
    Config::Float("Force Grab", "Distance", "carry distance in front of the camera", &m_distance, 0.2f, 5.f);
    Config::Float("Force Grab", "Throw",    "how much of your hand's speed the object keeps when let go (0 = drop)",
                  &m_throw, 0.f, 4.f);

    // THE CLIENT'S BUTTON IS ITS OWN PRESS: drop what is held, else take what the crosshair aims at.
    // It used to call OnUpdate(), which only acts on a PHYSICAL middle click -- so the button did
    // nothing at all. A take switches the module on (the carry happens in OnUpdate); a drop from the
    // button switches it back off if the button was what switched it on.
    Actions::Register("forceGrab", [](std::string const&, void* u) {
        auto* m = static_cast<ForceGrabModule*>(u);
        if (m->Holding()) {
            std::string was = m->m_heldName;
            m->Drop();
            if (m->m_autoOn) m->SetEnabled(false);
            ScreenUI::Toast("Force Grab: dropped " + was);
            return;
        }
        // the client's button is an explicit request, so it gets an answer; a physical press with nothing
        // under the aim gets none (OnUpdate)
        if (!m->Take()) { ScreenUI::Toast("Force Grab: nothing under your aim -- aim at the object first"); return; }
        if (!m->Enabled()) { m->SetEnabled(true); m->m_autoOn = true; }
        ScreenUI::Toast("Force Grab: holding " + m->m_heldName);
    }, this);

    // forceGrab = HOLDING SOMETHING, not "module on": the client's button reads DROP while it is
    // true, and reporting the switch made it read DROP forever.
    Actions::RegisterState([](std::string& out, void* u) {
        auto* m = static_cast<ForceGrabModule*>(u);
        bool holding = m->Holding();
        out += ",\"forceGrab\":"     + Json::Bool(holding);
        out += ",\"forceGrabName\":" + Json::Str(holding ? m->m_heldName : std::string());
    }, this);
}

bool ForceGrabModule::Holding() const { return m_held && Unity::IsAlive(m_held); }

// THROWN, NOT DROPPED (3.9.516): a body that was free to move gets the hand's last speed back (Throw),
// capped at 40 m/s. Unity 6 calls it linearVelocity; the older name is the fallback.
void ForceGrabModule::Drop() {
    float speed = 0.f;
    if (m_body && Unity::IsAlive(m_body)) {
        static void* setKin = Il2::FindMethod(OBF("UnityEngine.Rigidbody"), OBF("set_isKinematic"), 1);
        if (setKin) { bool v = m_wasKinematic; void* a[1] = { &v }; Il2::Invoke(setKin, m_body, a); }
        if (!m_wasKinematic && m_throw > 0.f && m_lastAt >= 0.0) {
            static void* setVel = []() {
                void* m = Il2::FindMethod(OBF("UnityEngine.Rigidbody"), OBF("set_linearVelocity"), 1);
                return m ? m : Il2::FindMethod(OBF("UnityEngine.Rigidbody"), OBF("set_velocity"), 1);
            }();
            float v[3] = { m_vel[0] * m_throw, m_vel[1] * m_throw, m_vel[2] * m_throw };
            speed = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            if (speed > 40.f) { float k = 40.f / speed; v[0] *= k; v[1] *= k; v[2] *= k; speed = 40.f; }
            if (setVel) { void* a[1] = { v }; Il2::Invoke(setVel, m_body, a); }
        }
    }
    if (!m_heldName.empty())
        Log::Writef("Info", OBF("[ForceGrab] let go of '%s'%s."), m_heldName.c_str(),
                    speed > 0.5f ? (" -- thrown at " + std::to_string(static_cast<int>(speed + 0.5f)) + " m/s").c_str() : "");
    m_held = m_body = nullptr;
    m_heldName.clear();
    m_networked = false;
    m_lastAt = -1.0;
    m_vel[0] = m_vel[1] = m_vel[2] = 0.f;
}

void ForceGrabModule::OnDisable() { Drop(); m_autoOn = false; }

// ONLY WHAT THE AIM PASSES THROUGH (3.9.654). Until then the object taken was the candidate closest to the
// line of sight inside a 25-degree cone: a press with the crosshair on nothing still took something, somewhere
// within 30 metres. Now the aim has to pass through the object's own box -- all its meshes together -- or within
// the Aim setting of it; GrabMath (include/grabmath.hpp) holds the arithmetic and is run outside the game.
// Still no physics ray: that would need a layer mask matched to each world's own setup and would miss anything
// whose collider is a trigger. And only ever among the loose props the shared collector hands over.
bool ForceGrabModule::Take() {
    float o[3], d[3];
    // what your right hand points at in VR (the head's line of sight when it cannot be mapped)
    if (!(Player::LocalInVR() && Player::VrAimRay(Player::Hand::Right, o, d)) && !CameraRay(o, d)) return false;
    {
        float l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (l < 1e-4f) return false;
        d[0] /= l; d[1] /= l; d[2] /= l;
    }

    std::vector<void*>         cands;
    std::vector<GrabMath::Aim> aims;
    std::vector<char>          inHand;
    int   inReach = 0, leftInHand = 0, around = 0;
    void* nearest = nullptr;             // for the journal when nothing is under the aim
    void* aroundYou = nullptr;           // an object whose box you are inside
    float nearestOff = 180.f;

    for (auto const& f : WorldObjects::Collect(o, m_reach, 200, false)) {
        if (!Unity::IsAlive(f.transform)) continue;
        float p[3];
        if (!Unity::GetPosition(f.transform, p)) continue;
        ++inReach;
        float off = GrabMath::OffAngle(o, d, p);
        if (off < nearestOff) { nearestOff = off; nearest = f.transform; }
        // Its meshes are not worth reading: its pivot is far off the aim AND metres away -- its own mesh would
        // have to reach metres from its pivot to be under the aim.
        if (off > 60.f && f.dist2 > 36.f) continue;

        float c[3], e[3] = { 0.f, 0.f, 0.f };
        if (!BoxOf(f.transform, c, e)) { c[0] = p[0]; c[1] = p[1]; c[2] = p[2]; e[0] = e[1] = e[2] = 0.f; }
        GrabMath::Aim a = GrabMath::Judge(o, d, c, e, m_reach, m_aim, kMinHalf);
        if (a.inside) { ++around; if (!aroundYou) aroundYou = f.transform; }
        if (!a.aimed) continue;

        // IN A HAND. Yours (VRChat's own grab): you already hold it. Another player's: taken when it is the one
        // you aim at -- the owner, 2026-11-10: "quand je selectionne un objet dans la main des autres joueurs, ce
        // qui est correct" -- unless FromHands is off. Only ever the one aimed at: nothing else is touched.
        void* pick = Unity::GetComponent(Unity::GameObjectOf(f.transform), kPickup);
        int holder = Unity::IsAlive(pick) ? PickupHeldBy(pick) : 0;
        if (holder == 1) continue;
        if (holder == 2 && !m_fromHands) { ++leftInHand; continue; }

        cands.push_back(f.transform);
        aims.push_back(a);
        inHand.push_back(holder == 2 ? 1 : 0);
    }

    int best = GrabMath::Pick(aims.data(), static_cast<int>(aims.size()));
    if (best < 0) {
        // NOTHING UNDER THE AIM: nothing is taken and nothing is shown. One journal line, not more than once in
        // 3 s, says how far off the closest object was -- what the Aim setting is tuned with.
        double now = Engine::Time();
        if (now >= m_missSay || now < m_missSay - 10.0) {
            m_missSay = now + 3.0;
            if (nearest)
                Log::Writef("Info", OBF("[ForceGrab] nothing under the aim -- nothing taken (%d object(s) in reach; the closest to "
                                        "the aim is '%s', its pivot %.1f degrees off%s%s%s%s)."),
                            inReach, Unity::Name(Unity::GameObjectOf(nearest)).c_str(), nearestOff,
                            leftInHand ? "; one in a player's hand was left alone, FromHands is off" : "",
                            around ? "; you are INSIDE the box of '" : "",
                            around ? Unity::Name(Unity::GameObjectOf(aroundYou)).c_str() : "",
                            around ? "', which is never aimed at from inside" : "");
            else
                Log::Writef("Info", OBF("[ForceGrab] nothing under the aim -- nothing taken (no loose object within %.0f m)."), m_reach);
        }
        return false;
    }

    m_held = cands[static_cast<size_t>(best)];
    m_heldName = Unity::Name(Unity::GameObjectOf(m_held));
    m_lastAt = -1.0;
    m_vel[0] = m_vel[1] = m_vel[2] = 0.f;
    // OURS ON THE NETWORK (3.9.516). Moving an object somebody else owns only moves it on this screen,
    // and their sync keeps pulling it back; once it is ours, its own sync carries every move to everyone.
    // A local-only object (nothing networked on it) exists separately on each screen anyway.
    void* heldGo = Unity::GameObjectOf(m_held);
    m_networked = Ownership::IsNetworked(heldGo);
    bool mine = m_networked && Ownership::Take(heldGo);
    m_nextOwn = Engine::Time() + 1.0;
    m_body = Unity::GetComponent(heldGo, OBF("UnityEngine.Rigidbody"));
    if (!Unity::IsAlive(m_body)) m_body = nullptr;
    if (m_body) {
        static void* getKin = Il2::FindMethod(OBF("UnityEngine.Rigidbody"), OBF("get_isKinematic"), 0);
        static void* setKin = Il2::FindMethod(OBF("UnityEngine.Rigidbody"), OBF("set_isKinematic"), 1);
        if (getKin) {
            void* r = Il2::Invoke(getKin, m_body, nullptr);
            m_wasKinematic = r && *reinterpret_cast<unsigned char*>(static_cast<char*>(r) + 0x10) != 0;
        }
        if (setKin) { bool v = true; void* a[1] = { &v }; Il2::Invoke(setKin, m_body, a); }
    }
    GrabMath::Aim const& hit = aims[static_cast<size_t>(best)];
    char how[112];
    if (hit.direct) std::snprintf(how, sizeof how, "the aim passes through it, %.1f m away", hit.along);
    else            std::snprintf(how, sizeof how, "the aim passes %.1f degrees off it, %.1f m away", hit.off, hit.along);
    Log::Writef("Info", OBF("[ForceGrab] took '%s' (%s%s; %d under the aim, %d in reach)%s."), m_heldName.c_str(), how,
                inHand[static_cast<size_t>(best)] ? ", out of a player's hand" : "",
                static_cast<int>(aims.size()), inReach,
                !m_networked ? " (local object: only on your screen)"
                : mine ? " -- it is yours on the network, everyone sees it move" : " -- ownership NOT granted, others may not see it");
    return true;
}

void ForceGrabModule::OnUpdate() {
    // Middle mouse takes and lets go, so it never fights VRChat's own grab on the usual buttons.
    // VR: the right stick's CLICK, for the same reason (grip and trigger are VRChat's grab there) --
    // read through VRChat's own SteamVR action first (3.9.516: Unity's XR buttons answer nothing on PC VR).
    // The middle click only counts in the game's own window (3.9.654): the key state is the whole desktop's.
    bool vr = Player::LocalInVR();
    bool press = (Key(VK_MBUTTON) && GameHasFocus()) ||
                 (vr && (Player::VrActionButton(Player::VrButtonAction::StickClick, Player::Hand::Right) ||
                         Player::VrButton(Player::Hand::Right, "Primary2DAxisClick")));
    if (press && !m_pressWas) {
        // NOTHING UNDER THE AIM = NOTHING HAPPENS (3.9.654, the owner: "pas faire chier si j'aim pas l'objet"):
        // no object taken, no message on screen. Take() leaves one line in the journal.
        if (m_held) Drop();
        else Take();
    }
    m_pressWas = press;

    if (!m_held) return;
    if (!Unity::IsAlive(m_held)) { m_held = m_body = nullptr; m_heldName.clear(); m_networked = false; return; }

    // Still ours: someone else's grab or script can take it back -- asked again once a second.
    double now = Engine::Time();
    if (m_networked && (now >= m_nextOwn || now < m_nextOwn - 5.0)) {
        m_nextOwn = now + 1.0;
        void* go = Unity::GameObjectOf(m_held);
        if (!Ownership::IsMine(go, true)) Ownership::Take(go);
    }

    // in VR the object rides your right hand's ray; the head's ray when the hand cannot be mapped
    float o[3], d[3];
    if (!(vr && Player::VrAimRay(Player::Hand::Right, o, d)) && !CameraRay(o, d)) return;
    float p[3] = { o[0] + d[0] * m_distance, o[1] + d[1] * m_distance, o[2] + d[2] * m_distance };
    // The hand's speed, smoothed over a few frames, for the throw.
    if (m_lastAt >= 0.0 && now > m_lastAt) {
        float dt = static_cast<float>(now - m_lastAt);
        if (dt > 0.0005f && dt < 0.25f)
            for (int i = 0; i < 3; ++i) m_vel[i] = m_vel[i] * 0.5f + ((p[i] - m_lastPos[i]) / dt) * 0.5f;
    }
    m_lastPos[0] = p[0]; m_lastPos[1] = p[1]; m_lastPos[2] = p[2];
    m_lastAt = now;
    Unity::SetPosition(m_held, p);
}

}
