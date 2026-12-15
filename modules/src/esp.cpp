#include "esp.hpp"
#include "obf.hpp"
#include "worldobjects.hpp"
#include "bridge.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "gcref.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "panelskin.hpp"
#include "player.hpp"
#include "portals.hpp"
#include "screenui.hpp"
#include "unity.hpp"
#include "vatags.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// THE C# ESP FAMILY, NATIVE. One file, four parts, the same switches:
//
//   SCREEN     EspModule.cs        -- box / skeleton / name / distance, in screen space
//   HIGHLIGHT  HighlightEspModule  -- HighlightsFX on avatar meshes, portals and pickups
//   CAPSULE    CapsuleEspModule    -- a SelectRegion clone, invisible, outlined by HighlightsFX
//   NAMEPLATE  NameplateEspModule  -- the nameplate materials told to ignore depth
//
// plus EspCameraGuard (keep it all out of your own camera, stream and mirrors).
//
// Everything held across frames goes through a GC handle (GcRef): the il2cpp collector does not see
// this DLL's heap, and a raw pointer to an avatar's renderer is a pointer into freed memory the
// moment that avatar is swapped. Player api pointers are checked against the live player list
// every frame before anything is read off them.
namespace VRCA {

namespace {

EspModule* g_mod = nullptr;          // the one instance: the settings live on it

// ===================================================================================== helpers
double Now() { return Engine::Time(); }
double Ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

template <typename T> T Unbox(void* boxed) {
    return boxed ? *reinterpret_cast<T*>(static_cast<char*>(boxed) + 0x10) : T{};
}

char const* NameOfClass(void* k) {
    char const* n = k ? Il2::ClassName(k) : nullptr;
    return n ? n : "";
}

// The overload whose parameter classes are exactly `params` (short names): FindMethod by arity
// alone takes whichever comes first, which is how Material(Material) gets called with a Shader.
void* MethodWithParams(char const* className, char const* methodName, std::initializer_list<char const*> params) {
    void* k = Il2::FindClass(className);
    if (!k) return nullptr;
    void* it = nullptr;
    while (void* m = Il2::NextMethod(k, &it)) {
        char const* n = Il2::MethodName(m);
        if (!n || std::strcmp(n, methodName) != 0) continue;
        if (Il2::MethodParamCount(m) != static_cast<int>(params.size())) continue;
        int i = 0;
        bool same = true;
        for (char const* p : params)
            if (std::strcmp(NameOfClass(Il2::MethodParamClass(m, i++)), p) != 0) { same = false; break; }
        if (same) return m;
    }
    return nullptr;
}

void* ChainMethod(void* obj, char const* name, int argc) {
    for (void* k = obj ? Il2::ClassOfObject(obj) : nullptr; k; k = Il2::ClassParent(k))
        if (void* m = Il2::FindMethodIn(k, name, argc)) return m;
    return nullptr;
}

void* TypeObjectOf(void* klass) {
    static void* cgt = Il2::Export("il2cpp_class_get_type");
    static void* tgo = Il2::Export("il2cpp_type_get_object");
    if (!klass || !cgt || !tgo) return nullptr;
    using CGT = void*(*)(void*); using TGO = void*(*)(void*);
    void* t = reinterpret_cast<CGT>(cgt)(klass);
    return t ? reinterpret_cast<TGO>(tgo)(t) : nullptr;
}

std::string Lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

int InstanceId(void* obj) {
    static void* m = Il2::FindMethod(OBF("UnityEngine.Object"), OBF("GetInstanceID"), 0);
    return (obj && m) ? Unbox<int>(Il2::Invoke(m, obj, nullptr)) : 0;
}
bool ActiveInHierarchy(void* go) {
    static void* m = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("get_activeInHierarchy"), 0);
    return go && m && Unbox<unsigned char>(Il2::Invoke(m, go, nullptr)) != 0;
}
void* CompTransform(void* comp) {
    static void* m = Il2::FindMethod(OBF("UnityEngine.Component"), OBF("get_transform"), 0);
    if (!comp || !m) return nullptr;
    void* t = Il2::Invoke(m, comp, nullptr);
    return Unity::IsAlive(t) ? t : nullptr;
}
void SetLayer(void* go, int layer) {
    static void* m = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("set_layer"), 1);
    if (!go || !m) return;
    void* a[1] = { &layer };
    Il2::Invoke(m, go, a);
}
void SetLocalTRS(void* tr, float px, float py, float pz, float const q[4], float sx, float sy, float sz) {
    static void* sp = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localPosition"), 1);
    static void* sr = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localRotation"), 1);
    static void* ss = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localScale"), 1);
    if (!tr) return;
    float p[3] = { px, py, pz }, r[4] = { q[0], q[1], q[2], q[3] }, s[3] = { sx, sy, sz };
    if (sp) { void* a[1] = { p }; Il2::Invoke(sp, tr, a); }
    if (sr) { void* a[1] = { r }; Il2::Invoke(sr, tr, a); }
    if (ss) { void* a[1] = { s }; Il2::Invoke(ss, tr, a); }
}

// Every ACTIVE object of a class in the loaded scenes. FindObjectsByType(None) is the same walk
// as FindObjectsOfType without the sort by instance id -- the sort is what made the C# pickup
// scan cost 70 ms for 63 pickups.
std::vector<void*> AllOfClass(void* klass) {
    std::vector<void*> out;
    static void* byType = MethodWithParams(OBF("UnityEngine.Object"), OBF("FindObjectsByType"), { "Type", "FindObjectsSortMode" });
    static void* ofType = MethodWithParams(OBF("UnityEngine.Object"), OBF("FindObjectsOfType"), { "Type" });
    void* sysType = TypeObjectOf(klass);
    if (!sysType) return out;
    void* arr = nullptr;
    if (byType) {
        int none = 0;
        void* a[2] = { sysType, &none };
        arr = Il2::Invoke(byType, nullptr, a);
    } else if (ofType) {
        void* a[1] = { sysType };
        arr = Il2::Invoke(ofType, nullptr, a);
    }
    int n = Il2::ArrayLength(arr);
    out.reserve(static_cast<size_t>(n > 0 ? n : 0));
    for (int i = 0; i < n; ++i)
        if (void* o = Il2::ArrayAt(arr, i)) out.push_back(o);
    return out;
}

// Every object of a class Unity holds, assets and inactive objects included.
std::vector<void*> AllOfClassEverywhere(void* klass) {
    std::vector<void*> out;
    static void* findAll = MethodWithParams(OBF("UnityEngine.Resources"), OBF("FindObjectsOfTypeAll"), { "Type" });
    void* sysType = TypeObjectOf(klass);
    if (!findAll || !sysType) return out;
    void* a[1] = { sysType };
    void* arr = Il2::Invoke(findAll, nullptr, a);
    int n = Il2::ArrayLength(arr);
    out.reserve(static_cast<size_t>(n > 0 ? n : 0));
    for (int i = 0; i < n; ++i)
        if (void* o = Il2::ArrayAt(arr, i)) out.push_back(o);
    return out;
}

void* NewGameObject(char const* name) {
    static void* newObj = Il2::Export("il2cpp_object_new");
    static void* ctor = MethodWithParams(OBF("UnityEngine.GameObject"), OBF(".ctor"), { "String" });
    void* goClass = Il2::FindClass(OBF("UnityEngine.GameObject"));
    if (!newObj || !ctor || !goClass) return nullptr;
    using NO = void*(*)(void*);
    void* go = reinterpret_cast<NO>(newObj)(goClass);
    if (!go) return nullptr;
    void* a[1] = { Il2::NewString(name) };
    Il2::Invoke(ctor, go, a);
    return Unity::IsAlive(go) ? go : nullptr;
}

// ===================================================================================== colours
struct Col { float r = 1.f, g = 1.f, b = 1.f, a = 1.f; };
bool Same(Col const& x, Col const& y) {
    return std::fabs(x.r - y.r) < 0.004f && std::fabs(x.g - y.g) < 0.004f &&
           std::fabs(x.b - y.b) < 0.004f && std::fabs(x.a - y.a) < 0.004f;
}

// The official VRChat rank colours (TrustKit), plus a bright red for the VRChat Team rank and
// VRChat's own gold for friends.
constexpr Col kVisitor  { 0.84f, 0.84f, 0.88f };   // #D6D6E0
constexpr Col kNewUser  { 0.09f, 0.47f, 1.00f };   // #1778FF
constexpr Col kUser     { 0.17f, 0.81f, 0.36f };   // #2BCF5C
constexpr Col kKnown    { 1.00f, 0.48f, 0.26f };   // #FF7B42
constexpr Col kTrusted  { 0.51f, 0.26f, 0.90f };   // #8143E6
constexpr Col kNuisance { 0.55f, 0.00f, 0.00f };   // #8B0000
constexpr Col kVrcTeam  { 1.00f, 0.12f, 0.12f };   // #FF1F1F
constexpr Col kFriend   { 1.00f, 1.00f, 0.00f };   // #FFFF00

Col RankColour(std::string const& t) {
    if (t == "VRChat Team")  return kVrcTeam;
    if (t == "Nuisance")     return kNuisance;
    if (t == "Trusted User" || t == "Veteran User" || t == "Legendary User") return kTrusted;
    if (t == "Known User")   return kKnown;
    if (t == "User")         return kUser;
    if (t == "New User")     return kNewUser;
    return kVisitor;
}

// ColorPalette.cs. Index 0 of the player palette means "the rank colour".
constexpr Col kPlayerPalette[] = {
    { 1.00f, 1.00f, 1.00f },                       // 0 Trust Rank (not used as a colour)
    { 0.00f, 0.85f, 1.00f }, { 0.18f, 0.95f, 0.40f }, { 1.00f, 0.85f, 0.15f }, { 1.00f, 0.55f, 0.15f },
    { 1.00f, 0.25f, 0.25f }, { 1.00f, 0.35f, 0.75f }, { 0.70f, 0.35f, 1.00f }, { 0.95f, 0.95f, 1.00f },
};
constexpr Col kItemPalette[] = {
    { 1.00f, 0.72f, 0.25f },                       // 0 Gold -- the C# glow's own pickup colour
    { 0.00f, 0.85f, 1.00f }, { 0.20f, 0.95f, 0.40f }, { 1.00f, 0.35f, 0.75f },
    { 0.70f, 0.35f, 1.00f }, { 0.95f, 0.95f, 1.00f }, { 1.00f, 0.25f, 0.25f },
};
constexpr Col kPortalPalette[] = {
    { 0.66f, 0.36f, 1.00f },                       // 0 Purple -- the C# glow's own portal colour
    { 1.00f, 0.25f, 0.80f }, { 0.00f, 0.85f, 1.00f }, { 0.18f, 0.92f, 0.45f },
    { 1.00f, 0.80f, 0.20f }, { 0.25f, 0.60f, 1.00f }, { 1.00f, 0.25f, 0.25f },
};
template <size_t N> Col Pick(Col const (&p)[N], int i) {
    return p[(i >= 0 && i < static_cast<int>(N)) ? i : 0];
}

Col Hsv(float h, float s, float v) {
    float r = v, g = v, b = v;
    if (s > 0.f) {
        h = (h - std::floor(h)) * 6.f;
        int i = static_cast<int>(h);
        float f = h - static_cast<float>(i);
        float p = v * (1.f - s), q = v * (1.f - s * f), t = v * (1.f - s * (1.f - f));
        switch (i % 6) {
            case 0: r = v; g = t; b = p; break;
            case 1: r = q; g = v; b = p; break;
            case 2: r = p; g = v; b = t; break;
            case 3: r = p; g = q; b = v; break;
            case 4: r = t; g = p; b = v; break;
            default: r = v; g = p; b = q; break;
        }
    }
    return { r, g, b, 1.f };
}

// TrustKit.Spectrum: the signature rainbow, one loop every 1/RainbowSpeed seconds.
Col Spectrum() {
    double t = Now() * static_cast<double>(g_mod ? g_mod->m_rainbowSpeed : 0.35f);
    return Hsv(static_cast<float>(t - std::floor(t)), 0.85f, 1.f);
}

// ===================================================================================== roster
// Name, id, rank and the rainbow verdict, refreshed twice a second: Player::All() resolves every
// account and avatar, which is far too much to pay per frame for values that change on join.
struct Who {
    std::string name, userId, trust;
    bool isFriend = false, rainbow = false;
    double at = -99.0;                  // when this entry was last resolved
};
std::unordered_map<void*, Who> g_who;
double g_nextRoster = 0.0;

// INCREMENTAL. Player::All() resolves every player's avatar, platform and position too, and calling
// it twice a second was a 20-30 ms spike every half second in a full instance. Only what the ESP
// draws is read here, only for players not seen yet (four per pass, so a join wave is spread), and
// each known player is re-checked every 10 s (a rank or a friendship can change, a name cannot).
void RefreshRoster(bool force) {
    double now = Now();
    if (!force && now < g_nextRoster && now >= g_nextRoster - 1.0) return;
    g_nextRoster = now + 0.5;
    auto apis = Player::AllApis();
    std::unordered_set<void*> live(apis.begin(), apis.end());
    for (auto it = g_who.begin(); it != g_who.end();) it = live.count(it->first) ? std::next(it) : g_who.erase(it);
    // A SIGNATURE, DECIDED IN ONE PLACE (TrustKit.IsRainbow): anyone carrying the Archive
    // Legendary badge, and anyone listed by id, is drawn with the rainbow by every ESP.
    std::string ids = Lower(g_mod->m_rainbowUsers);
    bool legendary = g_mod->m_legendary;
    int budget = force ? 64 : 4;
    auto resolve = [&](void* api) {
        Who& w = g_who[api];
        if (w.name.empty())   w.name = Player::DisplayName(api);
        if (w.userId.empty()) w.userId = Player::UserId(api);
        w.trust = Player::Trust(api);
        w.isFriend = !w.userId.empty() && Player::IsFriend(w.userId);
        w.rainbow = !w.userId.empty() &&
                    ((legendary && VaTagsModule::IsLegendary(w.userId)) ||
                     (!ids.empty() && ids.find(Lower(w.userId)) != std::string::npos));
        w.at = now;
    };
    for (void* api : apis)                                   // new players first
        if (budget > 0 && !g_who.count(api)) { resolve(api); --budget; }
    for (void* api : apis) {                                 // then the oldest re-checks
        if (budget <= 0) break;
        auto it = g_who.find(api);
        if (it != g_who.end() && now - it->second.at > 10.0) { resolve(api); --budget; }
    }
}

Who const* WhoOf(void* api) {
    auto it = g_who.find(api);
    return it == g_who.end() ? nullptr : &it->second;
}

// THE RAINBOW IS A SIGNATURE: Archive Legendary members (and the listed ids) only, on every ESP
// type at once. Everyone else wears their trust rank.
bool RainbowFor(Who const* w) { return w && w->rainbow; }

// The rainbow's clock in hue turns, and a hue as a colour: everything rainbow is drawn from these, so
// every part of one player (box edges, bones, letters, outlines) flows along the same spectrum.
double RainbowBase() { return Now() * static_cast<double>(g_mod ? g_mod->m_rainbowSpeed : 0.35f); }
Col HueCol(double h) { return Hsv(static_cast<float>(h - std::floor(h)), 0.80f, 1.f); }

// "<color=#RRGGBB>x</color>" per character, the spectrum running along the word.
std::string RainbowText(std::string const& s, double base) {
    std::string out;
    size_t n = 0;
    for (size_t i = 0; i < s.size(); ++n) {
        size_t len = 1;
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= 0xF0) len = 4; else if (c >= 0xE0) len = 3; else if (c >= 0xC0) len = 2;
        Col col = HueCol(base + static_cast<double>(n) * 0.06);
        char tag[24];
        std::snprintf(tag, sizeof tag, "<color=#%02X%02X%02X>", static_cast<int>(col.r * 255.f),
                      static_cast<int>(col.g * 255.f), static_cast<int>(col.b * 255.f));
        out += tag;
        out.append(s, i, std::min(len, s.size() - i));
        out += "</color>";
        i += len;
    }
    return out;
}

// The 2D box colours by rank only (the C# EspModule never painted friends gold).
Col ScreenColour(Who const* w) {
    if (RainbowFor(w)) return Spectrum();
    if (g_mod->m_playerColor > 0) return Pick(kPlayerPalette, g_mod->m_playerColor);
    return w ? RankColour(w->trust) : kVisitor;
}
// The glows use TrustKit.ColorOf: friends gold over the rank, as VRChat's own nameplates do.
Col GlowColour(Who const* w) {
    if (RainbowFor(w)) return Spectrum();
    if (g_mod->m_playerColor > 0) return Pick(kPlayerPalette, g_mod->m_playerColor);
    if (w && w->isFriend) return kFriend;
    return w ? RankColour(w->trust) : kVisitor;
}

// ===================================================================================== health
// The line the client draws under each switch: what the feature is actually doing, not just
// that the value arrived ("on -- 3 avatar(s) outlined", "on, but the effect is missing").
struct HealthLine { std::string state, text; };
std::unordered_map<std::string, HealthLine> g_health;
void Health(char const* id, char const* state, std::string text) {
    g_health[id] = { state, std::move(text) };
}
void Ok(char const* id, std::string text)     { Health(id, "ok", std::move(text)); }
void Idle(char const* id)                      { Health(id, "idle", "off"); }
void Broken(char const* id, std::string text) { Health(id, "broken", std::move(text)); }

// THE COST, MEASURED. Per part, the average and the worst frame over 10 s, said in the journal while
// any ESP is on -- what a "22 fps with the ESP" report needs to be answered with numbers.
struct Cost { double sum = 0.0, max = 0.0; int n = 0; };
enum Part { P2D, PCaps, PGlow, PRainbow, PPlates, PCount };
Cost g_cost[PCount];
double g_costAt = -1.0;
void Spend(Part p, double ms) {
    Cost& c = g_cost[p];
    c.sum += ms; ++c.n;
    if (ms > c.max) c.max = ms;
}
void CostReport(bool anyOn) {
    double now = Now();
    if (g_costAt < 0.0 || now < g_costAt) g_costAt = now;
    if (now - g_costAt < 10.0) return;
    g_costAt = now;
    if (anyOn) {
        auto f = [](Cost const& c) {
            char b[48];
            std::snprintf(b, sizeof b, "%.2f/%.1f", c.n ? c.sum / c.n : 0.0, c.max);
            return std::string(b);
        };
        Log::Writef("Info", OBF("[ESP] cost per frame, avg/max ms over 10 s -- 2D %s, capsules %s, glow %s, rainbow %s, nameplates %s."),
                    f(g_cost[P2D]).c_str(), f(g_cost[PCaps]).c_str(), f(g_cost[PGlow]).c_str(),
                    f(g_cost[PRainbow]).c_str(), f(g_cost[PPlates]).c_str());
    }
    for (auto& c : g_cost) c = Cost{};
}

double g_nextSlowLog = 0.0;
void SlowLog(double ms, double limit, char const* what) {
    if (ms <= limit || Now() < g_nextSlowLog) return;
    g_nextSlowLog = Now() + 10.0;
    Log::Writef("Warning", OBF("[ESP] %s took %.1f ms this frame."), what, ms);
}

// ===================================================================================== HighlightsFX
// VRChat's own highlight post-effect -- the "Hold to Grab" glow. Renamed on this build; the
// recovery pass found it by its (Renderer, Color, Boolean) method and posed the alias.
struct Fx {
    GcRef inst;
    void* klass = nullptr;
    void* add = nullptr;     bool addStatic = false;
    void* remove = nullptr;  bool removeStatic = false; int removeArgc = 0;
    bool  methodsTried = false;
    double nextScan = 0.0, firstTry = 0.0;
    bool  warned = false, litOnce = false;
    std::string lastBlame;
    int   generation = 0;    // bumped when a new instance is found (a new world)
};
Fx g_fx;

bool FxAlive(void* fx) { return fx && Unity::IsAlive(fx); }

void Blame(std::string const& why) {
    // Once per distinct reason: this runs per renderer, and anything louder buries the log. It
    // is the difference between "the glow is off" and "the glow tried and failed".
    if (why == g_fx.lastBlame) return;
    g_fx.lastBlame = why;
    Log::Writef("Warning", OBF("[HighlightEsp] glow not applied: %s."), why.c_str());
}

void ResolveFxMethods() {
    if (g_fx.methodsTried) return;
    g_fx.methodsTried = true;
    g_fx.klass = Il2::FindClass(OBF("HighlightsFX"));
    if (!g_fx.klass) { Log::Warn(OBF("[HighlightEsp] HighlightsFX not found on this build -- no glow ESP.")); return; }
    void* it = nullptr;
    while (void* m = Il2::NextMethod(g_fx.klass, &it)) {
        if (Il2::MethodParamCount(m) != 3) continue;
        if (std::strcmp(NameOfClass(Il2::MethodParamClass(m, 0)), "Renderer") != 0) continue;
        if (std::strcmp(NameOfClass(Il2::MethodParamClass(m, 1)), "Color") != 0) continue;
        if (std::strcmp(NameOfClass(Il2::MethodParamClass(m, 2)), "Boolean") != 0) continue;
        if (g_fx.add && !g_fx.addStatic) continue;          // an instance method wins
        g_fx.add = m;
        g_fx.addStatic = Il2::MethodIsStatic(m);
    }
    // THE REMOVE METHOD, BY SHAPE: the one instance void method taking exactly (Renderer). Its name
    // is scrambled on this build, so the old by-name lookup found nothing and every un-light went
    // through add(renderer, clear, false) -- which, measured live, removes NOTHING: the renderer
    // stays in the effect's table and glows for good. This method takes it out.
    it = nullptr;
    int oneArg = 0;
    void* byShape = nullptr;
    while (void* m = Il2::NextMethod(g_fx.klass, &it)) {
        if (Il2::MethodIsStatic(m) || Il2::MethodParamCount(m) != 1) continue;
        if (std::strcmp(NameOfClass(Il2::MethodReturnClass(m)), "Void") != 0) continue;
        if (std::strcmp(NameOfClass(Il2::MethodParamClass(m, 0)), "Renderer") != 0) continue;
        ++oneArg;
        byShape = m;
    }
    if (oneArg == 1) { g_fx.remove = byShape; g_fx.removeArgc = 1; g_fx.removeStatic = false; }
    else {
        // More than one candidate: only a name can tell them apart, where a build keeps it.
        it = nullptr;
        while (void* m = Il2::NextMethod(g_fx.klass, &it)) {
            std::string n = Lower(Il2::MethodName(m) ? Il2::MethodName(m) : "");
            if (n.find("remove") == std::string::npos) continue;
            if (std::strcmp(NameOfClass(Il2::MethodReturnClass(m)), "Void") != 0) continue;
            int pc = Il2::MethodParamCount(m);
            if (pc < 1 || std::strcmp(NameOfClass(Il2::MethodParamClass(m, 0)), "Renderer") != 0) continue;
            if (pc == 2 && std::strcmp(NameOfClass(Il2::MethodParamClass(m, 1)), "Boolean") == 0) {
                g_fx.remove = m; g_fx.removeArgc = 2; g_fx.removeStatic = Il2::MethodIsStatic(m); break;
            }
            if (pc == 1 && !g_fx.remove) { g_fx.remove = m; g_fx.removeArgc = 1; g_fx.removeStatic = Il2::MethodIsStatic(m); }
        }
    }
    Log::Writef(g_fx.add && g_fx.remove ? "Info" : "Warning", OBF("[HighlightEsp] HighlightsFX methods: add=%s%s, remove=%s."),
                g_fx.add ? "found" : "MISSING", g_fx.addStatic ? " (static)" : "",
                g_fx.remove ? (oneArg == 1 ? "found (by shape)" : "found (by name)")
                            : "MISSING -- glows cannot be switched off on this build");
}

// The live instance. NOT YET IS NOT NEVER: the effect does not exist while a world loads, so the
// hunt is retried once a second and only reported once it has really been missing for 30 s.
bool FxResolve() {
    if (g_fx.add && FxAlive(g_fx.inst.Get())) return true;
    ResolveFxMethods();
    if (!g_fx.add) return false;
    double now = Now();
    if (g_fx.firstTry <= 0.0) g_fx.firstTry = now > 0.0 ? now : 0.001;
    if (now < g_fx.nextScan && now >= g_fx.nextScan - 2.0) return false;
    g_fx.nextScan = now + 1.0;

    void* fx = nullptr;
    char const* how = nullptr;
    // THE SINGLETON FIRST. HighlightsFX keeps its live instance in a static field of its own type --
    // the one VRChat's own "Hold to Grab" lights through. A copy sitting on Camera.main that is not
    // that instance accepts every renderer and draws none of them.
    static void* selfField = nullptr;
    static bool looked = false;
    if (!looked) {
        looked = true;
        for (void* k = g_fx.klass; k && !selfField; k = Il2::ClassParent(k)) {
            void* it = nullptr;
            while (void* f = Il2::NextField(k, &it))
                if (Il2::FieldIsStatic(f) && Il2::FieldClass(f) == g_fx.klass) { selfField = f; break; }
        }
    }
    static void* getStatic = Il2::Export("il2cpp_field_static_get_value");
    if (selfField && getStatic) {
        void* inst = nullptr;
        reinterpret_cast<void (*)(void*, void*)>(getStatic)(selfField, &inst);
        if (Unity::IsAlive(inst)) { fx = inst; how = "its own static instance"; }
    }
    static void* camMain = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_main"), 0);
    if (!fx && camMain) {
        void* cam = Il2::Invoke(camMain, nullptr, nullptr);
        if (Unity::IsAlive(cam)) {
            void* go = Unity::GameObjectOf(cam);
            fx = Unity::GetComponent(go, "HighlightsFX");
            if (!fx) fx = Unity::GetComponentInChildren(go, "HighlightsFX", true);
            if (fx) how = "the main camera";
        }
    }
    if (!fx) {
        for (void* o : AllOfClass(g_fx.klass))
            if (Unity::IsAlive(o)) { fx = o; how = "a scene scan"; break; }
    }
    if (!fx) {
        if (!g_fx.warned && now - g_fx.firstTry >= 30.0) {
            g_fx.warned = true;
            Log::Warn(OBF("[HighlightEsp] HighlightsFX still not found after 30 s -- capsule, avatar, portal "
                      "and pickup glow will do nothing until it appears. Still retrying once a second."));
        }
        return false;
    }
    g_fx.inst.Set(fx);
    ++g_fx.generation;
    // FOUND IS NOT RUNNING. VRChat switches the effect off with some graphics settings, and a
    // disabled post-effect draws nothing while every call into it still succeeds silently.
    if (!Unity::BehaviourEnabled(fx)) {
        Unity::SetBehaviourEnabled(fx, true);
        Log::Info(OBF("[HighlightEsp] the effect was disabled -- switched on."));
    }
    Log::Writef("Info", OBF("[HighlightEsp] highlight effect resolved via %s (on '%s', class '%s')."), how,
                Unity::Name(Unity::GameObjectOf(fx)).c_str(), NameOfClass(Il2::ClassOfObject(fx)));
    return true;
}

// THE EFFECT'S OWN TABLE: renderer -> { renderer, int, Color }, a Dictionary field of HighlightsFX.
// Measured live (2026-10-07): the colour sits at +0x1C of each 0x30-byte entry and the effect reads
// it every frame, so writing it there recolours a glow at once with no call into the game -- what
// lets a rainbow move on every avatar every frame. The layout is never assumed: it is accepted only
// after the renderer just lit is found in the table with that exact colour at that exact place.
constexpr int kEntKey = 0x08, kEntRend = 0x10, kEntColor = 0x1C;

// Every glow colour goes through here: above 1 the effect draws it brighter.
Col Bright(Col c) {
    float k = g_mod ? g_mod->m_glowIntensity : 1.f;
    c.r *= k; c.g *= k; c.b *= k;
    return c;
}
struct FxTable {
    bool  probed = false, ok = false;
    int   gen = -1;
    int   fieldOff = -1, entriesOff = -1, countOff = -1, stride = 0;
    void* removeKey = nullptr;          // Dictionary.Remove(TKey)
};
FxTable g_tab;

void* FxDict(void* fx) {
    return (fx && g_tab.ok) ? *reinterpret_cast<void**>(static_cast<char*>(fx) + g_tab.fieldOff) : nullptr;
}

void FxTableProbe(void* fx, void* rend, Col const& c) {
    if (g_tab.probed && g_tab.gen == g_fx.generation) return;
    g_tab = FxTable{};
    g_tab.probed = true;
    g_tab.gen = g_fx.generation;
    // The entry size: the array's byte length over its length (il2cpp_class_array_element_size wants
    // the ELEMENT class, and handed the array class it answered a pointer's size).
    using ByteLen = uint32_t (*)(void*);
    static auto byteLen = reinterpret_cast<ByteLen>(Il2::Export("il2cpp_array_get_byte_length"));
    if (!byteLen) { Log::Warn(OBF("[HighlightEsp] no array byte length export -- colours change through the effect's add call.")); return; }
    auto elemSize = [](void* arr) -> int {
        int len = Il2::ArrayLength(arr);
        return len > 0 ? static_cast<int>(byteLen(arr) / static_cast<uint32_t>(len)) : 0;
    };
    for (void* k = Il2::ClassOfObject(fx); k && !g_tab.ok; k = Il2::ClassParent(k)) {
        void* it = nullptr;
        while (void* f = Il2::NextField(k, &it)) {
            if (Il2::FieldIsStatic(f) || std::strncmp(NameOfClass(Il2::FieldClass(f)), "Dictionary`2", 12) != 0) continue;
            int off = Il2::FieldOffsetOf(f);
            void* dict = off > 0 ? *reinterpret_cast<void**>(static_cast<char*>(fx) + off) : nullptr;
            if (!dict) continue;
            void* dk = Il2::ClassOfObject(dict);
            int eo = Il2::FieldOffset(dk, OBF("_entries")), co = Il2::FieldOffset(dk, OBF("_count"));
            if (eo <= 0 || co <= 0) continue;
            void* arr = *reinterpret_cast<void**>(static_cast<char*>(dict) + eo);
            int count = *reinterpret_cast<int*>(static_cast<char*>(dict) + co);
            int stride = arr ? elemSize(arr) : 0;
            if (!arr || count <= 0 || stride < kEntColor + 16) continue;
            int len = Il2::ArrayLength(arr);
            char* base = static_cast<char*>(arr) + 0x20;
            for (int i = 0; i < count && i < len; ++i) {
                char* e = base + static_cast<size_t>(i) * stride;
                if (*reinterpret_cast<void**>(e + kEntKey) != rend) continue;
                auto const* cc = reinterpret_cast<float const*>(e + kEntColor);
                bool same = *reinterpret_cast<void**>(e + kEntRend) == rend &&
                            std::fabs(cc[0] - c.r) < 0.01f && std::fabs(cc[1] - c.g) < 0.01f &&
                            std::fabs(cc[2] - c.b) < 0.01f && std::fabs(cc[3] - c.a) < 0.01f;
                if (!same) break;
                g_tab.ok = true;
                g_tab.fieldOff = off; g_tab.entriesOff = eo; g_tab.countOff = co; g_tab.stride = stride;
                g_tab.removeKey = Il2::FindMethodIn(dk, OBF("Remove"), 1);
                break;
            }
            if (g_tab.ok) break;
        }
    }
    Log::Writef(g_tab.ok ? "Info" : "Warning", g_tab.ok
                ? "[HighlightEsp] the effect's colour table is readable (field @0x%X, %d-byte entries): glows recolour in place."
                : "[HighlightEsp] the effect's colour table was not recognised (field @0x%X, %d) -- colours change through its add call.",
                g_tab.fieldOff, g_tab.stride);
}

// One pass over the table: every entry whose renderer is in `want` takes its colour. Returns how many.
int FxTableRecolour(void* fx, std::unordered_map<void*, Col> const& want) {
    void* dict = FxDict(fx);
    if (!dict || want.empty()) return 0;
    void* arr = *reinterpret_cast<void**>(static_cast<char*>(dict) + g_tab.entriesOff);
    if (!arr) return 0;
    int count = *reinterpret_cast<int*>(static_cast<char*>(dict) + g_tab.countOff);
    int len = Il2::ArrayLength(arr);
    char* base = static_cast<char*>(arr) + 0x20;
    int n = 0;
    for (int i = 0; i < count && i < len; ++i) {
        char* e = base + static_cast<size_t>(i) * g_tab.stride;
        void* key = *reinterpret_cast<void**>(e + kEntKey);
        if (!key || *reinterpret_cast<void**>(e + kEntRend) != key) continue;
        auto w = want.find(key);
        if (w == want.end()) continue;
        Col c = Bright(w->second);
        auto* cc = reinterpret_cast<float*>(e + kEntColor);
        cc[0] = c.r; cc[1] = c.g; cc[2] = c.b; cc[3] = c.a;
        ++n;
    }
    return n;
}

// A renderer destroyed while lit (avatar swap, world change) is ignored by the effect's own remove,
// so it would sit in the table for good. Its key is dropped from the table directly.
void FxTablePurge(void* fx, void* rend) {
    void* dict = FxDict(fx);
    if (!dict || !g_tab.removeKey || !rend) return;
    void* a[1] = { rend };
    Il2::Invoke(g_tab.removeKey, dict, a);
}

bool Highlight(void* rend, Col const& c0, GcRef* litWith) {
    if (!Unity::IsAlive(rend)) return false;
    if (!FxResolve()) { Blame("HighlightsFX did not resolve"); return false; }
    void* fx = g_fx.inst.Get();
    Col c = Bright(c0);
    float col[4] = { c.r, c.g, c.b, c.a };
    bool on = true;
    void* a[3] = { rend, col, &on };
    Il2::Invoke(g_fx.add, g_fx.addStatic ? nullptr : fx, a);
    if (void* exc = Il2::LastException()) {
        Blame("the effect's add call threw " + Il2::DescribeException(exc));
        return false;
    }
    if (litWith) litWith->Set(fx);
    FxTableProbe(fx, rend, c);
    if (!g_fx.litOnce) { g_fx.litOnce = true; Log::Info(OBF("[HighlightEsp] first renderer lit -- the glow path works.")); }
    return true;
}

void UnhighlightOn(void* fx, void* rend) {
    if (g_fx.remove) {
        if (g_fx.removeArgc == 2) {
            bool off = false;
            void* a[2] = { rend, &off };
            Il2::Invoke(g_fx.remove, g_fx.removeStatic ? nullptr : fx, a);
        } else {
            void* a[1] = { rend };
            Il2::Invoke(g_fx.remove, g_fx.removeStatic ? nullptr : fx, a);
        }
        return;
    }
    // No remove on this build: the add call with enabled=false is all there is (it did not take a
    // renderer out on 25686233, which is why the remove is bound by shape above).
    if (g_fx.add) {
        float clear[4] = { 0.f, 0.f, 0.f, 0.f };
        bool off = false;
        void* a[3] = { rend, clear, &off };
        Il2::Invoke(g_fx.add, g_fx.addStatic ? nullptr : fx, a);
    }
}

// UNCONDITIONAL: against the instance the renderer was lit on (when still alive) and against the
// current one when that is a different, live instance. A destroyed renderer is purged from the table
// instead -- the effect's own remove ignores it.
void Unhighlight(void* rend, void* litWith) {
    if (!rend) return;
    void* primary = FxAlive(litWith) ? litWith : nullptr;
    void* current = FxAlive(g_fx.inst.Get()) ? g_fx.inst.Get() : nullptr;
    if (!Unity::IsAlive(rend)) {
        if (primary) FxTablePurge(primary, rend);
        if (current && current != primary) FxTablePurge(current, rend);
        return;
    }
    if (primary) UnhighlightOn(primary, rend);
    if (current && current != primary) UnhighlightOn(current, rend);
}

// A STRONGER GLOW while an ESP glow is on: the effect's own blurSize / blurIterations (plain fields,
// names intact) widened to ESP/GlowWidth and ESP/GlowPasses, and VRChat's values put back the moment
// no glow is on any more -- its grab highlight is the same effect.
struct GlowLook { bool applied = false; GcRef fx; float origSize = 3.f; int origIter = 2; int offSize = -1, offIter = -1; };
GlowLook g_look;
void ApplyGlowLook(bool want) {
    void* fx = g_fx.inst.Get();
    if (want && FxAlive(fx)) {
        if (!g_look.applied || g_look.fx.Get() != fx) {
            if (g_look.applied && FxAlive(g_look.fx.Get())) ApplyGlowLook(false);
            g_look.offSize = g_look.offIter = -1;
            for (void* k = Il2::ClassOfObject(fx); k && (g_look.offSize < 0 || g_look.offIter < 0); k = Il2::ClassParent(k)) {
                if (g_look.offSize < 0) g_look.offSize = Il2::FieldOffset(k, OBF("blurSize"));
                if (g_look.offIter < 0) g_look.offIter = Il2::FieldOffset(k, OBF("blurIterations"));
            }
            if (g_look.offSize <= 0 && g_look.offIter <= 0) return;
            if (g_look.offSize > 0) g_look.origSize = *reinterpret_cast<float*>(static_cast<char*>(fx) + g_look.offSize);
            if (g_look.offIter > 0) g_look.origIter = *reinterpret_cast<int*>(static_cast<char*>(fx) + g_look.offIter);
            g_look.fx.Set(fx);
            g_look.applied = true;
        }
        if (g_look.offSize > 0) *reinterpret_cast<float*>(static_cast<char*>(fx) + g_look.offSize) = g_mod->m_glowWidth;
        if (g_look.offIter > 0) *reinterpret_cast<int*>(static_cast<char*>(fx) + g_look.offIter) = g_mod->m_glowPasses;
        return;
    }
    if (!g_look.applied) return;
    if (void* old = g_look.fx.Get(); FxAlive(old)) {
        if (g_look.offSize > 0) *reinterpret_cast<float*>(static_cast<char*>(old) + g_look.offSize) = g_look.origSize;
        if (g_look.offIter > 0) *reinterpret_cast<int*>(static_cast<char*>(old) + g_look.offIter) = g_look.origIter;
    }
    g_look.applied = false;
    g_look.fx.Reset();
}

// ===================================================================================== camera guard
// ESP OUT OF YOUR OWN CAMERA (ESP/HideFromCamera). Two things can leak it into a photo, a stream
// or a mirror: the capsules (real objects, any camera renders them) and the glow (HighlightsFX
// is a per-camera post effect). So the capsules live on layer 7, which only Camera.main renders,
// and any HighlightsFX on another camera is switched off -- all of it put back when the option,
// the glows or the module go off.
constexpr int kEspLayer = 7;             // an unnamed built-in layer no world uses
constexpr int kEspBit = 1 << kEspLayer;

struct Guard {
    int frame = 0;
    int lastCount = -1;
    double nextRescan = 0.0;
    std::vector<GcRef> cams;             // the enabled cameras other than the main one
    std::vector<GcRef> fxOff;            // HighlightsFX copies we switched off
    GcRef main;
    bool active = false;                 // something was changed that Restore must undo
};
Guard g_guard;

struct CamM {
    void* main = nullptr, *getMask = nullptr, *setMask = nullptr, *count = nullptr, *all = nullptr;
    bool ready = false;
};
CamM g_cam;
void EnsureCamM() {
    if (g_cam.ready) return;
    g_cam.ready = true;
    g_cam.main    = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_main"), 0);
    g_cam.getMask = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_cullingMask"), 0);
    g_cam.setMask = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("set_cullingMask"), 1);
    g_cam.count   = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_allCamerasCount"), 0);
    g_cam.all     = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_allCameras"), 0);
}
int GetMask(void* cam) { return g_cam.getMask ? Unbox<int>(Il2::Invoke(g_cam.getMask, cam, nullptr)) : -1; }
void SetMask(void* cam, int mask) {
    if (!g_cam.setMask) return;
    void* a[1] = { &mask };
    Il2::Invoke(g_cam.setMask, cam, a);
}

void GuardRestore() {
    for (auto& r : g_guard.fxOff)
        if (void* b = r.Get(); Unity::IsAlive(b)) Unity::SetBehaviourEnabled(b, true);
    // The culling masks go back too: a permanent edit to cameras that belong to the world, made by
    // a switch the user already turned off, is exactly what the C# guard once left behind.
    for (auto& r : g_guard.cams)
        if (void* c = r.Get(); Unity::IsAlive(c)) { int m = GetMask(c); if ((m & kEspBit) == 0) SetMask(c, m | kEspBit); }
    if (void* main = g_guard.main.Get(); Unity::IsAlive(main)) {
        int m = GetMask(main);
        if (m & kEspBit) SetMask(main, m & ~kEspBit);
    }
    g_guard.fxOff.clear();
    g_guard.cams.clear();
    g_guard.main.Reset();
    g_guard.lastCount = -1;
    if (g_guard.active) Log::Info(OBF("[EspCameraGuard] cameras handed back."));
    g_guard.active = false;
}

void GuardRescan(void* main) {
    g_guard.cams.clear();
    if (!g_cam.all) return;
    void* arr = Il2::Invoke(g_cam.all, nullptr, nullptr);
    int n = Il2::ArrayLength(arr);
    void* ours = g_fx.inst.Get();
    for (int i = 0; i < n; ++i) {
        void* cam = Il2::ArrayAt(arr, i);
        if (!Unity::IsAlive(cam) || cam == main) continue;
        g_guard.cams.emplace_back(cam);
        if (!g_fx.klass) continue;
        void* comp = Unity::GetComponent(Unity::GameObjectOf(cam), "HighlightsFX");
        if (!comp || comp == ours) continue;              // the instance the glow ESP itself uses
        if (!Unity::BehaviourEnabled(comp)) continue;     // already off (by us, or by VRChat)
        Unity::SetBehaviourEnabled(comp, false);
        g_guard.fxOff.emplace_back(comp);
    }
}

void GuardTick(bool want) {
    if (!want) { if (g_guard.active) GuardRestore(); return; }
    if (++g_guard.frame < 10) return;                    // cameras appear on a human timescale
    g_guard.frame = 0;
    EnsureCamM();
    g_guard.active = true;
    void* main = g_cam.main ? Il2::Invoke(g_cam.main, nullptr, nullptr) : nullptr;
    if (Unity::IsAlive(main)) {
        g_guard.main.Set(main);
        int m = GetMask(main);
        if ((m & kEspBit) == 0) SetMask(main, m | kEspBit);
    } else main = nullptr;
    int count = g_cam.count ? Unbox<int>(Il2::Invoke(g_cam.count, nullptr, nullptr)) : -1;
    double now = Now();
    if (count != g_guard.lastCount || now >= g_guard.nextRescan || now < g_guard.nextRescan - 4.0) {
        g_guard.lastCount = count;
        g_guard.nextRescan = now + 3.0;                  // a same-count swap is caught here
        GuardRescan(main);
    }
    for (auto& r : g_guard.cams) {
        void* c = r.Get();
        if (!Unity::IsAlive(c)) continue;
        int m = GetMask(c);
        if (m & kEspBit) SetMask(c, m & ~kEspBit);
    }
}

// ===================================================================================== highlight
// One lit thing: the renderers registered and the effect instance they were registered with -- a
// world change replaces the effect, and an un-light must reach the instance that holds them.
struct Lit {
    GcRef root;
    std::vector<GcRef> rends;
    GcRef fx;
    Col   col;
    bool  rainbow = false;
};

constexpr int kScanFrames = 90;                 // players: avatars swap, people come and go
constexpr double kWorldSec = 4.0;               // portals: one scan plus a liveness sweep
constexpr size_t kMaxRendPlayer = 24;           // avatars can have dozens; cap the cost
constexpr size_t kMaxRendObject = 8;
constexpr char const* kCapsuleName = "VA_CapsuleESP";

std::unordered_map<std::string, Lit> g_hlPlayers;
std::unordered_map<int, Lit> g_hlPortals, g_hlItems;
int    g_hlFrame = kScanFrames;
double g_nextWorld = 0.0;
bool   g_wasPlayers = false, g_wasPortals = false, g_wasItems = false;
int    g_fxGenSeen = 0;
int    g_lastPlayerColor = -1, g_lastItemColor = -1, g_lastPortalColor = -1;

void UnlightAll(Lit& l) {
    void* fx = l.fx.Get();
    for (auto& r : l.rends) Unhighlight(r.Get(), fx);
}

// ONE PROBE BEFORE THE SWEEP. A swap or a destroy takes every renderer of the object down at once,
// so while the first stored one is alive the object is: answer without sweeping. Dead renderers are
// purged from the effect's table (its own remove ignores them) and forgotten.
size_t PruneDead(Lit& l) {
    if (!l.rends.empty() && Unity::IsAlive(l.rends.front().Get())) return l.rends.size();
    void* fx = l.fx.Get();
    l.rends.erase(std::remove_if(l.rends.begin(), l.rends.end(),
                                 [fx](GcRef const& r) {
                                     void* p = r.Get();
                                     if (Unity::IsAlive(p)) return false;
                                     Unhighlight(p, fx);
                                     return true;
                                 }),
                  l.rends.end());
    return l.rends.size();
}
bool IsLive(Lit& l) {
    void* t = l.root.Get();
    if (!Unity::IsAlive(t)) return false;
    if (!ActiveInHierarchy(Unity::GameObjectOf(t))) return false;
    return PruneDead(l) > 0;
}

template <typename K> void Drop(std::unordered_map<K, Lit>& d, K const& k) {
    auto it = d.find(k);
    if (it == d.end()) return;
    Lit l = std::move(it->second);
    d.erase(it);
    UnlightAll(l);
}
template <typename K> void ClearMap(std::unordered_map<K, Lit>& d) {
    std::vector<K> keys;
    keys.reserve(d.size());
    for (auto& kv : d) keys.push_back(kv.first);
    for (auto const& k : keys) Drop(d, k);
    d.clear();
}

bool IsOurCapsule(void* rend) {
    return Unity::Name(Unity::GameObjectOf(rend)) == kCapsuleName;
}
// VRChat's own invisible click capsule under each player. Highlighted by the glow it showed as a
// big capsule outline in one turning colour on top of the flowing shell (owner, 2026-10-07: "le
// contour doit être changé"); the glow is for the avatar's own meshes.
bool IsSelectRegion(void* rend) {
    return Unity::Name(Unity::GameObjectOf(rend)) == "SelectRegion";
}

// WHY THE STABLE PATH MUST BE FREE. Every add/remove on HighlightsFX has a real cost, and relighting
// an avatar is up to 24 renderers. An avatar is relit only when ALL its renderers died (a swap),
// when its colour changed (a rank resolving late, a palette change) -- never on a timer.
// TWO AVATARS LIT PER PASS (3.9.533, perf): a world filling up, or everyone changing avatar at once,
// made one pass light hundreds of renderers in a single frame (spikes of 100+ ms). An avatar over the
// budget keeps its current glow and is lit on the next frame, then the next -- a few frames instead of
// one, the same outlines. g_hlBacklog asks HighlightUpdate for that next pass right away.
bool g_hlBacklog = false;

void PlayerPass() {
    double t0 = Ms();
    g_hlBacklog = false;
    int budget = 2;
    RefreshRoster(false);
    void* local = Player::LocalApi();
    std::unordered_set<std::string> seen;
    int kept = 0, relit = 0, relitR = 0, pruned = 0, checked = 0, noGo = 0, noRend = 0;
    for (void* api : Player::AllApis()) {
        if (api == local) continue;                       // your own avatar would only fog your view
        ++checked;
        Who const* w = WhoOf(api);
        char buf[32];
        std::snprintf(buf, sizeof(buf), "api:%p", api);
        std::string key = (w && !w->userId.empty()) ? w->userId : std::string(buf);
        seen.insert(key);
        bool rainbow = RainbowFor(w);
        Col col = GlowColour(w);
        auto it = g_hlPlayers.find(key);
        if (it != g_hlPlayers.end()) {
            size_t before = it->second.rends.size();
            size_t live = PruneDead(it->second);
            pruned += static_cast<int>(before - live);
            bool sameLook = it->second.rainbow == rainbow && (rainbow || Same(it->second.col, col));
            if (live > 0 && sameLook) { ++kept; continue; }
            if (budget <= 0) { g_hlBacklog = true; continue; }     // relit on the next frame
            Drop(g_hlPlayers, key);
        } else if (budget <= 0) { g_hlBacklog = true; continue; }
        --budget;
        void* go = Player::GameObjectOf(api);
        if (!Unity::IsAlive(go)) { ++noGo; continue; }
        Lit lit;
        lit.root.Set(Unity::Transform(go));
        lit.col = col;
        lit.rainbow = rainbow;
        for (void* r : Unity::ComponentsInChildren(go, OBF("UnityEngine.Renderer"), false)) {
            if (lit.rends.size() >= kMaxRendPlayer) break;
            if (!Unity::IsAlive(r) || IsOurCapsule(r) || IsSelectRegion(r)) continue;
            if (Highlight(r, col, &lit.fx)) lit.rends.emplace_back(r);
        }
        if (!lit.rends.empty()) {
            ++relit;
            relitR += static_cast<int>(lit.rends.size());
            g_hlPlayers.emplace(key, std::move(lit));
        } else ++noRend;
    }
    std::vector<std::string> gone;
    for (auto& kv : g_hlPlayers) if (!seen.count(kv.first)) gone.push_back(kv.first);
    for (auto const& k : gone) Drop(g_hlPlayers, k);

    double ms = Ms() - t0;
    if (ms > 20.0 && Now() >= g_nextSlowLog) {
        g_nextSlowLog = Now() + 10.0;
        Log::Writef("Warning", OBF("[HighlightEsp] player pass %.0f ms: %d avatar(s) kept, %d relit (%d renderers), "
                    "%d dead renderer(s) forgotten, %zu left."), ms, kept, relit, relitR, pruned, gone.size());
    }
    static size_t saidCount = static_cast<size_t>(-1);
    static int saidNoGo = -1, saidNoRend = -1;
    if (g_hlPlayers.size() != saidCount || noGo != saidNoGo || noRend != saidNoRend) {
        saidCount = g_hlPlayers.size(); saidNoGo = noGo; saidNoRend = noRend;
        Log::Writef("Info", OBF("[HighlightEsp] player pass: %d player(s), %zu outlined (%d relit / %d renderer(s), %d kept), "
                    "%d without a player object, %d with nothing lit."), checked, g_hlPlayers.size(), relit, relitR,
                    kept, noGo, noRend);
    }
    Ok("ESP/Highlight", g_hlPlayers.empty() ? "on -- no other players to outline"
                                            : "on -- " + std::to_string(g_hlPlayers.size()) + " avatar(s) outlined");
}

// The same glow, on the object itself (portals, pickups): VRChat's own "Hold to Grab" look, with
// no label at all.
void Glow(std::unordered_map<int, Lit>& d, void* tr, int id, Col const& col, std::unordered_set<int>* seen) {
    if (!tr || !id) return;
    if (d.count(id)) { if (seen) seen->insert(id); return; }
    void* go = Unity::GameObjectOf(tr);
    if (!ActiveInHierarchy(go)) return;
    Lit lit;
    lit.root.Set(tr);
    lit.col = col;
    for (void* r : Unity::ComponentsInChildren(go, OBF("UnityEngine.Renderer"), false)) {
        if (lit.rends.size() >= kMaxRendObject) break;
        if (!Unity::IsAlive(r)) continue;
        if (Highlight(r, col, &lit.fx)) lit.rends.emplace_back(r);
    }
    if (lit.rends.empty()) return;
    d.emplace(id, std::move(lit));
    if (seen) seen->insert(id);
}

void DropUnseen(std::unordered_map<int, Lit>& d, std::unordered_set<int> const& seen) {
    std::vector<int> gone;
    for (auto& kv : d) if (!seen.count(kv.first)) gone.push_back(kv.first);
    for (int id : gone) Drop(d, id);
}

void Validate(std::unordered_map<int, Lit>& d) {
    std::vector<int> gone;
    for (auto& kv : d) if (!IsLive(kv.second)) gone.push_back(kv.first);
    for (int id : gone) Drop(d, id);
}

bool HasComponentAbove(void* tr, char const* cls) {
    int guard = 0;
    for (void* p = tr; p && guard++ < 32; p = Unity::Parent(p))
        if (Unity::GetComponent(Unity::GameObjectOf(p), cls)) return true;
    return false;
}

// ---- portals. THE PORTAL IS THE COMPONENT, never a name: the old "any Transform called *Portal*"
// rule kept a world prop named "PortalDrop_Chain" lit forever. The class is renamed on this build
// and learned from a live portal (PortalModule's finder), so until one has existed nothing is
// marked and the health line says so.
void* g_portalClass = nullptr;
double g_nextPortalClassTry = 0.0;

void PortalPass(Col const& col) {
    double now = Now();
    if (!g_portalClass && (now >= g_nextPortalClassTry || now < g_nextPortalClassTry - 20.0)) {
        g_nextPortalClassTry = now + 15.0;               // the finder walks every GameObject
        g_portalClass = PortalComponentClass();
        if (g_portalClass) Log::Writef("Info", OBF("[HighlightEsp] portals: component class known ('%s')."),
                                       NameOfClass(g_portalClass));
    }
    if (!g_portalClass) {
        if (!g_hlPortals.empty()) ClearMap(g_hlPortals);
        Ok("ESP/Portals", "on -- no portal seen yet this session (the portal type is learned from the first one)");
        return;
    }
    std::unordered_set<int> seen;
    for (void* comp : AllOfClass(g_portalClass)) {
        if (!Unity::IsAlive(comp)) continue;
        void* tr = CompTransform(comp);
        if (!tr) continue;
        int id = InstanceId(tr);
        // ALREADY GLOWING (3.9.533, perf): it passed the checks below when it was lit, and what it is
        // does not change -- marked seen, without walking its parents again every 4 s.
        if (id && g_hlPortals.count(id)) { seen.insert(id); continue; }
        // A portal is never a physics prop or a pickup: anything that is one is a world object
        // wearing the component and is left alone.
        if (HasComponentAbove(tr, OBF("UnityEngine.Rigidbody")) || HasComponentAbove(tr, OBF("VRC.SDKBase.VRC_Pickup"))) continue;
        Glow(g_hlPortals, tr, id, col, &seen);
    }
    DropUnseen(g_hlPortals, seen);
    Ok("ESP/Portals", g_hlPortals.empty() ? "on -- no portals right now"
                                          : "on -- " + std::to_string(g_hlPortals.size()) + " portal(s) glowing");
}

// ---- pickups, INCREMENTAL. One pass that enumerated, lit and swept every pickup took 2.9 s in a
// 1000-pickup world. Now: enumerate on an adaptive interval (10 s while the set changes, doubling
// to 60 s once it has settled), light 6 a frame, validate 2 every 0.1 s.
struct ItemCand { GcRef t; int id = 0; };
std::vector<ItemCand> g_itemCands;
std::unordered_set<int> g_itemIds;
std::unordered_map<int, bool> g_cameraVerdict;   // per instance id: is it VRChat's own camera rig?
std::unordered_map<int, bool> g_systemVerdict;   // per instance id: is it one of VRChat's own objects? (3.9.533)
size_t g_itemCursor = static_cast<size_t>(-1);
std::vector<int> g_itemKeys;
size_t g_itemValidate = 0;
double g_nextItemEnum = 0.0, g_itemEnumInterval = 10.0, g_nextItemValidate = 0.0;
long long g_itemSig = -1;
bool g_itemReport = false;

void RequestItemEnumerate() {
    g_nextItemEnum = 0.0;
    g_itemEnumInterval = 10.0;
    g_itemSig = -1;
}

// YOUR OWN CAMERA IS A PICKUP. VRChat's handheld camera and its viewfinder are VRC_Pickups, so
// they lit up in your hand and in every photo. Anything named like a camera, itself or in its
// six parents, is never marked.
bool IsCameraObject(void* tr, int id) {
    auto it = g_cameraVerdict.find(id);
    if (it != g_cameraVerdict.end()) return it->second;
    bool cam = false;
    int up = 0;
    for (void* p = tr; p && up < 7; p = Unity::Parent(p), ++up) {
        std::string n = Lower(Unity::Name(Unity::GameObjectOf(p)));
        if (n.find("camera") != std::string::npos || n.find("viewfinder") != std::string::npos) { cam = true; break; }
    }
    if (g_cameraVerdict.size() > 4096) g_cameraVerdict.clear();
    g_cameraVerdict[id] = cam;
    return cam;
}

void ItemEnumerate() {
    g_itemCands.clear();
    g_itemIds.clear();
    if (void* k = Il2::FindClass(OBF("VRC.SDKBase.VRC_Pickup"))) {
        for (void* pk : AllOfClass(k)) {
            if (!Unity::IsAlive(pk)) continue;
            void* tr = CompTransform(pk);
            if (!tr) continue;
            int id = InstanceId(tr);
            if (!id || IsCameraObject(tr, id)) continue;
            // Never VRChat's own (the personal mirror). The verdict is kept per object (3.9.533, perf): the
            // walk to the root was redone for every pickup at every enumeration -- its 10-17 ms spikes.
            auto sv = g_systemVerdict.find(id);
            bool system = sv != g_systemVerdict.end() ? sv->second : WorldObjects::IsSystemObject(tr);
            if (sv == g_systemVerdict.end()) {
                if (g_systemVerdict.size() > 4096) g_systemVerdict.clear();
                g_systemVerdict[id] = system;
            }
            if (system) continue;
            ItemCand c;
            c.t.Set(tr);
            c.id = id;
            g_itemCands.push_back(std::move(c));
            g_itemIds.insert(id);
        }
    }
    DropUnseen(g_hlItems, g_itemIds);                     // anything the world no longer has
    static size_t saidPickups = static_cast<size_t>(-1);
    if (g_itemCands.size() != saidPickups) {
        saidPickups = g_itemCands.size();
        Log::Writef("Info", OBF("[HighlightEsp] pickups: %zu grabbable object(s) in this world."), saidPickups);
    }
    g_itemCursor = 0;
    g_itemReport = true;
    // FINGERPRINT THE SET AND PACE THE NEXT WALK: count + order-free XOR of the ids, so the same
    // pickups in a different order still compare equal.
    unsigned x = 0;
    for (int id : g_itemIds) x ^= static_cast<unsigned>(id);
    long long sig = (static_cast<long long>(g_itemIds.size()) << 32) ^ static_cast<long long>(x);
    g_itemEnumInterval = (sig == g_itemSig) ? (std::min)(g_itemEnumInterval * 2.0, 60.0) : 10.0;
    g_itemSig = sig;
}

void ItemStep(Col const& col) {
    double t0 = Ms();
    double now = Now();
    if (now >= g_nextItemEnum || now < g_nextItemEnum - 70.0) {
        g_nextItemEnum = now + g_itemEnumInterval;
        ItemEnumerate();
    }
    double t1 = Ms();
    int n = 0, litNow = 0;
    while (g_itemCursor < g_itemCands.size() && n < 6) {
        ItemCand& c = g_itemCands[g_itemCursor++];
        ++n;
        void* tr = c.t.Get();
        if (!Unity::IsAlive(tr)) continue;
        size_t before = g_hlItems.size();
        Glow(g_hlItems, tr, c.id, col, nullptr);
        if (g_hlItems.size() > before) ++litNow;
    }
    if (g_itemCursor >= g_itemCands.size() && g_itemReport) {
        g_itemReport = false;
        Ok("ESP/Items", g_hlItems.empty() ? "on -- no grabbable pickups in this world"
                                          : "on -- " + std::to_string(g_hlItems.size()) + " pickup(s) glowing");
    }
    double t2 = Ms();
    int v = 0;
    if (!g_hlItems.empty() && (now >= g_nextItemValidate || now < g_nextItemValidate - 1.0)) {
        g_nextItemValidate = now + 0.1;
        if (g_itemValidate >= g_itemKeys.size()) {
            g_itemKeys.clear();
            for (auto& kv : g_hlItems) g_itemKeys.push_back(kv.first);
            g_itemValidate = 0;
        }
        while (g_itemValidate < g_itemKeys.size() && v < 2) {
            int id = g_itemKeys[g_itemValidate++];
            ++v;
            auto it = g_hlItems.find(id);
            if (it != g_hlItems.end() && !IsLive(it->second)) Drop(g_hlItems, id);
        }
    }
    double t3 = Ms();
    if (t3 - t0 > 8.0 && now >= g_nextSlowLog) {
        g_nextSlowLog = now + 5.0;
        Log::Writef("Warning", OBF("[HighlightEsp] item step %.1f ms: enumerate %.1f, light %.1f (%d seen, %d newly lit, "
                    "cursor %zu/%zu), validate %.1f (%d checked, %zu glowing)."), t3 - t0, t1 - t0, t2 - t1, n, litNow,
                    g_itemCursor, g_itemCands.size(), t3 - t2, v, g_hlItems.size());
    }
}

void HighlightClearAll() {
    ClearMap(g_hlPlayers);
    ClearMap(g_hlPortals);
    ClearMap(g_hlItems);
}

void HighlightUpdate(EspModule& m) {
    bool wantPlayers = m.m_highlight, wantPortals = m.m_portals, wantItems = m.m_items;

    // OFF FIRST, AND BEFORE ANY EARLY RETURN: a switch reading OFF over a portal still lit is the
    // ghost glow. Each category clears only its own entries, on the frame its switch flips and on
    // every later frame that still finds something (a removal that failed once is retried).
    if (!wantPlayers) { if (!g_hlPlayers.empty()) ClearMap(g_hlPlayers); Idle("ESP/Highlight"); }
    if (!wantPortals) { if (!g_hlPortals.empty()) ClearMap(g_hlPortals); Idle("ESP/Portals"); }
    if (!wantItems)   { if (!g_hlItems.empty())   ClearMap(g_hlItems);   Idle("ESP/Items"); }

    // AN ENABLE IS INSTANT TOO: on an off->on edge the relevant pass runs this frame.
    bool edgePlayers = wantPlayers && !g_wasPlayers;
    bool edgeWorld = (wantPortals && !g_wasPortals) || (wantItems && !g_wasItems);
    g_wasPlayers = wantPlayers; g_wasPortals = wantPortals; g_wasItems = wantItems;
    if (!wantPlayers && !wantPortals && !wantItems) return;

    double r0 = Ms();
    bool resolved = FxResolve();
    SlowLog(Ms() - r0, 8.0, "resolving the highlight effect");
    if (!resolved) {
        char const* why = "on, but VRChat's highlight effect is not available yet -- nothing will glow";
        if (wantPlayers) Broken("ESP/Highlight", why);
        if (wantPortals) Broken("ESP/Portals", why);
        if (wantItems)   Broken("ESP/Items", why);
        return;
    }

    // A NEW EFFECT IS A NEW WORLD: what was lit went with the old one. Forget it and start over.
    if (g_fxGenSeen != g_fx.generation) {
        g_fxGenSeen = g_fx.generation;
        g_hlPlayers.clear(); g_hlPortals.clear(); g_hlItems.clear();
        g_cameraVerdict.clear();
        g_systemVerdict.clear();
        g_portalClass = nullptr;      // re-learned against the new world's portals
        edgePlayers = wantPlayers;
        edgeWorld = true;
    }
    // A COLOUR CHOICE CHANGED: relight that category in the new colour.
    if (m.m_playerColor != g_lastPlayerColor) { g_lastPlayerColor = m.m_playerColor; edgePlayers = wantPlayers; }
    if (m.m_itemColor != g_lastItemColor) {
        g_lastItemColor = m.m_itemColor;
        if (!g_hlItems.empty()) ClearMap(g_hlItems);
        edgeWorld = true;
    }
    if (m.m_portalColor != g_lastPortalColor) {
        g_lastPortalColor = m.m_portalColor;
        if (!g_hlPortals.empty()) ClearMap(g_hlPortals);
        edgeWorld = true;
    }

    if (edgePlayers) g_hlFrame = kScanFrames;
    if (edgeWorld) { g_nextWorld = 0.0; RequestItemEnumerate(); }
    if (wantItems) ItemStep(Pick(kItemPalette, m.m_itemColor));

    if (g_hlBacklog) g_hlFrame = kScanFrames;            // avatars still waiting for their glow
    if (++g_hlFrame >= kScanFrames) {
        g_hlFrame = 0;
        if (wantPlayers) PlayerPass();
    }

    // The world pass on a real clock, not on the player frame counter.
    double now = Now();
    if (wantPortals && (now >= g_nextWorld || now < g_nextWorld - 10.0)) {
        g_nextWorld = now + kWorldSec;
        double w0 = Ms();
        Validate(g_hlPortals);
        PortalPass(Pick(kPortalPalette, m.m_portalColor));
        SlowLog(Ms() - w0, 20.0, "the portal pass");
    }
}

// ===================================================================================== capsule
// A REAL 3D CAPSULE, lit by VRChat's own glow (CapsuleEspModule). Every player carries a
// "SelectRegion" -- the capsule VRChat itself uses to decide you clicked on someone: already the
// right shape, size and place, and it follows the avatar. Its mesh is cloned into an object of our
// own with a fully transparent material, parented to it with an identity transform, and handed to
// HighlightsFX, which draws the OUTLINE of what it is given. Invisible mesh + outline effect =
// a glowing capsule that turns, scales and occludes like the player.
struct Cap {
    bool  rainbow = false;
    bool  improvised = false;     // built without SelectRegion; upgraded when it appears
    GcRef region, go, rend, mat, fx;
    Col   col;
    bool  lit = false;
    // THE LEGENDARY FLOW, on the 3D mesh itself: a private copy of the capsule mesh whose vertex
    // colours are rewritten 30 times a second (GUI/Text Shader multiplies them in), so rainbow
    // ribbons spiral around and up the real capsule. Per vertex: its angle around the axis (0..1)
    // and its height (0..1), measured once.
    GcRef flowMesh, flowOrig, flowColors, flowOrigShader;
    std::vector<float> flowU, flowV;
    std::vector<float> flowP, flowN;   // each vertex's position and normal (local), for the rim
    bool  flowTried = false;
};
std::unordered_map<void*, Cap> g_caps;           // by VRCPlayerApi, checked against the live list
std::vector<GcRef> g_made;                       // EVERY capsule ever built: OFF destroys them all
GcRef g_capsuleMesh;
int   g_capFrame = 0;
bool  g_capWasOn = false;
int   g_lastThrough = -1;
bool  g_capReported = false;
constexpr int kRescanFrames = 60;

// Unity's primitive capsule mesh, made once: CreatePrimitive builds a whole GameObject (with a
// collider) for a mesh we only want to share.
void* CapsuleMesh() {
    if (void* mesh = g_capsuleMesh.Get(); Unity::IsAlive(mesh)) return mesh;
    static void* create = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("CreatePrimitive"), 1);
    static void* getMesh = Il2::FindMethod(OBF("UnityEngine.MeshFilter"), OBF("get_sharedMesh"), 0);
    if (!create || !getMesh) return nullptr;
    int capsule = 1;                                   // PrimitiveType.Capsule
    void* a[1] = { &capsule };
    void* prim = Il2::Invoke(create, nullptr, a);
    if (!Unity::IsAlive(prim)) return nullptr;
    Unity::SetActive(prim, false);
    void* mf = Unity::GetComponent(prim, OBF("UnityEngine.MeshFilter"));
    void* mesh = mf ? Il2::Invoke(getMesh, mf, nullptr) : nullptr;
    if (Unity::IsAlive(mesh)) g_capsuleMesh.Set(mesh);
    Unity::Destroy(prim);
    return Unity::IsAlive(mesh) ? mesh : nullptr;
}

struct MatM {
    void* setFloat = nullptr, *getFloat = nullptr, *hasProp = nullptr;
    void* setQueue = nullptr, *getQueue = nullptr, *getShader = nullptr, *setColor = nullptr;
    void* ctor = nullptr, *find = nullptr;
    bool ready = false;
};
MatM g_mat;
void EnsureMatM() {
    if (g_mat.ready) return;
    g_mat.ready = true;
    g_mat.setFloat = MethodWithParams(OBF("UnityEngine.Material"), OBF("SetFloat"), { "String", "Single" });
    g_mat.getFloat = MethodWithParams(OBF("UnityEngine.Material"), OBF("GetFloat"), { "String" });
    g_mat.hasProp  = MethodWithParams(OBF("UnityEngine.Material"), "HasProperty", { "String" });
    g_mat.setQueue = Il2::FindMethod(OBF("UnityEngine.Material"), OBF("set_renderQueue"), 1);
    g_mat.getQueue = Il2::FindMethod(OBF("UnityEngine.Material"), OBF("get_renderQueue"), 0);
    g_mat.getShader = Il2::FindMethod(OBF("UnityEngine.Material"), OBF("get_shader"), 0);
    g_mat.setColor = Il2::FindMethod(OBF("UnityEngine.Material"), OBF("set_color"), 1);
    g_mat.ctor = MethodWithParams(OBF("UnityEngine.Material"), OBF(".ctor"), { "Shader" });
    g_mat.find = MethodWithParams(OBF("UnityEngine.Shader"), "Find", { "String" });
}
void MatSetFloat(void* mat, char const* prop, float v) {
    if (!mat || !g_mat.setFloat) return;
    void* a[2] = { Il2::NewString(prop), &v };
    Il2::Invoke(g_mat.setFloat, mat, a);
}
bool MatHas(void* mat, char const* prop) {
    if (!mat || !g_mat.hasProp) return false;
    void* a[1] = { Il2::NewString(prop) };
    return Unbox<unsigned char>(Il2::Invoke(g_mat.hasProp, mat, a)) != 0;
}
float MatGetFloat(void* mat, char const* prop) {
    if (!mat || !g_mat.getFloat) return 0.f;
    void* a[1] = { Il2::NewString(prop) };
    return Unbox<float>(Il2::Invoke(g_mat.getFloat, mat, a));
}
void MatSetQueue(void* mat, int q) {
    if (!mat || !g_mat.setQueue) return;
    void* a[1] = { &q };
    Il2::Invoke(g_mat.setQueue, mat, a);
}
int MatGetQueue(void* mat) { return (mat && g_mat.getQueue) ? Unbox<int>(Il2::Invoke(g_mat.getQueue, mat, nullptr)) : 0; }
std::string ShaderName(void* mat) {
    void* sh = (mat && g_mat.getShader) ? Il2::Invoke(g_mat.getShader, mat, nullptr) : nullptr;
    return Unity::IsAlive(sh) ? Unity::Name(sh) : std::string();
}

// Drawn over the world (walls never hide it) or in the scene like ordinary geometry. ZWrite stays on
// either way: it is what stops a crowd's capsules smearing into one colour.
void ApplyDepth(void* mat, bool through) {
    MatSetFloat(mat, "_ZTest", through ? 8.f : 4.f);   // CompareFunction.Always / LessEqual
    MatSetFloat(mat, "_ZWrite", 1.f);
    MatSetQueue(mat, through ? 9999 : 2500);            // last of everything, or with the world
}

void CapLight(Cap& c, bool on) {
    if (on && g_mod && !g_mod->m_capsuleEdge) on = false;   // ESP/CapsuleEdge off: never lit
    void* rend = c.rend.Get();
    if (!Unity::IsAlive(rend)) return;
    if (on) { if (Highlight(rend, c.col, &c.fx)) c.lit = true; }
    else    { Unhighlight(rend, c.fx.Get()); c.lit = false; }
}
// THE LIGHT GLOW INSIDE: the capsule's own material tinted with the player's colour at a low alpha
// (ESP/CapsuleFill), under the outline HighlightsFX draws. 0 = outline only.
void CapFill(Cap& c, Col const& col) {
    void* mat = c.mat.Get();
    if (!Unity::IsAlive(mat) || !g_mat.setColor) return;
    if (Unity::IsAlive(c.flowMesh.Get())) return;   // a shell carries its colour in its vertices (FlowPaint)
    float v[4] = { col.r, col.g, col.b, (g_mod && g_mod->m_capsule) ? std::clamp(g_mod->m_capsuleFill, 0.f, 0.6f) : 0.f };
    void* a[1] = { v };
    Il2::Invoke(g_mat.setColor, mat, a);
}

// The Legendary flow is set up once per capsule: the mesh is COPIED (VRChat's SelectRegion mesh is
// shared, and Unity's primitive is ours to share too), its vertices read once, and a Color[] kept
// to be rewritten in place -- no allocation per frame.
bool FlowSetup(Cap& c) {
    if (c.flowTried) return Unity::IsAlive(c.flowMesh.Get());
    c.flowTried = true;
    static void* getMesh  = Il2::FindMethod(OBF("UnityEngine.MeshFilter"), OBF("get_sharedMesh"), 0);
    static void* setMesh  = Il2::FindMethod(OBF("UnityEngine.MeshFilter"), OBF("set_sharedMesh"), 1);
    static void* getVerts = Il2::FindMethod(OBF("UnityEngine.Mesh"), OBF("get_vertices"), 0);
    static void* arrNew   = Il2::Export("il2cpp_array_new");
    void* colorClass = Il2::FindClass(OBF("UnityEngine.Color"));
    void* go = c.go.Get();
    void* mf = Unity::IsAlive(go) ? Unity::GetComponent(go, OBF("UnityEngine.MeshFilter")) : nullptr;
    if (!mf || !getMesh || !setMesh || !getVerts || !arrNew || !colorClass) return false;
    void* orig = Il2::Invoke(getMesh, mf, nullptr);
    if (!Unity::IsAlive(orig)) return false;
    void* copy = Unity::Instantiate(orig);
    if (!Unity::IsAlive(copy)) return false;
    void* verts = Il2::Invoke(getVerts, copy, nullptr);
    int n = Il2::ArrayLength(verts);
    if (n <= 0 || n > 65535) { Unity::Destroy(copy); return false; }
    auto const* v = reinterpret_cast<float const*>(static_cast<char*>(verts) + 0x20);
    float yMin = v[1], yMax = v[1];
    for (int i = 0; i < n; ++i) { yMin = (std::min)(yMin, v[i * 3 + 1]); yMax = (std::max)(yMax, v[i * 3 + 1]); }
    float span = (std::max)(1e-4f, yMax - yMin);
    c.flowU.resize(static_cast<size_t>(n));
    c.flowV.resize(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        c.flowU[static_cast<size_t>(i)] = std::atan2(v[i * 3 + 2], v[i * 3]) / 6.2831853f + 0.5f;
        c.flowV[static_cast<size_t>(i)] = (v[i * 3 + 1] - yMin) / span;
    }
    // Positions and normals, for the rim: the glow lives where the surface turns away from the
    // camera, so the capsule reads as a 3D shell and not as a flat painted blob.
    c.flowP.assign(v, v + static_cast<size_t>(n) * 3);
    c.flowN.assign(static_cast<size_t>(n) * 3, 0.f);
    static void* getNormals = Il2::FindMethod(OBF("UnityEngine.Mesh"), OBF("get_normals"), 0);
    void* norms = getNormals ? Il2::Invoke(getNormals, copy, nullptr) : nullptr;
    if (norms && Il2::ArrayLength(norms) == n) {
        auto const* nn = reinterpret_cast<float const*>(static_cast<char*>(norms) + 0x20);
        std::copy(nn, nn + static_cast<size_t>(n) * 3, c.flowN.begin());
    } else {
        for (int i = 0; i < n; ++i) {            // a capsule's normal is close to its radial direction
            float x = v[i * 3], y = v[i * 3 + 1] - (yMin + yMax) * 0.5f, z = v[i * 3 + 2];
            float l = std::sqrt(x * x + y * y + z * z);
            if (l < 1e-5f) l = 1.f;
            c.flowN[static_cast<size_t>(i) * 3] = x / l;
            c.flowN[static_cast<size_t>(i) * 3 + 1] = y / l;
            c.flowN[static_cast<size_t>(i) * 3 + 2] = z / l;
        }
    }
    using AN = void* (*)(void*, uintptr_t);
    void* colors = reinterpret_cast<AN>(arrNew)(colorClass, static_cast<uintptr_t>(n));
    if (!colors) { Unity::Destroy(copy); return false; }
    void* a[1] = { copy };
    Il2::Invoke(setMesh, mf, a);
    c.flowOrig.Set(orig);
    c.flowMesh.Set(copy);
    c.flowColors.Set(colors);
    // THE SHELL IS DRAWN ADDITIVE ("Legacy Shaders/Particles/Additive", in the build, measured live):
    // it multiplies the vertex colours in and ADDS them to the picture, so the rainbow is luminous on
    // any background and both faces of the capsule show -- the GUI/Text Shader blended it in at a low
    // alpha, which on a bright world read as a pale haze (owner, 2026-10-07: "je veux la vraie
    // capsule 3D en flux rainbow"). The shader is put back when the flow ends.
    if (void* mat = c.mat.Get(); Unity::IsAlive(mat)) {
        static void* setShader = Il2::FindMethod(OBF("UnityEngine.Material"), OBF("set_shader"), 1);
        if (g_mat.getShader) c.flowOrigShader.Set(Il2::Invoke(g_mat.getShader, mat, nullptr));
        if (setShader && g_mat.find) {
            void* fa[1] = { Il2::NewString("Legacy Shaders/Particles/Additive") };
            void* additive = Il2::Invoke(g_mat.find, nullptr, fa);
            if (Unity::IsAlive(additive)) { void* sa[1] = { additive }; Il2::Invoke(setShader, mat, sa); }
        }
        if (g_mat.setColor) {                  // harmless on the particle shader, white on the other
            float w[4] = { 1.f, 1.f, 1.f, 1.f };
            void* ca[1] = { w };
            Il2::Invoke(g_mat.setColor, mat, ca);
        }
    }
    return true;
}

// Back to the plain capsule (the player lost Legendary, or the capsule goes).
void FlowOff(Cap& c) {
    static void* setMesh = Il2::FindMethod(OBF("UnityEngine.MeshFilter"), OBF("set_sharedMesh"), 1);
    if (void* copy = c.flowMesh.Get(); Unity::IsAlive(copy)) {
        void* go = c.go.Get();
        void* mf = Unity::IsAlive(go) ? Unity::GetComponent(go, OBF("UnityEngine.MeshFilter")) : nullptr;
        if (mf && setMesh && Unity::IsAlive(c.flowOrig.Get())) { void* a[1] = { c.flowOrig.Get() }; Il2::Invoke(setMesh, mf, a); }
        Unity::Destroy(copy);
    }
    if (void* mat = c.mat.Get(); Unity::IsAlive(mat)) {
        static void* setShader = Il2::FindMethod(OBF("UnityEngine.Material"), OBF("set_shader"), 1);
        if (void* sh = c.flowOrigShader.Get(); setShader && Unity::IsAlive(sh)) { void* a[1] = { sh }; Il2::Invoke(setShader, mat, a); }
    }
    c.flowMesh.Reset(); c.flowOrig.Reset(); c.flowColors.Reset(); c.flowOrigShader.Reset();
    c.flowU.clear(); c.flowV.clear(); c.flowP.clear(); c.flowN.clear();
    c.flowTried = false;
}

// THE FLOW: hue spirals around the axis and climbs with the clock, and bright ribbons (a second,
// faster spiral) run through it -- a stream of colour wrapping the capsule, not a capsule changing
// colour. The fill strength follows ESP/CapsuleFill, with a floor so the stream always reads.
// The main camera's world position (VRChat's own), for the rim.
bool CameraWorld(float out[3]) {
    static void* getMain = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_main"), 0);
    static void* getTr = Il2::FindMethod(OBF("UnityEngine.Component"), OBF("get_transform"), 0);
    void* cam = getMain ? Il2::Invoke(getMain, nullptr, nullptr) : nullptr;
    void* tr = (Unity::IsAlive(cam) && getTr) ? Il2::Invoke(getTr, cam, nullptr) : nullptr;
    return tr && Unity::GetPosition(tr, out);
}

// THE 3D RIM: the camera is brought into the capsule's own space, and each vertex glows by how far
// its normal turns away from the eye (a Fresnel rim), so the shell reads as a real capsule -- bright
// along its silhouette, clear where it faces you -- with the rainbow spiralling along it and the
// ribbons running through. Nothing changes colour as a whole; the colours travel.
// `solid` set = an ordinary player's shell (owner, 2026-10-17: "les capsules sont trop opaques, y a
// juste la legendary rainbow qui est vraiment bien"): the same see-through rim in the player's own
// colour, with a slower, softer band running up it instead of the rainbow ribbons.
void FlowPaint(Cap& c, double base, float const* camWorld, Col const* solid = nullptr) {
    static void* setColors = Il2::FindMethod(OBF("UnityEngine.Mesh"), OBF("set_colors"), 1);   // the Color[] property
    void* mesh = c.flowMesh.Get();
    void* colors = c.flowColors.Get();
    if (!setColors || !Unity::IsAlive(mesh) || !colors) return;
    size_t n = c.flowU.size();
    if (static_cast<size_t>(Il2::ArrayLength(colors)) != n) return;
    auto* out = reinterpret_cast<float*>(static_cast<char*>(colors) + 0x20);
    float fill = g_mod ? std::clamp(g_mod->m_capsuleFill, 0.f, 0.6f) : 0.3f;
    float strength = (std::max)(solid ? 0.45f : 0.55f, fill * 2.f);
    float t = static_cast<float>(base);
    float camL[3] = { 0.f, 0.f, 0.f };
    bool haveCam = false;
    bool haveGeom = c.flowP.size() == n * 3 && c.flowN.size() == n * 3;
    if (camWorld && haveGeom) {
        static void* inv = MethodWithParams(OBF("UnityEngine.Transform"), "InverseTransformPoint", { "Vector3" });
        void* go = c.go.Get();
        void* tr = Unity::IsAlive(go) ? Unity::Transform(go) : nullptr;
        if (inv && tr) {
            float pw[3] = { camWorld[0], camWorld[1], camWorld[2] };
            void* a[1] = { pw };
            if (void* r = Il2::Invoke(inv, tr, a)) {
                auto const* l = reinterpret_cast<float const*>(static_cast<char*>(r) + 0x10);
                camL[0] = l[0]; camL[1] = l[1]; camL[2] = l[2];
                haveCam = true;
            }
        }
    }
    for (size_t i = 0; i < n; ++i) {
        float u = c.flowU[i], v = c.flowV[i];
        Col h = solid ? *solid : HueCol(static_cast<double>(u + v * 0.85f - t));
        float s = solid ? v * 2.f - t * 0.6f : u * 2.f + v * 3.f - t * 2.4f;
        s -= std::floor(s);
        float band = 1.f - std::fabs(2.f * s - 1.f);          // 0..1..0 across each ribbon
        if (solid) band = 0.55f + 0.45f * band;               // a soft swell, not ribbons
        float rim = 1.f;
        if (haveCam) {
            float vx = camL[0] - c.flowP[i * 3], vy = camL[1] - c.flowP[i * 3 + 1], vz = camL[2] - c.flowP[i * 3 + 2];
            float l = std::sqrt(vx * vx + vy * vy + vz * vz);
            if (l < 1e-5f) l = 1.f;
            float d = std::fabs((c.flowN[i * 3] * vx + c.flowN[i * 3 + 1] * vy + c.flowN[i * 3 + 2] * vz) / l);
            rim = 1.f - std::clamp(d, 0.f, 1.f);
            rim = rim * rim;
        }
        out[i * 4 + 0] = h.r;
        out[i * 4 + 1] = h.g;
        out[i * 4 + 2] = h.b;
        out[i * 4 + 3] = strength * (0.08f + 0.92f * rim) * (0.45f + 0.55f * band * band);
    }
    void* a[1] = { colors };
    Il2::Invoke(setColors, mesh, a);
}

// A new colour. add() on a lit renderer recolours it in place (measured live); the remove first is
// what lets go of an effect instance that is no longer the current one.
void Repaint(Cap& c, Col const& col) {
    CapLight(c, false);
    c.col = col;
    CapLight(c, true);
    CapFill(c, col);
}

bool BuildCap(void* api, Cap& out) {
    static bool saidNoRoot = false, saidNoGo = false, saidNoRend = false, saidNoMat = false;
    void* playerGo = Player::GameObjectOf(api);
    void* root = Unity::IsAlive(playerGo) ? Unity::Transform(playerGo) : nullptr;
    if (!root) {
        if (!saidNoRoot) { saidNoRoot = true; Log::Warn(OBF("[CapsuleEsp] a player has no player object yet -- capsule waits.")); }
        return false;
    }

    // A DIRECT CHILD OF THE PLAYER (measured live 2026-10-10, every remote player: VRCPlayer[Remote] .../
    // SelectRegion). The deep search that followed a miss walked the whole avatar of a player still
    // loading -- up to three of them per pass, the capsule rescan's 100 ms spikes -- and never found it
    // anywhere else (3.9.534, perf).
    void* region = Unity::ChildByName(root, "SelectRegion");
    // NO SelectRegion, STILL A CAPSULE: it is not there before the avatar has loaded, and giving up
    // meant those players silently had no ESP. A body-sized capsule hangs off the root instead and
    // is replaced by the real one on a later rescan.
    bool improvised = region == nullptr;
    if (improvised) region = root;

    void* go = NewGameObject(kCapsuleName);
    if (!go) {
        if (!saidNoGo) { saidNoGo = true; Log::Warn(OBF("[CapsuleEsp] could not create a GameObject -- no capsule.")); }
        return false;
    }
    g_made.emplace_back(go);                             // teardown authority
    SetLayer(go, kEspLayer);                             // rendered by your view only (camera guard)
    void* tr = Unity::Transform(go);
    Unity::SetParent(tr, region, false);
    float id[4] = { 0.f, 0.f, 0.f, 1.f };
    SetLocalTRS(tr, 0.f, 0.f, 0.f, id, 1.f, 1.f, 1.f);

    EnsureMatM();
    static void* getMesh = Il2::FindMethod(OBF("UnityEngine.MeshFilter"), OBF("get_sharedMesh"), 0);
    static void* setMesh = Il2::FindMethod(OBF("UnityEngine.MeshFilter"), OBF("set_sharedMesh"), 1);
    void* mf = Unity::AddComponent(go, OBF("UnityEngine.MeshFilter"));
    void* regionGo = Unity::GameObjectOf(region);
    void* src = improvised ? nullptr : Unity::GetComponent(regionGo, OBF("UnityEngine.MeshFilter"));
    void* mesh = (src && getMesh) ? Il2::Invoke(getMesh, src, nullptr) : nullptr;
    if (Unity::IsAlive(mesh)) {
        if (mf && setMesh) { void* a[1] = { mesh }; Il2::Invoke(setMesh, mf, a); }
    } else {
        // SelectRegion is often a bare CapsuleCollider. The primitive is radius 0.5 / height 2, so
        // it is scaled to the collider's own radius, height and axis -- never clamped: a capsule
        // reaching the ceiling is an avatar that tall, not a bug.
        void* prim = CapsuleMesh();
        if (mf && setMesh && prim) { void* a[1] = { prim }; Il2::Invoke(setMesh, mf, a); }
        void* col = improvised ? nullptr : Unity::GetComponent(regionGo, OBF("UnityEngine.CapsuleCollider"));
        if (col) {
            float r = (std::max)(0.01f, Unbox<float>(Il2::Invoke(Il2::FindMethod(OBF("UnityEngine.CapsuleCollider"), OBF("get_radius"), 0), col, nullptr)));
            float h = (std::max)(2.f * r, Unbox<float>(Il2::Invoke(Il2::FindMethod(OBF("UnityEngine.CapsuleCollider"), OBF("get_height"), 0), col, nullptr)));
            int dir = Unbox<int>(Il2::Invoke(Il2::FindMethod(OBF("UnityEngine.CapsuleCollider"), OBF("get_direction"), 0), col, nullptr));
            float cx = 0.f, cy = 0.f, cz = 0.f;
            if (void* b = Il2::Invoke(Il2::FindMethod(OBF("UnityEngine.CapsuleCollider"), OBF("get_center"), 0), col, nullptr)) {
                auto const* f = reinterpret_cast<float const*>(static_cast<char*>(b) + 0x10);
                cx = f[0]; cy = f[1]; cz = f[2];
            }
            float const s45 = 0.70710678f;
            float q[4] = { 0.f, 0.f, 0.f, 1.f };
            if (dir == 0)      { q[2] = s45; q[3] = s45; }   // X axis: Euler(0, 0, 90)
            else if (dir == 2) { q[0] = s45; q[3] = s45; }   // Z axis: Euler(90, 0, 0)
            SetLocalTRS(tr, cx, cy, cz, q, r / 0.5f, h / 2.f, r / 0.5f);
        } else {
            // Neither a mesh nor a capsule collider: a body-sized capsule, not Unity's 2 m bubble.
            // On the player root the origin is at the feet, so it is lifted half a body.
            SetLocalTRS(tr, 0.f, improvised ? 0.9f : 0.f, 0.f, id, 0.55f, 0.9f, 0.55f);
        }
    }

    void* rend = Unity::AddComponent(go, OBF("UnityEngine.MeshRenderer"));
    if (!rend) {
        if (!saidNoRend) { saidNoRend = true; Log::Warn(OBF("[CapsuleEsp] MeshRenderer could not be added -- no capsule.")); }
        Unity::Destroy(go);
        return false;
    }
    // Fully transparent: we contribute NO pixels of our own. Everything seen is the outline.
    void* mat = nullptr;
    if (g_mat.ctor && g_mat.find) {
        void* fa[1] = { Il2::NewString("GUI/Text Shader") };
        void* shader = Il2::Invoke(g_mat.find, nullptr, fa);
        void* matClass = Il2::FindClass(OBF("UnityEngine.Material"));
        static void* newObj = Il2::Export("il2cpp_object_new");
        if (Unity::IsAlive(shader) && matClass && newObj) {
            using NO = void*(*)(void*);
            mat = reinterpret_cast<NO>(newObj)(matClass);
            void* ca[1] = { shader };
            Il2::Invoke(g_mat.ctor, mat, ca);
            if (!Unity::IsAlive(mat)) mat = nullptr;
        }
    }
    if (!mat && !saidNoMat) { saidNoMat = true; Log::Warn(OBF("[CapsuleEsp] the 'GUI/Text Shader' material could not be made -- the capsule keeps the default one.")); }
    if (mat) {
        if (g_mat.setColor) { float c[4] = { 0.f, 0.f, 0.f, 0.f }; void* a[1] = { c }; Il2::Invoke(g_mat.setColor, mat, a); }
        ApplyDepth(mat, g_mod->m_throughWalls);
        if (void* sm = Il2::FindMethod(OBF("UnityEngine.Renderer"), OBF("set_sharedMaterial"), 1)) { void* a[1] = { mat }; Il2::Invoke(sm, rend, a); }
    }
    if (void* sc = Il2::FindMethod(OBF("UnityEngine.Renderer"), OBF("set_shadowCastingMode"), 1)) { int off = 0; void* a[1] = { &off }; Il2::Invoke(sc, rend, a); }
    if (void* rs = Il2::FindMethod(OBF("UnityEngine.Renderer"), OBF("set_receiveShadows"), 1)) { bool no = false; void* a[1] = { &no }; Il2::Invoke(rs, rend, a); }

    out.region.Set(region);
    out.go.Set(go);
    out.rend.Set(rend);
    out.mat.Set(mat);
    out.improvised = improvised;
    out.col = Col{};
    CapLight(out, true);
    return true;
}

void CapRemove(void* api) {
    auto it = g_caps.find(api);
    if (it == g_caps.end()) return;
    Cap c = std::move(it->second);
    g_caps.erase(it);
    CapLight(c, false);
    if (void* copy = c.flowMesh.Get(); Unity::IsAlive(copy)) Unity::Destroy(copy);   // our mesh copy
    // The GameObject goes whether or not the effect was there to un-light it: a destroyed renderer
    // cannot glow, so this alone makes the capsule vanish.
    if (void* go = c.go.Get(); Unity::IsAlive(go)) Unity::Destroy(go);
}

void CapClearAll() {
    std::vector<void*> keys;
    for (auto& kv : g_caps) keys.push_back(kv.first);
    for (void* k : keys) CapRemove(k);
    g_caps.clear();
    // THEN every capsule ever made, tracked or not: an orphan is how a capsule glowed on with the
    // switch OFF in the C# mod.
    for (auto& r : g_made) if (void* go = r.Get(); Unity::IsAlive(go)) Unity::Destroy(go);
    g_made.clear();
}

void CapRescan(EspModule& m) {
    RefreshRoster(false);
    void* local = Player::LocalApi();
    Player::Vec3 me = local ? Player::Position(local) : Player::Vec3{};
    std::unordered_set<void*> seen;
    int built = 0;
    for (void* api : Player::AllApis()) {
        if (api == local) continue;                      // your own capsule tells you nothing
        if (m.m_maxDistance > 0.f) {
            Player::Vec3 p = Player::Position(api);
            float dx = p.x - me.x, dy = p.y - me.y, dz = p.z - me.z;
            if (std::sqrt(dx * dx + dy * dy + dz * dz) > m.m_maxDistance) continue;
        }
        seen.insert(api);

        // An improvised capsule is replaced as soon as VRChat's own region exists.
        auto it = g_caps.find(api);
        if (it != g_caps.end() && it->second.improvised) {
            void* go = Player::GameObjectOf(api);
            void* root = Unity::IsAlive(go) ? Unity::Transform(go) : nullptr;
            if (root && Unity::ChildByName(root, "SelectRegion")) { CapRemove(api); it = g_caps.end(); }
        }
        if (it != g_caps.end() && !Unity::IsAlive(it->second.go.Get())) { CapRemove(api); it = g_caps.end(); }
        if (it == g_caps.end()) {
            // Three new capsules per pass: a whole instance at once (a world join) cost 125 ms in one frame.
            if (built >= 3) continue;
            Cap c;
            if (!BuildCap(api, c)) continue;
            ++built;
            it = g_caps.emplace(api, std::move(c)).first;
        }
        Cap& cap = it->second;

        Who const* w = WhoOf(api);
        // THE EDGE AND THE BODY ARE TWO SWITCHES (owner, 2026-10-07: "séparer ces deux types de ESP,
        // de façon individuelle"): an edge switched off comes off every lit capsule here, and the
        // rainbow shell exists only while the body is on.
        if (!m.m_capsuleEdge && cap.lit) CapLight(cap, false);
        if (RainbowFor(w)) {
            // PaintRainbow moves it every frame; here only the state flips, with one immediate repaint
            // and the mesh flow set up (the colour then lives in the vertices, see FlowPaint).
            if (!cap.rainbow) { cap.rainbow = true; Repaint(cap, Spectrum()); }
            if (m.m_capsule) FlowSetup(cap);
            else if (Unity::IsAlive(cap.flowMesh.Get())) FlowOff(cap);
            // THE EDGE STAYS ON A FLOWING SHELL TOO (owner, 2026-10-07: "j'ai pas le RGB de edge
            // capsule"): HighlightsFX draws one colour per object, so the edge turns through the
            // spectrum on the rainbow's clock (PaintRainbow). ESP/CapsuleEdge switches it off.
            if (!cap.lit || !FxAlive(cap.fx.Get())) CapLight(cap, true);
        } else if (!w) {
            // "I DO NOT KNOW" IS NOT "NO": a pass that learned nothing changes nothing.
            if (!cap.lit || !FxAlive(cap.fx.Get())) CapLight(cap, true);
        } else {
            bool wasRainbow = cap.rainbow;
            cap.rainbow = false;
            // EVERY CAPSULE IS A SHELL NOW: the same see-through 3D rim as the Legendary one, in the
            // player's colour (PaintShells). The flat fill it replaces read as a solid blob up close.
            if (m.m_capsule) FlowSetup(cap);
            else if (Unity::IsAlive(cap.flowMesh.Get())) FlowOff(cap);
            Col col = GlowColour(w);
            // A changed colour is REPAINTED (add() on a lit renderer is ignored); a capsule built
            // while the effect was still absent is lit on every rescan until it takes.
            if (wasRainbow || !Same(col, cap.col)) Repaint(cap, col);
            else if (!cap.lit || !FxAlive(cap.fx.Get())) CapLight(cap, true);
        }
        if (!cap.rainbow) CapFill(cap, cap.col);   // a changed CapsuleFill shows on the next rescan
    }
    std::vector<void*> gone;
    for (auto& kv : g_caps) if (!seen.count(kv.first)) gone.push_back(kv.first);
    for (void* k : gone) CapRemove(k);
    // The table of everything made sheds what Unity already destroyed (players who left take
    // their SelectRegion -- and our child -- with them).
    g_made.erase(std::remove_if(g_made.begin(), g_made.end(),
                                [](GcRef const& r) { return !Unity::IsAlive(r.Get()); }), g_made.end());

    if (!FxResolve())
        Broken("ESP/Capsule", "on, but VRChat's highlight effect is not available yet -- capsules are built but will not glow");
    else
        Ok("ESP/Capsule", g_caps.empty() ? "on -- no other players in range"
                                         : "on -- " + std::to_string(g_caps.size()) + " player capsule(s)");
    static size_t saidCaps = static_cast<size_t>(-1);
    if (g_caps.size() != saidCaps) {
        saidCaps = g_caps.size();
        Log::Writef("Info", OBF("[CapsuleEsp] %zu capsule(s) for %zu player(s) in range."), g_caps.size(), seen.size());
    }
    if (!g_capReported && !seen.empty()) {
        g_capReported = true;
        Log::Writef("Info", OBF("[CapsuleEsp] seen %zu player(s) in range, %zu capsule(s) built."), seen.size(), g_caps.size());
    }
}

void CapsuleUpdate(EspModule& m) {
    if (!m.m_capsule && !m.m_capsuleEdge) {      // neither the body nor the edge: nothing to carry
        if (!g_caps.empty() || !g_made.empty()) CapClearAll();
        g_capWasOn = false;
        Idle("ESP/Capsule");
        return;
    }
    if (!g_capWasOn) { g_capWasOn = true; g_capFrame = kRescanFrames; }

    // THROUGH-WALLS IS LIVE: flipping it changes the capsules already on screen.
    int through = m.m_throughWalls ? 1 : 0;
    if (through != g_lastThrough) {
        g_lastThrough = through;
        EnsureMatM();
        for (auto& kv : g_caps) if (void* mat = kv.second.mat.Get(); Unity::IsAlive(mat)) ApplyDepth(mat, through != 0);
    }

    // Track: a child of SelectRegion with an identity transform follows on its own; this only puts
    // it back if something in the world reparented it -- rare, so checked every 20 frames, not every
    // frame for every capsule.
    if (g_capFrame % 20 == 0)
        for (auto& kv : g_caps) {
            void* go = kv.second.go.Get();
            void* region = kv.second.region.Get();
            if (!Unity::IsAlive(go) || !Unity::IsAlive(region)) continue;
            void* tr = Unity::Transform(go);
            if (tr && Unity::Parent(tr) != region) Unity::SetParent(tr, region, false);
        }

    if (++g_capFrame < kRescanFrames) return;
    g_capFrame = 0;
    double t0 = Ms();
    CapRescan(m);
    SlowLog(Ms() - t0, 20.0, "the capsule rescan");
}

// THE RAINBOW MOVES EVERY FRAME, AND IS SPREAD. A Legendary avatar's renderers each take their own
// hue along the spectrum (body, hair, clothes a step apart), so the outline reads as a flowing
// gradient rather than one blinking colour; the capsule's outline and its inner glow follow the same
// clock. Colours go straight into the effect's table -- one pass, no call into the game. Where the
// table was not recognised, the add call recolours instead, five times a second.
double g_paintAt = 0.0;
void PaintRainbow() {
    double base = RainbowBase();
    std::unordered_map<void*, Col> want;
    static double flowAt = 0.0;
    double nowFlow = Now();
    bool flowTick = nowFlow - flowAt >= 1.0 / 30.0 || nowFlow < flowAt;
    if (flowTick) flowAt = nowFlow;
    float cam[3] = { 0.f, 0.f, 0.f };
    bool haveCam = flowTick && CameraWorld(cam);
    for (auto& kv : g_hlPlayers) {
        if (!kv.second.rainbow) continue;
        int i = 0;
        for (auto& r : kv.second.rends)
            if (void* p = r.Get()) want[p] = HueCol(base + 0.11 * i++);
    }
    // The ordinary shells keep their colour, so only the rim (it follows your eye) and the soft swell
    // move: 15 times a second is enough, and half the work of the rainbow's 30.
    static double shellAt = 0.0;
    bool shellTick = nowFlow - shellAt >= 1.0 / 15.0 || nowFlow < shellAt;
    if (shellTick) {
        shellAt = nowFlow;
        float sc[3] = { 0.f, 0.f, 0.f };
        bool haveSc = haveCam ? (sc[0] = cam[0], sc[1] = cam[1], sc[2] = cam[2], true) : CameraWorld(sc);
        for (auto& kv : g_caps) {
            Cap& c = kv.second;
            if (c.rainbow || !Unity::IsAlive(c.flowMesh.Get())) continue;
            Col col = c.col;
            FlowPaint(c, base, haveSc ? sc : nullptr, &col);
        }
    }
    // A Legendary capsule's body carries the flow in its vertices (30 times a second is smooth and
    // cheap); its HighlightsFX edge turns through the spectrum on the same clock (one colour per object
    // is all the effect can draw).
    for (auto& kv : g_caps) {
        Cap& c = kv.second;
        if (!c.rainbow) continue;
        Col col = HueCol(base);
        bool flowing = Unity::IsAlive(c.flowMesh.Get());
        if (flowing) { if (flowTick) FlowPaint(c, base, haveCam ? cam : nullptr); }
        else CapFill(c, col);
        if (c.lit) if (void* p = c.rend.Get()) want[p] = col;
    }
    if (want.empty()) return;
    void* fx = g_fx.inst.Get();
    if (!FxAlive(fx)) return;
    if (g_tab.ok && g_tab.gen == g_fx.generation) { FxTableRecolour(fx, want); return; }
    double now = Now();
    if (now - g_paintAt < 0.2 && now >= g_paintAt) return;
    g_paintAt = now;
    int budget = 256;
    for (auto const& kv : want) {
        if (budget-- <= 0) break;
        if (Unity::IsAlive(kv.first)) Highlight(kv.first, kv.second, nullptr);
    }
}

// ===================================================================================== nameplates
// THROUGH WALLS, IN PLACE, CHEAPLY. Each nameplate text under the NameplateManager is switched to
// TextMeshPro's own isOverlay (its material then ignores depth) once, when first seen; the manager's
// own plate materials get ZTest Always (unity_GUIZTestMode = 8) and draw late. Nothing is cloned, so
// VRChat's billboarding and placement keep working, and everything is put back when the switch goes
// off. The first version walked EVERY material in memory (738 nameplate ones, none of them exposing a
// depth property it could set) and every component under the manager every 1.5 s, for no effect: now
// only the manager's texts are walked, every 3 s, and only new ones are touched.
struct NpMat { GcRef mat; float origZ = 4.f; int origQueue = 0; };
std::vector<NpMat> g_npMats;
std::unordered_set<int> g_npIds;
std::vector<GcRef> g_npTexts;
std::unordered_set<void*> g_npTextSeen;
double g_npAt = 0.0;
bool   g_npLast = false, g_npSaid = false;
GcRef  g_npManager;
double g_npNextManager = 0.0;

void NpMatAdd(void* mat) {
    if (!Unity::IsAlive(mat)) return;
    int id = InstanceId(mat);
    if (!id || g_npIds.count(id)) return;
    NpMat n;
    n.mat.Set(mat);
    if (MatHas(mat, "unity_GUIZTestMode")) n.origZ = MatGetFloat(mat, "unity_GUIZTestMode");
    n.origQueue = MatGetQueue(mat);
    MatSetFloat(mat, "unity_GUIZTestMode", 8.f);       // CompareFunction.Always
    MatSetQueue(mat, 4000);
    g_npIds.insert(id);
    g_npMats.push_back(std::move(n));
}

void* NpManager() {
    if (void* go = g_npManager.Get(); Unity::IsAlive(go)) return go;
    double now = Now();
    if (now < g_npNextManager && now >= g_npNextManager - 10.0) return nullptr;
    g_npNextManager = now + 5.0;
    void* go = Unity::Find(OBF("NameplateManager"));
    if (!go) go = Unity::Find(OBF("_Application/NameplateManager"));
    if (go) g_npManager.Set(go);
    return go;
}

void SetOverlay(void* text, bool on) {
    static void* set = nullptr;
    if (!set) set = ChainMethod(text, OBF("set_isOverlay"), 1);
    if (!set || !Unity::IsAlive(text)) return;
    bool v = on;
    void* a[1] = { &v };
    Il2::Invoke(set, text, a);
}

// Only what is new since the last pass is touched.
void NpScanNew() {
    EnsureMatM();
    void* mgr = NpManager();
    if (!mgr) return;
    // The manager's own Material fields, once per manager: the plates drawn by the manager itself.
    static void* fieldsOf = nullptr;
    if (mgr != fieldsOf) {
        fieldsOf = mgr;
        for (void* comp : Unity::ComponentsInChildren(mgr, OBF("UnityEngine.MonoBehaviour"), true)) {
            if (!Unity::IsAlive(comp) || Unity::GameObjectOf(comp) != mgr) continue;
            for (void* k = Il2::ClassOfObject(comp); k; k = Il2::ClassParent(k)) {
                char const* ns = Il2::ClassNamespace(k);
                if (ns && std::strncmp(ns, "UnityEngine", 11) == 0) break;
                void* it = nullptr;
                while (void* f = Il2::NextField(k, &it)) {
                    if (Il2::FieldIsStatic(f) || std::strcmp(NameOfClass(Il2::FieldClass(f)), "Material") != 0) continue;
                    int off = Il2::FieldOffsetOf(f);
                    if (off > 0) NpMatAdd(*reinterpret_cast<void**>(static_cast<char*>(comp) + off));
                }
            }
        }
    }
    g_npTexts.erase(std::remove_if(g_npTexts.begin(), g_npTexts.end(), [](GcRef const& r) {
                        void* t = r.Get();
                        if (Unity::IsAlive(t)) return false;
                        g_npTextSeen.erase(t);
                        return true;
                    }), g_npTexts.end());
    for (void* t : Unity::ComponentsInChildren(mgr, OBF("TMPro.TMP_Text"), true)) {
        if (!Unity::IsAlive(t) || !g_npTextSeen.insert(t).second) continue;
        SetOverlay(t, true);
        g_npTexts.emplace_back(t);
    }
}

void NpRestore() {
    for (auto& r : g_npTexts) SetOverlay(r.Get(), false);
    for (auto& n : g_npMats) {
        void* mat = n.mat.Get();
        if (!Unity::IsAlive(mat)) continue;
        MatSetFloat(mat, "unity_GUIZTestMode", n.origZ);
        MatSetQueue(mat, n.origQueue);
    }
    g_npTexts.clear(); g_npTextSeen.clear();
    g_npMats.clear(); g_npIds.clear();
    g_npSaid = false;
}

// Kept for OnDisable's "put everything back".
void NpApply(bool enable) { if (enable) NpScanNew(); else NpRestore(); }

void NameplateUpdate(EspModule& m) {
    // WITHDRAWN. Switching VRChat's nameplate texts to TextMeshPro's overlay mode swaps their material
    // for an overlay variant whose shader this build does not ship: every nameplate and tag became a
    // stack of huge white blobs (the distance-field atlas drawn as plain white). Nothing touches the
    // nameplates any more, whatever the old setting says; anything a previous build changed is put back.
    (void)m;
    bool want = false;
    double now = Now();
    if (want != g_npLast) {
        g_npLast = want;
        if (!want) { NpRestore(); Idle("ESP/NameplateEsp"); return; }
        g_npAt = -99.0;
    }
    if (!want) return;
    if (now - g_npAt > 3.0 || now < g_npAt) {
        g_npAt = now;
        NpScanNew();
        if (!g_npSaid && !g_npTexts.empty()) {
            g_npSaid = true;
            Log::Writef("Info", OBF("[NameplateEsp] %zu nameplate text(s) drawn over walls (isOverlay), %zu plate material(s) set to ZTest Always."),
                        g_npTexts.size(), g_npMats.size());
        }
    }
    Ok("ESP/NameplateEsp", g_npTexts.empty() && g_npMats.empty() ? "on -- no nameplate found yet"
                           : "on -- " + std::to_string(g_npTexts.size()) + " nameplate text(s) drawn through walls");
}

// ===================================================================================== screen ESP
// The C# EspModule, drawn with pooled HUD quads instead of IMGUI: a box around each remote player
// (height = feet to head, width half of it, 20 px minimum), the name above and the distance below,
// and a 16-segment skeleton over humanoid rigs. Nearest 24 only; frustum-culled first; projected
// with the frame's view-projection matrix in plain arithmetic -- no engine call per point.
// 48: at 24, a busy instance (30+) left the farther players with a capsule but no box, name or
// skeleton -- "some players have the ESP, others not". The 3.9.403 costs (0.03 ms a frame, 441 lines
// for 23 players) leave room for twice as many.
constexpr int kEspCap = 48;
constexpr int kBones[17] = { 10, 9, 8, 7, 0, 13, 15, 17, 14, 16, 18, 1, 3, 5, 2, 4, 6 };   // HumanBodyBones
constexpr int kSeg[16][2] = {
    { 0, 1 }, { 1, 2 }, { 2, 3 }, { 3, 4 },               // head-neck-chest-spine-hips
    { 1, 5 }, { 5, 6 }, { 6, 7 },                          // left arm
    { 1, 8 }, { 8, 9 }, { 9, 10 },                         // right arm
    { 4, 11 }, { 11, 12 }, { 12, 13 },                     // left leg
    { 4, 14 }, { 14, 15 }, { 15, 16 },                     // right leg
};

struct Frame {
    float vp[16] = {};
    float W = 0.f, H = 0.f;
    float cam[3] = {};
    float planes[6][4] = {};
};

bool BuildFrame(Frame& f) {
    static void* camMain = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_main"), 0);
    static void* proj = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_projectionMatrix"), 0);
    static void* view = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_worldToCameraMatrix"), 0);
    if (!camMain || !proj || !view) return false;
    void* cam = Il2::Invoke(camMain, nullptr, nullptr);
    if (!Unity::IsAlive(cam)) return false;
    void* bp = Il2::Invoke(proj, cam, nullptr);
    void* bv = Il2::Invoke(view, cam, nullptr);
    if (!bp || !bv) return false;
    float P[16], V[16];
    std::memcpy(P, static_cast<char*>(bp) + 0x10, sizeof(P));
    std::memcpy(V, static_cast<char*>(bv) + 0x10, sizeof(V));
    // Column-major: M(r, c) = m[c * 4 + r]. VP = P * V.
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c) {
            float s = 0.f;
            for (int k = 0; k < 4; ++k) s += P[k * 4 + r] * V[c * 4 + k];
            f.vp[c * 4 + r] = s;
        }
    ScreenUI::ScreenSize(f.W, f.H);
    if (f.W < 1.f || f.H < 1.f) return false;
    if (!Unity::GetPosition(CompTransform(cam), f.cam)) return false;
    // Frustum planes straight from the matrix rows (Gribb/Hartmann).
    auto row = [&](int i, int c) { return f.vp[c * 4 + i]; };
    for (int c = 0; c < 4; ++c) {
        f.planes[0][c] = row(3, c) + row(0, c);
        f.planes[1][c] = row(3, c) - row(0, c);
        f.planes[2][c] = row(3, c) + row(1, c);
        f.planes[3][c] = row(3, c) - row(1, c);
        f.planes[4][c] = row(3, c) + row(2, c);
        f.planes[5][c] = row(3, c) - row(2, c);
    }
    return true;
}

// Screen position with GUI's y axis (top-down, like the C# overlay); false behind the camera.
bool Project(Frame const& f, float x, float y, float z, float& gx, float& gy) {
    float const* m = f.vp;
    float cx = m[0] * x + m[4] * y + m[8] * z + m[12];
    float cy = m[1] * x + m[5] * y + m[9] * z + m[13];
    float cw = m[3] * x + m[7] * y + m[11] * z + m[15];
    // A NEAR PLANE OF 25 cm: a point barely in front of the lens projects thousands of pixels away,
    // and the box and bones drawn to it were long lines slashing across the whole screen.
    if (cw <= 0.25f) return false;
    float inv = 1.f / cw;
    gx = (cx * inv * 0.5f + 0.5f) * f.W;
    gy = f.H - (cy * inv * 0.5f + 0.5f) * f.H;
    return true;
}

bool AabbVisible(Frame const& f, float cx, float cy, float cz, float ex, float ey, float ez) {
    for (auto const& p : f.planes) {
        float px = cx + (p[0] >= 0.f ? ex : -ex);
        float py = cy + (p[1] >= 0.f ? ey : -ey);
        float pz = cz + (p[2] >= 0.f ? ez : -ez);
        if (p[0] * px + p[1] * py + p[2] * pz + p[3] < 0.f) return false;
    }
    return true;
}

// The humanoid rig behind a player: its Animator and the 17 bone transforms, re-found every two
// seconds (an avatar swap rebuilds them all). Active animators only: TrueView keeps a sleeping copy
// of the avatar (with its own humanoid Animator) under the same player, and its bones never move.
struct Rig {
    GcRef animator;
    GcRef bones[17];
    float w[17][3] = {};
    bool  ok[17] = {};
    double rigAt = -10.0, boneAt = -10.0;
};
std::unordered_map<void*, Rig> g_rigs;
double g_nextRigPrune = 0.0;

// THE WALK IS RATIONED. A rig still alive and active is kept without walking the avatar again (an
// avatar swap destroys the old Animator, which is what sends a player back here); a walk is a
// GetComponentsInChildren over a whole avatar, so at most two happen per frame -- a crowd turning
// into view is resolved over a few frames instead of in one long one.
int g_rigBudget = 0;
void ResolveRig(void* api, Rig& rig) {
    double now = Now();
    void* cur = rig.animator.Get();
    if (Unity::IsAlive(cur)) {
        if (now - rig.rigAt < 5.0 && now >= rig.rigAt) return;
        if (ActiveInHierarchy(Unity::GameObjectOf(cur))) { rig.rigAt = now; return; }
    }
    if (g_rigBudget <= 0) return;
    --g_rigBudget;
    rig.rigAt = now;
    static void* isHuman = Il2::FindMethod(OBF("UnityEngine.Animator"), OBF("get_isHuman"), 0);
    static void* getBone = Il2::FindMethod(OBF("UnityEngine.Animator"), OBF("GetBoneTransform"), 1);
    void* go = Player::GameObjectOf(api);
    void* found = nullptr;
    if (Unity::IsAlive(go) && isHuman)
        for (void* a : Unity::ComponentsInChildren(go, OBF("UnityEngine.Animator"), false))
            if (Unity::IsAlive(a) && Unbox<unsigned char>(Il2::Invoke(isHuman, a, nullptr))) { found = a; break; }
    if (found == rig.animator.Get() && found) return;
    rig.animator.Set(found);
    for (int i = 0; i < 17; ++i) {
        void* t = nullptr;
        if (found && getBone) {
            int b = kBones[i];
            void* a[1] = { &b };
            t = Il2::Invoke(getBone, found, a);
        }
        if (Unity::IsAlive(t)) rig.bones[i].Set(t); else rig.bones[i].Reset();
        rig.ok[i] = false;
    }
    rig.boneAt = -10.0;
}

// BONES AT 12 Hz, PROJECTION EVERY FRAME. A body does not move 200 times a second; the camera
// does, so the cheap half follows it exactly while the expensive half is amortised (17 reads per
// player per refresh, in a full instance). A bone more than 3 m from the player's own position is a
// glitched rig, not a bone, and is dropped.
void RefreshBones(Rig& rig, float const feet[3]) {
    double now = Now();
    if (now - rig.boneAt < 0.083 && now >= rig.boneAt) return;
    rig.boneAt = now;
    float cx = feet[0], cy = feet[1] + 1.f, cz = feet[2];
    for (int i = 0; i < 17; ++i) {
        rig.ok[i] = false;
        void* t = rig.bones[i].Get();
        if (!Unity::IsAlive(t)) continue;
        float p[3];
        if (!Unity::GetPosition(t, p)) continue;
        if (p[0] == 0.f && p[1] == 0.f && p[2] == 0.f) continue;
        float dx = p[0] - cx, dy = p[1] - cy, dz = p[2] - cz;
        if (dx * dx + dy * dy + dz * dz > 9.f) continue;
        rig.w[i][0] = p[0]; rig.w[i][1] = p[1]; rig.w[i][2] = p[2];
        rig.ok[i] = true;
    }
}

// A PLAYER'S LABELS OUTLIVE A GLANCE AWAY. Turning your head took every label back to the pool and
// the next look took them out again, re-styled and re-texted (a TMP rebuild each); now a label off
// screen is only hidden, and handed back after 5 s without being seen.
struct PLab {
    ScreenUI::Label name = ScreenUI::kNoLabel, dist = ScreenUI::kNoLabel;
    std::string nameText, distText;
    Col nameCol{ -1.f, -1.f, -1.f, -1.f }, distCol{ -1.f, -1.f, -1.f, -1.f };
    bool seen = false, hidden = false;
    double lastSeen = 0.0;
};
constexpr float kNameSize = 15.f, kDistSize = 13.f;   // px; 11 was unreadable at 1440p
int g_labelBudget = 0;                                 // new labels per frame (a styled TMP clone each)
std::unordered_map<void*, PLab> g_plabs;
std::vector<ScreenUI::Line> g_lines;
size_t   g_lineUsed = 0;
int      g_lineMadeThisFrame = 0;
unsigned g_uiGen = 0;

void Seg(Frame const& f, float gx0, float gy0, float gx1, float gy1, float thick, Col const& c) {
    float dx = gx1 - gx0, dy = gy1 - gy0;
    float len = std::sqrt(dx * dx + dy * dy);
    if (len < 0.5f || len > 6000.f) return;                 // degenerate / absurd
    if (g_lineUsed >= g_lines.size()) {
        // Spread the first build of the pool over a few frames rather than one long one.
        if (g_lineMadeThisFrame >= 96) return;
        ScreenUI::Line h = ScreenUI::AcquireLine();
        if (h == ScreenUI::kNoLine) return;
        ++g_lineMadeThisFrame;
        g_lines.push_back(h);
    }
    ScreenUI::Line h = g_lines[g_lineUsed++];
    ScreenUI::SetLine(h, gx0, f.H - gy0, gx1, f.H - gy1, thick);
    ScreenUI::SetLineColor(h, c.r, c.g, c.b, c.a);
    ScreenUI::SetLineVisible(h, true);
}

void ReleaseLab(PLab& l) {
    if (l.name != ScreenUI::kNoLabel) ScreenUI::ReleaseLabel(l.name);
    if (l.dist != ScreenUI::kNoLabel) ScreenUI::ReleaseLabel(l.dist);
    l.name = l.dist = ScreenUI::kNoLabel;
}

void HideScreen() {
    for (ScreenUI::Line h : g_lines) ScreenUI::SetLineVisible(h, false);
    for (auto& kv : g_plabs) ReleaseLab(kv.second);
    g_plabs.clear();
}

void PutLabel(ScreenUI::Label& h, std::string& lastText, Col& lastCol, std::string const& text,
              Col const& c, float x, float y, float size) {
    if (h == ScreenUI::kNoLabel) {
        if (g_labelBudget <= 0) return;                  // the rest next frame
        --g_labelBudget;
        h = ScreenUI::AcquireLabel();
        if (h == ScreenUI::kNoLabel) return;
        // Bold, centred; wide enough that a long name is never cut.
        ScreenUI::StyleLabel(h, size, true, 460.f, size + 6.f);
        lastText.clear();
        lastCol = Col{ -1.f, -1.f, -1.f, -1.f };
    }
    if (text != lastText) { ScreenUI::SetText(h, text); lastText = text; }
    if (!Same(c, lastCol)) { ScreenUI::SetColor(h, c.r, c.g, c.b, c.a); lastCol = c; }
    ScreenUI::SetScreenPos(h, x, y);
}

// ===================================================================================== the ESP in the world
// IN VR THE 2D ESP NEVER REACHES THE HEADSET (owner, 2026-10-17: "en VR la ESP box marche pas", "pareil pour
// les ESP name"). Box, skeleton, names and distances are drawn on a flat screen from a projection of the
// desktop camera; a headset has no such screen. So in VR -- or on desktop with ESP/World3D -- they are drawn
// IN THE WORLD: the box is a frame of lines around the player, turned to face your eye; the skeleton is three
// 3D lines through the real bones (spine, arms, legs); the name and the distance float over the head on a
// world canvas of their own, facing you and scaled with the distance so they read the same size near or far.
// The lines are LineRenderers (Click TP's VR aim beam proved them in the headset), drawn on the ESP layer
// (your main camera only, like the capsules), over the walls when ESP/ThroughWalls is on.
bool XrOn() {
    static void* m = Il2::FindMethod(OBF("UnityEngine.XR.XRSettings"), OBF("get_isDeviceActive"), 0);
    void* r = m ? Il2::Invoke(m, nullptr, nullptr) : nullptr;
    return r && *(static_cast<unsigned char*>(r) + 0x10) != 0;
}

void Call1W(void* obj, void* method, void* arg) {
    if (!obj || !method) return;
    void* a[1] = { arg };
    Il2::Invoke(method, obj, a);
}

// The rotation whose forward points from the eye to p (a canvas is read looking along its +Z).
bool FaceFrom(float const eye[3], float const p[3], float q[4]) {
    float f[3] = { p[0] - eye[0], p[1] - eye[1], p[2] - eye[2] };
    float fl = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    if (fl < 1e-4f) return false;
    for (float& c : f) c /= fl;
    float up[3] = { 0.f, 1.f, 0.f };
    if (std::fabs(f[1]) > 0.98f) { up[1] = 0.f; up[2] = 1.f; }
    float x[3] = { up[1] * f[2] - up[2] * f[1], up[2] * f[0] - up[0] * f[2], up[0] * f[1] - up[1] * f[0] };
    float xl = std::sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
    for (float& c : x) c /= xl;
    float y[3] = { f[1] * x[2] - f[2] * x[1], f[2] * x[0] - f[0] * x[2], f[0] * x[1] - f[1] * x[0] };
    float m00 = x[0], m01 = y[0], m02 = f[0], m10 = x[1], m11 = y[1], m12 = f[1], m20 = x[2], m21 = y[2], m22 = f[2];
    float tr0 = m00 + m11 + m22;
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
    return true;
}

// One material for every line: GUI/Text Shader (vertex colour x white, its ZTest read from
// unity_GUIZTestMode, which is how UGUI itself draws over everything), late in the queue. The particle
// shader Click TP's beam uses is the fallback.
GcRef g_wMat;
int   g_wMatThrough = -1;
void* WorldLineMat(bool through) {
    void* mat = g_wMat.Get();
    if (!Unity::IsAlive(mat)) {
        mat = nullptr;
        g_wMatThrough = -1;
        static void* find = MethodWithParams(OBF("UnityEngine.Shader"), "Find", { "String" });
        static void* ctor = MethodWithParams(OBF("UnityEngine.Material"), OBF(".ctor"), { "Shader" });
        static void* hide = Il2::FindMethod(OBF("UnityEngine.Object"), OBF("set_hideFlags"), 1);
        static void* newObj = Il2::Export("il2cpp_object_new");
        void* matClass = Il2::FindClass(OBF("UnityEngine.Material"));
        if (!find || !ctor || !newObj || !matClass) return nullptr;
        void* shader = nullptr;
        for (char const* name : { "GUI/Text Shader", "Legacy Shaders/Particles/Alpha Blended" }) {
            void* fa[1] = { Il2::NewString(name) };
            shader = Il2::Invoke(find, nullptr, fa);
            if (Unity::IsAlive(shader)) break;
            shader = nullptr;
        }
        if (!shader) return nullptr;
        using NO = void* (*)(void*);
        mat = reinterpret_cast<NO>(newObj)(matClass);
        void* ca[1] = { shader };
        Il2::Invoke(ctor, mat, ca);
        if (!Unity::IsAlive(mat)) return nullptr;
        if (hide) { int flags = 61; Call1W(mat, hide, &flags); }                  // HideAndDontSave
        EnsureMatM();
        if (g_mat.setColor) { float w[4] = { 1.f, 1.f, 1.f, 1.f }; Call1W(mat, g_mat.setColor, w); }
        g_wMat.Set(mat);
        Log::Writef("Info", OBF("[ESP] 3D lines drawn with '%s'."), ShaderName(mat).c_str());
    }
    int t = through ? 1 : 0;
    if (t != g_wMatThrough) {
        g_wMatThrough = t;
        MatSetFloat(mat, "unity_GUIZTestMode", through ? 8.f : 4.f);        // Always / LessEqual
        MatSetQueue(mat, through ? 4000 : 3000);
    }
    return mat;
}

struct WLine {
    GcRef go, lr;
    int n = -1;
    bool loop = false, on = false;
    float w = -1.f;
    Col c0{ -1.f, -1.f, -1.f, -1.f }, c1{ -1.f, -1.f, -1.f, -1.f };
};
std::vector<WLine> g_wl;
size_t g_wlUsed = 0;
int    g_wlMade = 0;
std::unordered_map<int, GcRef> g_vecArrays;      // Vector3[] by length, reused every frame

struct LrM {
    void* count = nullptr, *setPositions = nullptr, *setPos = nullptr, *w0 = nullptr, *w1 = nullptr;
    void* c0 = nullptr, *c1 = nullptr, *world = nullptr, *loop = nullptr, *mat = nullptr, *shadows = nullptr, *receive = nullptr;
    bool ready = false;
};
LrM g_lr;
void EnsureLrM() {
    if (g_lr.ready) return;
    g_lr.ready = true;
    char const* k = OBF("UnityEngine.LineRenderer");
    g_lr.count = Il2::FindMethod(k, OBF("set_positionCount"), 1);
    g_lr.setPositions = MethodWithParams(k, OBF("SetPositions"), { "Vector3[]" });
    g_lr.setPos = Il2::FindMethod(k, OBF("SetPosition"), 2);
    g_lr.w0 = Il2::FindMethod(k, OBF("set_startWidth"), 1);
    g_lr.w1 = Il2::FindMethod(k, OBF("set_endWidth"), 1);
    g_lr.c0 = Il2::FindMethod(k, OBF("set_startColor"), 1);
    g_lr.c1 = Il2::FindMethod(k, OBF("set_endColor"), 1);
    g_lr.world = Il2::FindMethod(k, OBF("set_useWorldSpace"), 1);
    g_lr.loop = Il2::FindMethod(k, OBF("set_loop"), 1);
    g_lr.mat = Il2::FindMethod(OBF("UnityEngine.Renderer"), OBF("set_sharedMaterial"), 1);
    g_lr.shadows = Il2::FindMethod(OBF("UnityEngine.Renderer"), OBF("set_shadowCastingMode"), 1);
    g_lr.receive = Il2::FindMethod(OBF("UnityEngine.Renderer"), OBF("set_receiveShadows"), 1);
}

WLine* AcquireWLine(bool through) {
    if (g_wlUsed < g_wl.size()) {
        WLine& l = g_wl[g_wlUsed];
        if (Unity::IsAlive(l.lr.Get())) { ++g_wlUsed; return &l; }
        g_wl.erase(g_wl.begin() + static_cast<std::ptrdiff_t>(g_wlUsed));   // a world change took it
    }
    if (g_wlMade >= 24) return nullptr;                                    // the rest next frame
    EnsureLrM();
    void* mat = WorldLineMat(through);
    if (!g_lr.count || !g_lr.mat || !mat) return nullptr;
    void* go = NewGameObject("VA_EspWorldLine");
    if (!go) return nullptr;
    SetLayer(go, kEspLayer);
    void* lr = Unity::AddComponent(go, OBF("UnityEngine.LineRenderer"));
    if (!lr) { Unity::Destroy(go); return nullptr; }
    bool yes = true, no = false;
    int off = 0;
    Call1W(lr, g_lr.world, &yes);
    Call1W(lr, g_lr.shadows, &off);
    Call1W(lr, g_lr.receive, &no);
    Call1W(lr, g_lr.mat, mat);
    ++g_wlMade;
    WLine l;
    l.go.Set(go);
    l.lr.Set(lr);
    l.on = true;
    g_wl.insert(g_wl.begin() + static_cast<std::ptrdiff_t>(g_wlUsed), std::move(l));
    return &g_wl[g_wlUsed++];
}

void* VecArray(int n) {
    auto it = g_vecArrays.find(n);
    if (it != g_vecArrays.end() && it->second.Get()) return it->second.Get();
    static void* arrNew = Il2::Export("il2cpp_array_new");
    void* vec = Il2::FindClass(OBF("UnityEngine.Vector3"));
    if (!arrNew || !vec) return nullptr;
    using AN = void* (*)(void*, uintptr_t);
    void* arr = reinterpret_cast<AN>(arrNew)(vec, static_cast<uintptr_t>(n));
    if (!arr) return nullptr;
    g_vecArrays[n].Set(arr);
    return arr;
}

// A polyline in the world: n points (xyz), its width, a colour from the first point to the last.
void WorldLine(bool through, float const* pts, int n, float width, Col const& c0, Col const& c1, bool loop) {
    if (n < 2) return;
    WLine* l = AcquireWLine(through);
    if (!l) return;
    void* lr = l->lr.Get();
    if (n != l->n) { Call1W(lr, g_lr.count, &n); l->n = n; }
    if (loop != l->loop) { bool b = loop; Call1W(lr, g_lr.loop, &b); l->loop = loop; }
    void* arr = g_lr.setPositions ? VecArray(n) : nullptr;
    if (arr) {
        std::memcpy(static_cast<char*>(arr) + 0x20, pts, sizeof(float) * 3 * static_cast<size_t>(n));
        Call1W(lr, g_lr.setPositions, arr);
    } else if (g_lr.setPos) {
        for (int i = 0; i < n; ++i) {
            float p[3] = { pts[i * 3], pts[i * 3 + 1], pts[i * 3 + 2] };
            void* a[2] = { &i, p };
            Il2::Invoke(g_lr.setPos, lr, a);
        }
    }
    if (std::fabs(width - l->w) > l->w * 0.08f) {
        Call1W(lr, g_lr.w0, &width);
        Call1W(lr, g_lr.w1, &width);
        l->w = width;
    }
    if (!Same(c0, l->c0)) { float c[4] = { c0.r, c0.g, c0.b, c0.a }; Call1W(lr, g_lr.c0, c); l->c0 = c0; }
    if (!Same(c1, l->c1)) { float c[4] = { c1.r, c1.g, c1.b, c1.a }; Call1W(lr, g_lr.c1, c); l->c1 = c1; }
    if (!l->on) { Unity::SetActive(l->go.Get(), true); l->on = true; }
}

// The name and the distance over one player's head: a world canvas of its own with one TMP text.
struct WLab {
    GcRef go, tmp;
    std::string text;
    Col col{ -1.f, -1.f, -1.f, -1.f };
    bool seen = false, on = false;
    double lastSeen = 0.0;
};
std::unordered_map<void*, WLab> g_wlabs;
int g_wLabBudget = 0;

bool WLabMake(WLab& l, bool through) {
    if (g_wLabBudget <= 0) return false;
    --g_wLabBudget;
    static void* setMode = Il2::FindMethod(OBF("UnityEngine.Canvas"), OBF("set_renderMode"), 1);
    EnsureMatM();
    if (!Ui::EnsureFont(Unity::Find("UserInterface"))) return false;
    void* go = Ui::NewRect("VA_EspWorldName", nullptr);
    if (!go) return false;
    void* canvas = Unity::AddComponent(go, OBF("UnityEngine.Canvas"));
    if (!canvas) { Unity::Destroy(go); return false; }
    int world = 2;                                                         // RenderMode.WorldSpace
    Call1W(canvas, setMode, &world);
    Ui::SetSize(Ui::RectOf(go), 900.f, 180.f);
    void* tmp = Ui::Text(Unity::Transform(go), "VA_Name", 60.f, 1026 /* Bottom (centre) */, true);
    if (!tmp) { Unity::Destroy(go); return false; }
    Ui::Stretch(Ui::RectOf(Unity::GameObjectOf(tmp)), 0.f);
    SetLayer(go, kEspLayer);
    SetLayer(Unity::GameObjectOf(tmp), kEspLayer);
    // OVER THE WALLS like the lines: the text's own material copy, told to skip the depth test.
    if (through)
        if (void* fm = ChainMethod(tmp, OBF("get_fontMaterial"), 0))
            if (void* inst = Il2::Invoke(fm, tmp, nullptr); Unity::IsAlive(inst)) {
                MatSetFloat(inst, "unity_GUIZTestMode", 8.f);
                MatSetQueue(inst, 4000);
            }
    l.go.Set(go);
    l.tmp.Set(tmp);
    l.text.clear();
    l.col = Col{ -1.f, -1.f, -1.f, -1.f };
    l.on = true;
    return true;
}

void WLabPlace(WLab& l, std::string const& text, Col const& col, float const at[3], float const eye[3], float dist) {
    void* tmp = l.tmp.Get();
    void* go = l.go.Get();
    if (!Unity::IsAlive(tmp) || !Unity::IsAlive(go)) return;
    if (text != l.text) { Ui::SetText(tmp, text); l.text = text; }
    if (!Same(col, l.col)) { Ui::SetColor(tmp, { col.r, col.g, col.b, col.a }); l.col = col; }
    static void* setRot = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_rotation"), 1);
    static void* setScale = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localScale"), 1);
    void* tr = Unity::Transform(go);
    Unity::SetPosition(tr, at);
    float q[4];
    if (setRot && FaceFrom(eye, at, q)) Call1W(tr, setRot, q);
    float s = std::max(1.f, dist) * 0.00042f;                             // 60-unit text: ~0.025 x distance tall
    float sc[3] = { s, s, s };
    Call1W(tr, setScale, sc);
    if (!l.on) { Unity::SetActive(go, true); l.on = true; }
}

bool g_worldWas = false;

void WorldHide() {
    for (auto& l : g_wl)
        if (l.on) { if (void* go = l.go.Get(); Unity::IsAlive(go)) Unity::SetActive(go, false); l.on = false; }
    for (auto& kv : g_wlabs)
        if (kv.second.on) { if (void* go = kv.second.go.Get(); Unity::IsAlive(go)) Unity::SetActive(go, false); kv.second.on = false; }
}

void WorldClear() {
    for (auto& l : g_wl) if (void* go = l.go.Get(); Unity::IsAlive(go)) Unity::Destroy(go);
    for (auto& kv : g_wlabs) if (void* go = kv.second.go.Get(); Unity::IsAlive(go)) Unity::Destroy(go);
    g_wl.clear();
    g_wlabs.clear();
    g_wlUsed = 0;
    g_wMatThrough = -1;
}

// Unity's camera at the eye (the headset's centre eye in VR).
bool EyePos(float out[3]) {
    static void* camMain = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_main"), 0);
    void* cam = camMain ? Il2::Invoke(camMain, nullptr, nullptr) : nullptr;
    return Unity::IsAlive(cam) && Unity::GetPosition(CompTransform(cam), out);
}

void DrawWorld(EspModule& m) {
    float eye[3];
    if (!EyePos(eye)) { WorldHide(); return; }
    double t0 = Ms();
    bool through = m.m_throughWalls;
    g_rigBudget = 2;
    g_wLabBudget = 4;
    g_wlUsed = 0;
    g_wlMade = 0;

    RefreshRoster(false);
    void* local = Player::LocalApi();
    auto apis = Player::AllApis();
    struct Near { void* api; float d; float feet[3]; };
    std::vector<Near> near_;
    near_.reserve(apis.size());
    for (void* api : apis) {
        if (api == local) continue;
        Player::Vec3 p = Player::Position(api);
        float dx = p.x - eye[0], dy = p.y - eye[1], dz = p.z - eye[2];
        float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (m.m_maxDistance > 0.f && d > m.m_maxDistance) continue;
        near_.push_back({ api, d, { p.x, p.y, p.z } });
    }
    std::sort(near_.begin(), near_.end(), [](Near const& a, Near const& b) { return a.d < b.d; });
    if (near_.size() > static_cast<size_t>(kEspCap)) near_.resize(static_cast<size_t>(kEspCap));
    for (auto& kv : g_wlabs) kv.second.seen = false;

    for (auto const& n : near_) {
        float const* feet = n.feet;
        Rig& rig = g_rigs[n.api];
        ResolveRig(n.api, rig);
        float head[3] = { feet[0], feet[1] + 1.7f, feet[2] };
        if (void* ht = rig.bones[0].Get(); Unity::IsAlive(ht)) {
            float p[3];
            if (Unity::GetPosition(ht, p) && !(p[0] == 0.f && p[1] == 0.f && p[2] == 0.f)) {
                float dx = p[0] - feet[0], dy = p[1] - feet[1], dz = p[2] - feet[2];
                if (dx * dx + dy * dy + dz * dz < 9.f && dy > 0.2f) { head[0] = p[0]; head[1] = p[1]; head[2] = p[2]; }
            }
        }
        Who const* who = WhoOf(n.api);
        Col col = ScreenColour(who);
        bool rainbow = RainbowFor(who);
        double base = rainbow ? RainbowBase() : 0.0;
        // A line about 0.15 degrees wide at any distance, within sane bounds.
        float width = std::clamp(n.d * 0.0026f, 0.006f, 0.08f);

        // THE BOX: a rectangle standing at the player, its plane square to your line of sight.
        float bottom = feet[1] - 0.05f, top = head[1] + 0.22f;
        float h = std::max(0.4f, top - bottom), halfW = h * 0.25f;
        float cx = (feet[0] + head[0]) * 0.5f, cz = (feet[2] + head[2]) * 0.5f;
        float fx = cx - eye[0], fz = cz - eye[2];
        float fl = std::sqrt(fx * fx + fz * fz);
        float rx = fl > 1e-3f ? fz / fl : 1.f, rz = fl > 1e-3f ? -fx / fl : 0.f;   // right, square to the view
        if (m.m_screen) {
            float pts[12] = {
                cx - rx * halfW, top,    cz - rz * halfW,
                cx + rx * halfW, top,    cz + rz * halfW,
                cx + rx * halfW, bottom, cz + rz * halfW,
                cx - rx * halfW, bottom, cz - rz * halfW,
            };
            WorldLine(through, pts, 4, width, rainbow ? HueCol(base) : col, rainbow ? HueCol(base + 0.5) : col, true);
        }

        // THE SKELETON: spine, arms and legs, each one line through the real bones; a missing bone cuts
        // its chain in two rather than drawing to nowhere.
        if (m.m_skeleton && Unity::IsAlive(rig.animator.Get())) {
            RefreshBones(rig, feet);
            static int const kChains[3][7] = { { 0, 1, 2, 3, 4, -1, -1 }, { 7, 6, 5, 1, 8, 9, 10 }, { 13, 12, 11, 4, 14, 15, 16 } };
            int ci = 0;
            for (auto const& chain : kChains) {
                float pts[21];
                int k = 0;
                auto flush = [&]() {
                    if (k >= 2) {
                        double hh = base - ci / 3.0;
                        WorldLine(through, pts, k, width * 0.8f, rainbow ? HueCol(hh) : col, rainbow ? HueCol(hh - 0.3) : col, false);
                    }
                    k = 0;
                };
                for (int b : chain) {
                    if (b < 0) break;
                    if (!rig.ok[b]) { flush(); continue; }
                    pts[k * 3] = rig.w[b][0]; pts[k * 3 + 1] = rig.w[b][1]; pts[k * 3 + 2] = rig.w[b][2];
                    ++k;
                }
                flush();
                ++ci;
            }
        }

        // THE NAME AND THE DISTANCE over the head, one floating label.
        if (m.m_names || m.m_distances) {
            WLab& lab = g_wlabs[n.api];
            lab.seen = true;
            lab.lastSeen = Now();
            if (!Unity::IsAlive(lab.go.Get()) && !WLabMake(lab, through)) continue;
            std::string nm = (who && !who->name.empty()) ? who->name : std::string("?");
            std::string dt = std::to_string(static_cast<int>(std::lround(n.d))) + " m";
            double hq = std::floor(base * 40.0) / 40.0;
            std::string text;
            if (m.m_names) text = rainbow ? RainbowText(nm, hq) : nm;
            if (m.m_distances) {
                std::string d2 = rainbow ? RainbowText(dt, hq + 0.5) : dt;
                text += (text.empty() ? "" : "\n") + std::string("<size=75%>") + d2 + "</size>";
            }
            float at[3] = { head[0], top + 0.04f + n.d * 0.004f, head[2] };
            WLabPlace(lab, text, rainbow ? Col{ 1.f, 1.f, 1.f, 1.f } : col, at, eye, n.d);
        }
    }

    // Whatever this frame did not use goes dark; a label unseen for 5 s is destroyed.
    for (size_t i = g_wlUsed; i < g_wl.size(); ++i)
        if (g_wl[i].on) { if (void* go = g_wl[i].go.Get(); Unity::IsAlive(go)) Unity::SetActive(go, false); g_wl[i].on = false; }
    double now = Now();
    for (auto it = g_wlabs.begin(); it != g_wlabs.end();) {
        WLab& l = it->second;
        if (l.seen) { ++it; continue; }
        if (l.on) { if (void* go = l.go.Get(); Unity::IsAlive(go)) Unity::SetActive(go, false); l.on = false; }
        if (now - l.lastSeen < 5.0 && now >= l.lastSeen) { ++it; continue; }
        if (void* go = l.go.Get(); Unity::IsAlive(go)) Unity::Destroy(go);
        it = g_wlabs.erase(it);
    }
    SlowLog(Ms() - t0, 6.0, "the 3D ESP");
    static size_t saidN = static_cast<size_t>(-1);
    static double saidAt = -100.0;
    if (near_.size() != saidN && (Now() - saidAt > 5.0 || saidN == static_cast<size_t>(-1))) {
        saidN = near_.size();
        saidAt = Now();
        Log::Writef("Info", OBF("[ESP] 3D (%s): %zu player(s), %zu line(s), %zu label(s)."),
                    XrOn() ? "VR" : "ESP/World3D", near_.size(), g_wlUsed, g_wlabs.size());
    }
}


void DrawScreen(EspModule& m) {
    // FOUR INDEPENDENT TYPES: box, skeleton, names, distances. Any one of them on draws just itself.
    // (A Legendary's capsule is the 3D one, its flow painted into the mesh -- nothing of it is 2D.)
    bool any2d = m.m_screen || m.m_skeleton || m.m_names || m.m_distances;
    if (!any2d) {
        if (!g_plabs.empty() || g_lineUsed) { HideScreen(); g_lineUsed = 0; }
        if (g_worldWas) { WorldHide(); g_worldWas = false; }
        Idle("ESP/Enabled");
        return;
    }
    // IN VR (or with ESP/World3D) the same four ESPs are drawn in the world: a flat overlay never reaches
    // a headset. See DrawWorld.
    if (XrOn() || m.m_world3d) {
        if (!g_plabs.empty() || g_lineUsed) { HideScreen(); g_lineUsed = 0; }
        g_worldWas = true;
        DrawWorld(m);
        Ok("ESP/Enabled", XrOn() ? "on -- drawn in the world (VR)" : "on -- drawn in the world (ESP/World3D)");
        return;
    }
    if (g_worldWas) { WorldHide(); g_worldWas = false; }
    if (!ScreenUI::Ready()) { Broken("ESP/Enabled", "on, but VRChat's HUD is not there yet (not in a world)"); return; }
    static int saidPhase = -1;
    int phase = Engine::LateTicking() ? 1 : 0;
    if (phase != saidPhase) {
        saidPhase = phase;
        Log::Writef("Info", OBF("[ESP] 2D overlay drawing in the %s."), phase ? "late phase (after the camera moved)"
                                                                      : "main tick (the late phase is not ticking)");
    }
    if (ScreenUI::Generation() != g_uiGen) {             // the HUD was rebuilt: our handles are stale
        g_uiGen = ScreenUI::Generation();
        g_lines.clear();
        g_plabs.clear();
        g_lineUsed = 0;
    }
    Frame f;
    if (!BuildFrame(f)) { HideScreen(); g_lineUsed = 0; return; }
    double t0 = Ms();
    g_rigBudget = 2;
    g_labelBudget = 6;

    RefreshRoster(false);
    void* local = Player::LocalApi();
    auto apis = Player::AllApis();

    // NEAREST-N, inside the distance cap. Projection, bones and drawing are bounded by count so a
    // full instance cannot freeze the frame; anyone past the cap is distant clutter.
    struct Near { void* api; float d; float feet[3]; };
    std::vector<Near> near_;
    near_.reserve(apis.size());
    for (void* api : apis) {
        if (api == local) continue;
        Player::Vec3 p = Player::Position(api);
        float dx = p.x - f.cam[0], dy = p.y - f.cam[1], dz = p.z - f.cam[2];
        float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (m.m_maxDistance > 0.f && d > m.m_maxDistance) continue;
        near_.push_back({ api, d, { p.x, p.y, p.z } });
    }
    std::sort(near_.begin(), near_.end(), [](Near const& a, Near const& b) { return a.d < b.d; });
    if (near_.size() > static_cast<size_t>(kEspCap)) near_.resize(static_cast<size_t>(kEspCap));

    g_lineUsed = 0;
    g_lineMadeThisFrame = 0;
    for (auto& kv : g_plabs) kv.second.seen = false;
    int drawn = 0;

    for (auto const& n : near_) {
        float const* feet = n.feet;
        // A person-sized box at the feet: if none of it is in view, skip the player entirely.
        if (!AabbVisible(f, feet[0], feet[1] + 1.f, feet[2], 0.6f, 1.2f, 0.6f)) continue;

        Rig& rig = g_rigs[n.api];
        ResolveRig(n.api, rig);
        // THE HEAD MUST BELONG TO THE BODY. A hidden, blocked or fallback avatar can leave its head
        // bone metres from the player (or a broken rig puts it anywhere): taken as is, the box became
        // a screen-sized slash, and since 3.9.413 the player was dropped instead -- some players had
        // their ESP, others none. A head more than 3 m from the feet, or not above them, is ignored
        // and the standard height is used.
        float head[3] = { feet[0], feet[1] + 1.7f, feet[2] };
        if (void* ht = rig.bones[0].Get(); Unity::IsAlive(ht)) {
            float p[3];
            if (Unity::GetPosition(ht, p) && !(p[0] == 0.f && p[1] == 0.f && p[2] == 0.f)) {
                float dx = p[0] - feet[0], dy = p[1] - feet[1], dz = p[2] - feet[2];
                if (dx * dx + dy * dy + dz * dz < 9.f && dy > 0.2f) { head[0] = p[0]; head[1] = p[1]; head[2] = p[2]; }
            }
        }

        float fx, feetY, hx, headY;
        bool fOk = Project(f, feet[0], feet[1], feet[2], fx, feetY);
        bool hOk = Project(f, head[0], head[1], head[2], hx, headY);
        if (!fOk && !hOk) continue;                       // fully behind the camera
        if (!fOk) { fx = hx; feetY = headY; }
        if (!hOk) { hx = fx; headY = feetY; }
        float top = (std::min)(feetY, headY);
        float h = std::fabs(feetY - headY);
        // Someone standing in your face is bigger than the screen: nothing to frame, only noise.
        if (h > f.H * 1.6f || std::fabs(fx - hx) > f.W) continue;
        if (h < 20.f) h = 20.f;
        float w = h * 0.5f;
        float cx = (fx + hx) * 0.5f;
        float bx = cx - w * 0.5f, by = top, bxMax = bx + w, byMax = top + h;

        Who const* who = WhoOf(n.api);
        Col col = ScreenColour(who);
        bool rainbow = RainbowFor(who);
        double base = rainbow ? RainbowBase() : 0.0;

        // BOX = a rectangle, outline thickness 2, each edge inside the box like GUI.DrawTexture did.
        // A Legendary's box is a gradient that runs around its edge: 6 steps per side, the hue
        // advancing along the perimeter and flowing with the clock.
        if (m.m_screen) {
            float t = 2.f;
            float ex[4][4] = {
                { bx, by + t * 0.5f, bxMax, by + t * 0.5f },               // top, left to right
                { bxMax - t * 0.5f, by, bxMax - t * 0.5f, byMax },         // right, top to bottom
                { bxMax, byMax - t * 0.5f, bx, byMax - t * 0.5f },         // bottom, right to left
                { bx + t * 0.5f, byMax, bx + t * 0.5f, by },               // left, bottom to top
            };
            if (!rainbow) {
                for (auto const& e : ex) Seg(f, e[0], e[1], e[2], e[3], t, col);
            } else {
                constexpr int kSteps = 6;
                for (int s = 0; s < 4; ++s)
                    for (int k = 0; k < kSteps; ++k) {
                        float a0 = static_cast<float>(k) / kSteps, a1 = static_cast<float>(k + 1) / kSteps;
                        auto const& e = ex[s];
                        Seg(f, e[0] + (e[2] - e[0]) * a0, e[1] + (e[3] - e[1]) * a0,
                               e[0] + (e[2] - e[0]) * a1, e[1] + (e[3] - e[1]) * a1, t,
                            HueCol(base - (s * kSteps + k) / static_cast<double>(4 * kSteps)));
                    }
            }
        }

        // SKELETON: bone-to-bone lines that follow the real pose (humanoid rigs only). A segment
        // longer than a third of the screen is a bad projection, not a bone, and is skipped. A
        // Legendary's bones each take a step of the spectrum.
        if (m.m_skeleton && Unity::IsAlive(rig.animator.Get())) {
            RefreshBones(rig, feet);
            float px[17], py[17];
            bool pk[17];
            for (int i = 0; i < 17; ++i)
                pk[i] = rig.ok[i] && Project(f, rig.w[i][0], rig.w[i][1], rig.w[i][2], px[i], py[i]);
            float maxSeg = f.H * 0.33f;
            int si = 0;
            for (auto const& s : kSeg) {
                int a = s[0], b = s[1];
                double h = base - (si++) / 16.0;
                if (!pk[a] || !pk[b]) continue;
                float dx = px[b] - px[a], dy = py[b] - py[a];
                if (dx * dx + dy * dy > maxSeg * maxSeg) continue;
                Seg(f, px[a], py[a], px[b], py[b], 2.f, rainbow ? HueCol(h) : col);
            }
        }

        // Name above the box, distance below, in the same colour; a Legendary's letter by letter
        // along the spectrum (the hue is stepped so the text is not rebuilt every frame).
        PLab& lab = g_plabs[n.api];
        lab.seen = true;
        lab.lastSeen = Now();
        if (lab.hidden) {
            lab.hidden = false;
            if (lab.name != ScreenUI::kNoLabel) ScreenUI::SetVisible(lab.name, true);
            if (lab.dist != ScreenUI::kNoLabel) ScreenUI::SetVisible(lab.dist, true);
        }
        double hq = std::floor(base * 40.0) / 40.0;
        Col white{ 1.f, 1.f, 1.f, 1.f };
        float nameY = f.H - (by - kNameSize * 0.5f - 4.f), distY = f.H - (byMax + kDistSize * 0.5f + 4.f);
        if (m.m_names) {
            std::string nm = (who && !who->name.empty()) ? who->name : std::string("?");
            if (rainbow) PutLabel(lab.name, lab.nameText, lab.nameCol, RainbowText(nm, hq), white, cx, nameY, kNameSize);
            else PutLabel(lab.name, lab.nameText, lab.nameCol, nm, col, cx, nameY, kNameSize);
        } else if (lab.name != ScreenUI::kNoLabel) { ScreenUI::ReleaseLabel(lab.name); lab.name = ScreenUI::kNoLabel; }
        if (m.m_distances) {
            std::string dt = std::to_string(static_cast<int>(std::lround(n.d))) + "m";
            if (rainbow) PutLabel(lab.dist, lab.distText, lab.distCol, RainbowText(dt, hq + 0.5), white, cx, distY, kDistSize);
            else PutLabel(lab.dist, lab.distText, lab.distCol, dt, col, cx, distY, kDistSize);
        } else if (lab.dist != ScreenUI::kNoLabel) { ScreenUI::ReleaseLabel(lab.dist); lab.dist = ScreenUI::kNoLabel; }
        ++drawn;
    }

    // Whatever this frame did not use goes dark.
    for (size_t i = g_lineUsed; i < g_lines.size(); ++i) ScreenUI::SetLineVisible(g_lines[i], false);
    double nowLab = Now();
    for (auto it = g_plabs.begin(); it != g_plabs.end();) {
        PLab& l = it->second;
        if (l.seen) { ++it; continue; }
        if (nowLab - l.lastSeen < 5.0 && nowLab >= l.lastSeen) {
            if (!l.hidden) {
                l.hidden = true;
                if (l.name != ScreenUI::kNoLabel) ScreenUI::SetVisible(l.name, false);
                if (l.dist != ScreenUI::kNoLabel) ScreenUI::SetVisible(l.dist, false);
            }
            ++it;
            continue;
        }
        ReleaseLab(l);
        it = g_plabs.erase(it);
    }
    // Rigs of players who left, every two seconds.
    double now = Now();
    if (now >= g_nextRigPrune || now < g_nextRigPrune - 5.0) {
        g_nextRigPrune = now + 2.0;
        std::unordered_set<void*> live(apis.begin(), apis.end());
        for (auto it = g_rigs.begin(); it != g_rigs.end();)
            it = live.count(it->first) ? std::next(it) : g_rigs.erase(it);
    }
    SlowLog(Ms() - t0, 6.0, "the 2D screen ESP");
    static int saidDrawn = -1;
    static double saidAt = -100.0;
    if (drawn != saidDrawn && (Now() - saidAt > 5.0 || saidDrawn < 0)) {
        saidDrawn = drawn;
        saidAt = Now();
        Log::Writef("Info", OBF("[ESP] 2D: %zu player(s) near, %d drawn, %zu line(s), %zu label set(s)."),
                    near_.size(), drawn, g_lineUsed, g_plabs.size());
    }
    Ok("ESP/Enabled", drawn == 0 ? "on -- nobody in view" : "on -- " + std::to_string(drawn) + " player(s) drawn");
}

} // namespace

// ===================================================================================== module
EspModule::EspModule()
    : Module("ESP", "every ESP: screen box and skeleton, avatar glow, capsules, portals, pickups, nameplates")
{
    g_mod = this;
    // NO MASTER SWITCH. Every ESP type below is its own toggle; a master on top of them was a ninth
    // switch that silently blanked the other eight while they all still read ON (owner: "pas des
    // vrais toggles individuels"). The module itself is built in: always on, never offered.
    m_enabled = true;
    m_locked = true;

    // Every type is its own switch; none needs another on to draw.
    Config::Bool("ESP", "Enabled",
                 "Box ESP: a 2D box around each remote player, in their trust-rank colour (the rainbow for "
                 "Archive Legendary). Independent toggle.", &m_screen);
    Config::Bool("ESP", "Skeleton",
                 "Skeleton ESP: bone-to-bone lines over each player (humanoid avatars only). Independent toggle.",
                 &m_skeleton);
    Config::Bool("ESP", "Names", "Name ESP: each player's display name on screen. Independent toggle.", &m_names);
    Config::Bool("ESP", "Distances", "Distance ESP: how far each player is, in metres. Independent toggle.",
                 &m_distances);
    Config::Bool("ESP", "Capsule",
                 "The 3D capsule body around each player: a see-through shell that glows along its outline in their trust colour, the flowing rainbow shell on Legendary / Admin. Independent toggle.", &m_capsule);
    Config::Bool("ESP", "CapsuleEdge",
                 "The outline round each capsule (HighlightsFX), in the player's colour. Independent of the capsule body.", &m_capsuleEdge);
    Config::Float("ESP", "CapsuleFill",
                  "How bright the capsule shell is (its floor keeps it visible; above 0.25 it gets stronger).",
                  &m_capsuleFill, 0.f, 0.6f);
    Config::Float("ESP", "GlowWidth",
                  "How wide the glow around outlines and capsules spreads (VRChat's own grab glow is 3).",
                  &m_glowWidth, 1.f, 12.f);
    Config::Int("ESP", "GlowPasses", "How many blur passes the glow gets: more is softer and fuller (VRChat's own: 2).",
                &m_glowPasses, 1, 6);
    Config::Float("ESP", "GlowIntensity", "How bright every ESP glow is (1 = the colour as is).",
                  &m_glowIntensity, 0.5f, 4.f);
    Config::Bool("ESP", "Highlight",
                 "Glow along the outline of each player's actual avatar mesh, in their trust colour. "
                 "Independent toggle.", &m_highlight);
    Config::Bool("ESP", "Portals",
                 "Glow on every open portal in the world. Independent toggle; no label is drawn.", &m_portals);
    Config::Bool("ESP", "Items",
                 "Glow on every grabbable pickup in the world. Independent toggle; no label is drawn.", &m_items);
    Config::Bool("ESP", "ThroughWalls",
                 "Player capsules are drawn over the world so walls never hide them. Off: capsules sit in the "
                 "scene and occlude each other, which keeps colours separate in a crowd. Also the 3D box, skeleton "
                 "and names of ESP/World3D (and of VR).",
                 &m_throughWalls);
    Config::Bool("ESP", "World3D",
                 "Draw the box, skeleton, names and distances in the world as 3D objects instead of on the screen. "
                 "Always so in VR, where a screen overlay never reaches the headset.",
                 &m_world3d);
    Config::Bool("ESP", "HideFromCamera",
                 "Keep the ESP out of your own camera, stream and mirrors: the player capsules are drawn by your "
                 "view only, and the glow effect is switched off on every other camera. The 2D screen box never "
                 "enters a camera anyway.", &m_hideFromCam);
    Config::Float("ESP", "MaxDistance",
                  "How far away a player still gets a 2D box or a capsule, in metres. 0 = unlimited.",
                  &m_maxDistance, 0.f, 1000.f);
    // ESP/NameplateEsp is withdrawn (see NameplateUpdate): no setting, no card.
    Config::Int("ESP", "PlayerColorIndex",
                "Player colour for every ESP: 0 = trust rank (default), 1 = Cyan, 2 = Neon Green, 3 = Gold Yellow, "
                "4 = Vibrant Orange, 5 = Ruby Red, 6 = Hot Pink, 7 = Purple, 8 = Ice White. Archive Legendary "
                "members are always the rainbow.", &m_playerColor, 0, 8);
    Config::Int("ESP", "ItemColorIndex",
                "Pickup glow colour: 0 = Gold, 1 = Cyan, 2 = Lime Green, 3 = Hot Pink, 4 = Violet, 5 = Pure White, "
                "6 = Crimson.", &m_itemColor, 0, 6);
    Config::Int("ESP", "PortalColorIndex",
                "Portal glow colour: 0 = Purple, 1 = Magenta, 2 = Cyan, 3 = Emerald, 4 = Sun Gold, 5 = Sky Blue, "
                "6 = Crimson.", &m_portalColor, 0, 6);
    Config::Bool("ESP", "LegendaryRainbow",
                 "Draw anyone holding the Archive Legendary rank with the cycling rainbow, in every ESP. The rank "
                 "is granted and revoked by the tag system itself, so the rainbow follows it.", &m_legendary);
    Config::Text("ESP", "RainbowUsers",
                 "Comma-separated usr_ ids drawn with a cycling rainbow instead of a trust colour.", &m_rainbowUsers);
    Config::Float("ESP", "RainbowSpeed", "How fast the rainbow cycles, in full loops per second.",
                  &m_rainbowSpeed, 0.05f, 3.f);

    // THE HEALTH LINE under each switch in the client's ESP page.
    Actions::RegisterState([](std::string& out, void*) {
        if (g_health.empty()) return;
        out += ",\"health\":{";
        bool first = true;
        for (auto const& [id, h] : g_health) {
            if (!first) out += ',';
            first = false;
            out += Json::Str(id) + ":{\"s\":" + Json::Str(h.state) + ",\"t\":" + Json::Str(h.text) + "}";
        }
        out += "}";
    }, this);
}

void EspModule::OnUpdate() {
    // EVERY SWITCH SAYS WHEN IT FLIPS, so the journal shows what was actually on during a test.
    struct Sw { char const* name; bool const* v; bool last; };
    static Sw sw[] = {
        { "Box", &m_screen, false }, { "Skeleton", &m_skeleton, false }, { "Names", &m_names, false },
        { "Distances", &m_distances, false },
        { "Capsule", &m_capsule, false }, { "Highlight", &m_highlight, false }, { "Portals", &m_portals, false },
        { "Items", &m_items, false }, { "NameplateEsp", &m_nameplates, false }, { "HideFromCamera", &m_hideFromCam, false },
    };
    for (auto& w : sw)
        if (*w.v != w.last) { w.last = *w.v; Log::Writef("Info", OBF("[ESP] %s %s."), w.name, w.last ? "ON" : "OFF"); }

    // Capsules first: an un-light must reach the effect while it is still the one they were lit on.
    double t0 = Ms();
    CapsuleUpdate(*this);
    double t1 = Ms();
    HighlightUpdate(*this);
    double t2 = Ms();
    PaintRainbow();
    double t3 = Ms();
    bool anyGlow = m_capsule || m_highlight || m_portals || m_items;
    ApplyGlowLook(anyGlow);
    GuardTick(anyGlow && m_hideFromCam);
    double t4 = Ms();
    NameplateUpdate(*this);
    double t5 = Ms();
    Spend(PCaps, t1 - t0); Spend(PGlow, (t2 - t1) + (t4 - t3)); Spend(PRainbow, t3 - t2); Spend(PPlates, t5 - t4);
    SlowLog(t5 - t0, 25.0, "the ESP update");
    CostReport(anyGlow || m_nameplates || m_screen || m_skeleton || m_names || m_distances);
    // When the late phase is not ticking on this build, the overlay is drawn from here instead -- a
    // frame behind the camera beats nothing at all.
    if (!Engine::LateTicking()) { double s0 = Ms(); DrawScreen(*this); Spend(P2D, Ms() - s0); }
}

void EspModule::OnLateUpdate() {
    double s0 = Ms();
    DrawScreen(*this);
    Spend(P2D, Ms() - s0);
}

// MASTER OFF: everything any part drew, lit, built or changed is undone, this frame.
void EspModule::OnDisable() {
    ApplyGlowLook(false);
    HideScreen();
    g_lineUsed = 0;
    WorldClear();
    g_worldWas = false;
    CapClearAll();
    g_capWasOn = false;
    HighlightClearAll();
    g_wasPlayers = g_wasPortals = g_wasItems = false;
    GuardRestore();
    if (g_npLast) { NpApply(false); g_npLast = false; }
    for (char const* id : { "ESP/Enabled", "ESP/Highlight", "ESP/Portals", "ESP/Items", "ESP/Capsule", "ESP/NameplateEsp" })
        Idle(id);
    Log::Info(OBF("[ESP] off -- every glow, capsule, overlay and nameplate change undone."));
}

// THE F7 EXPLORER'S SELECTION OUTLINE (devgizmos.cpp): VRChat's own highlight effect, the one the ESP glows
// use, lit on a renderer the explorer chose. Each renderer remembers the effect instance it was lit on, so
// the un-light still reaches it after a world change replaced the effect.
namespace {
    std::unordered_map<void*, GcRef> g_extLit;
}

bool Glow::Light(void* renderer, float r, float g, float b, float a) {
    GcRef with;
    if (!Highlight(renderer, Col{ r, g, b, a }, &with)) return false;
    g_extLit[renderer] = std::move(with);
    return true;
}

void Glow::Unlight(void* renderer) {
    auto it = g_extLit.find(renderer);
    Unhighlight(renderer, it != g_extLit.end() ? it->second.Get() : nullptr);
    if (it != g_extLit.end()) g_extLit.erase(it);
}

}
