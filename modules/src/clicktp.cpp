#include "clicktp.hpp"
#include "obf.hpp"
#include "bridge.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "panelskin.hpp"
#include "player.hpp"
#include "screenui.hpp"
#include "unity.hpp"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace VRCA {

namespace {
    // The camera's position and forward (the crosshair direction). Same resolution Mark uses.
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

    // The aimed surface. Unity::Raycast picks the Physics.Raycast overload by its parameter types:
    // FindMethod("Raycast", 4) took the (origin, direction, distance, mask) overload and read our hit
    // buffer as a distance of 0 -- every tap logged "ray hit nothing" (journal 2026-10-06). It also
    // skips trigger volumes and players, so you land on the floor you aim at, not on a hidden box.
    // NO RANGE LIMIT: infinity is Physics.Raycast's own default distance (Mathf.Infinity).
    bool RayHit(float const o[3], float const d[3], float outPoint[3]) {
        return Unity::Raycast(o, d, std::numeric_limits<float>::infinity(), Unity::kWorldRayMask, outPoint);
    }

    // FAR AWAY, NOTHING IS SOLID (owner, 2026-10-09: "le click tp yer pas infini"). The ray itself
    // has no range limit; what stops it is the world: distant scenery is usually drawn WITHOUT a
    // collider (or on a layer the world mask skips), so the crosshair sits on a mountain the physics
    // cannot see and the tap did nothing. Two fallbacks, in order:
    //   1. the same ray against EVERY layer but the UI, the players and the mirrors (Ignore Raycast,
    //      Pickup, Walkthrough... colliders count);
    //   2. the VISIBLE scenery: the nearest mesh's bounding box the ray enters, then the ground under
    //      that point if any collider is below it (else that point itself).
    constexpr int kWideRayMask = ~((1 << 5) | (1 << 9) | (1 << 10) | (1 << 12) | (1 << 18));

    struct Box { float mn[3], mx[3]; };
    struct BoxCache {
        std::vector<Box> boxes;
        double builtAt = -1e9;
        void*  root = nullptr;           // the local root it was built under (a new world = a new root)
    };
    BoxCache g_boxes;

    void* TypeObjectOf(char const* cls) {
        static auto cgt = reinterpret_cast<void* (*)(void*)>(Il2::Export("il2cpp_class_get_type"));
        static auto tgo = reinterpret_cast<void* (*)(void*)>(Il2::Export("il2cpp_type_get_object"));
        void* k = Il2::FindClass(cls);
        if (!k || !cgt || !tgo) return nullptr;
        void* t = cgt(k);
        return t ? tgo(t) : nullptr;
    }

    // Every active object of a class in the loaded scenes (FindObjectsByType without the sort).
    std::vector<void*> ActiveOf(char const* cls) {
        std::vector<void*> out;
        static void* byType = nullptr;
        static void* ofType = nullptr;
        static bool looked = false;
        if (!looked) {
            looked = true;
            if (void* ok = Il2::FindClass(OBF("UnityEngine.Object"))) {
                void* it = nullptr;
                while (void* m = Il2::NextMethod(ok, &it)) {
                    char const* n = Il2::MethodName(m);
                    if (!n || !Il2::MethodIsStatic(m)) continue;
                    int pc = Il2::MethodParamCount(m);
                    auto pn = [&](int i) { void* c = Il2::MethodParamClass(m, i); char const* s = c ? Il2::ClassName(c) : nullptr; return std::string(s ? s : ""); };
                    if (std::strcmp(n, OBF("FindObjectsByType")) == 0 && pc == 2 && pn(0) == "Type" && pn(1) == OBF("FindObjectsSortMode")) byType = m;
                    if (std::strcmp(n, OBF("FindObjectsOfType")) == 0 && pc == 1 && pn(0) == "Type") ofType = m;
                }
            }
        }
        void* type = TypeObjectOf(cls);
        if (!type) return out;
        void* arr = nullptr;
        if (byType) { int none = 0; void* a[2] = { type, &none }; arr = Il2::Invoke(byType, nullptr, a); }
        else if (ofType) { void* a[1] = { type }; arr = Il2::Invoke(ofType, nullptr, a); }
        int n = Il2::ArrayLength(arr);
        out.reserve(static_cast<size_t>(n > 0 ? n : 0));
        for (int i = 0; i < n; ++i) if (void* o = Il2::ArrayAt(arr, i)) out.push_back(o);
        return out;
    }

    // The scenery's boxes, rebuilt when aiming starts and the list is stale (20 s, or a new world).
    void BuildBoxes(void* root) {
        static void* getEnabled = Il2::FindMethod(OBF("UnityEngine.Renderer"), OBF("get_enabled"), 0);
        static void* getBounds  = Il2::FindMethod(OBF("UnityEngine.Renderer"), OBF("get_bounds"), 0);
        static void* getGo      = Il2::FindMethod(OBF("UnityEngine.Component"), OBF("get_gameObject"), 0);
        static void* getLayer   = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("get_layer"), 0);
        g_boxes.boxes.clear();
        g_boxes.builtAt = Engine::Time();
        g_boxes.root = root;
        if (!getBounds) return;
        ULONGLONG t0 = GetTickCount64();
        std::vector<void*> rs = ActiveOf(OBF("UnityEngine.MeshRenderer"));
        constexpr int kSkipLayers = (1 << 5) | (1 << 9) | (1 << 10) | (1 << 12) | (1 << 13) | (1 << 14) | (1 << 18);
        for (void* r : rs) {
            if (getEnabled) {
                void* e = Il2::Invoke(getEnabled, r, nullptr);
                if (!e || !*reinterpret_cast<unsigned char*>(static_cast<char*>(e) + 0x10)) continue;
            }
            if (getGo && getLayer) {
                void* go = Il2::Invoke(getGo, r, nullptr);
                void* l = go ? Il2::Invoke(getLayer, go, nullptr) : nullptr;
                int layer = l ? *reinterpret_cast<int*>(static_cast<char*>(l) + 0x10) : 0;
                if (layer >= 0 && layer < 32 && (kSkipLayers & (1 << layer))) continue;
            }
            void* b = Il2::Invoke(getBounds, r, nullptr);
            if (!b) continue;
            auto const* f = reinterpret_cast<float const*>(static_cast<char*>(b) + 0x10);   // center, extents
            if (f[3] > 3000.f || f[4] > 3000.f || f[5] > 3000.f) continue;                 // sky domes
            if (f[3] <= 0.f && f[4] <= 0.f && f[5] <= 0.f) continue;
            g_boxes.boxes.push_back({ { f[0] - f[3], f[1] - f[4], f[2] - f[5] }, { f[0] + f[3], f[1] + f[4], f[2] + f[5] } });
        }
        static int said = 0;
        if (said++ < 3)
            Log::Writef("Info", OBF("[ClickTP] scenery for far aims: %zu mesh box(es) of %zu renderer(s) in %llu ms."),
                        g_boxes.boxes.size(), rs.size(), static_cast<unsigned long long>(GetTickCount64() - t0));
    }

    // The nearest box the ray ENTERS (one that holds the eye is a room or a dome: skipped).
    bool BoxHit(float const o[3], float const d[3], float out[3]) {
        float best = 1e30f;
        for (auto const& bx : g_boxes.boxes) {
            float t0 = -1e30f, t1 = 1e30f;
            bool ok = true;
            for (int a = 0; a < 3 && ok; ++a) {
                if (std::fabs(d[a]) < 1e-8f) { ok = o[a] >= bx.mn[a] && o[a] <= bx.mx[a]; continue; }
                float ta = (bx.mn[a] - o[a]) / d[a], tb = (bx.mx[a] - o[a]) / d[a];
                if (ta > tb) std::swap(ta, tb);
                if (ta > t0) t0 = ta;
                if (tb < t1) t1 = tb;
                ok = t0 <= t1;
            }
            if (!ok || t1 < 0.f || t0 < 0.5f) continue;     // behind, or the eye is inside it
            if (t0 < best) best = t0;
        }
        if (best >= 1e29f) return false;
        for (int a = 0; a < 3; ++a) out[a] = o[a] + d[a] * best;
        return true;
    }

    // Where a tap lands, and how it was found: 0 = solid world, 1 = any collider, 2 = scenery box
    // with ground under it, 3 = the scenery box itself (nothing solid under it).
    int AimPoint(float const o[3], float const d[3], float out[3]) {
        if (Unity::Raycast(o, d, std::numeric_limits<float>::infinity(), Unity::kWorldRayMask, out)) return 0;
        if (Unity::Raycast(o, d, std::numeric_limits<float>::infinity(), kWideRayMask, out)) return 1;
        float e[3];
        if (!BoxHit(o, d, e)) return -1;
        float from[3] = { e[0], e[1] + 0.5f, e[2] }, down[3] = { 0.f, -1.f, 0.f }, g[3];
        if (Unity::Raycast(from, down, 3000.f, kWideRayMask, g)) { out[0] = g[0]; out[1] = g[1]; out[2] = g[2]; return 2; }
        out[0] = e[0]; out[1] = e[1]; out[2] = e[2];
        return 3;
    }

    float Dist(float const a[3], float const b[3]) {
        float dx = b[0] - a[0], dy = b[1] - a[1], dz = b[2] - a[2];
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    }

    // Cursor.lockState == Locked (1). Desktop VRChat locks the cursor while you look and frees it
    // in a menu, so this is the cleanest "we are in gameplay, not clicking UI" test. Unknown -> do
    // not block the feature.
    bool CursorLocked() {
        static void* m = Il2::FindMethod(OBF("UnityEngine.Cursor"), OBF("get_lockState"), 0);
        if (!m) return true;
        void* r = Il2::Invoke(m, nullptr, nullptr);
        if (!r) return true;
        return *reinterpret_cast<int*>(static_cast<char*>(r) + 0x10) == 1;   // CursorLockMode.Locked
    }

    // The game window is the foreground one. GetAsyncKeyState reads the PHYSICAL button whatever is
    // focused, so without this a left click in another app could warp you.
    bool GameFocused() {
        HWND fg = GetForegroundWindow();
        if (!fg) return false;
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        return pid == GetCurrentProcessId();
    }

    // A method by class, name and EXACT parameter class names (Material has three 1-arg constructors).
    void* Sig(char const* cls, char const* name, std::initializer_list<char const*> params) {
        void* k = Il2::FindClass(cls);
        void* it = nullptr;
        while (k) {
            void* m = Il2::NextMethod(k, &it);
            if (!m) break;
            char const* mn = Il2::MethodName(m);
            if (!mn || std::strcmp(mn, name) != 0 || Il2::MethodParamCount(m) != static_cast<int>(params.size())) continue;
            int i = 0;
            bool ok = true;
            for (char const* want : params) {
                void* pk = Il2::MethodParamClass(m, i++);
                char const* pn = pk ? Il2::ClassName(pk) : nullptr;
                if (!pn || std::strcmp(pn, want) != 0) { ok = false; break; }
            }
            if (ok) return m;
        }
        return nullptr;
    }
    void* NewObject(void* klass) {
        static auto f = reinterpret_cast<void* (*)(void*)>(Il2::Export("il2cpp_object_new"));
        return (f && klass) ? f(klass) : nullptr;
    }
    void* NewGameObject(char const* name) {
        static void* ctor = Sig(OBF("UnityEngine.GameObject"), OBF(".ctor"), { "String" });
        void* go = ctor ? NewObject(Il2::FindClass(OBF("UnityEngine.GameObject"))) : nullptr;
        if (!go) return nullptr;
        void* a[1] = { Il2::NewString(name) };
        Il2::Invoke(ctor, go, a);
        return Unity::IsAlive(go) ? go : nullptr;
    }
    void Call1(void* obj, void* method, void* arg) {
        if (!obj || !method) return;
        void* a[1] = { arg };
        Il2::Invoke(method, obj, a);
    }

    // THE BEAM'S MATERIAL: Particles/Alpha Blended is in the build (Shader.Find, vrca-il2cpp-lessons) and
    // multiplies the line's own vertex colours; tint = colour / 2 (the shader doubles it). One per tint,
    // made once, kept across worlds (HideAndDontSave).
    void* TintMaterial(GcRef& slot, float r, float g, float b, float a) {
        if (void* m = slot.Get(); m && Unity::IsAlive(m)) return m;
        static void* find  = Sig(OBF("UnityEngine.Shader"), OBF("Find"), { "String" });
        static void* ctor  = Sig(OBF("UnityEngine.Material"), OBF(".ctor"), { "Shader" });
        static void* color = Sig(OBF("UnityEngine.Material"), OBF("SetColor"), { "String", "Color" });
        static void* hide  = Il2::FindMethod(OBF("UnityEngine.Object"), OBF("set_hideFlags"), 1);
        if (!find || !ctor) return nullptr;
        void* fa[1] = { Il2::NewString(OBF("Legacy Shaders/Particles/Alpha Blended")) };
        void* shader = Il2::Invoke(find, nullptr, fa);
        if (!shader || !Unity::IsAlive(shader)) return nullptr;
        void* m = NewObject(Il2::FindClass(OBF("UnityEngine.Material")));
        if (!m) return nullptr;
        Call1(m, ctor, shader);
        if (Il2::LastException() || !Unity::IsAlive(m)) return nullptr;
        if (color) {
            float c[4] = { r * 0.5f, g * 0.5f, b * 0.5f, a * 0.5f };
            void* ca[2] = { Il2::NewString(OBF("_TintColor")), c };
            Il2::Invoke(color, m, ca);
        }
        if (hide) { int flags = 61; Call1(m, hide, &flags); }
        slot.Set(m);
        return m;
    }
    GcRef g_beamMat, g_dotMat;

    // VRCHAT'S OWN LASER (owner, 2026-10-11: "the blue line is the vrchat laser aim, so you need have exactly
    // the same pattern"). When VRChat draws its laser from the right hand, that line IS the aim and is copied
    // as is. Its LineRenderers under VRChat's root (_Application, the camera's root) are listed when an aim
    // starts (at most every 10 s); one that is drawn this frame and starts within 35 cm of the hand gives the
    // ray. The first listing goes to the journal, so the laser's real shape is known from any user's log.
    struct VrcLines { std::vector<GcRef> lines; double at = -100.0; bool logged = false; };
    VrcLines g_vrc;

    bool ReadVec(void* boxed, float out[3]) {
        if (!boxed) return false;
        auto const* f = reinterpret_cast<float const*>(static_cast<char*>(boxed) + 0x10);
        out[0] = f[0]; out[1] = f[1]; out[2] = f[2];
        return true;
    }
    bool Flag(void* boxed) { return boxed && *(static_cast<unsigned char*>(boxed) + 0x10) != 0; }

    // A line's first and last points in world space; false when it is not drawn.
    bool LineEnds(void* lr, float a[3], float b[3], bool needDrawn) {
        static void* count  = Il2::FindMethod(OBF("UnityEngine.LineRenderer"), OBF("get_positionCount"), 0);
        static void* getPos = Il2::FindMethod(OBF("UnityEngine.LineRenderer"), OBF("GetPosition"), 1);
        static void* world  = Il2::FindMethod(OBF("UnityEngine.LineRenderer"), OBF("get_useWorldSpace"), 0);
        static void* en     = Il2::FindMethod(OBF("UnityEngine.Renderer"), OBF("get_enabled"), 0);
        static void* act    = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("get_activeInHierarchy"), 0);
        static void* tPoint = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("TransformPoint"), 1);
        if (!lr || !Unity::IsAlive(lr) || !count || !getPos) return false;
        if (needDrawn) {
            if (en && !Flag(Il2::Invoke(en, lr, nullptr))) return false;
            if (act && !Flag(Il2::Invoke(act, Unity::GameObjectOf(lr), nullptr))) return false;
        }
        void* c = Il2::Invoke(count, lr, nullptr);
        int n = c ? *reinterpret_cast<int*>(static_cast<char*>(c) + 0x10) : 0;
        if (n < 2) return false;
        int i0 = 0, i1 = n - 1;
        { void* x[1] = { &i0 }; if (!ReadVec(Il2::Invoke(getPos, lr, x), a)) return false; }
        { void* x[1] = { &i1 }; if (!ReadVec(Il2::Invoke(getPos, lr, x), b)) return false; }
        if (world && !Flag(Il2::Invoke(world, lr, nullptr)) && tPoint) {
            void* tr = Unity::Transform(Unity::GameObjectOf(lr));
            float la[3] = { a[0], a[1], a[2] }, lb[3] = { b[0], b[1], b[2] };
            { void* x[1] = { la }; ReadVec(Il2::Invoke(tPoint, tr, x), a); }
            { void* x[1] = { lb }; ReadVec(Il2::Invoke(tPoint, tr, x), b); }
        }
        return true;
    }

    void ListVrcLines() {
        double now = Engine::Time();
        if (now - g_vrc.at < 10.0 && now >= g_vrc.at) return;
        g_vrc.at = now;
        g_vrc.lines.clear();
        static void* mainCam = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_main"), 0);
        void* cam = mainCam ? Il2::Invoke(mainCam, nullptr, nullptr) : nullptr;
        void* root = cam ? Unity::Root(Unity::Transform(Unity::GameObjectOf(cam))) : nullptr;
        if (!root) return;
        for (void* lr : Unity::ComponentsInChildren(Unity::GameObjectOf(root), OBF("UnityEngine.LineRenderer"), true)) {
            g_vrc.lines.emplace_back();
            g_vrc.lines.back().Set(lr);
        }
        if (g_vrc.logged) return;
        g_vrc.logged = true;
        std::string list;
        int shown = 0;
        for (auto& g : g_vrc.lines) {
            void* lr = g.Get();
            if (!lr || shown >= 12) continue;
            ++shown;
            void* go = Unity::GameObjectOf(lr);
            void* par = Unity::Parent(Unity::Transform(go));
            float a[3], b[3];
            bool drawn = LineEnds(lr, a, b, true);
            bool any = drawn || LineEnds(lr, a, b, false);
            char buf[256];
            std::snprintf(buf, sizeof buf, "%s%s/%s %s (%.2f %.2f %.2f)->(%.2f %.2f %.2f)", list.empty() ? "" : "; ",
                          par ? Unity::Name(Unity::GameObjectOf(par)).c_str() : "-", Unity::Name(go).c_str(),
                          drawn ? "drawn" : "hidden", any ? a[0] : 0.f, any ? a[1] : 0.f, any ? a[2] : 0.f,
                          any ? b[0] : 0.f, any ? b[1] : 0.f, any ? b[2] : 0.f);
            list += buf;
        }
        Log::Writef("Info", OBF("[ClickTP] VRChat's lines (%zu): %s."), g_vrc.lines.size(), list.empty() ? "none" : list.c_str());
    }

    // VRChat's laser from this hand, drawn this frame: its start and direction.
    bool VrcLaser(float const hand[3], float o[3], float d[3]) {
        for (auto& g : g_vrc.lines) {
            float a[3], b[3];
            if (!LineEnds(g.Get(), a, b, true)) continue;
            float hx = a[0] - hand[0], hy = a[1] - hand[1], hz = a[2] - hand[2];
            if (hx * hx + hy * hy + hz * hz > 0.35f * 0.35f) continue;
            float dx = b[0] - a[0], dy = b[1] - a[1], dz = b[2] - a[2];
            float len = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (len < 0.05f) continue;
            o[0] = a[0]; o[1] = a[1]; o[2] = a[2];
            d[0] = dx / len; d[1] = dy / len; d[2] = dz / len;
            return true;
        }
        return false;
    }
}

// THE VR AIM BEAM: a LineRenderer from the right hand to where a pull of the trigger lands, and a dot on
// that spot -- in the world, so the headset sees them (the distance label is a desktop overlay). Built on
// the first aim, rebuilt when a world change took it, hidden between aims.
void ClickTpModule::ShowBeam(bool on, float const from[3], float const to[3], bool landing) {
    void* go = m_beamGo.Get();
    void* dot = m_dotGo.Get();
    if (!on) {
        if (m_beamShown) {
            if (go && Unity::IsAlive(go)) Unity::SetActive(go, false);
            if (dot && Unity::IsAlive(dot)) Unity::SetActive(dot, false);
            m_beamShown = false;
        }
        return;
    }
    static void* setCount = Il2::FindMethod(OBF("UnityEngine.LineRenderer"), OBF("set_positionCount"), 1);
    static void* setPos   = Il2::FindMethod(OBF("UnityEngine.LineRenderer"), OBF("SetPosition"), 2);
    static void* setW0    = Il2::FindMethod(OBF("UnityEngine.LineRenderer"), OBF("set_startWidth"), 1);
    static void* setW1    = Il2::FindMethod(OBF("UnityEngine.LineRenderer"), OBF("set_endWidth"), 1);
    static void* setC0    = Il2::FindMethod(OBF("UnityEngine.LineRenderer"), OBF("set_startColor"), 1);
    static void* setC1    = Il2::FindMethod(OBF("UnityEngine.LineRenderer"), OBF("set_endColor"), 1);
    static void* setWorld = Il2::FindMethod(OBF("UnityEngine.LineRenderer"), OBF("set_useWorldSpace"), 1);
    static void* setMat   = Il2::FindMethod(OBF("UnityEngine.Renderer"), OBF("set_sharedMaterial"), 1);
    static void* setShad  = Il2::FindMethod(OBF("UnityEngine.Renderer"), OBF("set_shadowCastingMode"), 1);
    static void* setScale = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localScale"), 1);
    static void* create   = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("CreatePrimitive"), 1);
    if (!setCount || !setPos) return;

    if (!go || !Unity::IsAlive(go)) {
        m_beamLine.Reset();
        go = NewGameObject("VRCA_ClickTpBeam");
        if (!go) return;
        void* line = Unity::AddComponent(go, OBF("UnityEngine.LineRenderer"));
        if (!line) { Unity::Destroy(go); return; }
        int two = 2, off = 0;
        bool yes = true;
        float w0 = 0.006f, w1 = 0.012f;
        float c0[4] = { 1.f, 0.54f, 0.83f, 0.95f }, c1[4] = { 0.71f, 0.55f, 1.f, 0.75f };   // pink -> lavender
        Call1(line, setWorld, &yes);
        Call1(line, setCount, &two);
        Call1(line, setW0, &w0);
        Call1(line, setW1, &w1);
        Call1(line, setC0, c0);
        Call1(line, setC1, c1);
        Call1(line, setShad, &off);
        Call1(line, setMat, TintMaterial(g_beamMat, 1.f, 1.f, 1.f, 1.f));
        m_beamGo.Set(go);
        m_beamLine.Set(line);
        Log::Info(OBF("[ClickTP] VR aim beam built."));
    }
    if ((!dot || !Unity::IsAlive(dot)) && create) {
        int sphere = 0;                                   // PrimitiveType.Sphere
        void* a[1] = { &sphere };
        dot = Il2::Invoke(create, nullptr, a);
        if (dot && Unity::IsAlive(dot)) {
            Unity::SetName(dot, "VRCA_ClickTpDot");
            // no collider: the dot must never be what the next ray hits
            if (void* col = Unity::GetComponent(dot, OBF("UnityEngine.Collider"))) Unity::Destroy(col);
            float s[3] = { 0.14f, 0.14f, 0.14f };
            if (void* tr = Unity::Transform(dot)) Call1(tr, setScale, s);
            if (void* r = Unity::GetComponent(dot, OBF("UnityEngine.Renderer"))) {
                int off = 0;
                Call1(r, setShad, &off);
                Call1(r, setMat, TintMaterial(g_dotMat, 1.f, 0.54f, 0.83f, 1.f));
            }
            m_dotGo.Set(dot);
        } else {
            dot = nullptr;
        }
    }
    void* line = m_beamLine.Get();
    if (!line || !Unity::IsAlive(line)) return;
    int i0 = 0, i1 = 1;
    float p0[3] = { from[0], from[1], from[2] }, p1[3] = { to[0], to[1], to[2] };
    { void* a[2] = { &i0, p0 }; Il2::Invoke(setPos, line, a); }
    { void* a[2] = { &i1, p1 }; Il2::Invoke(setPos, line, a); }
    if (!m_beamShown) { Unity::SetActive(go, true); m_beamShown = true; }
    if (dot && Unity::IsAlive(dot)) {
        if (landing) Unity::SetPosition(Unity::Transform(dot), p1);
        Unity::SetActive(dot, landing);
    }
}

// THE DISTANCE IN VR (owner, 2026-10-11: "grip pour enable view viser avec la distance"): the desktop
// readout is a screen overlay a headset never shows, so in VR the same text floats over the landing dot on
// a world-space canvas of its own -- turned to face your head and scaled with its distance from it, so it
// reads the same size near or far. metres < 0 = the ray hits nothing: "--", held 6 m down the beam.
void ClickTpModule::ShowTag(bool on, float const at[3], float const eye[3], float metres) {
    void* go = m_tagGo.Get();
    if (!on) {
        if (m_tagShown && go && Unity::IsAlive(go)) Unity::SetActive(go, false);
        m_tagShown = false;
        return;
    }
    static void* setRot   = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_rotation"), 1);
    static void* setScale = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localScale"), 1);
    static void* setMode  = Il2::FindMethod(OBF("UnityEngine.Canvas"), OBF("set_renderMode"), 1);
    if (!go || !Unity::IsAlive(go)) {
        m_tagText.Reset();
        m_tagStr.clear();
        if (!Ui::EnsureFont(Unity::Find("UserInterface"))) return;        // VRChat's own TMP font, once
        go = Ui::NewRect("VRCA_ClickTpDistance", nullptr);
        if (!go) return;
        void* canvas = Unity::AddComponent(go, OBF("UnityEngine.Canvas"));
        if (!canvas) { Unity::Destroy(go); return; }
        int world = 2;                                                     // RenderMode.WorldSpace
        Call1(canvas, setMode, &world);
        Ui::SetSize(Ui::RectOf(go), 420.f, 110.f);
        void* tmp = Ui::Text(Unity::Transform(go), "VA_Distance", 80.f, 514 /* Center */, true);
        if (!tmp) { Unity::Destroy(go); return; }
        Ui::Stretch(Ui::RectOf(Unity::GameObjectOf(tmp)), 0.f);
        Ui::SetColor(tmp, { 0.86f, 0.74f, 1.f, 1.f });                    // the mod's mauve, like the desktop label
        m_tagGo.Set(go);
        m_tagText.Set(tmp);
        m_tagShown = true;
    }
    void* tmp = m_tagText.Get();
    if (!tmp || !Unity::IsAlive(tmp)) return;

    char buf[32];
    if (metres < 0.f)        std::snprintf(buf, sizeof buf, "--");
    else if (metres < 100.f) std::snprintf(buf, sizeof buf, "%.1f m", static_cast<double>(metres));
    else                     std::snprintf(buf, sizeof buf, "%.0f m", static_cast<double>(metres));
    if (m_tagStr != buf) { m_tagStr = buf; Ui::SetText(tmp, m_tagStr); }

    // over the dot by a share of its distance from the head, facing the head, ~2.5 degrees tall
    float dx = at[0] - eye[0], dy = at[1] - eye[1], dz = at[2] - eye[2];
    float span = std::sqrt(dx * dx + dy * dy + dz * dz);              // ('far' is a Windows macro)
    if (span < 0.3f) span = 0.3f;
    float p[3] = { at[0], at[1] + span * 0.045f, at[2] };
    void* tr = Unity::Transform(go);
    Unity::SetPosition(tr, p);
    // rotation whose forward points from the head to the tag (a canvas is read looking along its +Z)
    float f[3] = { p[0] - eye[0], p[1] - eye[1], p[2] - eye[2] };
    float fl = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    if (setRot && fl > 1e-4f) {
        for (float& c : f) c /= fl;
        float up[3] = { 0.f, 1.f, 0.f };
        if (std::fabs(f[1]) > 0.98f) { up[1] = 0.f; up[2] = 1.f; }
        float x[3] = { up[1] * f[2] - up[2] * f[1], up[2] * f[0] - up[0] * f[2], up[0] * f[1] - up[1] * f[0] };
        float xl = std::sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
        for (float& c : x) c /= xl;
        float y[3] = { f[1] * x[2] - f[2] * x[1], f[2] * x[0] - f[0] * x[2], f[0] * x[1] - f[1] * x[0] };
        // columns x, y, f -> quaternion (x, y, z, w)
        float m00 = x[0], m01 = y[0], m02 = f[0], m10 = x[1], m11 = y[1], m12 = f[1], m20 = x[2], m21 = y[2], m22 = f[2];
        float q[4], tr0 = m00 + m11 + m22;
        if (tr0 > 0.f) {
            float s = std::sqrt(tr0 + 1.f) * 2.f;
            q[3] = 0.25f * s; q[0] = (m21 - m12) / s; q[1] = (m02 - m20) / s; q[2] = (m10 - m01) / s;
        } else if (m00 > m11 && m00 > m22) {
            float s = std::sqrt(1.f + m00 - m11 - m22) * 2.f;
            q[3] = (m21 - m12) / s; q[0] = 0.25f * s; q[1] = (m01 + m10) / s; q[2] = (m02 + m20) / s;
        } else if (m11 > m22) {
            float s = std::sqrt(1.f + m11 - m00 - m22) * 2.f;
            q[3] = (m02 - m20) / s; q[0] = (m01 + m10) / s; q[1] = 0.25f * s; q[2] = (m12 + m21) / s;
        } else {
            float s = std::sqrt(1.f + m22 - m00 - m11) * 2.f;
            q[3] = (m10 - m01) / s; q[0] = (m02 + m20) / s; q[1] = (m12 + m21) / s; q[2] = 0.25f * s;
        }
        Call1(tr, setRot, q);
    }
    float s = span * 0.00055f;                         // 80-unit text -> about 0.044 x distance tall
    float sc[3] = { s, s, s };
    Call1(tr, setScale, sc);
    if (!m_tagShown) { Unity::SetActive(go, true); m_tagShown = true; }
}

ClickTpModule::ClickTpModule()
    : Module("Click TP", "hold right mouse and tap left to teleport where you are aiming -- "
                         "VR: hold the right grip and pull the right trigger, aiming with your hand")
{
    // Bound so the desktop client can turn it off, but it DEFAULTS ON (owner's ask). The module is
    // always enabled; m_on is the real gate, so the config toggle takes effect without re-register.
    Config::Bool ("Click TP", "Enabled", "hold right mouse + tap left to teleport to your aim (no range limit; "
                  "the distance to your aim shows under the crosshair while right mouse is held). "
                  "VR: hold the right grip, pull the right trigger", &m_on);
    m_enabled = true;      // costs nothing until the two-button combo is pressed
    Config::Float("Click TP", "VrAimPitch", "VR: degrees the controller's raw pose is turned down so the beam points "
                  "like VRChat's own laser (used when VRChat's laser line is not on screen to copy)",
                  &Player::VrAimPitch(), -90.f, 90.f);

    // THE CLIENT'S CLICK TP SWITCH (MOVEMENT card): "" / "toggle" flips it, "on" / "off" set it.
    Actions::Register("clickTp", [](std::string const& v, void* u) {
        auto* m = static_cast<ClickTpModule*>(u);
        if (v.empty() || v == "toggle") m->m_on = !m->m_on;
        else m->m_on = (v == "on" || v == "true" || v == "1");
        m->m_leftWas = false;
        if (m->m_on && !m->Enabled()) m->SetEnabled(true);   // a module switched off by an older card
        Log::Writef("Info", OBF("[ClickTp] %s"), m->m_on ? "ON" : "OFF");
    }, this);

    Actions::RegisterState([](std::string& out, void* u) {
        out += ",\"clickTp\":" + Json::Bool(static_cast<ClickTpModule*>(u)->m_on);
    }, this);
}

void ClickTpModule::OnDisable() {
    m_on = false;
    m_leftWas = m_rightWas = false;
    ShowDistance(false, 0.f);
    ShowBeam(false);
    ShowTag(false);
}

// THE DISTANCE UNDER THE CROSSHAIR. One pooled HUD label, centred 44 px below the screen centre
// (where VRChat's crosshair sits on desktop). metres < 0 = the ray hit nothing: "--".
void ClickTpModule::ShowDistance(bool on, float metres) {
    if (m_label != ScreenUI::kNoLabel && ScreenUI::Generation() != m_labelGen) {
        m_label = ScreenUI::kNoLabel;                    // the HUD was rebuilt: the handle names another slot
        m_labelShown = false;
    }
    if (!on) {
        if (m_label != ScreenUI::kNoLabel && m_labelShown) { ScreenUI::SetVisible(m_label, false); m_labelShown = false; }
        return;
    }
    if (!ScreenUI::Ready()) return;
    if (m_label == ScreenUI::kNoLabel) {
        m_label = ScreenUI::AcquireLabel();
        if (m_label == ScreenUI::kNoLabel) return;
        m_labelGen = ScreenUI::Generation();
        ScreenUI::StyleLabel(m_label, 20.f, true, 300.f, 26.f);
        ScreenUI::SetColor(m_label, 0.86f, 0.74f, 1.f, 1.f);     // the mod's mauve
        m_labelText.clear();
    }
    char buf[32];
    if (metres < 0.f)          std::snprintf(buf, sizeof buf, "--");
    else if (metres < 100.f)   std::snprintf(buf, sizeof buf, "%.1f m", static_cast<double>(metres));
    else                       std::snprintf(buf, sizeof buf, "%.0f m", static_cast<double>(metres));
    if (m_labelText != buf) { m_labelText = buf; ScreenUI::SetText(m_label, m_labelText); }
    float w = 0.f, h = 0.f;
    ScreenUI::ScreenSize(w, h);
    ScreenUI::SetScreenPos(m_label, w * 0.5f, h * 0.5f - 44.f);
    if (!m_labelShown) { ScreenUI::SetVisible(m_label, true); m_labelShown = true; }
}

// WHY A CLICK DID NOTHING (3.9.610, owner: "mon click tp marche, mes amis qui utilisent mon mod non"): a
// friend's PC is only readable through their journal (GET LOGS), and every refusal before the teleport
// stage was silent. Each reason is said a few times per session -- enough to read, never a flood.
static void SayWhyIgnored(char const* why) {
    static int said = 0;
    if (said >= 6) return;
    ++said;
    Log::Writef("Info", OBF("[ClickTP] click ignored: %s."), why);
}

void ClickTpModule::OnUpdate() {
    if (!m_on) {
        // The desktop combo pressed while the switch is off (QuickMenu MOVEMENT card / the app): said, so a
        // journal tells "off" from "broken".
        bool r = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0, l = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        if (r && l && !m_leftWas && GameFocused()) SayWhyIgnored("Click TP is OFF (QuickMenu MOVEMENT card or the app's switch)");
        m_leftWas = l;
        ShowDistance(false, 0.f); ShowBeam(false); ShowTag(false);
        return;
    }

    // Right held + left pressed THIS frame. Edge-detect the left button so one tap teleports once.
    // VR (no mouse in a headset): hold the right GRIP to aim, pull the right TRIGGER to go -- the same
    // two-step gesture, and the ray leaves the right hand instead of the screen centre. VRChat's own
    // SteamVR actions first (Grab = grip, Interact = trigger, right hand): Unity XR alone answers nothing
    // on PC VR, which left Click TP deaf in a headset until 3.9.557.
    bool vr = Player::LocalInVR();
    bool right, left;
    if (vr) {
        // every source VRChat may answer on: its SteamVR button actions, its SteamVR analog actions per
        // hand, and Unity XR (Oculus / OpenXR runtimes). A grip or trigger pulled past 60% counts.
        bool gripBtn  = Player::VrActionButton(Player::VrButtonAction::Grab, Player::Hand::Right);
        float gripAx  = Player::VrActionHandAxis(Player::VrHandAxis::Grip, Player::Hand::Right);
        bool gripXr   = Player::VrButton(Player::Hand::Right, "GripButton") ||
                        Player::VrAxis(Player::Hand::Right, "Grip") > 0.6f;
        bool trigBtn  = Player::VrActionButton(Player::VrButtonAction::Interact, Player::Hand::Right);
        float trigAx  = Player::VrActionHandAxis(Player::VrHandAxis::Trigger, Player::Hand::Right);
        bool trigXr   = Player::VrAxis(Player::Hand::Right, "Trigger") > 0.6f;
        // Unity's Input System XR controller (VRChat's OpenXR input processor -- a Quest through Virtual
        // Desktop logged it); -1 = no such device or control on this setup
        int gripIs    = Player::VrInputSystemPressed(Player::Hand::Right, "gripPressed");
        int trigIs    = Player::VrInputSystemPressed(Player::Hand::Right, "triggerPressed");
        right = gripBtn || gripAx > 0.6f || gripXr || gripIs == 1;
        left  = trigBtn || trigAx > 0.6f || trigXr || trigIs == 1;
        // THE JOURNAL SAYS WHICH SOURCES ANSWER (a VR report from someone else's PC is only readable
        // through their journal): the action list once, then the first time each source moves.
        static bool listed = false;
        if (!listed) {
            listed = true;
            Log::Writef("Info", OBF("[ClickTP] VR input -- VRChat SteamVR actions: %s; Unity Input System right controller: %s."),
                        Player::VrActionsReport().c_str(),
                        gripIs < 0 && trigIs < 0 ? "absent" : "present");
        }
        static unsigned seen = 0;
        auto first = [&](unsigned bit, bool on, char const* what) {
            if (on && !(seen & bit)) { seen |= bit; Log::Writef("Info", OBF("[ClickTP] VR input: %s answers."), what); }
        };
        first(1, gripBtn, "right grip (SteamVR Grab)");
        first(2, gripAx > 0.3f, "right grip (SteamVR Grip_Axis)");
        first(4, gripXr, "right grip (Unity XR)");
        first(8, trigBtn, "right trigger (SteamVR Interact)");
        first(16, trigAx > 0.3f, "right trigger (SteamVR Trigger_Axis)");
        first(32, trigXr, "right trigger (Unity XR)");
        first(64, gripIs == 1, "right grip (Unity Input System)");
        first(128, trigIs == 1, "right trigger (Unity Input System)");
    } else {
        right = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
        left  = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    }
    bool leftEdge = left && !m_leftWas;
    m_leftWas = left;

    // AIMING: right held, in gameplay. Desktop needs the game focused with the cursor captured (the
    // mouse buttons are global); a headset's controllers only ever speak to the game.
    if (right && leftEdge && !vr) {
        if (!GameFocused())       SayWhyIgnored("the game window is not the focused one");
        else if (!CursorLocked()) SayWhyIgnored("the mouse is not captured by the game (a menu or the cursor is out)");
    }
    if (!right || (!vr && (!GameFocused() || !CursorLocked()))) {
        ShowDistance(false, 0.f);
        ShowBeam(false);
        ShowTag(false);
        m_rightWas = false;
        return;
    }
    // Aiming starts: the far scenery's boxes are (re)listed if stale -- once per aim, never per frame.
    if (!m_rightWas) {
        void* root = Player::LocalRoot();
        if (root != g_boxes.root || Engine::Time() - g_boxes.builtAt > 20.0) BuildBoxes(root);
    }
    m_rightWas = true;
    // the hand's ray in VR, the head's when the hand cannot be mapped (and always on desktop)
    float o[3], d[3];
    bool handRay = vr && Player::VrAimRay(Player::Hand::Right, o, d);
    bool haveRay = handRay || CameraRay(o, d);
    // VRChat's own laser from that hand, when it is on screen: copied exactly (owner: "the same pattern")
    if (handRay) {
        ListVrcLines();                       // re-lists at most every 10 s
        float lo[3], ld[3];
        bool copied = VrcLaser(o, lo, ld);
        if (copied) { o[0] = lo[0]; o[1] = lo[1]; o[2] = lo[2]; d[0] = ld[0]; d[1] = ld[1]; d[2] = ld[2]; }
        static int copyNoted = -1;
        if (static_cast<int>(copied) != copyNoted) {
            copyNoted = copied ? 1 : 0;
            Log::Writef("Info", OBF("[ClickTP] VR aim: %s."), copied ? "copies VRChat's own laser line"
                        : "the hand's pose turned down by Click TP/VrAimPitch (VRChat's laser line not on screen)");
        }
    }
    if (vr) {
        static int noted = -1;
        int now = handRay ? 1 : haveRay ? 0 : 2;
        if (now != noted) {
            noted = now;
            Log::Writef("Info", OBF("[ClickTP] VR aim ray: %s."), now == 1 ? "from the right hand"
                        : now == 0 ? "from the HEAD (the right hand's pose could not be mapped)" : "none (no camera)");
        }
    }
    {
        // THE READOUT SHOWS WHERE A TAP WILL LAND: the same chain as the teleport, fallbacks included.
        float pt[3];
        bool lands = haveRay && AimPoint(o, d, pt) >= 0;
        if (haveRay) ShowDistance(!vr, lands ? Dist(o, pt) : -1.f);
        else         ShowDistance(false, 0.f);
        // VR: the beam from the hand (a hand-width ahead of it) to the landing spot, or 200 m out at the sky
        if (vr && haveRay) {
            float from[3] = { o[0] + d[0] * 0.05f, o[1] + d[1] * 0.05f, o[2] + d[2] * 0.05f };
            float sky[3]  = { o[0] + d[0] * 200.f, o[1] + d[1] * 200.f, o[2] + d[2] * 200.f };   // ('far' is a Windows macro)
            ShowBeam(true, from, lands ? pt : sky, lands);
            // and the distance over the dot (or 6 m down the beam when nothing is hit), facing the head
            float eye[3], fwd[3];
            if (!CameraRay(eye, fwd)) { eye[0] = o[0]; eye[1] = o[1]; eye[2] = o[2]; }
            float mid[3] = { o[0] + d[0] * 6.f, o[1] + d[1] * 6.f, o[2] + d[2] * 6.f };
            ShowTag(true, lands ? pt : mid, eye, lands ? Dist(o, pt) : -1.f);
        } else {
            ShowBeam(false);
            ShowTag(false);
        }
    }

    if (!leftEdge) return;

    // STAGE DIAGNOSTICS. A teleport never fired in-game though the toggle was on (journal 2026-10-06):
    // the combo or one of the lookups is failing silently. Each stage says why, a few times only, so
    // the next test names the exact step instead of guessing. Dropped once the feature is confirmed.
    static int diag = 0;
    bool say = diag < 12;
    auto note = [&](char const* m) { if (say) { ++diag; Log::Writef("Info", OBF("[ClickTP] %s"), m); } };

    // the same ray the readout used (the right hand's in VR)
    if (!haveRay) { note("no camera (Camera.main null?) -- cannot aim"); return; }
    float pt[3];
    int how = AimPoint(o, d, pt);
    if (how < 0) { note("nothing along the ray -- no collider and no scenery (aimed at the sky)"); return; }

    // MOVE THE WAY FLY MOVES. The C# mod teleported with root.position = dest, NOT VRCPlayerApi
    // .TeleportTo -- its own notes say TeleportTo stopped moving the view on this build, and the
    // native Fly module floats the player the same way (Unity::SetPosition on the local root). The
    // old TeleportTo call here was simply a no-op in game, which is why nothing happened.
    void* root = Player::LocalRoot();
    if (!root) { note("local player root not found -- cannot move"); return; }
    pt[1] += 0.15f;                                     // just above the surface, not clipped into it
    Unity::SetPosition(root, pt);
    if (void* local = Player::LocalApi()) Player::ZeroVelocity(local);

    static char const* const kHow[] = { "solid world", "collider on another layer",
                                        "scenery, landed on the ground under it", "scenery with nothing solid under it" };
    Log::Writef("Info", OBF("[ClickTP] teleported to %.1f %.1f %.1f (%.0f m, %s)."),
                static_cast<double>(pt[0]), static_cast<double>(pt[1]), static_cast<double>(pt[2]),
                static_cast<double>(Dist(o, pt)), kHow[how]);
}

}
