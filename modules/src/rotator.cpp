#include "rotator.hpp"
#include "obf.hpp"
#include "bridge.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "hooks.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "player.hpp"
#include "unity.hpp"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <cmath>
#include <cstring>

namespace VRCA {

namespace {
    constexpr float kDeg2Rad = 3.14159265358979f / 180.f;
    constexpr float kRad2Deg = 180.f / 3.14159265358979f;

    bool Key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
    bool KeyDown(int vk, bool& was) {
        bool now = Key(vk);
        bool edge = now && !was;
        was = now;
        return edge;
    }
    // GetAsyncKeyState reads the PHYSICAL keys whatever window is in front: arrows typed into
    // another app must not tumble the player.
    bool GameFocused() {
        HWND fg = GetForegroundWindow();
        if (!fg) return false;
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        return pid == GetCurrentProcessId();
    }
    float Dist3(float const a[3], float const b[3]) {
        float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    }
}

// --------------------------------------------------------------------------- quaternion maths
//
// Hand-rolled rather than called through il2cpp: each would otherwise be a managed invoke and a
// boxed allocation, several per frame, for a dozen multiplies. Unity's conventions exactly --
// (x, y, z, w), Hamilton product, a * b = "b first, then a", q * v = the rotated vector.
namespace {
    using Quat = RotatorModule::Quat;

    Quat QMul(Quat const& a, Quat const& b) {
        return { a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
                 a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                 a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
                 a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z };
    }
    Quat QInv(Quat const& q) { return { -q.x, -q.y, -q.z, q.w }; }
    Quat QNorm(Quat q) {
        float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
        if (n < 1e-6f) return {};
        return { q.x / n, q.y / n, q.z / n, q.w / n };
    }
    Quat QAngleAxis(float deg, float ax, float ay, float az) {
        float len = std::sqrt(ax * ax + ay * ay + az * az);
        if (len < 1e-6f || std::fabs(deg) < 1e-6f) return {};
        float h = deg * 0.5f * kDeg2Rad, s = std::sin(h) / len;
        return { ax * s, ay * s, az * s, std::cos(h) };
    }
    // q * v (Unity's Quaternion * Vector3).
    void QRotate(Quat const& q, float const v[3], float out[3]) {
        float tx = 2.f * (q.y * v[2] - q.z * v[1]);
        float ty = 2.f * (q.z * v[0] - q.x * v[2]);
        float tz = 2.f * (q.x * v[1] - q.y * v[0]);
        float r0 = v[0] + q.w * tx + (q.y * tz - q.z * ty);
        float r1 = v[1] + q.w * ty + (q.z * tx - q.x * tz);
        float r2 = v[2] + q.w * tz + (q.x * ty - q.y * tx);
        out[0] = r0; out[1] = r1; out[2] = r2;
    }
    // The rotation's angle in degrees, 0..180.
    float QDeg(Quat const& q) {
        float w = std::fabs(q.w);
        if (w > 1.f) w = 1.f;
        return 2.f * std::acos(w) * kRad2Deg;
    }

    bool GetQ(void* transform, char const* getter, Quat& out) {
        void* get = Il2::FindMethod(OBF("UnityEngine.Transform"), getter, 0);
        if (!transform || !get) return false;
        void* boxed = Il2::Invoke(get, transform, nullptr);
        if (!boxed) return false;
        auto const* f = reinterpret_cast<float const*>(static_cast<char*>(boxed) + 0x10);
        out = { f[0], f[1], f[2], f[3] };
        return true;
    }
    void SetQ(void* transform, char const* setter, Quat const& q) {
        void* set = Il2::FindMethod(OBF("UnityEngine.Transform"), setter, 1);
        if (!transform || !set) return;
        float v[4] = { q.x, q.y, q.z, q.w };
        void* a[1] = { v };
        Il2::Invoke(set, transform, a);
    }
    bool GetV(void* transform, char const* getter, float out[3]) {
        void* get = Il2::FindMethod(OBF("UnityEngine.Transform"), getter, 0);
        if (!transform || !get) return false;
        void* boxed = Il2::Invoke(get, transform, nullptr);
        if (!boxed) return false;
        std::memcpy(out, static_cast<char*>(boxed) + 0x10, 12);
        return true;
    }
    void SetV(void* transform, char const* setter, float const v[3]) {
        void* set = Il2::FindMethod(OBF("UnityEngine.Transform"), setter, 1);
        if (!transform || !set) return;
        float x[3] = { v[0], v[1], v[2] };
        void* a[1] = { x };
        Il2::Invoke(set, transform, a);
    }
    bool GetRotation(void* t, Quat& q) { return GetQ(t, OBF("get_rotation"), q); }
    void SetRotation(void* t, Quat const& q) { SetQ(t, OBF("set_rotation"), q); }

    void* MainCamera() {
        static void* mainCam = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_main"), 0);
        void* cam = mainCam ? Il2::Invoke(mainCam, nullptr, nullptr) : nullptr;
        return Unity::IsAlive(cam) ? cam : nullptr;
    }
    void* CameraTransform() {
        static void* getTr = Il2::FindMethod(OBF("UnityEngine.Component"), OBF("get_transform"), 0);
        void* cam = MainCamera();
        if (!cam || !getTr) return nullptr;
        void* tr = Il2::Invoke(getTr, cam, nullptr);
        return Unity::IsAlive(tr) ? tr : nullptr;
    }

    bool IsHumanoid(void* anim) {
        static void* isHuman = Il2::FindMethod(OBF("UnityEngine.Animator"), OBF("get_isHuman"), 0);
        void* h = isHuman ? Il2::Invoke(isHuman, anim, nullptr) : nullptr;
        return h && *reinterpret_cast<unsigned char*>(static_cast<char*>(h) + 0x10);
    }
    void* Bone(void* anim, int bone) {
        static void* getBone = Il2::FindMethod(OBF("UnityEngine.Animator"), OBF("GetBoneTransform"), 1);
        if (!getBone) return nullptr;
        int b = bone;
        void* a[1] = { &b };
        void* t = Il2::Invoke(getBone, anim, a);
        return Unity::IsAlive(t) ? t : nullptr;
    }

    // ---------------------------------------------------------------- the camera render hooks
    //
    // Camera.FireOnPreCull / FireOnPostRender are [RequiredByNativeCode] statics Unity calls for every
    // camera, every frame (measured: distinct code, not folded with anything). A fault in here would
    // be inside rendering, so the call into the module is guarded.
    RotatorModule* g_self = nullptr;
    using CamFn = void (*)(void* cam, void* methodInfo);
    CamFn g_preCullOrig = nullptr;
    CamFn g_postRenderOrig = nullptr;
    CamFn g_preRenderOrig = nullptr;

    void GuardedPre(void* cam) {
        __try { if (g_self) g_self->CamPreCull(cam); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    void GuardedPost(void* cam) {
        __try { if (g_self) g_self->CamPostRender(cam); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    void GuardedPreRender(void* cam) {
        __try { if (g_self) g_self->CamPreRender(cam); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    void PreRenderDetour(void* cam, void* mi) {
        GuardedPreRender(cam);
        g_preRenderOrig(cam, mi);
    }
    // VRChat's own mirror render: VRC_MirrorReflection.RenderMirrorCameras(this, Camera, ActiveRenderModes).
    using MirrorFn = void (*)(void* self, void* cam, int modes, void* mi);
    MirrorFn g_mirrorOrig = nullptr;
    void GuardedAfterMirror(void* cam) {
        __try { if (g_self) g_self->AfterMirror(cam); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    void MirrorDetour(void* self, void* cam, int modes, void* mi) {
        g_mirrorOrig(self, cam, modes, mi);
        GuardedAfterMirror(cam);
    }
    void GuardedReassert() {
        __try { if (g_self) g_self->AfterPreCull(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    void PreCullDetour(void* cam, void* mi) {
        GuardedPre(cam);
        g_preCullOrig(cam, mi);       // VRChat's mirrors render their reflection IN here
        GuardedReassert();            // ...and may have re-posed the camera: lean back on before the cull
    }
    void PostRenderDetour(void* cam, void* mi) {
        g_postRenderOrig(cam, mi);
        GuardedPost(cam);
    }
}

namespace {
    // The camera's up vector as its VIEW MATRIX has it -- what Unity actually draws with.
    bool ViewUp(void* cam, float up[3]) {
        static void* w2c = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_worldToCameraMatrix"), 0);
        void* b = (w2c && cam) ? Il2::Invoke(w2c, cam, nullptr) : nullptr;
        if (!b) return false;
        auto const* m = reinterpret_cast<float const*>(static_cast<char*>(b) + 0x10);   // column-major
        up[0] = m[1]; up[1] = m[5]; up[2] = m[9];                                      // row 1 = camera up
        return true;
    }
}

RotatorModule::RotatorModule()
    : Module("Rotator", "turn your whole player any way round, the view comes along -- "
                        "Up/Down pitch, Left/Right lean sideways, WASD/E/Q fly, Shift doubles -- "
                        "VR: right stick pitch/turn, left stick flies")
{
    g_self = this;
    Config::Float("Rotator", "TurnSpeed", "degrees per second on the arrow keys (Shift doubles it)",
                  &m_turnSpeed, 10.f, 360.f);
    Config::Float("Rotator", "FlySpeed", "metres per second flying while rotated (Shift doubles it; Rotation Drone: "
                  "its top speed)", &m_flySpeed, 0.5f, 100.f);
    Config::Bool ("Rotator", "Noclip", "desktop: pass through walls while rotating", &m_noclip);
    Config::Bool ("Rotator", "InvertPitch", "swap Up and Down (and the VR stick's pitch)", &m_invertPitch);
    Config::Bool ("Rotator", "Drone",
                  "ROTATION DRONE: drone controls and drone flight (W/S throttle, A/D yaw, arrows pitch/roll; VR: left "
                  "stick throttle/yaw, right stick pitch/roll) instead of the rotator's own", &m_drone);

    Actions::Register("rotator", [](std::string const&, void* u) {
        auto* m = static_cast<RotatorModule*>(u);
        m->SetEnabled(!m->Enabled());
    }, this);
    // Kept for the desktop app's buttons (the QuickMenu has only the on/off card, owner's call).
    Actions::Register("rotatorFlip", [](std::string const&, void* u) {
        auto* m = static_cast<RotatorModule*>(u);
        if (!m->Enabled()) m->SetEnabled(true);
        m->m_leveling = false;
        m->m_tilt = QNorm(QMul(m->m_tilt, QAngleAxis(180.f, 0, 0, -1)));
    }, this);
    Actions::Register("rotatorReset", [](std::string const&, void* u) {
        static_cast<RotatorModule*>(u)->ResetUpright();
    }, this);

    Actions::RegisterState([](std::string& out, void* u) {
        auto* m = static_cast<RotatorModule*>(u);
        // How far from upright, in degrees: the angle between the body's up and the world's up.
        double deg = 0.0;
        if (m->Enabled()) {
            float up[3] = { 0, 1, 0 }, t[3];
            QRotate(m->m_tilt, up, t);
            float c = t[1] > 1.f ? 1.f : (t[1] < -1.f ? -1.f : t[1]);
            deg = std::acos(static_cast<double>(c)) * 57.29577951308232;
        }
        out += ",\"rotator\":" + Json::Bool(m->Enabled());
        out += ",\"rotatorStatus\":" + Json::Str(
            !m->Enabled() ? std::string("inactive")
            : deg < 1.0   ? std::string("level -- arrows to rotate")
                          : "rotated by " + Json::Num(deg) + " degrees");
    }, this);
}

void RotatorModule::EnsureCameraHooks() {
    static bool tried = false;
    if (tried) return;
    tried = true;
    void* pre = Il2::MethodPointer(Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("FireOnPreCull"), 1));
    void* post = Il2::MethodPointer(Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("FireOnPostRender"), 1));
    bool ok = pre && post &&
              Hooks::Create(pre, reinterpret_cast<void*>(&PreCullDetour), reinterpret_cast<void**>(&g_preCullOrig)) &&
              Hooks::Create(post, reinterpret_cast<void*>(&PostRenderDetour), reinterpret_cast<void**>(&g_postRenderOrig));
    Log::Writef(ok ? "Info" : "Warning", OBF("[Rotator] camera render hooks %s."),
                ok ? "installed (Camera.FireOnPreCull / FireOnPostRender)" : "NOT installed -- the view cannot turn");
    // The mirror fix (CamPreRender) rides FireOnPreRender. Optional: without it the view still turns,
    // only a mirror in view keeps breaking it.
    // THE MIRROR ITSELF (round 4): its nested render reaches none of the camera callbacks above.
    void* rmc = Il2::MethodPointer(Il2::FindMethod(OBF("VRC.SDKBase.VRC_MirrorReflection"), OBF("RenderMirrorCameras"), 2));
    bool okM = rmc && Hooks::Create(rmc, reinterpret_cast<void*>(&MirrorDetour), reinterpret_cast<void**>(&g_mirrorOrig));
    Log::Writef(okM ? "Info" : "Warning", OBF("[Rotator] mirror hook %s."),
                okM ? "installed (VRC_MirrorReflection.RenderMirrorCameras) -- mirrors keep the lean"
                    : "NOT installed -- a mirror in view will still level the view");
    void* preR = Il2::MethodPointer(Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("FireOnPreRender"), 1));
    bool okR = preR && Hooks::Create(preR, reinterpret_cast<void*>(&PreRenderDetour), reinterpret_cast<void**>(&g_preRenderOrig));
    Log::Writef(okR ? "Info" : "Warning", OBF("[Rotator] pre-render hook %s."),
                okR ? "installed (Camera.FireOnPreRender) -- mirrors are handled"
                    : "NOT installed -- a mirror in view will still level the view");
}

// THE VIEW NODE: the TrackingVolume child the camera hangs under (TrackingSteam2(Clone) on desktop
// SteamVR). VRChat turns TrackingVolume and Neck, never this one -- so its pose can be taken back
// exactly.
void* RotatorModule::ViewNode() {
    if (Unity::IsAlive(m_view)) return m_view;
    m_view = nullptr;
    void* t = CameraTransform();
    for (int guard = 0; t && guard < 16; ++guard) {
        void* p = Unity::Parent(t);
        if (!p) break;
        if (Unity::Name(p) == "TrackingVolume") { m_view = t; break; }
        t = p;
    }
    static bool said = false;
    if (!said) {
        said = true;
        if (m_view) Log::Writef("Info", OBF("[Rotator] view node: TrackingVolume/%s."), Unity::Name(m_view).c_str());
        else Log::Warn(OBF("[Rotator] the camera is not under a TrackingVolume -- the body turns, the view cannot follow."));
    }
    return m_view;
}

// THE PIVOT, in the root's own space: the hips bone (the viewpoint for a non-humanoid avatar). Taken
// while the body is upright and kept, so breathing and IK do not shake the whole view.
bool RotatorModule::HipsLocal(void* root, float out3[3]) {
    float rp[3], hp[3];
    Quat rr;
    if (!Unity::GetPosition(root, rp) || !GetRotation(root, rr)) return false;
    bool have = false;
    void* avatar = Unity::FindChild(root, "ForwardDirection/Avatar");
    for (void* a : Unity::ComponentsInChildren(Unity::GameObjectOf(avatar ? avatar : root), OBF("UnityEngine.Animator"), false)) {
        if (!Unity::IsAlive(a) || !IsHumanoid(a)) continue;
        if (void* h = Bone(a, 0 /* Hips */)) { have = Unity::GetPosition(h, hp); if (have) break; }
    }
    if (!have) {
        void* cam = CameraTransform();
        have = cam && Unity::GetPosition(cam, hp);
    }
    if (!have) { hp[0] = rp[0]; hp[1] = rp[1] + 1.f; hp[2] = rp[2]; }
    float d[3] = { hp[0] - rp[0], hp[1] - rp[1], hp[2] - rp[2] };
    QRotate(QInv(rr), d, out3);
    m_hipsAvatar = avatar;
    return true;
}

void RotatorModule::Engage(void* root, void* api) {
    m_root = root;
    m_api = api;
    m_vr = Player::LocalInVR();
    m_tilt = {};
    m_D = {};
    m_lastD = {};
    m_bodyOn = m_viewOn = false;
    m_leveling = false;
    m_av[0] = m_av[1] = m_av[2] = 0.f;
    m_vel[0] = m_vel[1] = m_vel[2] = 0.f;
    m_lastTick = 0.0;
    m_viewHits = 0;
    m_neckComp = nullptr;
    m_pitchLimOff = -1;
    m_hookWarned = false;
    m_engagedAt = Engine::Time();
    Unity::GetPosition(root, m_anchor);
    HipsLocal(root, m_hipsLocal);

    m_gravityOriginal = Player::GetGravityStrength(api);
    if (m_gravityOriginal <= 0.001f) m_gravityOriginal = 1.f;   // a zero would be "restored" as zero
    Player::SetGravityStrength(api, 0.f);
    m_gravityHeld = true;

    m_savedWalk = Player::GetWalkSpeed(api);
    m_savedStrafe = Player::GetStrafeSpeed(api);
    m_savedRun = Player::GetRunSpeed(api);
    Player::SetWalkSpeed(api, 0.f);
    Player::SetStrafeSpeed(api, 0.f);
    Player::SetRunSpeed(api, 0.f);
    m_speedsHeld = true;

    m_cc = nullptr;
    if (!m_vr && m_noclip) {
        void* cc = Unity::GetComponent(Unity::GameObjectOf(root), OBF("UnityEngine.CharacterController"));
        if (Unity::IsAlive(cc)) { m_cc = cc; Unity::SetBehaviourEnabled(cc, false); }
    }
    if (m_vr) Player::Immobilize(api, true);
    EnsureCameraHooks();

    m_engaged = true;
    Log::Writef("Info", OBF("[Rotator] engaged (%s): gravity 0, %s; the turn exists only while the frame is drawn "
                "(pivot %.2f m above the feet)."),
                m_vr ? "VR" : "desktop", m_vr ? "locomotion immobilised" : (m_cc ? "noclip" : "collision kept"),
                static_cast<double>(m_hipsLocal[1]));
}

// Body and view back to exactly what VRChat had: the stored poses, no guessing.
void RotatorModule::RestoreAll() {
    if (m_viewOn) {
        m_viewOn = false;
        if (Unity::IsAlive(m_camXf)) {
            SetQ(m_camXf, OBF("set_localRotation"), m_viewLocalRot);   // the view lives on the camera itself now
            SetV(m_camXf, OBF("set_localPosition"), m_viewLocalPos);
        }
    }
    if (m_bodyOn) {
        m_bodyOn = false;
        if (Unity::IsAlive(m_root)) {
            SetRotation(m_root, m_bodyBase);
            Unity::SetPosition(m_root, m_anchor);
        }
    }
}

void RotatorModule::Disengage() {
    if (!m_engaged) return;
    RestoreAll();
    RestoreLookLimit();
    m_engaged = false;
    m_neckComp = nullptr;
    m_pitchLimOff = -1;
    m_tilt = {};
    m_D = {};
    m_lastD = {};
    m_leveling = false;

    // Collision comes back whatever it was: walking off with the controller still off would leave the
    // player falling through the floor.
    if (m_cc && Unity::IsAlive(m_cc)) Unity::SetBehaviourEnabled(m_cc, true);
    m_cc = nullptr;

    // The api belongs to the world we engaged in; a new world rebuilt the player and sets its own.
    void* api = Player::LocalApi();
    if (api && api == m_api) {
        if (m_gravityHeld) Player::SetGravityStrength(api, m_gravityOriginal);
        if (m_speedsHeld) {
            Player::SetWalkSpeed(api,   m_savedWalk   > 0.1f ? m_savedWalk   : 2.f);
            Player::SetStrafeSpeed(api, m_savedStrafe > 0.1f ? m_savedStrafe : 2.f);
            Player::SetRunSpeed(api,    m_savedRun    > 0.1f ? m_savedRun    : 4.f);
        }
        if (m_vr) Player::Immobilize(api, false);
        Player::ZeroVelocity(api);
    }
    m_gravityHeld = m_speedsHeld = false;
}

void RotatorModule::OnEnable() {
    m_engaged = false;
    if (m_drone)
        Log::Info(OBF("[Rotator] ON (ROTATION DRONE) -- W/S throttle, A/D yaw, arrows pitch/roll (VR: left stick "
                  "throttle/yaw, right stick pitch/roll)."));
    else
        Log::Info(OBF("[Rotator] ON -- Up/Down pitch, Left/Right lean sideways, WASD/E/Q fly, Shift doubles."));
}

void RotatorModule::OnDisable() {
    Disengage();
    // Switching it off ends either way of flying: the ROTATOR card then starts the rotator, the ROTATION DRONE
    // card the drone -- never the mode of the last session.
    m_drone = false;
    Log::Info(OBF("[Rotator] OFF -- standing upright again."));
}

void RotatorModule::ResetUpright() {
    if (!Enabled()) return;              // off is already upright
    m_leveling = true;
    Log::Info(OBF("[Rotator] levelling."));
}

// The world and the avatar load write gravity, speeds and the controller back: hold them.
void RotatorModule::HoldState(void* api) {
    Player::ZeroVelocity(api);
    if (Player::GetGravityStrength(api) > 0.001f) Player::SetGravityStrength(api, 0.f);
    if (Player::GetWalkSpeed(api) > 0.01f || Player::GetStrafeSpeed(api) > 0.01f ||
        Player::GetRunSpeed(api) > 0.01f) {
        Player::SetWalkSpeed(api, 0.f);
        Player::SetStrafeSpeed(api, 0.f);
        Player::SetRunSpeed(api, 0.f);
    }
    if (m_cc && Unity::IsAlive(m_cc) && Unity::BehaviourEnabled(m_cc)) Unity::SetBehaviourEnabled(m_cc, false);
}

void RotatorModule::OnUpdate() {
    // A frame whose camera never drew (minimised, menu-only) must not leave anything turned.
    RestoreAll();

    void* root = Player::LocalRoot();
    void* api = Player::LocalApi();
    if (!root || !api) return;

    // A new world or a rebuilt rig: what we held belonged to the old player -- engage afresh.
    if (m_engaged && (root != m_root || api != m_api)) {
        m_engaged = false;
        m_cc = nullptr;
        m_view = nullptr;
        m_camXf = nullptr;
        m_neckComp = nullptr;
        m_pitchLimOff = -1;
        m_gravityHeld = m_speedsHeld = false;
    }
    if (!m_engaged) Engage(root, api);

    // A TELEPORT (Click TP, a respawn, a world's own teleporter) moved the root away from the anchor:
    // that is where the player is now, so the anchor follows instead of pulling them back.
    {
        float cur[3];
        if (Unity::GetPosition(root, cur) && Dist3(cur, m_anchor) > 0.5f) {
            std::memcpy(m_anchor, cur, sizeof m_anchor);
            m_vel[0] = m_vel[1] = m_vel[2] = 0.f;
            Log::Info(OBF("[Rotator] the player was teleported -- the rotator follows."));
        }
    }

    // THE RENDER HOOKS MUST BE FIRING, or the view never turns: said once if they are not.
    if (!m_hookWarned && m_viewHits == 0 && QDeg(m_tilt) > 1.f && Engine::Time() - m_engagedAt > 3.0) {
        m_hookWarned = true;
        Log::Writef("Warning", OBF("[Rotator] the main camera has not been turned yet (Camera.main %s, view node %s)."),
                    MainCamera() ? "found" : "MISSING", ViewNode() ? "found" : "MISSING");
    }

    // Fly writes the same transform (and puts it back where IT left it whenever no key is held):
    // the rotator flies by itself.
    for (Module* mod : Engine::Modules())
        if (mod != this && mod->Name() == "Fly" && mod->Enabled()) {
            mod->SetEnabled(false);
            Log::Info(OBF("[Rotator] Fly switched off -- the rotator flies by itself (WASD, E/Q)."));
        }

    HoldState(api);

    // A PRECISE FRAME TIME (2026-10-10, owner: "sync la caméra vraiment mieux"). Engine::Time() moves in
    // 15.6 ms steps (GetTickCount64): above 64 fps most frames read 0 (then 1 ms was used) and every few frames
    // a whole step, so the turn and the flight -- and the view riding them -- advanced in jerks. The
    // performance counter gives every frame its own true dt: the same speeds, smooth at any frame rate.
    static double qpcPerSec = 0.0;
    if (qpcPerSec <= 0.0) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); qpcPerSec = static_cast<double>(f.QuadPart); }
    LARGE_INTEGER qnow;
    QueryPerformanceCounter(&qnow);
    double now = static_cast<double>(qnow.QuadPart) / qpcPerSec;
    float dt = (m_lastTick > 0.0) ? static_cast<float>(now - m_lastTick) : 0.016f;
    if (dt > 0.1f) dt = 0.1f;            // a hitch must not fling the body round
    if (dt <= 0.f) dt = 0.001f;
    m_lastTick = now;

    // The pivot follows an avatar change (taken upright: nothing is turned during Update).
    if (Unity::FindChild(root, "ForwardDirection/Avatar") != m_hipsAvatar) HipsLocal(root, m_hipsLocal);

    // ---------------------------------------------------------------- input
    // THE ROTATOR (as before 3.9.528, owner's "rotation fix"): TWO TURNS ONLY (owner, 2026-10-09: "le rotate
    // de Ctrl est le bon, supprime l'autre, sans Ctrl"): pitch on Up/Down, the turn about your own up axis on
    // Left/Right, no roll; WASD/E/Q fly where you look. ROTATION DRONE (Rotator/Drone): Mode 2 drone controls.
    // 2026-10-11 (owner: "les fleches des cotes tournent mon avatar sur lui-meme ... je veux comme la capsule se
    // penche sur les cotes", "le drone a ca et c'est bien"): on desktop Left/Right now LEAN you sideways -- the
    // drone's roll, same sign. The mouse still turns you round.
    float pitch = 0.f, yaw = 0.f, roll = 0.f, throttle = 0.f;   // -1..1 each
    float fly[3] = { 0, 0, 0 };
    bool fast = false;
    bool drone = m_drone;
    if (drone != m_droneWas) {                 // a switch of mode starts the drone at rest
        m_droneWas = drone;
        m_vel[0] = m_vel[1] = m_vel[2] = 0.f;
        Log::Info(drone ? "[Rotator] ROTATION DRONE: drone controls." : "[Rotator] rotator controls.");
    }

    // Where you LOOK is the turned view: the upright camera's axes, turned by the current turn.
    float camF[3] = { 0, 0, 1 }, camR[3] = { 1, 0, 0 }, camU[3] = { 0, 1, 0 };
    Quat rootRot;
    if (!GetRotation(root, rootRot)) rootRot = {};
    Quat Dnow = QNorm(QMul(QMul(rootRot, m_tilt), QInv(rootRot)));
    if (void* cam = CameraTransform()) {
        Quat cr;
        if (GetRotation(cam, cr)) {
            Quat w = QMul(Dnow, cr);
            float f[3] = { 0, 0, 1 }, r[3] = { 1, 0, 0 }, u[3] = { 0, 1, 0 };
            QRotate(w, f, camF);
            QRotate(w, r, camR);
            QRotate(w, u, camU);
        }
    }
    float bodyUp[3];
    {
        float u[3] = { 0, 1, 0 };
        QRotate(QMul(rootRot, m_tilt), u, bodyUp);
    }
    auto addFly = [&](float const v[3], float s) { fly[0] += v[0] * s; fly[1] += v[1] * s; fly[2] += v[2] * s; };

    if (m_vr) {
        // BOTH SOURCES, the way Fly reads them. VRChat drives PC VR through SteamVR Input, and there
        // Unity's XR devices answer nothing at all -- reading only XR (as this did) left the rotator and
        // the drone deaf to the sticks, the trigger and the stick click (owner 2026-10-11: "le drone en
        // VR les joysticks me permettent pas de faire comme sur desktop"). VRChat's own SteamVR actions
        // first, Unity XR for the headsets that use it, and the stronger of the two per stick.
        constexpr float kDead = 0.12f;                   // a resting stick never reads exactly 0
        auto bigger = [](float const a[2], float const b[2], float out[2]) {
            bool first = a[0] * a[0] + a[1] * a[1] >= b[0] * b[0] + b[1] * b[1];
            out[0] = first ? a[0] : b[0];
            out[1] = first ? a[1] : b[1];
        };
        float sm[2]{}, sr[2]{}, st[2]{}, xm[2]{}, xr[2]{}, l[2], rs[2];
        Player::VrActionAxis(Player::VrAction::Move, sm);      // left stick
        Player::VrActionAxis(Player::VrAction::Rotate, sr);    // right stick
        Player::VrActionAxis(Player::VrAction::Trigger, st);
        Player::VrStick(Player::Hand::Left, xm);
        Player::VrStick(Player::Hand::Right, xr);
        bigger(sm, xm, l);
        bigger(sr, xr, rs);
        bool haveL = true, haveR = true;                  // a silent source just reads zero
        bool trig = st[0] >= 0.4f || Player::VrAxis(Player::Hand::Right, "Trigger") >= 0.4f;

        static bool said = false;                         // which source answered: said once, for the next test
        if (!said && (std::fabs(l[0]) > kDead || std::fabs(l[1]) > kDead || std::fabs(rs[0]) > kDead || std::fabs(rs[1]) > kDead)) {
            said = true;
            Log::Writef("Info", OBF("[Rotator] VR sticks answer: left %.2f/%.2f (SteamVR %.2f/%.2f, XR %.2f/%.2f), right %.2f/%.2f (SteamVR %.2f/%.2f, XR %.2f/%.2f)."),
                        static_cast<double>(l[0]), static_cast<double>(l[1]), static_cast<double>(sm[0]), static_cast<double>(sm[1]),
                        static_cast<double>(xm[0]), static_cast<double>(xm[1]), static_cast<double>(rs[0]), static_cast<double>(rs[1]),
                        static_cast<double>(sr[0]), static_cast<double>(sr[1]), static_cast<double>(xr[0]), static_cast<double>(xr[1]));
        }
        if (drone) {
            auto dz = [](float v) { return std::fabs(v) > kDead ? v : 0.f; };
            if (haveL) { throttle = dz(l[1]); yaw  = dz(l[0]); }
            if (haveR) { pitch    = dz(rs[1]); roll = dz(rs[0]); }
            fast = trig;
        } else {
            if (haveL) {
                if (trig) { if (std::fabs(l[1]) > kDead) addFly(bodyUp, l[1]); }     // up/down along your body
                else      { if (std::fabs(l[1]) > kDead) addFly(camF, l[1]); }
                if (std::fabs(l[0]) > kDead) addFly(camR, l[0]);
            }
            if (haveR && !trig) {
                if (std::fabs(rs[1]) > kDead) pitch += rs[1];
                if (std::fabs(rs[0]) > kDead) yaw += rs[0];
            }
        }
        static bool levelWas = false;
        bool click = Player::VrActionButton(Player::VrButtonAction::StickClick, Player::Hand::Left) ||
                     Player::VrButton(Player::Hand::Left, "Primary2DAxisClick");
        if (click && !levelWas) ResetUpright();
        levelWas = click;
    } else if (GameFocused()) {
        fast = Key(VK_LSHIFT);
        if (drone) {
            if (Key('W')) throttle += 1.f;
            if (Key('S')) throttle -= 1.f;
            if (Key('D')) yaw += 1.f;
            if (Key('A')) yaw -= 1.f;
            if (Key(VK_UP))    pitch += 1.f;     // the stick pushed forward: nose down, you go forward
            if (Key(VK_DOWN))  pitch -= 1.f;
            if (Key(VK_RIGHT)) roll += 1.f;
            if (Key(VK_LEFT))  roll -= 1.f;
        } else {
            // Up/Down pitch like the drone (owner 2026-10-11: "inverse les flèches haut/bas, le drone a raison"):
            // Up pushes the nose down/forward, Down tilts you back -- same sign as the drone above.
            if (Key(VK_UP))    pitch += 1.f;
            if (Key(VK_DOWN))  pitch -= 1.f;
            if (Key(VK_RIGHT)) roll += 1.f;     // lean sideways, exactly like the drone
            if (Key(VK_LEFT))  roll -= 1.f;
            if (Key('W')) addFly(camF, 1.f);
            if (Key('S')) addFly(camF, -1.f);
            if (Key('D')) addFly(camR, 1.f);
            if (Key('A')) addFly(camR, -1.f);
            if (Key('E')) addFly(camU, 1.f);
            if (Key('Q')) addFly(camU, -1.f);
        }
        static bool resetWas = false;
        if (Key(VK_RSHIFT) && KeyDown(VK_BACK, resetWas)) ResetUpright();
    }
    if (m_invertPitch) pitch = -pitch;
    if (pitch != 0.f || yaw != 0.f || roll != 0.f) m_leveling = false;   // the keys win over levelling

    // ---------------------------------------------------------------- the turn
    // SMOOTH: the rate eases toward what the keys ask (60 ms), so a tap starts and stops softly.
    // Released keys = no rate = the turn STAYS where it is.
    float rate = m_turnSpeed * (fast ? 2.f : 1.f);
    float target[3] = { pitch * rate, yaw * rate, roll * rate };
    float k = 1.f - std::exp(-dt / 0.06f);
    for (int i = 0; i < 3; ++i) {
        m_av[i] += (target[i] - m_av[i]) * k;
        if (target[i] == 0.f && std::fabs(m_av[i]) < 0.5f) m_av[i] = 0.f;
    }
    // Pitch about your right, yaw about your up, roll about your back -- the BODY's own axes (a
    // post-multiplied local turn), so the keys keep their meaning upside down.
    Quat keyTurn{};                      // this frame's turn from the keys, about the body's own axes
    if (m_av[0] != 0.f || m_av[1] != 0.f || m_av[2] != 0.f) {
        keyTurn = QMul(QAngleAxis(m_av[0] * dt, 1, 0, 0),
                       QMul(QAngleAxis(m_av[1] * dt, 0, 1, 0), QAngleAxis(m_av[2] * dt, 0, 0, -1)));
        m_tilt = QNorm(QMul(m_tilt, keyTurn));
    } else if (m_leveling) {
        float deg = QDeg(m_tilt);
        if (deg < 0.3f) { m_tilt = {}; m_leveling = false; }
        else {
            // A fraction of the remaining turn each frame: soft at the end.
            Quat t = m_tilt.w < 0.f ? Quat{ -m_tilt.x, -m_tilt.y, -m_tilt.z, -m_tilt.w } : m_tilt;
            float s = std::sqrt(1.f - t.w * t.w);
            float keep = std::exp(-dt / 0.15f);
            if (s > 1e-5f) m_tilt = QAngleAxis(deg * keep, t.x / s, t.y / s, t.z / s);
            else m_tilt = {};
        }
    }

    HoldLookLimit();                           // keep VRChat's up/down stop open while we are on

    // ---------------------------------------------------------------- flight
    if (!drone) {
        // THE ROTATOR: straight where the keys / sticks say, no momentum.
        float len = std::sqrt(fly[0] * fly[0] + fly[1] * fly[1] + fly[2] * fly[2]);
        if (len > 0.001f) {
            // Diagonals are not faster; a half-pushed stick flies at half speed.
            float mag = len > 1.f ? 1.f : len;
            float step = m_flySpeed * (fast ? 2.f : 1.f) * dt * mag / len;
            m_anchor[0] += fly[0] * step; m_anchor[1] += fly[1] * step; m_anchor[2] += fly[2] * step;
        }
    } else {
        // ROTATION DRONE: LIFT along your body's up -- throttle in the middle is exactly the lift that holds you
        // up when level (you hover), full up climbs, full down lets you fall. GRAVITY down. AIR DRAG sized so a
        // drone on its side tops out at FlySpeed -- tilt, and the lift carries you that way.
        constexpr float kG = 9.81f;
        float boost = fast ? 2.f : 1.f;
        float lift = kG + throttle * kG * boost;
        float top = m_flySpeed * boost;
        if (top < 0.5f) top = 0.5f;
        float drag = kG / top;
        float acc[3] = { bodyUp[0] * lift, bodyUp[1] * lift - kG, bodyUp[2] * lift };
        float keep = std::exp(-drag * dt);
        for (int i = 0; i < 3; ++i) {
            m_vel[i] = (m_vel[i] + acc[i] * dt) * keep;
            if (std::fabs(m_vel[i]) < 0.005f && throttle == 0.f) m_vel[i] = 0.f;   // settled: no creep
            m_anchor[i] += m_vel[i] * dt;
        }
    }
    Unity::SetPosition(root, m_anchor);
}

// AFTER EVERY LATEUPDATE, BEFORE THE SKINNED MESHES AND THE CAMERAS: the body turns about the hips.
void RotatorModule::OnLateUpdate() {
    if (!m_engaged || !Unity::IsAlive(m_root) || Player::LocalRoot() != m_root) return;
    RestoreAll();                        // never two frames' turns on top of each other

    // A teleport after our Update in this same frame (Click TP runs after us): adopted here too.
    {
        float cur[3];
        if (Unity::GetPosition(m_root, cur) && Dist3(cur, m_anchor) > 0.5f) {
            std::memcpy(m_anchor, cur, sizeof m_anchor);
            Log::Info(OBF("[Rotator] the player was teleported -- the rotator follows."));
        }
    }

    m_mainCam = MainCamera();
    Quat base;
    if (!GetRotation(m_root, base)) return;
    if (QDeg(m_tilt) < 0.01f) {          // level: nothing to turn, the anchor still holds
        Unity::SetPosition(m_root, m_anchor);
        m_D = {};
        return;
    }

    // D = the tilt expressed in world space: base * tilt = D * base.
    m_D = QNorm(QMul(QMul(base, m_tilt), QInv(base)));
    m_lastD = m_D;
    QRotate(base, m_hipsLocal, m_pivot);
    m_pivot[0] += m_anchor[0]; m_pivot[1] += m_anchor[1]; m_pivot[2] += m_anchor[2];

    float d[3] = { m_anchor[0] - m_pivot[0], m_anchor[1] - m_pivot[1], m_anchor[2] - m_pivot[2] }, r[3];
    QRotate(m_D, d, r);
    float pos[3] = { m_pivot[0] + r[0], m_pivot[1] + r[1], m_pivot[2] + r[2] };
    m_bodyBase = base;
    SetRotation(m_root, QNorm(QMul(m_D, base)));
    Unity::SetPosition(m_root, pos);
    m_bodyOn = true;
}

// NO LOCK ON THE VIEW -- VRChat's own camera, just without its up/down stop.
//
// The view is VRChat's own again (owner 2026-10-11: "la vue de ma camera est 100% ma vue de la tete,
// ca doit etre purement lier a la vue normal ... la camera normal de vrchat mais sans lock de vision
// horizon"). Driving it ourselves is what made the head, the aim, the clicks and the menus drift off
// the picture; leaving it to VRChat keeps them together by construction. All we take away is the stop
// that keeps you from looking right over the top, so the view can loop like an FPV drone -- and all we
// add is the ROLL, which VRChat cannot do and which never changes where you point.
//
// MEASURED LIVE (2026-10-11, this build): the neck's behaviour holds the desktop pitch in a Vector3
// (x, opposite sign to the transform's euler) and the stop that guards it in a pair of floats next to
// it (-70 / +80). Both are the real state, not copies: a written pitch stays put, and a pitch past the
// stop is pulled back every frame until the stop itself is opened. Opening it to a full turn sticks.
//
// Found BY SHAPE, never by name: VRChat's names are scrambled and change with every build. We take the
// pair of floats that brackets zero with sane angles, on the behaviour sitting on the camera's parent.
bool RotatorModule::FindNeckPitch() {
    if (m_neckComp && m_pitchLimOff >= 0 && Unity::IsAlive(m_neckComp)) return true;
    m_neckComp = nullptr;
    m_pitchLimOff = -1;
    void* camXf = CameraTransform();
    void* neck = camXf ? Unity::Parent(camXf) : nullptr;
    if (!neck) return false;
    void* comp = Unity::GetComponent(Unity::GameObjectOf(neck), OBF("UnityEngine.MonoBehaviour"));
    if (!Unity::IsAlive(comp)) return false;
    void* k = Il2::ClassOfObject(comp);
    if (!k) return false;
    void* iter = nullptr;
    while (void* f = Il2::NextField(k, &iter)) {
        if (Il2::FieldIsStatic(f)) continue;
        int off = Il2::FieldOffsetOf(f);
        if (off <= 0) continue;
        float const* v = reinterpret_cast<float const*>(static_cast<char const*>(comp) + off);
        // a down stop and an up stop: one each side of level, both a believable look angle
        if (v[0] < -20.f && v[0] > -179.f && v[1] > 20.f && v[1] < 179.f) {
            m_neckComp = comp;
            m_pitchLimOff = off;
            m_pitchLimSaved[0] = v[0];
            m_pitchLimSaved[1] = v[1];
            Log::Writef("Info", OBF("[Rotator] VRChat's up/down look stop found (%.0f / %.0f) -- opening it."),
                        static_cast<double>(v[0]), static_cast<double>(v[1]));
            return true;
        }
    }
    return false;
}

// Hold the stop open while the rotator is on, so the mouse can take the view right over the top.
void RotatorModule::HoldLookLimit() {
    if (m_vr) return;          // in VR the look comes from the headset: this stop is a desktop thing only
    if (!FindNeckPitch()) return;
    float* v = reinterpret_cast<float*>(static_cast<char*>(m_neckComp) + m_pitchLimOff);
    if (v[0] > -359.f || v[1] < 359.f) { v[0] = -360.f; v[1] = 360.f; }
    m_pitchLimHeld = true;
}

// Give the player their own stop back: nothing of ours is left in the game once the rotator is off.
void RotatorModule::RestoreLookLimit() {
    if (!m_pitchLimHeld) return;
    m_pitchLimHeld = false;
    if (!m_neckComp || m_pitchLimOff < 0 || !Unity::IsAlive(m_neckComp)) return;
    float* v = reinterpret_cast<float*>(static_cast<char*>(m_neckComp) + m_pitchLimOff);
    v[0] = m_pitchLimSaved[0];
    v[1] = m_pitchLimSaved[1];
}

// THE MAIN CAMERA IS ABOUT TO DRAW: lean the camera in ITS OWN frame, so the screen tilts but the
// mouse stays true to it.
//
// The lean used to wrap VRChat's view node in a WORLD-space turn (m_D on the TrackingVolume child):
// that put the tilt OUTSIDE VRChat's mouse-look, so once you were rolled, pushing the mouse right swung
// the view left (owner 2026-10-11: "penché à droite, souris à droite -> la vue part à gauche"). VRChat
// applies desktop yaw above the camera and head pitch just above it; by post-multiplying the camera's
// OWN local rotation we lean INSIDE that look. A pure roll then leaves the look direction untouched --
// the horizon tilts, the mouse keeps pointing where it did -- and a pitch/yaw lean rides on top of the
// mouse look instead of fighting it. The eye stays put (we rotate in place, no orbit); the body still
// leans about the hips for mirrors and the other players (that is the root turn, untouched).
void RotatorModule::CamPreCull(void* cam) {
    // another camera starting INSIDE our frame is a mirror rendering: noted from its start as well as its
    // end, so the mirror work below does not hang on a single callback reaching us
    if (m_viewOn && cam && cam != m_mainCam) m_mirrorThisFrame = true;
    if (m_viewOn || !cam || cam != m_mainCam || !m_engaged) return;
    void* c = CameraTransform();
    if (!c) return;
    if (!GetQ(c, OBF("get_localRotation"), m_viewLocalRot)) return;   // put back after the draw
    if (!GetV(c, OBF("get_localPosition"), m_viewLocalPos)) return;
    // THE EYE RIDES THE LEANING BODY. The body turns about the hips, but the camera rig is not under
    // the player, so without this the body leans away and you end up looking at yourself from outside
    // (owner 2026-10-11: "la camera weird et pas centré sur ma vue d'Avatar comme en VR"). Same pivot
    // as the body, so the eye stays exactly where the head went.
    float wp[3];
    m_viewMovedEye = false;
    if (QDeg(m_tilt) > 0.01f && GetV(c, OBF("get_position"), wp)) {
        float d[3] = { wp[0] - m_pivot[0], wp[1] - m_pivot[1], wp[2] - m_pivot[2] }, r[3];
        QRotate(m_D, d, r);
        float np[3] = { m_pivot[0] + r[0], m_pivot[1] + r[1], m_pivot[2] + r[2] };
        SetV(c, OBF("set_position"), np);
        std::memcpy(m_viewSetPos, np, sizeof np);
        m_viewMovedEye = true;
    }
    // Only the ROLL is ours, and in the camera's OWN frame: where you look stays exactly VRChat's, so
    // the head, the aim, the clicks and the menus never leave the picture.
    m_viewSetRot = QNorm(QMul(m_viewLocalRot, m_tilt));
    SetQ(c, OBF("set_localRotation"), m_viewSetRot);
    m_mirrorThisFrame = false;
    m_camXf = c;
    m_viewOn = true;
    if (m_viewHits++ == 0) Log::Info(OBF("[Rotator] the view leans with the body; VRChat still aims it."));
}

// THE MAIN CAMERA HAS DRAWN: everything back to what VRChat had, before any of its logic runs again.
void RotatorModule::CamPostRender(void* cam) {
    if (!cam) return;
    // ANOTHER camera finished INSIDE our frame -- a mirror's reflection. Put the lean back now, so a
    // second mirror in view reads the leaned eye too, not just the first one.
    if (cam != m_mainCam) {
        if (m_viewOn) m_mirrorThisFrame = true;
        ReassertView();
        return;
    }
    // CENSUS (round 4): every 3 s, what the mirror hook saw.
    if (m_mirrorIn + m_mirrorOut > 0) {
        double now = Engine::Time();
        if (now >= m_censusAt || now < m_censusAt - 10.0) {
            m_censusAt = now + 3.0;
            Log::Writef("Info", OBF("[Rotator] census: mirror renders %d inside the lean window, %d outside; %d had taken the lean off."),
                        m_mirrorIn, m_mirrorOut, m_mirrorReposed);
            m_mirrorIn = m_mirrorOut = m_mirrorReposed = 0;
        }
    }
    // WHAT THE DRAW REALLY USED (round 3): the main camera has drawn, the lean is still on. Whatever view
    // matrix the camera holds now is the one the frame was drawn with -- if it disagrees with the leaned
    // transform on mirror frames, the matrix is the culprit; if it agrees, it is not.
    if (m_viewOn && Unity::IsAlive(m_camXf)) {
        bool mirror = m_mirrorThisFrame;
        int& left = mirror ? m_diagDrawMirror : m_diagDrawPlain;
        if (left > 0) {
            --left;
            float vu[3] = { 0, 0, 0 }, tu[3] = { 0, 0, 0 };
            bool okV = ViewUp(cam, vu), okT = GetV(m_camXf, OBF("get_up"), tu);
            float agree = (okV && okT) ? vu[0] * tu[0] + vu[1] * tu[1] + vu[2] * tu[2] : -9.f;
            Log::Writef("Info", OBF("[Rotator] diag DRAWN %s: view matrix up %.2f %.2f %.2f / camera up %.2f %.2f %.2f, agree %.3f."),
                        mirror ? "WITH a mirror" : "no mirror",
                        static_cast<double>(vu[0]), static_cast<double>(vu[1]), static_cast<double>(vu[2]),
                        static_cast<double>(tu[0]), static_cast<double>(tu[1]), static_cast<double>(tu[2]),
                        static_cast<double>(agree));
        }
    }
    RestoreAll();
}

// JUST BEFORE THE MAIN CAMERA DRAWS (3.9.568, second round on the mirror bug).
//
// 3.9.567 assumed the mirror's nested render re-posed the camera. LIVE it never did: ReassertView's line
// never appeared, so the camera's transform still held the lean -- and the frame still drew level with a
// mirror in view. What draws is not the transform but the camera's VIEW MATRIX and the render state Unity
// sets from it, and a nested Camera.Render() inside onPreCull (that is how VRChat's mirrors render) can
// leave either of them on the values from before our lean.
//
// So this measures, on a few frames with and without a mirror, what Unity will really draw with -- the up
// vector of Camera.worldToCameraMatrix against the leaned transform's -- and then, only on a frame where a
// mirror rendered, makes Unity take the leaned camera again: ResetWorldToCameraMatrix (back to "follow the
// transform") then Camera.SetupCurrent (re-apply this camera's matrices to the render state). Frames
// without a mirror are left exactly as before.

void RotatorModule::CamPreRender(void* cam) {
    if (!m_viewOn || !cam || cam != m_mainCam || !Unity::IsAlive(m_camXf)) return;
    bool mirror = m_mirrorThisFrame;
    bool report = mirror ? (m_diagMirror > 0) : (m_diagPlain > 0);
    float vu[3] = { 0, 0, 0 }, tu[3] = { 0, 0, 0 };
    if (report) {
        bool okV = ViewUp(cam, vu), okT = GetV(m_camXf, OBF("get_up"), tu);
        float agree = (okV && okT) ? vu[0] * tu[0] + vu[1] * tu[1] + vu[2] * tu[2] : -9.f;
        Log::Writef("Info", OBF("[Rotator] diag %s: view matrix up %.2f %.2f %.2f / camera up %.2f %.2f %.2f, agree %.3f."),
                    mirror ? "WITH a mirror" : "no mirror",
                    static_cast<double>(vu[0]), static_cast<double>(vu[1]), static_cast<double>(vu[2]),
                    static_cast<double>(tu[0]), static_cast<double>(tu[1]), static_cast<double>(tu[2]),
                    static_cast<double>(agree));
        if (mirror) --m_diagMirror; else --m_diagPlain;
    }
    if (!mirror) return;

    static void* reset = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("ResetWorldToCameraMatrix"), 0);
    static void* setup = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("SetupCurrent"), 1);
    ReassertView();
    if (reset) Il2::Invoke(reset, cam, nullptr);
    if (setup) { void* a[1] = { cam }; Il2::Invoke(setup, nullptr, a); }
    if (report) {
        float agree = -9.f;
        if (ViewUp(cam, vu) && GetV(m_camXf, OBF("get_up"), tu)) agree = vu[0] * tu[0] + vu[1] * tu[1] + vu[2] * tu[2];
        Log::Writef("Info", OBF("[Rotator] diag after the mirror fix: view matrix up %.2f %.2f %.2f, agree %.3f."),
                    static_cast<double>(vu[0]), static_cast<double>(vu[1]), static_cast<double>(vu[2]),
                    static_cast<double>(agree));
    }
    if (m_mirrorFixes++ == 0)
        Log::Info(OBF("[Rotator] a mirror rendered inside the frame -- the leaned camera is put back in charge before it draws."));
}

// RIGHT AFTER VRCHAT RENDERED A MIRROR (round 4). The one place that sees every mirror render, wherever
// VRChat calls it from. Inside our lean window: the frame is a mirror frame, the lean goes back on if the
// mirror's render took it off, and the camera is made to follow its leaned transform again -- all before
// the main camera draws. A census line every 3 s says how many mirror renders fell inside / outside the
// window and how many had taken the lean off, so the next look at the journal is exact.
void RotatorModule::AfterMirror(void* cam) {
    if (!m_viewOn) { ++m_mirrorOut; return; }
    ++m_mirrorIn;
    m_mirrorThisFrame = true;
    if (Unity::IsAlive(m_camXf)) {
        Quat cur;
        if (GetQ(m_camXf, OBF("get_localRotation"), cur)) {
            float dot = cur.x * m_viewSetRot.x + cur.y * m_viewSetRot.y + cur.z * m_viewSetRot.z + cur.w * m_viewSetRot.w;
            if (dot < 0.f) dot = -dot;
            if (dot <= 0.999999f) ++m_mirrorReposed;
        }
    }
    ReassertView();
    if (m_mainCam) {
        static void* reset = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("ResetWorldToCameraMatrix"), 0);
        static void* resetCull = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("ResetCullingMatrix"), 0);
        if (reset) Il2::Invoke(reset, m_mainCam, nullptr);
        if (resetCull) Il2::Invoke(resetCull, m_mainCam, nullptr);
    }
    if (m_mirrorFixes++ == 0)
        Log::Writef("Info", OBF("[Rotator] a mirror rendered inside the frame (for %s) -- the lean is held through it."),
                    cam == m_mainCam ? "the main camera" : "another camera");
}

// RIGHT AFTER onPreCull (round 3). VRChat's mirrors render INSIDE the main camera's onPreCull, so this is
// the first moment after the mirror and the last one before the main camera culls and draws -- and unlike
// FireOnPreRender, Unity really calls it here. On a frame where a mirror rendered: measure the view matrix
// against the leaned transform, then make the camera follow its transform again
// (ResetWorldToCameraMatrix / ResetCullingMatrix -- a nested Camera.Render() can leave the outer camera on
// an explicit matrix from before the lean) and measure again. Frames without a mirror: only the reassert.
void RotatorModule::AfterPreCull() {
    ReassertView();
    if (!m_viewOn || !m_mirrorThisFrame || !m_mainCam || !Unity::IsAlive(m_camXf)) return;
    bool report = m_diagMirror > 0;
    float vu[3] = { 0, 0, 0 }, tu[3] = { 0, 0, 0 };
    float before = -9.f;
    if (report && ViewUp(m_mainCam, vu) && GetV(m_camXf, OBF("get_up"), tu))
        before = vu[0] * tu[0] + vu[1] * tu[1] + vu[2] * tu[2];
    static void* reset = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("ResetWorldToCameraMatrix"), 0);
    static void* resetCull = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("ResetCullingMatrix"), 0);
    if (reset) Il2::Invoke(reset, m_mainCam, nullptr);
    if (resetCull) Il2::Invoke(resetCull, m_mainCam, nullptr);
    if (report) {
        --m_diagMirror;
        float after = -9.f;
        if (ViewUp(m_mainCam, vu) && GetV(m_camXf, OBF("get_up"), tu)) after = vu[0] * tu[0] + vu[1] * tu[1] + vu[2] * tu[2];
        Log::Writef("Info", OBF("[Rotator] diag after the mirror: view matrix vs leaned camera, agree %.3f before the fix, %.3f after."),
                    static_cast<double>(before), static_cast<double>(after));
    }
    if (m_mirrorFixes++ == 0)
        Log::Info(OBF("[Rotator] a mirror rendered inside the frame -- the camera is made to follow its leaned transform again before it draws."));
}

// A MIRROR IN VIEW RE-POSES THE CAMERA (owner 2026-10-11, filmed: "si j'ai un mirroir activé c'est ma vue
// dans le mirroir qui tourne et pas la vue totale"; the menu upside down IN the mirror, the room level
// around it; with the mirror behind him the lean was perfect).
//
// VRChat's mirrors render their reflection INSIDE the main camera's onPreCull
// (VRC_MirrorReflection.CameraOnPreCull -> UpdateParentTransform -> IsVisibleToCamera -> RenderMirrorCameras,
// read off the disassembly), and only while the mirror is in view. The reflection is therefore taken from
// the LEANED eye -- correct. But that nested render runs VRChat's camera callbacks again, and whatever owns
// the camera's pose (the neck behaviour that also holds the desktop pitch) puts it back on the head,
// dropping the lean. The main camera then culled and drew LEVEL while the reflection had been drawn
// leaned, so the screen-space reflection came out rotated against the room.
//
// The fix is NOT to lean after the mirror: the reflection must be drawn from the very eye that draws the
// frame, or the mirror's screen-space lookup is off. The lean stays where it was and is simply put back
// after each nested render and after onPreCull, before the main camera culls. With nothing re-posing the
// camera (no mirror in view) the rotation reads back unchanged and nothing is written.
void RotatorModule::ReassertView() {
    if (!m_viewOn || !Unity::IsAlive(m_camXf)) return;
    Quat cur;
    if (!GetQ(m_camXf, OBF("get_localRotation"), cur)) return;
    float dot = cur.x * m_viewSetRot.x + cur.y * m_viewSetRot.y + cur.z * m_viewSetRot.z + cur.w * m_viewSetRot.w;
    if (dot < 0.f) dot = -dot;
    if (dot > 0.999999f) return;                 // untouched: the usual frame
    if (m_viewMovedEye) SetV(m_camXf, OBF("set_position"), m_viewSetPos);
    SetQ(m_camXf, OBF("set_localRotation"), m_viewSetRot);
    if (m_viewReposed++ == 0)
        Log::Info(OBF("[Rotator] a mirror in view re-posed the camera during its render -- the lean is put back before the frame is drawn."));
}


}
