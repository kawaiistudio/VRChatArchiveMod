#include "mark.hpp"
#include "obf.hpp"
#include "bridge.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "objects.hpp"
#include "player.hpp"
#include "screenui.hpp"
#include "unity.hpp"
#include "world.hpp"
#include "worldobjects.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace VRCA {

namespace {
    constexpr float kPi = 3.14159265358979f;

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

    // The camera's right and up, so a shape faces the person who placed it rather than the world
    // axes -- a heart drawn on the world's XY plane is edge-on from most places you stand.
    bool FacingAxes(float right[3], float up[3]) {
        Art::FacingRight(right);
        up[0] = 0.f; up[1] = 1.f; up[2] = 0.f;
        return true;
    }

    // The aimed point. Unity::Raycast picks the Physics.Raycast overload by its parameter types --
    // FindMethod("Raycast", 4) here used to take the (origin, direction, distance, mask) overload and
    // read our hit buffer as the distance, so the ray never hit anything.
    bool RayHit(float const o[3], float const d[3], float maxDist, float outPoint[3]) {
        return Unity::Raycast(o, d, maxDist, Unity::kWorldRayMask, outPoint);
    }

    void* MakeSphere() {
        static void* create = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("CreatePrimitive"), 1);
        if (!create) return nullptr;
        int sphere = 0;                      // PrimitiveType.Sphere
        void* a[1] = { &sphere };
        void* go = Il2::Invoke(create, nullptr, a);
        if (!Unity::IsAlive(go)) return nullptr;

        Unity::SetName(go, "VRCA_Mark");
        // No collider: the anchor must never block a step, a pickup or a world trigger.
        if (void* col = Unity::GetComponent(go, OBF("UnityEngine.Collider"))) Unity::Destroy(col);
        static void* setScale = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localScale"), 1);
        if (void* tr = Unity::Transform(go); tr && setScale) {
            float s[3] = { 0.12f, 0.12f, 0.12f };
            void* sa[1] = { s };
            Il2::Invoke(setScale, tr, sa);
        }
        return go;
    }

    // Which world (and instance) we are in, off VRChat's own log. Empty until a join line was seen.
    std::string WorldKey() {
        std::string id = World::Id();
        return id.empty() ? std::string() : id + ":" + World::Instance();
    }

    ObjectOrbitModule* Orbit() {
        for (Module* m : Engine::Modules())
            if (auto* o = dynamic_cast<ObjectOrbitModule*>(m)) return o;
        return nullptr;
    }

    std::string LowerAscii(std::string s) {
        for (char& ch : s) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        return s;
    }

    // The shapes, exactly as the C# module draws them.
    std::vector<std::array<float, 3>> ShapePoints(std::string const& kind, int n, float size,
                                                  float const right[3], float const up[3]) {
        std::vector<std::array<float, 3>> pts;
        if (n <= 0) return pts;
        pts.reserve(static_cast<size_t>(n));
        float R = size * 0.5f;
        float fwd[3] = { up[1] * right[2] - up[2] * right[1],
                         up[2] * right[0] - up[0] * right[2],
                         up[0] * right[1] - up[1] * right[0] };
        auto at = [&](float a, float b, float c) {
            return std::array<float, 3>{ right[0] * a + up[0] * b + fwd[0] * c,
                                         right[1] * a + up[1] * b + fwd[1] * c,
                                         right[2] * a + up[2] * b + fwd[2] * c };
        };

        if (kind == "line") {
            for (int i = 0; i < n; ++i)
                pts.push_back(at((static_cast<float>(i) / (std::max)(1, n - 1) - 0.5f) * size, 0.3f, 0.f));
        } else if (kind == "wall") {
            int cols = (std::max)(1, static_cast<int>(std::ceil(std::sqrt(n * 1.6f))));
            for (int i = 0; i < n; ++i) {
                int c = i % cols, r = i / cols;
                pts.push_back(at((static_cast<float>(c) / (std::max)(1, cols - 1) - 0.5f) * size,
                                 0.2f + r * (size / (std::max)(1, cols)) * 0.9f, 0.f));
            }
        } else if (kind == "heart") {
            for (int i = 0; i < n; ++i) {
                float t = static_cast<float>(i) / n * kPi * 2.f;
                float st = std::sin(t);
                float x = 16.f * st * st * st;
                float y = 13.f * std::cos(t) - 5.f * std::cos(2 * t) - 2.f * std::cos(3 * t) - std::cos(4 * t);
                pts.push_back(at(x / 17.f * R, 0.9f + y / 17.f * R, 0.f));
            }
        } else if (kind == "spiral") {
            for (int i = 0; i < n; ++i) {
                float t = static_cast<float>(i) / n, a = t * kPi * 6.f;
                pts.push_back(at(std::cos(a) * R * t, 0.1f + t * size, std::sin(a) * R * t));
            }
        } else if (kind == "cube") {
            int side = (std::max)(2, static_cast<int>(std::ceil(std::pow(static_cast<float>(n), 1.f / 3.f))));
            float s = size / (std::max)(1, side - 1);
            for (int i = 0; i < n; ++i) {
                int x = i % side, y = (i / side) % side, z = i / (side * side);
                pts.push_back(at((x - (side - 1) * 0.5f) * s, 0.15f + y * s, (z - (side - 1) * 0.5f) * s));
            }
        } else if (kind == "star") {
            for (int i = 0; i < n; ++i) {
                float t = static_cast<float>(i) / n * kPi * 2.f;
                float rr = R * (0.55f + 0.45f * std::fabs(std::cos(t * 2.5f)));
                pts.push_back(at(std::cos(t) * rr, R + std::sin(t) * rr, 0.f));
            }
        } else if (kind == "911") {
            // The spinning gammadion is handled by MarkModule::Shape directly (vertical plane,
            // animated by AnimateSpinningShape). This fallback -- only reached if someone calls
            // ShapePoints outside Mark -- draws it once in the horizontal plane, no rotation.
            constexpr int arms = 4;
            int perArm = (std::max)(2, static_cast<int>(std::ceil(n / static_cast<float>(arms))));
            float half = perArm * 0.5f;
            for (int i = 0; i < n; ++i) {
                int arm = (std::min)(arms - 1, i / perArm);
                int local = i - arm * perArm;
                float a = arm * (kPi * 0.5f);
                float cx = std::cos(a),   cz = std::sin(a);
                float px = -std::sin(a),  pz = std::cos(a);
                float u, armX, armZ;
                if (local < half) { u = half > 0.f ? local / half : 0.f;
                    armX = cx * u * R; armZ = cz * u * R;
                } else { u = half > 0.f ? (local - half) / half : 0.f;
                    armX = cx * R + px * u * R; armZ = cz * R + pz * u * R;
                }
                pts.push_back(at(armX, 0.6f, armZ));
            }
        } else {                                   // "ring", and anything unrecognised
            for (int i = 0; i < n; ++i) {
                float a = static_cast<float>(i) / n * kPi * 2.f;
                pts.push_back(at(std::cos(a) * R, 0.6f, std::sin(a) * R));
            }
        }
        return pts;
    }
}

MarkModule::MarkModule()
    : Module("Mark", "an anchor placed at your aim: teleport objects to it, spin them, form shapes or play object clips")
{
    Config::Float("Mark", "Range",   "pickup radius in metres (shapes / teleport)", &m_range, 2.f, 200.f);
    Config::Float("Mark", "ArtSize", "shape / picture width in metres -- 0 = auto (objects edge to edge)",
                  &m_artSize, 0.f, 200.f);
    Config::Int  ("Mark", "Count",   "object count for shapes / teleport -- 0 = all", &m_count, 0, 800);
    Config::Bool ("Mark", "BadAppleMusic",
                  "play the object clip's soundtrack (built-in badapple.wav, or <clip>.wav beside a local clip), "
                  "in sync with the picture", &m_music);
    Config::Float("Mark", "BadAppleMusicVolume", "object clip soundtrack volume", &m_musicVolume, 0.f, 1.f);
    Config::Bool ("Mark", "Networked",
                  "shapes, TP, orbit and object clips are owned and moved for EVERYONE (off: only on your screen)",
                  &m_networked);
    Config::Float("Mark", "NetBudget",
                  "VRCHAT NETWORK object clips: object moves per second. Every moved object streams ~10 events/s "
                  "for a while; 500+ events/s queues up for everyone else. 120 is the safe default.",
                  &m_netBudget, 40.f, 260.f);

    Actions::Register("markPut",   [](std::string const&, void* u) { static_cast<MarkModule*>(u)->Put(); }, this);
    Actions::Register("markClear", [](std::string const&, void* u) { static_cast<MarkModule*>(u)->Clear(); }, this);
    Actions::Register("markTp",    [](std::string const&, void* u) { static_cast<MarkModule*>(u)->TeleportObjects(); }, this);
    Actions::Register("markOrbit", [](std::string const&, void* u) { static_cast<MarkModule*>(u)->OrbitObjects(); }, this);
    Actions::Register("markShape", [](std::string const& v, void* u) { static_cast<MarkModule*>(u)->Shape(v); }, this);
    Actions::Register("markMode",  [](std::string const& v, void* u) { static_cast<MarkModule*>(u)->SetMode(v); }, this);
    Actions::Register("markBadApple", [](std::string const& v, void* u) {
        static_cast<MarkModule*>(u)->ToggleClip(v);
    }, this);

    // WHAT THE CLIENT SHOWS: the mark, the mode shapes / TP / orbit use, the clip player (STOP is
    // shown from markArt, which stays true while a networked show is still putting objects back),
    // the clip list, and the network renderer's telemetry ("" when it is not running).
    Actions::RegisterState([](std::string& out, void* u) {
        auto* m = static_cast<MarkModule*>(u);
        out += ",\"mark\":"      + Json::Bool(m->HasMark());
        out += ",\"markArt\":"   + Json::Bool(m->m_clips.Playing() || m->m_clips.Restoring());
        out += ",\"markMode\":"  + Json::Str(m->m_mode);
        out += ",\"markClip\":"  + Json::Str(m->m_clips.ClipName());
        out += ",\"markClips\":" + m->ClipsJson();
        out += ",\"markNet\":"   + Json::Str(m->m_clips.NetInfo());
    }, this);

    m_enabled = true;       // costs nothing until a mark is placed
}

bool MarkModule::HasMark() const { return Unity::IsAlive(m_marker.Get()); }

ObjectClipPlayer::Settings MarkModule::ClipSettings() const {
    ObjectClipPlayer::Settings s;
    s.artSize = m_artSize;
    s.music = m_music;
    s.musicVolume = m_musicVolume;
    s.netBudget = m_netBudget;
    return s;
}

// The clips folders are listed every few seconds, not on every sync: a freshly baked clip shows up
// in the client's list on its own, without a directory walk per sync.
std::string MarkModule::ClipsJson() {
    double now = Engine::Time();
    if (now >= m_nextClipsScan || now < m_nextClipsScan - 10.0) {
        m_nextClipsScan = now + 3.0;
        std::string j = "[";
        bool first = true;
        for (auto const& n : Clips::List()) {
            if (!first) j += ",";
            j += Json::Str(n);
            first = false;
        }
        m_clipsJson = j + "]";
    }
    return m_clipsJson;
}

void MarkModule::SetMark(float const pos[3]) {
    if (!HasMark()) m_marker.Set(MakeSphere());
    void* go = m_marker.Get();
    if (!Unity::IsAlive(go)) { Log::Warn(OBF("[Mark] could not create the anchor.")); m_marker.Reset(); return; }
    m_pos[0] = pos[0]; m_pos[1] = pos[1]; m_pos[2] = pos[2];
    Unity::SetPosition(Unity::Transform(go), m_pos);
    Unity::SetActive(go, true);
    m_placed = true;
    m_worldKey = WorldKey();
    m_placedAt = Engine::Time();
}

void MarkModule::Put() {
    // IN VR, YOUR HAND AIMS (owner: "en VR ils doivent être capables de poser des marks"). The tap that
    // asked for it is still on the menu, so the mark follows the right controller's ray until the right
    // trigger sets it -- or until a SHOWCASE action takes it where it stands.
    if (Player::LocalInVR()) {
        m_vrArmed = true;
        m_vrTrigWas = true;
        m_vrArmedAt = Engine::Time();
        ScreenUI::Toast("Point with your RIGHT hand, pull the trigger to place the mark");
        Log::Info(OBF("[Mark] VR placement armed (right controller)."));
        return;
    }
    float o[3], d[3];
    if (!CameraRay(o, d)) { ScreenUI::Toast("Mark: no camera"); return; }

    // Where you are LOOKING. Nothing hit means three metres ahead, which is still a usable anchor
    // in an open space rather than a refusal.
    float p[3] = { o[0] + d[0] * 3.f, o[1] + d[1] * 3.f, o[2] + d[2] * 3.f };
    RayHit(o, d, 80.f, p);
    SetMark(p);
    if (!HasMark()) { ScreenUI::Toast("Mark: could not create the anchor"); return; }
    Log::Writef("Info", OBF("[Mark] anchor placed at %.2f %.2f %.2f"), static_cast<double>(p[0]),
                static_cast<double>(p[1]), static_cast<double>(p[2]));
    ScreenUI::Toast("Mark placed -- TP / orbit / shapes / object clips act around it");
}

// VR: the mark rides the right controller's ray while armed; the right trigger (VRChat's Interact on
// that hand, or the XR trigger) sets it. Armed for at most 30 s -- then it stays where it is.
void MarkModule::VrPlaceTick(double now) {
    if (!m_vrArmed) return;
    if (!Player::LocalInVR()) { m_vrArmed = false; return; }
    float o[3], d[3];
    if (Player::VrAimRay(Player::Hand::Right, o, d)) {
        float p[3] = { o[0] + d[0] * 3.f, o[1] + d[1] * 3.f, o[2] + d[2] * 3.f };
        RayHit(o, d, 80.f, p);
        SetMark(p);                          // the preview IS the mark
    }
    bool trig = Player::VrActionButton(Player::VrButtonAction::Interact, Player::Hand::Right) ||
                Player::VrAxis(Player::Hand::Right, "Trigger") > 0.6f;
    bool press = trig && !m_vrTrigWas;
    m_vrTrigWas = trig;
    if (press && HasMark()) { VrPlaceLock("by the trigger"); return; }
    if (now - m_vrArmedAt > 30.0 || now < m_vrArmedAt) VrPlaceLock("after 30 s");
}

void MarkModule::VrPlaceLock(char const* how) {
    m_vrArmed = false;
    if (!HasMark()) return;
    Log::Writef("Info", OBF("[Mark] VR mark set %s at %.2f %.2f %.2f"), how, static_cast<double>(m_pos[0]),
                static_cast<double>(m_pos[1]), static_cast<double>(m_pos[2]));
    ScreenUI::Toast("Mark placed -- shapes, TP, orbit and Bad Apple act around it");
}

void MarkModule::RestoreArt() {
    for (auto& a : m_art) Art::Restore(a);
    if (!m_art.empty()) Log::Writef("Info", OBF("[Mark] %zu object(s) put back where they were."), m_art.size());
    m_art.clear();
    m_reapplyAfterDrain = false;
    m_spinKind.clear();
    m_spinUV.clear();
}

// An orbit around the mark ends with the mark (its centre is the anchor's transform).
void MarkModule::StopMarkOrbit() {
    ObjectOrbitModule* orbit = Orbit();
    void* go = m_marker.Get();
    if (!orbit || !orbit->Enabled() || !Unity::IsAlive(go)) return;
    void* centre = orbit->CenterTransform();
    if (centre && centre == Unity::Transform(go)) orbit->SetEnabled(false);
}

void MarkModule::Clear() {
    m_clips.Stop(true);
    RestoreArt();
    m_ownQ.Clear();
    StopMarkOrbit();
    if (HasMark()) Unity::Destroy(m_marker.Get());
    m_marker.Reset();
    m_placed = false;
    m_worldKey.clear();
    Log::Info(OBF("[Mark] anchor removed."));
    ScreenUI::Toast("Mark cleared -- arranged objects put back");
}

// A WORLD CHANGE ENDS EVERYTHING. The objects in the ledger belong to a scene that is being torn
// down, so nothing is written to them -- the ledger is dropped. The show's soundtrack sits on an
// object that survives scene loads, so it has to be told; otherwise the song follows you into the
// next world with no picture and no way to switch it off.
void MarkModule::ForgetWorld(char const* why) {
    m_clips.Forget();
    m_art.clear();
    m_ownQ.Clear();
    m_reapplyAfterDrain = false;
    m_spinKind.clear();
    m_spinUV.clear();
    if (HasMark()) { StopMarkOrbit(); Unity::Destroy(m_marker.Get()); }
    m_marker.Reset();
    m_placed = false;
    m_worldKey.clear();
    Log::Writef("Info", OBF("[Mark] mark dropped -- %s."), why);
}

void MarkModule::OnDisable() { Clear(); }

std::vector<void*> MarkModule::Gather() const {
    std::vector<void*> out;
    int want = m_count > 0 ? m_count : 800;
    // vrchat mode: networkable pickups nobody holds -- moving anything else would be invisible to
    // the people the mode exists for.
    for (auto const& f : WorldObjects::Collect(m_pos, m_range, want, Networked()))
        if (Unity::IsAlive(f.transform)) out.push_back(f.transform);
    return out;
}

// Take an object and send it to `pos`. Callers start from an empty ledger (RestoreArt first), so
// every object is taken exactly once.
void MarkModule::Place(void* transform, float const pos[3], bool freeze, bool pin) {
    unsigned flags = Art::kPickup;
    if (freeze) flags |= Art::kFreeze;
    if (!Networked()) flags |= Art::kMuteSync;         // LOCAL MEANS LOCAL: nothing leaves this client
    ArtObject a;
    if (!Art::Take(transform, flags, a)) return;
    m_art.push_back(std::move(a));
    Target(m_art.back(), pos, pin);
}

// Give an arranged object its target and write it there. In vrchat mode the write lands BEFORE the
// hand-over, so the previous owner's next update snaps it back: the target is re-sent once the
// ownership queue drains (ReapplyTargets).
void MarkModule::Target(ArtObject& a, float const pos[3], bool pin) {
    a.target[0] = pos[0]; a.target[1] = pos[1]; a.target[2] = pos[2];
    a.hasTarget = true;
    a.pin = pin;
    if (Networked()) { m_ownQ.Push(a.go.Get()); m_reapplyAfterDrain = true; }
    Unity::SetPosition(a.tr.Get(), pos);
    if (a.frozen) Art::Move(a, pos);
}

void MarkModule::TeleportObjects() {
    if (m_vrArmed) VrPlaceLock("by an action");
    if (!HasMark()) { ScreenUI::Toast("Place a mark first (RightShift+K)"); return; }
    if (m_clips.Playing() || m_clips.Restoring()) { ScreenUI::Toast("Stop the object clip first"); return; }
    RestoreArt();
    m_ownQ.Clear();
    auto objs = Gather();
    if (objs.empty()) {
        Log::Warn(OBF("[Mark] no loose object in range."));
        ScreenUI::Toast(Networked() ? "No free networkable pickup in range" : "No loose objects in range");
        return;
    }
    // Left free: they are meant to fall into a pile.
    for (size_t i = 0; i < objs.size(); ++i) {
        float a = static_cast<float>(i) * 2.39996f;      // the golden angle: an even pile
        float r = 0.35f + 0.09f * std::sqrt(static_cast<float>(i));
        float p[3] = { m_pos[0] + std::cos(a) * r,
                       m_pos[1] + 0.15f + 0.12f * static_cast<float>(i % 4),
                       m_pos[2] + std::sin(a) * r };
        Place(objs[i], p, false, false);
    }
    Log::Writef("Info", OBF("[Mark] %zu object(s) teleported to the anchor (%s)."), m_art.size(), m_mode.c_str());
    ScreenUI::Toast(std::to_string(m_art.size()) + " object(s) at the mark" +
                    (Networked() ? " (networked, everyone sees it)" : " (local)"));
}

void MarkModule::OrbitObjects() {
    if (m_vrArmed) VrPlaceLock("by an action");
    if (!HasMark()) { ScreenUI::Toast("Place a mark first (RightShift+K)"); return; }
    ObjectOrbitModule* orbit = Orbit();
    if (!orbit) { Log::Warn(OBF("[Mark] the Object Orbit module is not registered.")); return; }
    // Handed to the orbit module rather than reimplemented: one ring, one ledger, one restore. Its
    // centre is the anchor itself, so the ring circles the MARK (and follows it if it is moved), and
    // it stops -- objects put back -- the moment the anchor is cleared or the world changes.
    Log::Writef("Info", OBF("[Mark] orbit around the anchor -> Object Orbit (%s)."), m_mode.c_str());
    orbit->StartAround(Unity::Transform(m_marker.Get()), "mark", Networked());
}

void MarkModule::Shape(std::string const& kind) {
    if (m_vrArmed) VrPlaceLock("by an action");
    if (!HasMark()) { ScreenUI::Toast("Place a mark first (RightShift+K)"); return; }
    m_clips.Stop(true);                          // a shape takes the objects back from a clip
    RestoreArt();
    m_ownQ.Clear();
    auto objs = Gather();
    if (objs.empty()) {
        Log::Warn(OBF("[Mark] no loose object in range."));
        ScreenUI::Toast(Networked() ? "No free networkable pickup in range" : "No loose objects in range");
        return;
    }

    // Taken first (recorded, frozen) so the shape can be sized from the objects themselves. The
    // SPINNING gammadion also asks for RigidbodyInterpolation.Interpolate so the body carries the
    // velocity of each MovePosition between physics ticks -- it is what makes the rotation smooth
    // here, and what gives remote clients a velocity to dead-reckon when the shape is networked.
    bool spinning = LowerAscii(kind) == "911";
    unsigned flags = Art::kFreeze | Art::kPickup
                   | (spinning ? static_cast<unsigned>(Art::kInterpolate) : 0u)
                   | (Networked() ? 0u : static_cast<unsigned>(Art::kMuteSync));
    m_art.reserve(objs.size());
    for (void* t : objs) {
        ArtObject a;
        if (Art::Take(t, flags, a)) m_art.push_back(std::move(a));
    }
    int n = static_cast<int>(m_art.size());
    if (n == 0) { ScreenUI::Toast("No loose objects in range"); return; }

    float right[3] = { 1, 0, 0 }, up[3] = { 0, 1, 0 };
    FacingAxes(right, up);
    // Objects at their natural size, edge to edge, unless a width is set.
    float size = m_artSize > 0.f ? (std::min)((std::max)(m_artSize, 0.5f), 200.f)
                                 : (std::max)(1.f, static_cast<float>(n) * Art::MedianSize(m_art) * 1.05f / kPi);

    std::string k = LowerAscii(kind.empty() ? std::string("ring") : kind);

    // The gammadion stands up in the vertical plane facing the camera (right, up) and spins on
    // itself around its own centre. Its 2D offsets are stored once; AnimateSpinningShape rebuilds
    // every object's world position every frame (local) or every 100 ms (networked, so the
    // ObjectSync stream never floods).
    if (k == "911") {
        constexpr int arms = 4;
        int perArm = (std::max)(2, static_cast<int>(std::ceil(n / static_cast<float>(arms))));
        float half = perArm * 0.5f;
        float R = size * 0.5f;
        m_spinUV.clear();
        m_spinUV.reserve(n);
        for (int i = 0; i < n; ++i) {
            int arm = (std::min)(arms - 1, i / perArm);
            int local = i - arm * perArm;
            float a = arm * (kPi * 0.5f);
            float cx = std::cos(a), cy = std::sin(a);          // radial, in the (right, up) plane
            float px = -std::sin(a), py = std::cos(a);         // perpendicular (left turn)
            float u, armX, armY;
            if (local < half) { u = half > 0.f ? local / half : 0.f;
                armX = cx * u * R; armY = cy * u * R;
            } else { u = half > 0.f ? (local - half) / half : 0.f;
                armX = cx * R + px * u * R; armY = cy * R + py * u * R;
            }
            m_spinUV.push_back({ armX, armY });
        }
        std::memcpy(m_spinRight, right, sizeof(float) * 3);
        std::memcpy(m_spinUp,    up,    sizeof(float) * 3);
        m_spinStart = Engine::Time();
        m_spinNextRedraw = 0.0;
        m_spinKind = k;
        // Place every object at its θ=0 pose: AnimateSpinningShape takes it over on the next tick.
        float lift = 0.6f;
        for (size_t i = 0; i < m_art.size() && i < m_spinUV.size(); ++i) {
            float x = m_spinUV[i][0], y = m_spinUV[i][1];
            float p[3] = { m_pos[0] + m_spinRight[0] * x + m_spinUp[0] * (y + lift),
                           m_pos[1] + m_spinRight[1] * x + m_spinUp[1] * (y + lift),
                           m_pos[2] + m_spinRight[2] * x + m_spinUp[2] * (y + lift) };
            Target(m_art[i], p, true);
        }
        Log::Writef("Info", OBF("[Mark] shape '%s' (vertical, spinning) with %d object(s), size %.1f, %s."),
                    k.c_str(), n, static_cast<double>(size), m_mode.c_str());
        ScreenUI::Toast("Shape '" + k + "': " + std::to_string(n) + " object(s), vertical & spinning" +
                        (Networked() ? " (networked, everyone sees it)" : " (local)") + " -- CLEAR MARK puts them back");
        return;
    }

    auto pts = ShapePoints(k, n, size, right, up);
    for (size_t i = 0; i < m_art.size() && i < pts.size(); ++i) {
        float p[3] = { m_pos[0] + pts[i][0], m_pos[1] + pts[i][1], m_pos[2] + pts[i][2] };
        Target(m_art[i], p, true);
    }
    Log::Writef("Info", OBF("[Mark] shape '%s' with %d object(s), size %.1f, %s."), k.c_str(), n,
                static_cast<double>(size), m_mode.c_str());
    ScreenUI::Toast("Shape '" + k + "': " + std::to_string(n) + " object(s)" +
                    (Networked() ? " (networked, everyone sees it)" : " (local)") + " -- CLEAR MARK puts them back");
}

void MarkModule::SetMode(std::string const& mode) {
    if (m_clips.Playing() || m_clips.Restoring()) {
        ScreenUI::Toast("Stop the object clip first -- its mode is set by its own buttons");
        return;
    }
    m_mode = LowerAscii(mode) == "vrchat" ? "vrchat" : "local";
    m_networked = m_mode == "vrchat";
    Log::Writef("Info", OBF("[Mark] mode: %s."), m_mode.c_str());
    ScreenUI::Toast(Networked() ? "Mark is NETWORKED -- shapes, TP and orbit are owned and moved for everyone"
                                : "Mark is LOCAL -- shapes, TP and orbit are only on your screen");
}

void MarkModule::ToggleClip(std::string const& value) {
    if (m_clips.Restoring()) {
        // the paced restore is still running: the user wants out NOW, so the rest snaps home
        m_clips.Stop(true);
        ScreenUI::Toast("Object clip stopped -- objects put back");
        return;
    }
    if (m_clips.Playing()) {
        if (m_clips.NetMode()) {
            m_clips.BeginPacedRestore();
            ScreenUI::Toast("Object clip stopped -- objects going home at the network's pace (STOP again snaps them back)");
        } else {
            m_clips.Stop(true);
            ScreenUI::Toast("Object clip stopped");
        }
        return;
    }
    if (m_vrArmed) VrPlaceLock("by the show");
    if (!HasMark()) { ScreenUI::Toast("Place a mark first (PLACE MARK, or RightShift+K)"); return; }

    size_t cut = value.find(':');
    std::string mode = LowerAscii(cut == std::string::npos ? value : value.substr(0, cut));
    std::string clip = cut == std::string::npos ? std::string() : value.substr(cut + 1);
    // No mode named (the QuickMenu's card): the Networked switch decides.
    bool net = mode.empty() ? m_networked : mode == "vrchat";
    m_networked = net;

    // The show takes the objects: an arrangement goes home first, and an orbit around the mark ends.
    RestoreArt();
    m_ownQ.Clear();
    StopMarkOrbit();
    m_mode = net ? "vrchat" : "local";
    m_clips.Start(net, clip, m_pos, ClipSettings());
}

// SHAPES STAY PUT. Every second (local) or three (network), each arranged object is re-frozen if
// physics got hold of it and put back on its target if it drifted (a sync update, a collision, a
// world script). Network mode also asks back the ownership of anything somebody took, and re-sends
// the pose once the hand-over lands. Objects in someone's hands are theirs for now.
void MarkModule::ShapeKeepAlive(double now) {
    if (m_art.empty()) return;
    if (now < m_nextKeepAlive && now >= m_nextKeepAlive - 10.0) return;
    m_nextKeepAlive = now + (Networked() ? 3.0 : 1.0);
    int asked = 0, fixedPos = 0, refrozen = 0;
    for (auto& a : m_art) {
        if (!a.pin || !a.hasTarget || !Art::Alive(a)) continue;
        if (Art::Held(a)) continue;
        void* go = a.go.Get();
        if (Networked()) {
            if (a.networked < 0) a.networked = Ownership::IsNetworked(go) ? 1 : 0;
            if (a.networked && !Ownership::IsMine(go, true)) { m_ownQ.Push(go); ++asked; continue; }
        }
        if (Art::Refreeze(a)) ++refrozen;
        float p[3];
        void* tr = a.tr.Get();
        if (Unity::GetPosition(tr, p)) {
            float dx = p[0] - a.target[0], dy = p[1] - a.target[1], dz = p[2] - a.target[2];
            if (dx * dx + dy * dy + dz * dz > 0.0025f) {
                Unity::SetPosition(tr, a.target);
                if (a.frozen) Art::Move(a, a.target);
                ++fixedPos;
            }
        }
    }
    if (asked > 0) m_reapplyAfterDrain = true;
    if (fixedPos + refrozen + asked > 0 && (now >= m_nextKeepAliveLog || now < m_nextKeepAliveLog - 20.0)) {
        m_nextKeepAliveLog = now + 10.0;
        Log::Writef("Info", OBF("[Mark] shape keep-alive (%s): %d put back on target, %d re-frozen, %d ownership(s) asked back."),
                    m_mode.c_str(), fixedPos, refrozen, asked);
    }
}

// The last hand-over of a batch just went out: every arranged object goes back on its target, so
// what we now own is what everyone receives (the write before ownership was overridden).
void MarkModule::ReapplyTargets() {
    int n = 0;
    for (auto& a : m_art) {
        if (!a.hasTarget || !Art::Alive(a)) continue;
        Unity::SetPosition(a.tr.Get(), a.target);
        if (a.frozen) Art::Move(a, a.target);
        ++n;
    }
    if (n > 0) Log::Writef("Info", OBF("[Mark] re-sent %d position(s) now that the objects are ours."), n);
}

void MarkModule::OnUpdate() {
    // THE MARK BELONGS TO ITS WORLD. A scene change destroys the anchor (or the log says we joined
    // somewhere else first): everything that hung off it is dropped rather than kept as a stale
    // position in a world we already left.
    double now = Engine::Time();
    if (m_placed) {
        std::string key = WorldKey();
        // A key that moves within 20 s of placing is the log tail catching up with the join, not a
        // world change: it is adopted.
        bool settling = now - m_placedAt < 20.0 && now >= m_placedAt;
        if (!HasMark()) ForgetWorld("the anchor is gone (world change)");
        else if (!key.empty() && key != m_worldKey) {
            if (m_worldKey.empty() || settling) m_worldKey = key;
            else ForgetWorld("the world changed");
        }
    }

    VrPlaceTick(now);

    // THE NETWORKED SWITCH (Mark/Networked) sets the mode, except under a playing clip (its own mode).
    if (!m_clips.Playing() && !m_clips.Restoring()) {
        char const* want = m_networked ? "vrchat" : "local";
        if (m_mode != want) {
            m_mode = want;
            Log::Writef("Info", OBF("[Mark] mode: %s (Mark/Networked)."), m_mode.c_str());
        }
    }

    m_ownQ.Drain(now);
    if (m_reapplyAfterDrain && m_ownQ.Size() == 0) { m_reapplyAfterDrain = false; ReapplyTargets(); }

    m_clips.Update(m_pos, ClipSettings());
    if (!m_clips.Playing() && !m_clips.Restoring()) {
        AnimateSpinningShape(now);
        ShapeKeepAlive(now);
    }
}

// Every frame while a gammadion is up, every object's world position is rebuilt from its 2D offset
// in the shape's plane rotated by θ(t) around the mark. Pinned-only, skipping anything a player is
// holding. The target is updated in step so ShapeKeepAlive -- which snaps a drifted object back on
// target -- sees the current angle, not the one the shape was placed at.
void MarkModule::AnimateSpinningShape(double now) {
    if (m_spinKind != "911") return;
    if (m_art.empty() || m_spinUV.empty()) return;
    double period = Networked() ? 0.10 : 0.0;
    if (period > 0.0 && now < m_spinNextRedraw) return;
    m_spinNextRedraw = now + period;

    constexpr float kSpinRadPerSec = 1.047f;             // 60 deg/s = one full turn in six seconds
    float theta = static_cast<float>((now - m_spinStart) * kSpinRadPerSec);
    float cs = std::cos(theta), sn = std::sin(theta);
    constexpr float lift = 0.6f;

    for (size_t i = 0; i < m_art.size() && i < m_spinUV.size(); ++i) {
        auto& a = m_art[i];
        if (!a.pin || !a.hasTarget || !Art::Alive(a)) continue;
        if (Art::Held(a)) continue;
        if (Networked()) {
            if (a.networked < 0) a.networked = Ownership::IsNetworked(a.go.Get()) ? 1 : 0;
            if (a.networked && !Ownership::IsMine(a.go.Get(), true)) continue;
        }
        float u = m_spinUV[i][0], v = m_spinUV[i][1];
        float x = cs * u - sn * v;
        float y = sn * u + cs * v;
        float p[3] = { m_pos[0] + m_spinRight[0] * x + m_spinUp[0] * (y + lift),
                       m_pos[1] + m_spinRight[1] * x + m_spinUp[1] * (y + lift),
                       m_pos[2] + m_spinRight[2] * x + m_spinUp[2] * (y + lift) };
        a.target[0] = p[0]; a.target[1] = p[1]; a.target[2] = p[2];
        // Art::Move goes through Rigidbody.MovePosition when the body is frozen (the moving-
        // platform path, so the body's velocity is set to this frame's delta and interpolation
        // smooths rendering between physics ticks). A SetPosition call next to it would teleport
        // the transform and kill that velocity, so it is NOT called here.
        Art::Move(a, p);
    }
}

}
