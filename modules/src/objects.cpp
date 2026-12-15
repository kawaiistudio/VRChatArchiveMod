#include "objects.hpp"
#include "obf.hpp"
#include "bridge.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "player.hpp"
#include "screenui.hpp"
#include "unity.hpp"
#include "worldobjects.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace VRCA {

namespace {
    constexpr float kDeg2Rad = 3.14159265358979f / 180.f;

    void* RigidbodyOf(void* transform) {
        void* go = Unity::GameObjectOf(transform);
        void* b = Unity::GetComponent(go, OBF("UnityEngine.Rigidbody"));
        if (Unity::IsAlive(b)) return b;
        b = Unity::GetComponentInChildren(go, OBF("UnityEngine.Rigidbody"), false);
        return Unity::IsAlive(b) ? b : nullptr;
    }

    bool GetBool0(void* obj, char const* cls, char const* getter) {
        static void* cached = nullptr; (void)cached;
        void* m = Il2::FindMethod(cls, getter, 0);
        if (!obj || !m) return false;
        void* r = Il2::Invoke(m, obj, nullptr);
        return r && *reinterpret_cast<unsigned char*>(static_cast<char*>(r) + 0x10) != 0;
    }
    void SetBool1(void* obj, char const* cls, char const* setter, bool v) {
        void* m = Il2::FindMethod(cls, setter, 1);
        if (!obj || !m) return;
        bool b = v; void* a[1] = { &b };
        Il2::Invoke(m, obj, a);
    }
    int GetInt0(void* obj, char const* cls, char const* getter) {
        void* m = Il2::FindMethod(cls, getter, 0);
        if (!obj || !m) return 0;
        void* r = Il2::Invoke(m, obj, nullptr);
        return r ? *reinterpret_cast<int*>(static_cast<char*>(r) + 0x10) : 0;
    }
    void SetInt1(void* obj, char const* cls, char const* setter, int v) {
        void* m = Il2::FindMethod(cls, setter, 1);
        if (!obj || !m) return;
        int i = v; void* a[1] = { &i };
        Il2::Invoke(m, obj, a);
    }

    // MOVE THROUGH THE BODY when there is one: MovePosition on an interpolated kinematic body is
    // the moving-platform path, and it is the body's velocity that remote clients dead-reckon.
    void MoveTo(HeldObject const& h, float const p[3]) {
        static void* movePos = Il2::FindMethod(OBF("UnityEngine.Rigidbody"), OBF("MovePosition"), 1);
        if (h.body && movePos) {
            float v[3] = { p[0], p[1], p[2] };
            void* a[1] = { v };
            Il2::Invoke(movePos, h.body, a);
            return;
        }
        Unity::SetPosition(h.transform, p);
    }

    bool GetRot(void* transform, float out4[4]) {
        static void* get = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("get_rotation"), 0);
        if (!transform || !get) return false;
        void* boxed = Il2::Invoke(get, transform, nullptr);
        if (!boxed) return false;
        auto const* f = reinterpret_cast<float const*>(static_cast<char*>(boxed) + 0x10);
        out4[0] = f[0]; out4[1] = f[1]; out4[2] = f[2]; out4[3] = f[3];
        return true;
    }
    void SetRot(void* transform, float const in4[4]) {
        static void* set = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_rotation"), 1);
        if (!transform || !set) return;
        float v[4] = { in4[0], in4[1], in4[2], in4[3] };
        void* a[1] = { v };
        Il2::Invoke(set, transform, a);
    }

    // TAKE the object: freeze its body so physics stops fighting us, and record every value we
    // touched so Release() can undo exactly this and nothing more.
    HeldObject Take(void* transform, bool forceBody) {
        HeldObject h;
        h.transform  = transform;
        h.gameObject = Unity::GameObjectOf(transform);
        Unity::GetPosition(transform, h.pos);
        GetRot(transform, h.rot);

        h.body = RigidbodyOf(transform);
        if (!h.body && forceBody) {
            // A prop with no body is not a physics sweep: moving its transform pushes nothing, so a
            // platform made of them would not carry anyone. Give it one, and take it away again.
            h.body = Unity::AddComponent(h.gameObject, OBF("UnityEngine.Rigidbody"));
            h.addedBody = Unity::IsAlive(h.body);
            if (!h.addedBody) h.body = nullptr;
        }
        if (h.body) {
            h.wasKinematic     = GetBool0(h.body, OBF("UnityEngine.Rigidbody"), OBF("get_isKinematic"));
            h.wasInterpolation = GetInt0(h.body, OBF("UnityEngine.Rigidbody"), OBF("get_interpolation"));
            h.wasGravity       = GetBool0(h.body, OBF("UnityEngine.Rigidbody"), OBF("get_useGravity"));
            SetBool1(h.body, OBF("UnityEngine.Rigidbody"), OBF("set_isKinematic"), true);
            SetInt1 (h.body, OBF("UnityEngine.Rigidbody"), OBF("set_interpolation"), 1);  // Interpolate
            SetBool1(h.body, OBF("UnityEngine.Rigidbody"), OBF("set_useGravity"), false);
        }
        return h;
    }

    void Release(HeldObject const& h) {
        if (!Unity::IsAlive(h.transform)) return;
        if (h.collider && Unity::IsAlive(h.collider)) {
            if (void* m = Il2::FindMethod(OBF("UnityEngine.Collider"), OBF("set_isTrigger"), 1)) {
                bool v = h.colWasTrigger; void* a[1] = { &v }; Il2::Invoke(m, h.collider, a);
            }
            Unity::SetBehaviourEnabled(h.collider, h.colWasEnabled);
        }
        if (h.body && Unity::IsAlive(h.body)) {
            SetBool1(h.body, OBF("UnityEngine.Rigidbody"), OBF("set_useGravity"), h.wasGravity);
            SetInt1 (h.body, OBF("UnityEngine.Rigidbody"), OBF("set_interpolation"), h.wasInterpolation);
            SetBool1(h.body, OBF("UnityEngine.Rigidbody"), OBF("set_isKinematic"), h.wasKinematic);
            if (h.addedBody) Unity::Destroy(h.body);
        }
        Unity::SetPosition(h.transform, h.pos);
        SetRot(h.transform, h.rot);
    }

    void ReleaseAll(std::vector<HeldObject>& held) {
        for (auto const& h : held) Release(h);
        held.clear();
    }

    // A SOLID COLLIDER, or there is nothing to stand on: enabled and not a trigger. What it was is
    // recorded so Release() gives the world its trigger volumes back.
    void ForceSolid(HeldObject& h) {
        void* go = h.gameObject;
        void* col = Unity::GetComponent(go, OBF("UnityEngine.Collider"));
        if (!Unity::IsAlive(col)) col = Unity::GetComponentInChildren(go, OBF("UnityEngine.Collider"), false);
        if (!Unity::IsAlive(col)) return;
        h.collider = col;
        h.colWasEnabled = Unity::BehaviourEnabled(col);
        h.colWasTrigger = Unity::ColliderIsTrigger(col);
        if (!h.colWasEnabled) Unity::SetBehaviourEnabled(col, true);
        if (h.colWasTrigger)
            if (void* m = Il2::FindMethod(OBF("UnityEngine.Collider"), OBF("set_isTrigger"), 1)) {
                bool v = false; void* a[1] = { &v }; Il2::Invoke(m, col, a);
            }
    }

    // The shared helper, under the name every caller in this file already uses.
    bool TakeOwnership(void* go) { return Ownership::Take(go); }

    bool InList(void* api) {
        for (void* a : Player::AllApis()) if (a == api) return true;
        return false;
    }

    // The player a per-player button named, by user id, resolved afresh: a pointer does not survive
    // an avatar change.
    bool PositionOf(std::string const& userId, float out3[3]) {
        for (auto const& p : Player::All()) {
            if (p.userId != userId) continue;
            out3[0] = p.pos.x; out3[1] = p.pos.y; out3[2] = p.pos.z;
            return true;
        }
        return false;
    }
}

// ============================================================================== OWNERSHIP

namespace Ownership {
    namespace {
        struct Calls { void* setOwner = nullptr; void* isOwner = nullptr; };
        Calls const& Resolve() {
            static Calls c;
            static bool looked = false;
            if (!looked) {
                looked = true;
                if (void* k = Il2::FindClass(OBF("VRC.SDKBase.Networking"))) {
                    c.setOwner = Il2::FindMethodIn(k, OBF("SetOwner"), 2);
                    c.isOwner  = Il2::FindMethodIn(k, OBF("IsOwner"), 2);
                }
                if (!c.setOwner) Log::Warn(OBF("[Ownership] Networking.SetOwner unavailable -- synced modes cannot own anything."));
            }
            return c;
        }

        // Asked only once the object has proved it is networked.
        bool OwnedByMe(void* go) {
            Calls const& c = Resolve();
            void* me = Player::LocalApi();
            if (!c.isOwner || !me) return false;
            void* a[2] = { me, go };
            void* r = Il2::Invoke(c.isOwner, nullptr, a);
            return r && *reinterpret_cast<unsigned char*>(static_cast<char*>(r) + 0x10) != 0;
        }
    }

    namespace {
        int InstanceIdOf(void* obj) {
            static void* m = Il2::FindMethod(OBF("UnityEngine.Object"), OBF("GetInstanceID"), 0);
            void* r = (m && obj) ? Il2::Invoke(m, obj, nullptr) : nullptr;
            return r ? *reinterpret_cast<int*>(static_cast<char*>(r) + 0x10) : 0;
        }
        bool ComputeNetworked(void* go) {
            for (void* c : Unity::AllComponentsInChildren(go, true)) {
                if (!Unity::IsAlive(c) || Unity::GameObjectOf(c) != go) continue;
                for (void* k = Il2::ClassOfObject(c); k; k = Il2::ClassParent(k)) {
                    char const* n = Il2::ClassName(k);
                    if (!n) break;
                    std::string s(n);
                    if (s.find("Pickup") != std::string::npos || s.find("ObjectSync") != std::string::npos) return true;
                }
            }
            return false;
        }
    }

    // THE ANSWER IS KEPT (3.9.533, perf -- owner: "plus optimisé, aucune différence"). Finding out walked
    // the object's whole subtree of components and built a string per class: Force Pickup asked it for
    // every pickup of the world every two seconds, twice (IsMine, then Take) -- its frame spikes. Whether
    // an object carries a pickup or an object sync is set when the world is built, so the answer is
    // kept per object, keyed by its instance id (unique for the object's life: a recycled address never
    // inherits another object's answer). Game thread only, like every caller.
    bool IsNetworked(void* go) {
        if (!Unity::IsAlive(go)) return false;
        static std::unordered_map<int, bool> cache;
        int id = InstanceIdOf(go);
        if (id != 0) {
            auto it = cache.find(id);
            if (it != cache.end()) return it->second;
        }
        bool net = ComputeNetworked(go);
        if (id != 0) {
            if (cache.size() > 20000) cache.clear();      // a long session across many worlds: start over
            cache.emplace(id, net);
        }
        return net;
    }

    bool IsMine(void* go, bool knownNetworked) {
        if (!Unity::IsAlive(go)) return false;
        if (!knownNetworked && !IsNetworked(go)) return false;
        return OwnedByMe(go);
    }

    // The SDK's own call -- the one a world uses to hand an object to whoever grabbed it. Once we
    // own it, VRChat broadcasts its transform; without it every write stays on this client.
    bool Take(void* go) {
        Calls const& c = Resolve();
        if (!c.setOwner || !IsNetworked(go)) return false;
        void* me = Player::LocalApi();
        if (!me) return false;
        if (OwnedByMe(go)) return true;
        void* a[2] = { me, go };
        Il2::Invoke(c.setOwner, nullptr, a);
        return true;
    }
}

// ============================================================================== OBJECT ORBIT

ObjectOrbitModule::ObjectOrbitModule()
    : Module("Object Orbit", "spin the world's loose objects around a player")
{
    Config::Float("Object Orbit", "Radius", "ring radius",        &m_radius, 0.5f, 20.f);
    Config::Float("Object Orbit", "Height", "height above the feet", &m_height, -5.f, 10.f);
    Config::Float("Object Orbit", "Speed",  "degrees per second",       &m_speed, 0.f, 720.f);
    Config::Float("Object Orbit", "Range",  "pickup radius in metres", &m_range, 2.f, 200.f);
    Config::Int  ("Object Orbit", "Count",  "object count -- 0 = all", &m_count, 0, 400);
    Config::Bool ("Object Orbit", "Spin",   "also spin the objects on themselves", &m_spin);

    Actions::Register("objectOrbit", [](std::string const& v, void* u) {
        static_cast<ObjectOrbitModule*>(u)->Start(v);
    }, this);
    Actions::Register("objectOrbitStop", [](std::string const&, void* u) {
        static_cast<ObjectOrbitModule*>(u)->SetEnabled(false);
    }, this);

    Actions::RegisterState([](std::string& out, void* u) {
        auto* m = static_cast<ObjectOrbitModule*>(u);
        // The PLAYERS page matches this against the row's NAME, not its id.
        auto nameOf = [](std::string const& uid) {
            if (uid.empty()) return std::string();
            for (auto const& p : Player::All()) if (p.userId == uid) return p.name;
            return std::string();
        };
        bool on = m->Enabled();
        // A transform centre (the Mark) reads as its label ("mark"), a player as their name.
        std::string center = !on ? std::string()
                           : m->m_target.empty() ? m->m_centerLabel : nameOf(m->m_target);
        out += ",\"objectOrbit\":"       + Json::Bool(on);
        out += ",\"objectOrbitCenter\":" + Json::Str(center);
        out += ",\"objectOrbitCount\":"  + Json::Int(on ? static_cast<long long>(m->m_held.size()) : 0);
    }, this);
}

bool ObjectOrbitModule::Center(float out3[3]) const {
    if (!m_target.empty()) return PositionOf(m_target, out3);
    void* t = m_centerT.Get();
    return Unity::IsAlive(t) && Unity::GetPosition(t, out3);
}

void ObjectOrbitModule::StartAround(void* centerTransform, std::string const& label, bool synced) {
    Stop(nullptr);
    float c[3];
    if (!Unity::IsAlive(centerTransform) || !Unity::GetPosition(centerTransform, c)) {
        Log::Warn(OBF("[ObjectOrbit] the centre object is gone."));
        ScreenUI::Toast("Object orbit: the centre is gone");
        SetEnabled(false);
        return;
    }
    // SYNCED IS BOUNDED, LOCAL IS NOT (the C# ObjectOrbit's rule): every owned object is its own
    // ObjectSync stream at ~10 Hz, and 24 of them once timed the connection out -- so a synced ring
    // takes networkable pickups only, 40 at most. A local ring costs no network at all.
    int want = synced ? (std::min)((std::max)(m_count <= 0 ? 40 : m_count, 1), 40)
                      : (m_count > 0 ? m_count : 400);
    auto found = WorldObjects::Collect(c, m_range, want, synced);
    if (found.empty()) {
        Log::Writef("Warning", OBF("[ObjectOrbit] no %s within %d m of the %s."),
                    synced ? "free networkable pickup" : "loose object", static_cast<int>(m_range), label.c_str());
        ScreenUI::Toast(synced ? "No free networkable pickup in range" : "No loose objects in range");
        SetEnabled(false);
        return;
    }
    int owned = 0;
    m_held.reserve(found.size());
    for (size_t i = 0; i < found.size(); ++i) {
        HeldObject h = Take(found[i].transform, false);
        h.phase = (360.f / static_cast<float>(found.size())) * static_cast<float>(i);
        h.tilt  = (static_cast<float>(i % 5) - 2.f) * 0.45f;
        if (synced && TakeOwnership(h.gameObject)) ++owned;
        m_held.push_back(h);
    }
    m_target.clear();
    m_centerT.Set(centerTransform);
    m_centerLabel = label;
    m_synced = synced;
    m_nextOwn = Engine::Time() + 2.0;
    m_angle = 0.f;
    SetEnabled(true);
    std::string how = synced && owned > 0 ? std::to_string(owned) + " of them everyone sees"
                    : synced ? "none are networked, so only YOU see this"
                             : "only YOU see this";
    Log::Writef("Info", OBF("[ObjectOrbit] %zu object(s) ringed around the %s (%s, %d owned)."),
                m_held.size(), label.c_str(), synced ? "synced" : "local", owned);
    ScreenUI::Toast(std::to_string(m_held.size()) + " object(s) orbiting the " + label + " -- " + how);
}

void ObjectOrbitModule::Start(std::string const& userId) {
    Stop(nullptr);
    float c[3];
    if (!PositionOf(userId, c)) {
        Log::Writef("Warning", OBF("[ObjectOrbit] player '%s' not found."), userId.c_str());
        ScreenUI::Toast("Object orbit: player not found");
        return;
    }
    int want = m_count > 0 ? m_count : 400;
    auto found = WorldObjects::Collect(c, m_range, want, false);
    if (found.empty()) {
        Log::Writef("Warning", OBF("[ObjectOrbit] no loose object within %d m."),
                    static_cast<int>(m_range));
        ScreenUI::Toast("No loose objects in range");
        return;
    }
    m_held.reserve(found.size());
    for (size_t i = 0; i < found.size(); ++i) {
        HeldObject h = Take(found[i].transform, false);
        h.phase = (360.f / static_cast<float>(found.size())) * static_cast<float>(i);
        // Spread over a few heights so it reads as a swarm, not a flat disc.
        h.tilt  = (static_cast<float>(i % 5) - 2.f) * 0.45f;
        m_held.push_back(h);
    }
    m_target = userId;
    m_centerT.Reset();
    m_centerLabel.clear();
    m_synced = false;
    m_angle = 0.f;
    SetEnabled(true);
    Log::Writef("Info", OBF("[ObjectOrbit] %zu object(s) ringed around '%s'."),
                m_held.size(), userId.c_str());
}

void ObjectOrbitModule::Stop(char const* why) {
    if (!m_held.empty() && why)
        Log::Writef("Info", OBF("[ObjectOrbit] %s -- %zu object(s) put back."), why, m_held.size());
    ReleaseAll(m_held);
    m_target.clear();
    m_centerT.Reset();
    m_centerLabel.clear();
    m_synced = false;
}

void ObjectOrbitModule::OnDisable() { Stop("stopped"); }

void ObjectOrbitModule::OnUpdate() {
    if (m_held.empty()) { SetEnabled(false); return; }

    float c[3];
    if (!Center(c)) { Stop("the centre is gone"); SetEnabled(false); return; }

    double now = Engine::Time();
    float dt = (m_lastTick > 0.0) ? static_cast<float>(now - m_lastTick) : 0.016f;
    if (dt > 0.1f) dt = 0.1f;
    m_lastTick = now;

    m_angle += m_speed * dt;
    if (m_angle >= 360.f) m_angle -= 360.f;
    float r = (std::max)(0.5f, m_radius);

    // A synced ring re-asserts ownership every two seconds: a grab by anyone else takes it away and
    // the ring silently stops being visible to others.
    bool reassert = false;
    if (m_synced && (now >= m_nextOwn || now < m_nextOwn - 5.0)) { m_nextOwn = now + 2.0; reassert = true; }

    for (size_t i = m_held.size(); i-- > 0; ) {
        HeldObject const& h = m_held[i];
        // A held object can be destroyed under us at any moment -- a pickup despawning, a world
        // unloading a chunk -- and writing a freed transform is an access violation, not an
        // exception. Liveness is proven every frame.
        if (!Unity::IsAlive(h.transform)) {
            m_held.erase(m_held.begin() + static_cast<long long>(i));
            continue;
        }
        if (reassert) TakeOwnership(h.gameObject);
        float rad = (m_angle + h.phase) * kDeg2Rad;
        float p[3] = { c[0] + std::cos(rad) * r, c[1] + m_height + h.tilt, c[2] + std::sin(rad) * r };
        MoveTo(h, p);
    }

    if (m_held.empty()) { Log::Info(OBF("[ObjectOrbit] no live object left -- stopping.")); SetEnabled(false); }
}

// ============================================================================== ELEVATOR

ElevatorModule::ElevatorModule()
    : Module("Elevator", "gather the world's objects into a platform under a player and raise it")
{
    Config::Int  ("Elevator", "Count",
                  "MAX objects in the platform. 0 = ALL of them. Local platforms take up to 400; synced ones are "
                  "capped at 40 -- each owned object is its own ObjectSync stream and too many once disconnected you.",
                  &m_count, 0, 400);
    Config::Float("Elevator", "SearchRange",
                  "How far around the rider the props are collected, in metres. 0 = UNLIMITED (the whole world).",
                  &m_range, 0.f, 5000.f);
    Config::Float("Elevator", "ClimbSpeed",
                  "How fast the platform rises, in metres per second. Too fast and the rising colliders clip through "
                  "the rider instead of carrying them up; slower is safer.", &m_climbSpeed, 0.1f, 20.f);
    Config::Float("Elevator", "MaxHeight",
                  "How high the platform climbs above where it started, in metres. 0 = keep rising for as long as it is on.",
                  &m_maxHeight, 0.f, 500.f);
    Config::Float("Elevator", "PlatformRadius",
                  "Radius of the disc the props tile into, in metres. 0 = ALL AT ONE POINT: every prop on the same spot "
                  "so their colliders fuse into one solid block right under the feet.", &m_radius, 0.f, 12.f);
    Config::Float("Elevator", "StartDepth",
                  "The catch gap: how far below the rider's feet the platform starts and re-catches, in metres.",
                  &m_startDepth, 0.f, 5.f);
    Config::Bool ("Elevator", "AutoCorrect",
                  "Predictive glue: re-snap the platform under the rider every tick, leading their movement and pushing "
                  "the box up hard. OFF lets the platform rise steadily, giving the rider time to settle and sync onto it.",
                  &m_autoCorrect);
    Config::Float("Elevator", "Lead",
                  "Auto-correct prediction lead, in seconds: the glue aims where the rider is heading (velocity x this) "
                  "to beat their ping. 0 = no prediction.", &m_lead, 0.f, 1.f);
    Config::Float("Elevator", "SettleSeconds",
                  "Seconds the platform sits STILL under the rider before it rises, so VRChat syncs the objects to "
                  "everyone (and the rider lands on them) first. 0 = rise immediately.", &m_settle, 0.f, 10.f);
    Config::Bool ("Elevator", "Synced",
                  "EVERYONE SEES IT: takes ownership of real pickups (Networking.SetOwner) and lets VRChat broadcast "
                  "them, so the rider sees the platform under their feet. Off = any loose prop, on your screen only. "
                  "Whether a moving pickup carries a remote player is up to their own client's physics.", &m_synced);

    Actions::Register("elevatorPlayer", [](std::string const& v, void* u) {
        auto* m = static_cast<ElevatorModule*>(u);
        // The same player again is a stop, which is how the client's switch behaves.
        if (m->Enabled() && m->m_target == v) { m->SetEnabled(false); return; }
        m->Start(v);
    }, this);
    Actions::Register("elevatorPlayerStop", [](std::string const&, void* u) {
        static_cast<ElevatorModule*>(u)->SetEnabled(false);
    }, this);
    // The PLAYERS page number boxes: the typed value, 0 (or empty) = use the setting. Live.
    Actions::Register("elevatorHeight", [](std::string const& v, void* u) {
        float f = static_cast<float>(atof(v.c_str()));
        static_cast<ElevatorModule*>(u)->m_heightOverride = f > 0.f ? f : 0.f;
    }, this);
    Actions::Register("elevatorSpeed", [](std::string const& v, void* u) {
        float f = static_cast<float>(atof(v.c_str()));
        static_cast<ElevatorModule*>(u)->m_speedOverride = f > 0.f ? f : 0.f;
    }, this);
    Actions::Register("elevatorAutoCorrect", [](std::string const& v, void* u) {
        static_cast<ElevatorModule*>(u)->m_autoCorrect =
            (v == "1" || v == "True" || v == "true" || v == "on" || v == "yes");
    }, this);

    Actions::RegisterState([](std::string& out, void* u) {
        auto* m = static_cast<ElevatorModule*>(u);
        bool on = m->Enabled();
        // The PLAYERS page matches this against the row's NAME, not its id.
        out += ",\"elevator\":"            + Json::Bool(on);
        out += ",\"elevatorCenter\":"      + Json::Str(on ? m->m_targetName : std::string());
        out += ",\"elevatorCount\":"       + Json::Int(on ? static_cast<long long>(m->m_held.size()) : 0);
        out += ",\"elevatorAutoCorrect\":" + Json::Bool(m->m_autoCorrect);
    }, this);
}

float ElevatorModule::ClimbSpeed() const {
    float v = m_speedOverride > 0.f ? m_speedOverride : m_climbSpeed;
    return (std::min)((std::max)(v, 0.1f), 40.f);
}
float ElevatorModule::MaxHeight() const {
    return m_heightOverride > 0.f ? m_heightOverride : (std::max)(0.f, m_maxHeight);
}

void ElevatorModule::Start(std::string const& userId) {
    // AUTO-CORRECT IS NOT TOUCHED HERE (3.9.593). 3.9.5xx forced it on in Start(), so the client's
    // PLAYERS page could never run the elevator without it: its ELEVATOR switch dragged auto-correct
    // along (owner 2026-10-16: "c'est lié sur client et sur mod et ça fait chier"). The client now keeps
    // two independent switches. The QuickMenu Elevator button alone still switches both together
    // (owner 2026-10-15: it "doit toujours activer aussi auto correct"; 2026-10-16: off "désactive tout"),
    // in quickmenu.cpp, through the elevatorAutoCorrect action.
    Stop(nullptr);
    void* api = nullptr;
    std::string name;
    float c[3]{};
    for (auto const& p : Player::All()) {
        if (p.userId != userId) continue;
        api = p.api;
        name = p.name;
        c[0] = p.pos.x; c[1] = p.pos.y; c[2] = p.pos.z;
        break;
    }
    if (!api) {
        Log::Writef("Warning", OBF("[Elevator] player '%s' not found."), userId.c_str());
        ScreenUI::Toast("Elevator: can't reach that player yet");
        SetEnabled(false);
        return;
    }

    // HOW MANY. A local platform can be as dense as the world allows; a SYNCED one is capped low
    // because every owned object is its own ObjectSync stream.
    m_isSynced = m_synced;
    int want = m_isSynced ? (std::min)((std::max)(m_count <= 0 ? 40 : m_count, 1), 40)
                          : (std::min)((std::max)(m_count <= 0 ? 400 : m_count, 1), 400);
    float range = m_range <= 0.f ? 100000.f : (std::max)(2.f, m_range);
    // Synced restricts to networkable pickups nobody is holding: only those VRChat can broadcast.
    auto found = WorldObjects::Collect(c, range, want, m_isSynced);
    if (found.empty()) {
        Log::Writef("Warning", OBF("[Elevator] no %s within %d m to build a platform from."),
                    m_isSynced ? "free pickup" : "loose object", static_cast<int>(range));
        ScreenUI::Toast(m_isSynced ? "Elevator: no free pickup in this world to build a platform from"
                                   : "Elevator: no loose object to build a platform from");
        SetEnabled(false);
        return;
    }

    m_owned = 0;
    m_held.reserve(found.size());
    for (size_t i = 0; i < found.size(); ++i) {
        // A TINY FLAT disc (radius 0 = one point): sunflower-packed at the SAME height, a compact,
        // LEVEL pad of overlapping colliders right under the feet.
        HeldObject h = Take(found[i].transform, true);   // force a body: a platform must push
        float rr = m_radius <= 0.f ? 0.f
                 : m_radius * std::sqrt((static_cast<float>(i) + 0.5f) / static_cast<float>(found.size()));
        float ang = static_cast<float>(i) * 2.399963f;   // golden angle
        h.ox = std::cos(ang) * rr;
        h.oz = std::sin(ang) * rr;
        ForceSolid(h);
        if (m_isSynced && TakeOwnership(h.gameObject)) ++m_owned;
        m_held.push_back(h);
    }

    m_target = userId;
    m_targetName = name;
    m_api = api;
    m_base[0] = c[0]; m_base[1] = c[1]; m_base[2] = c[2];
    m_startY = c[1];
    m_platformY = m_startY - m_startDepth;               // begins under the feet, then rises into them
    m_prev[0] = c[0]; m_prev[1] = c[1]; m_prev[2] = c[2];
    m_prevValid = false;
    m_startTime = Engine::Time();
    m_nextOwn = m_startTime + 2.0;
    m_lastTick = 0.0;
    SetEnabled(true);

    // HONEST wording: "sees it" only -- whether a moving platform carries a remote player is up to
    // VRChat's physics on their side, not something to promise.
    std::string what = std::to_string(m_held.size()) + "-object platform under " + name;
    std::string how = m_isSynced && m_owned > 0 ? "SYNCED, everyone sees it"
                    : m_isSynced ? "SYNCED, but none of these objects are networked, so only YOU see it"
                                 : "LOCAL, only YOU see it";
    Log::Writef("Info", OBF("[Elevator] %s (%s, %d owned)."), what.c_str(), m_isSynced ? "synced" : "local only", m_owned);
    ScreenUI::Toast("Elevator: " + what + " -- " + how);
}

void ElevatorModule::Stop(char const* why) {
    if (!m_held.empty() && why)
        Log::Writef("Info", OBF("[Elevator] %s -- %zu object(s) put back."), why, m_held.size());
    ReleaseAll(m_held);
    m_target.clear();
    m_targetName.clear();
    m_api = nullptr;
    m_platformY = m_startY = 0.f;
}

void ElevatorModule::OnDisable() { Stop("stopped"); }

void ElevatorModule::OnUpdate() {
    if (m_held.empty()) { SetEnabled(false); return; }
    if (!m_api || !InList(m_api)) { Stop("the rider left"); SetEnabled(false); return; }

    double now = Engine::Time();
    float dt = (m_lastTick > 0.0 && now >= m_lastTick) ? static_cast<float>(now - m_lastTick) : 0.016f;
    if (dt > 0.1f) dt = 0.1f;
    if (dt <= 0.f) dt = 0.016f;
    m_lastTick = now;

    float climb = ClimbSpeed();
    float maxH = MaxHeight();

    // ALWAYS UNDER THE RIDER in X/Z: we know where they are every tick.
    Player::Vec3 p = Player::Position(m_api);
    float c[3] = { p.x, p.y, p.z };
    m_base[0] = c[0]; m_base[2] = c[2];
    float feetY = c[1];

    if (now - m_startTime < m_settle) {
        // SETTLE FIRST: the platform sits under the rider without climbing, so the ownership and
        // the positions reach everyone (and the rider lands on it) before the lift starts.
        m_platformY = feetY - m_startDepth;
    } else if (m_autoCorrect) {
        // PREDICTIVE POWER GLUE. Aim where the rider is HEADING (velocity x Lead stands in for the
        // round trip), nose the plane a little above those predicted feet so it keeps pushing the
        // box up, catch a fall the same tick, and never rise faster than ClimbSpeed.
        float vel[3] = { 0.f, 0.f, 0.f };
        if (m_prevValid)
            for (int i = 0; i < 3; ++i) vel[i] = (c[i] - m_prev[i]) / dt;
        float sq = vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2];
        if (sq > 900.f) { float k = 30.f / std::sqrt(sq); for (float& v : vel) v *= k; }   // a teleport is not a velocity
        float pred[3] = { c[0] + vel[0] * m_lead, c[1] + vel[1] * m_lead, c[2] + vel[2] * m_lead };
        m_base[0] = pred[0]; m_base[2] = pred[2];
        constexpr float kPower = 0.3f;
        bool atCap = maxH > 0.f && pred[1] - m_startY >= maxH;
        float want = pred[1] + (atCap ? -m_startDepth : kPower);
        if (want < m_platformY) m_platformY = want;                                      // catch a fall NOW
        else if (!atCap) m_platformY = (std::min)(want, m_platformY + climb * dt);       // push up at climb speed
    } else {
        // A steady rise from where it started; the rider is given the time to settle onto it.
        m_platformY += climb * dt;
        if (maxH > 0.f && m_platformY > m_startY + maxH) m_platformY = m_startY + maxH;
    }
    m_prev[0] = c[0]; m_prev[1] = c[1]; m_prev[2] = c[2];
    m_prevValid = true;

    // Ownership is re-asserted every two seconds: a grab by anyone else takes it away.
    bool reassert = false;
    if (m_isSynced && (now >= m_nextOwn || now < m_nextOwn - 5.0)) { m_nextOwn = now + 2.0; reassert = true; }

    for (size_t i = m_held.size(); i-- > 0; ) {
        HeldObject const& h = m_held[i];
        if (!Unity::IsAlive(h.transform) || !Unity::IsAlive(h.gameObject)) {
            m_held.erase(m_held.begin() + static_cast<long long>(i));
            continue;
        }
        if (reassert) TakeOwnership(h.gameObject);
        float t[3] = { m_base[0] + h.ox, m_platformY, m_base[2] + h.oz };
        MoveTo(h, t);
    }

    if (m_held.empty()) {
        Log::Info(OBF("[Elevator] every object was destroyed -- stopping."));
        ScreenUI::Toast("Elevator: the world reclaimed its objects");
        SetEnabled(false);
    }
}

// ============================================================================== FLOAT OBJECTS

FloatObjectsModule::FloatObjectsModule()
    : Module("Float Objects", "remove gravity from every pickupable object in the world")
{
    Config::Bool("FloatObjects", "Synced",
                 "take network ownership of every floated object (Networking.SetOwner, as the Udon tools' "
                 "Take Ownership does), so it floats for EVERYONE, not only on your screen", &m_synced);
    Actions::Register("floatObjects", [](std::string const&, void* u) {
        auto* m = static_cast<FloatObjectsModule*>(u);
        m->SetEnabled(!m->Enabled());
    }, this);

    Actions::RegisterState([](std::string& out, void* u) {
        auto* m = static_cast<FloatObjectsModule*>(u);
        out += ",\"floatObjects\":"      + Json::Bool(m->Enabled());
        out += ",\"floatObjectsCount\":" + Json::Int(static_cast<long long>(m->m_bodies.size()));
    }, this);
}

void FloatObjectsModule::OnDisable() {
    int restored = 0;
    for (auto const& f : m_bodies) {
        void* b = f.body.Get();
        if (!Unity::IsAlive(b)) continue;
        SetBool1(b, OBF("UnityEngine.Rigidbody"), OBF("set_useGravity"), f.wasGravity);
        ++restored;
    }
    m_bodies.clear();
    m_next = 0.0;
    if (restored) Log::Writef("Info", OBF("[FloatObjects] off -- %d object(s) fall again."), restored);
}

void FloatObjectsModule::OnUpdate() {
    double now = Engine::Time();
    // RE-ASSERTED TEN TIMES A SECOND (the C# ObjectGravityModule's loop): VRC_Pickup turns gravity back
    // ON the moment an object is DROPPED, so an object grabbed and let go fell like any other -- the
    // switch looked dead. Every floated body is checked and switched off again within 100 ms.
    if (now >= m_nextReassert || now < m_nextReassert - 1.0) {
        m_nextReassert = now + 0.1;
        for (auto const& f : m_bodies) {
            void* b = f.body.Get();
            if (Unity::IsAlive(b) && GetBool0(b, OBF("UnityEngine.Rigidbody"), OBF("get_useGravity")))
                SetBool1(b, OBF("UnityEngine.Rigidbody"), OBF("set_useGravity"), false);
        }
    }
    if (now < m_next) return;
    m_next = now + 2.0;   // re-swept, so pickups that appear later float too

    // Drop anything that died rather than carrying a dangling pointer into the next sweep.
    m_bodies.erase(std::remove_if(m_bodies.begin(), m_bodies.end(),
                                  [](Floated const& f) { return !Unity::IsAlive(f.body.Get()); }),
                   m_bodies.end());

    float origin[3] = { 0, 0, 0 };
    if (void* api = Player::LocalApi()) {
        Player::Vec3 p = Player::Position(api);
        origin[0] = p.x; origin[1] = p.y; origin[2] = p.z;
    }

    // OWNED, SO IT FLOATS FOR EVERYONE. A synced object is simulated by its network owner: on anyone
    // else's client its body follows the network and our useGravity changes nothing anyone sees.
    // Ownership is taken (and re-taken: a grab by someone else moves it) every sweep.
    int owned = 0;
    if (m_synced)
        for (auto const& f : m_bodies)
            if (void* b = f.body.Get(); Unity::IsAlive(b) && TakeOwnership(Unity::GameObjectOf(b))) ++owned;

    int added = 0;
    for (auto const& f : WorldObjects::Collect(origin, m_range, 2000, false)) {
        void* body = RigidbodyOf(f.transform);
        if (!body) continue;
        bool known = false;
        for (auto const& x : m_bodies) if (x.body.Get() == body) { known = true; break; }
        if (known) continue;
        bool was = GetBool0(body, OBF("UnityEngine.Rigidbody"), OBF("get_useGravity"));
        if (!was) continue;                   // already weightless: not ours to restore later
        Floated fl;
        fl.body.Set(body);
        fl.wasGravity = was;
        m_bodies.push_back(std::move(fl));
        if (m_synced && TakeOwnership(Unity::GameObjectOf(body))) ++owned;
        SetBool1(body, OBF("UnityEngine.Rigidbody"), OBF("set_useGravity"), false);
        ++added;
    }
    if (added > 0)
        Log::Writef("Info", OBF("[FloatObjects] %zu object(s) weightless (+%d), %d owned by you (synced for everyone)."),
                    m_bodies.size(), added, owned);
}

}
