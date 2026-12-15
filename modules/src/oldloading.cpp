#include "oldloading.hpp"
#include "obf.hpp"
#include "audio.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "gcref.hpp"
#include "il2cpp.hpp"
#include "loadingvideo.hpp"
#include "log.hpp"
#include "panelskin.hpp"
#include "player.hpp"
#include "screenui.hpp"
#include "unity.hpp"
#include "world.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

// THE WARP TUNNEL, NATIVE.
//
// GodClient painted it into ImGui's foreground draw list on its render thread, which kept moving
// while the game thread stalled in a load. Here it is Unity UI on the game thread -- VRChat keeps
// rendering through its own loading screen, so the pump keeps ticking -- built from pieces that are
// moved, never redrawn:
//
//   background    a vertical gradient texture stretched over the screen
//   nebula        the six-disc wash, baked into one mipmapped texture
//   160 streaks   pooled RawImages turned once to their ray, then slid and stretched per frame
//   16 rings      a ring texture scaled per frame; a ring's line thickness grows far slower than its
//                 radius, so eight textures with ever thinner lines are swapped in as a ring grows
//   core          the six bloom discs baked into one texture, plus the hot point, both scaled
//   LOADING       TextMeshPro with per-letter colour and vertical offset tags (the shimmer wave)
//   progress bar  a track clipped by a RectMask2D and a gradient highlight sliding along it
//
// The canvas is DontDestroyOnLoad and every texture is HideAndDontSave, so a scene change takes
// nothing away from under it; each is still checked alive before use and rebuilt if it went.
namespace VRCA {

namespace {

constexpr int   kStars   = 160;
constexpr int   kRings   = 16;
constexpr int   kRingTex = 256;         // ring texture size
constexpr float kRingR   = 120.f;       // ring radius inside it
constexpr int   kVariants = 8;          // line widths, each 1/sqrt(2) of the last
constexpr float kWidest  = 5.5f;        // texture pixels, the first variant
constexpr int   kSorting = 32700;       // over every other overlay canvas
// The warp tunnel itself is switched off for good (owner): only the dancer is drawn, over VRChat's own
// loading screen, while the loading song plays. The tunnel code stays for reference.
constexpr bool  kTunnel  = false;

double Ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

// WHERE IT IS, for the journal. The first build crashed the game from inside Unity with nothing
// saying which call: every step of the first build and the first frames is now named before it runs,
// and a fault is caught here and reported with the step. After a fault the overlay is taken down for
// the session (the song still plays): a half-built canvas left on screen is what takes the game down.
char const* g_step = "idle";
bool        g_verbose = true;      // name every step until the first frame has fully run
bool        g_dead = false;        // a fault happened: no overlay this session
void Step(char const* s) {
    g_step = s;
    if (g_verbose) Log::Writef("Info", OBF("[OG Loading] step: %s"), s);
}

// ===================================================================================== il2cpp
template <typename T> T Unbox(void* boxed) {
    return boxed ? *reinterpret_cast<T*>(static_cast<char*>(boxed) + 0x10) : T{};
}

void* Sig(char const* cls, char const* name, std::initializer_list<char const*> params) {
    void* k = Il2::FindClass(cls);
    if (!k) return nullptr;
    void* it = nullptr;
    while (void* m = Il2::NextMethod(k, &it)) {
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

// A method on the object's REAL class chain (TMP overrides set_color), cached per (class, name).
void* On(void* obj, char const* name, int argc) {
    struct E { void* k; char const* n; int argc; void* m; };
    static std::vector<E> cache;
    void* k = obj ? Il2::ClassOfObject(obj) : nullptr;
    if (!k) return nullptr;
    for (auto const& e : cache)
        if (e.k == k && e.argc == argc && std::strcmp(e.n, name) == 0) return e.m;
    void* m = nullptr;
    for (void* c = k; c && !m; c = Il2::ClassParent(c)) m = Il2::FindMethodIn(c, name, argc);
    cache.push_back({ k, name, argc, m });
    return m;
}
void Set1(void* obj, char const* name, void* arg) {
    if (!obj) return;
    if (void* m = On(obj, name, 1)) { void* a[1] = { arg }; Il2::Invoke(m, obj, a); }
}
void SetB(void* o, char const* n, bool v)  { Set1(o, n, &v); }
void SetI(void* o, char const* n, int v)   { Set1(o, n, &v); }
void SetF(void* o, char const* n, float v) { Set1(o, n, &v); }

struct Tm {
    void* setLocalPos = nullptr, *setLocalRot = nullptr, *setLocalScale = nullptr;
    void* dontDestroy = nullptr, *objNew = nullptr;
    bool  ready = false;
};
Tm& T() {
    static Tm t;
    if (t.ready) return t;
    t.ready = true;
    t.setLocalPos   = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localPosition"), 1);
    t.setLocalRot   = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localRotation"), 1);
    t.setLocalScale = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localScale"), 1);
    t.dontDestroy   = Il2::FindMethod(OBF("UnityEngine.Object"), OBF("DontDestroyOnLoad"), 1);
    t.objNew        = Il2::Export("il2cpp_object_new");
    return t;
}
void* ObjNew(void* klass) {
    Tm& t = T();
    return (t.objNew && klass) ? reinterpret_cast<void* (*)(void*)>(t.objNew)(klass) : nullptr;
}
void Vec3(void* method, void* obj, float x, float y, float z) {
    if (!method || !obj) return;
    float v[3] = { x, y, z };
    void* a[1] = { v };
    Il2::Invoke(method, obj, a);
}

// ===================================================================================== colours
struct Col { float r = 1.f, g = 1.f, b = 1.f, a = 1.f; };
constexpr Col Hex(int hex, float a = 1.f) {
    return { ((hex >> 16) & 0xFF) / 255.f, ((hex >> 8) & 0xFF) / 255.f, (hex & 0xFF) / 255.f, a };
}
Col Mix(Col x, Col y, float t) {
    return { x.r + (y.r - x.r) * t, x.g + (y.g - x.g) * t, x.b + (y.b - x.b) * t, x.a + (y.a - x.a) * t };
}
Col Alpha(Col c, float a) { c.a = a; return c; }
bool Same(Col const& x, Col const& y) {
    return std::fabs(x.r - y.r) < 0.004f && std::fabs(x.g - y.g) < 0.004f &&
           std::fabs(x.b - y.b) < 0.004f && std::fabs(x.a - y.a) < 0.004f;
}
float SmoothStep(float t) { t = t < 0.f ? 0.f : (t > 1.f ? 1.f : t); return t * t * (3.f - 2.f * t); }

// GodClient's default theme: Ui::Accent() and Ui::Accent2().
constexpr Col kWhite   { 1.f, 1.f, 1.f, 1.f };
constexpr Col kAccent  = Hex(0x8B5CFF);
constexpr Col kAccent2 = Hex(0x5D7CFF);

// ===================================================================================== bitmaps
float Clamp01(float v) { return v < 0.f ? 0.f : (v > 1.f ? 1.f : v); }

struct Bitmap {
    int w = 0, h = 0;
    Col base;
    std::vector<float> px;      // straight RGBA, rows bottom-up
    Bitmap(int w_, int h_, Col base_) : w(w_), h(h_), base(base_), px(static_cast<size_t>(w_) * static_cast<size_t>(h_) * 4) {
        for (size_t i = 0; i < px.size(); i += 4) { px[i] = base.r; px[i + 1] = base.g; px[i + 2] = base.b; px[i + 3] = 0.f; }
    }
    void Over(int x, int y, Col c, float cover) {
        float sa = Clamp01(c.a * cover);
        if (sa <= 0.f) return;
        float* p = &px[(static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4];
        float keep = p[3] * (1.f - sa);
        float oa = sa + keep;
        p[0] = (c.r * sa + p[0] * keep) / oa;
        p[1] = (c.g * sa + p[1] * keep) / oa;
        p[2] = (c.b * sa + p[2] * keep) / oa;
        p[3] = oa;
    }
    void Put(int x, int y, Col c) {
        float* p = &px[(static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4];
        p[0] = c.r; p[1] = c.g; p[2] = c.b; p[3] = c.a;
    }
};

float Band(float d, float c, float w) {
    return Clamp01(std::min(d + 0.5f, c + w * 0.5f) - std::max(d - 0.5f, c - w * 0.5f));
}

void PaintDisc(Bitmap& b, float cx, float cy, float r, Col c) {
    for (int y = 0; y < b.h; ++y)
        for (int x = 0; x < b.w; ++x) {
            float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
            float cov = Clamp01(r - std::sqrt(dx * dx + dy * dy) + 0.5f);
            if (cov > 0.f) b.Over(x, y, c, cov);
        }
}

unsigned char Byte(float v) { return static_cast<unsigned char>(std::lround(Clamp01(v) * 255.f)); }

// The texture's bytes, with its whole mip chain when asked: each level a 2x2 average taken in
// premultiplied alpha (a straight average would bleed the transparent pixels' colour into the
// edges). A ring seen at a tenth of its size samples a level made for that size instead of
// sparkling.
std::vector<unsigned char> Bytes(Bitmap const& b, bool mips) {
    std::vector<unsigned char> out;
    out.reserve(b.px.size() * (mips ? 4 : 3) / 3);
    for (float v : b.px) out.push_back(Byte(v));
    if (!mips) return out;
    int w = b.w, h = b.h;
    std::vector<float> cur(b.px.size());
    for (size_t i = 0; i < b.px.size(); i += 4) {
        float a = b.px[i + 3];
        cur[i] = b.px[i] * a; cur[i + 1] = b.px[i + 1] * a; cur[i + 2] = b.px[i + 2] * a; cur[i + 3] = a;
    }
    while (w > 1 || h > 1) {
        int nw = std::max(1, w / 2), nh = std::max(1, h / 2);
        std::vector<float> nx(static_cast<size_t>(nw) * static_cast<size_t>(nh) * 4, 0.f);
        for (int y = 0; y < nh; ++y)
            for (int x = 0; x < nw; ++x) {
                float acc[4] = { 0.f, 0.f, 0.f, 0.f };
                for (int dy = 0; dy < 2; ++dy)
                    for (int dx = 0; dx < 2; ++dx) {
                        int sx = std::min(w - 1, x * 2 + dx), sy = std::min(h - 1, y * 2 + dy);
                        float const* s = &cur[(static_cast<size_t>(sy) * static_cast<size_t>(w) + static_cast<size_t>(sx)) * 4];
                        for (int k = 0; k < 4; ++k) acc[k] += s[k];
                    }
                float* d = &nx[(static_cast<size_t>(y) * static_cast<size_t>(nw) + static_cast<size_t>(x)) * 4];
                for (int k = 0; k < 4; ++k) d[k] = acc[k] * 0.25f;
            }
        for (size_t i = 0; i < nx.size(); i += 4) {
            float a = nx[i + 3];
            if (a > 1e-5f) {
                out.push_back(Byte(nx[i] / a)); out.push_back(Byte(nx[i + 1] / a)); out.push_back(Byte(nx[i + 2] / a));
            } else {
                out.push_back(Byte(b.base.r)); out.push_back(Byte(b.base.g)); out.push_back(Byte(b.base.b));
            }
            out.push_back(Byte(a));
        }
        cur.swap(nx);
        w = nw;
        h = nh;
    }
    return out;
}

// ===================================================================================== textures
std::vector<GcRef> g_assets;     // every texture made here: HideAndDontSave, so only we free them

void* NewTexture(Bitmap const& b, bool mips) {
    static void* ctor   = Sig(OBF("UnityEngine.Texture2D"), OBF(".ctor"), { "Int32", "Int32", "TextureFormat", "Boolean" });
    static void* load   = Sig(OBF("UnityEngine.Texture2D"), "LoadRawTextureData", { "Byte[]" });
    static void* apply  = Sig(OBF("UnityEngine.Texture2D"), "Apply", { "Boolean", "Boolean" });
    static void* wrap   = Il2::FindMethod(OBF("UnityEngine.Texture"), OBF("set_wrapMode"), 1);
    static void* filter = Il2::FindMethod(OBF("UnityEngine.Texture"), OBF("set_filterMode"), 1);
    static void* flags  = Il2::FindMethod(OBF("UnityEngine.Object"), OBF("set_hideFlags"), 1);
    static auto arrNew  = reinterpret_cast<void* (*)(void*, unsigned long long)>(Il2::Export("il2cpp_array_new"));
    if (!ctor || !load || !apply || !arrNew || b.w <= 0 || b.h <= 0) return nullptr;
    void* tex = ObjNew(Il2::FindClass(OBF("UnityEngine.Texture2D")));
    if (!tex) return nullptr;
    int w = b.w, h = b.h, fmt = 4 /* RGBA32 */;
    bool chain = mips;
    void* ca[4] = { &w, &h, &fmt, &chain };
    Il2::Invoke(ctor, tex, ca);
    if (!Unity::IsAlive(tex)) return nullptr;
    g_assets.emplace_back(tex);
    std::vector<unsigned char> bytes = Bytes(b, mips);
    void* arr = arrNew(Il2::FindClass(OBF("System.Byte")), bytes.size());
    if (!arr) return nullptr;
    std::memcpy(static_cast<char*>(arr) + 0x20, bytes.data(), bytes.size());
    void* la[1] = { arr };
    Il2::Invoke(load, tex, la);
    if (void* exc = Il2::LastException()) {
        static bool said = false;
        if (!said) {
            said = true;
            Log::Writef("Warning", OBF("[OG Loading] texture %dx%d refused its data: %s"), b.w, b.h,
                        Il2::DescribeException(exc).c_str());
        }
    }
    if (wrap)   { int m = 1; void* a[1] = { &m }; Il2::Invoke(wrap, tex, a); }                  // Clamp
    if (filter) { int m = mips ? 2 : 1; void* a[1] = { &m }; Il2::Invoke(filter, tex, a); }    // Trilinear / Bilinear
    bool updateMips = false, noLongerReadable = true;
    void* aa[2] = { &updateMips, &noLongerReadable };
    Il2::Invoke(apply, tex, aa);
    if (flags) { int hide = 61; void* a[1] = { &hide }; Il2::Invoke(flags, tex, a); }
    return tex;
}

// ---------------------------------------------------------------------------------- the textures
// Deep space: near-black at the top, a faint accent tint toward the bottom.
void* GradientTex() {
    Bitmap b(2, 64, kWhite);
    Col top { 0.004f, 0.005f, 0.012f, 1.f };
    Col bottom = Alpha(Mix(Col{ 0.01f, 0.01f, 0.03f, 1.f }, kAccent, 0.10f), 1.f);
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 2; ++x) b.Put(x, y, Mix(bottom, top, y / 63.f));
    return NewTexture(b, false);
}

// The nebula wash behind the tunnel mouth: six discs, largest first, accent to accent2.
void* NebulaTex() {
    Bitmap b(256, 256, kAccent);
    for (int i = 6; i >= 1; --i) {
        float f = static_cast<float>(i) / 6.f;
        PaintDisc(b, 128.f, 128.f, 120.f * f, Alpha(Mix(kAccent, kAccent2, f), 0.028f * (1.f - f * 0.6f)));
    }
    return NewTexture(b, true);
}

// A streak's cross-section: a soft line, so a thin rotated quad still reads antialiased.
void* StreakTex() {
    Bitmap b(2, 4, kWhite);
    float const prof[4] = { 0.35f, 1.f, 1.f, 0.35f };
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 2; ++x) b.Put(x, y, Alpha(kWhite, prof[y]));
    return NewTexture(b, false);
}

// One tunnel ring, radius kRingR, line `w` texture pixels wide.
void* RingTex(float w) {
    Bitmap b(kRingTex, kRingTex, kWhite);
    float c = kRingTex * 0.5f;
    for (int y = 0; y < kRingTex; ++y)
        for (int x = 0; x < kRingTex; ++x) {
            float dx = x + 0.5f - c, dy = y + 0.5f - c;
            float cov = Band(std::sqrt(dx * dx + dy * dy), kRingR, w);
            if (cov > 0.f) b.Over(x, y, kWhite, cov);
        }
    return NewTexture(b, true);
}

// The core's bloom: six discs of radius 10..60, alpha 0.15/i (GodClient's 0.05 / f * 3).
void* BloomTex() {
    Bitmap b(128, 128, kWhite);
    Col tint = Mix(kAccent, kWhite, 0.3f);
    for (int i = 6; i >= 1; --i)
        PaintDisc(b, 64.f, 64.f, 10.f * static_cast<float>(i), Alpha(tint, 0.15f / static_cast<float>(i)));
    return NewTexture(b, true);
}

// The hot point: radius 7, near-white.
void* CoreTex() {
    Bitmap b(18, 18, kWhite);
    PaintDisc(b, 9.f, 9.f, 7.f, Col{ 0.95f, 0.97f, 1.f, 0.95f });
    return NewTexture(b, false);
}

// The progress highlight: clear, solid in the middle, clear (GodClient's two gradient quads).
void* HighlightTex() {
    Bitmap b(64, 2, kWhite);
    for (int y = 0; y < 2; ++y)
        for (int x = 0; x < 64; ++x) b.Put(x, y, Alpha(kWhite, 1.f - std::fabs((x + 0.5f) / 32.f - 1.f)));
    return NewTexture(b, false);
}

// ===================================================================================== UI pieces
struct El {
    GcRef go, rect, gfx;
    float x = 1e9f, y = 1e9f, sx = 1e9f, sy = 1e9f;
    Col   c{ -1.f, -1.f, -1.f, -1.f };
    void* tex = nullptr;
    bool  on = true;
};
void ElPos(El& e, float x, float y) {
    if (std::fabs(x - e.x) < 0.05f && std::fabs(y - e.y) < 0.05f) return;
    e.x = x; e.y = y;
    Vec3(T().setLocalPos, e.rect.Get(), x, y, 0.f);
}
void ElScale(El& e, float sx, float sy) {
    if (std::fabs(sx - e.sx) < 0.002f && std::fabs(sy - e.sy) < 0.002f) return;
    e.sx = sx; e.sy = sy;
    Vec3(T().setLocalScale, e.rect.Get(), sx, sy, 1.f);
}
void SetCol(void* gfx, Col c) {
    float v[4] = { c.r, c.g, c.b, c.a };
    Set1(gfx, OBF("set_color"), v);
}
void ElColor(El& e, Col c) {
    if (Same(c, e.c)) return;
    e.c = c;
    SetCol(e.gfx.Get(), c);
}
void ElTex(El& e, void* tex) {
    if (e.tex == tex) return;
    e.tex = tex;
    Set1(e.gfx.Get(), OBF("set_texture"), tex);
}
void ElShow(El& e, bool on) {
    if (e.on == on) return;
    e.on = on;
    Unity::SetActive(e.go.Get(), on);
}

// Centred on a point relative to the screen centre, y up.
void PlaceC(void* rect, float x, float y, float w, float h) {
    Ui::SetAnchors(rect, 0.5f, 0.5f, 0.5f, 0.5f);
    Ui::SetPivot(rect, 0.5f, 0.5f);
    Ui::SetSize(rect, w, h);
    Ui::SetPos(rect, x, y);
}

bool MakeRaw(El& e, char const* name, void* parentTr, void* tex, Col c) {
    void* go = Ui::NewRect(name, parentTr);
    if (!go) return false;
    void* raw = Unity::AddComponent(go, OBF("UnityEngine.UI.RawImage"));
    if (!raw) { Unity::Destroy(go); return false; }
    SetB(raw, OBF("set_raycastTarget"), false);
    e.go.Set(go);
    e.rect.Set(Ui::RectOf(go));
    e.gfx.Set(raw);
    ElTex(e, tex);
    ElColor(e, c);
    return true;
}

// ===================================================================================== the screen
struct Star {
    El    el;
    float ang = 0.f, spd = 0.f, phase = 0.f;
    float dx = 1.f, dy = 0.f;   // the ray, in Unity's y-up frame
    Col   col;
    float qa = -1.f;         // the alpha last applied, in 1/48 steps
};
struct Ring { El el; int variant = -1; };

struct Screen {
    GcRef root, group;
    El    bg, nebula, bloom, core, track, head;
    El    dancer;                                // bottom-right, a RawImage over the frame sheet
    int   dancerFrame = -1;
    double dancerAt = -1.0, dancerAcc = 0.0;
    GcRef text, shadow, textGo, shadowGo;
    std::vector<Star> stars;
    std::vector<Ring> rings;
    void* ringTex[kVariants] = {};
    float sw = 0.f, sh = 0.f, R = 0.f;          // the layout last applied
    float fs = 21.6f, barW = 200.f, textY = 0.f, barY = 0.f;
    float alpha = -1.f;
    double textAt = -1.0;
    std::string textStr;
    bool  textOn = true;
};
Screen g_s;

void DestroyScreen() {
    if (void* root = g_s.root.Get(); Unity::IsAlive(root)) Unity::Destroy(root);
    g_s = Screen{};
    for (auto& a : g_assets)
        if (void* o = a.Get(); Unity::IsAlive(o)) Unity::Destroy(o);
    g_assets.clear();
}

bool ScreenAlive() {
    if (!Unity::IsAlive(g_s.root.Get())) return false;
    if (kTunnel)
        for (void* t : g_s.ringTex) if (!Unity::IsAlive(t)) return false;
    return true;
}

// The font every text uses, taken off a live VRChat text (Ui::Text's own rule): the HUD is the
// cheapest place to look, the whole interface the fallback.
void EnsureFont() {
    void* ui = Unity::Find("UserInterface");
    if (!ui) return;
    void* hud = Unity::FindChild(Unity::Transform(ui), "UnscaledUI/HudContent");
    if (hud && Ui::EnsureFont(Unity::GameObjectOf(hud))) return;
    Ui::EnsureFont(ui);
}

void* MakeTmp(void* parentTr, char const* name, float size) {
    void* tmp = Ui::Text(parentTr, name, size, 514 /* Center */, false);
    if (!tmp) return nullptr;
    SetI(tmp, OBF("set_fontStyle"), 1);                // Bold
    SetF(tmp, OBF("set_characterSpacing"), 32.f);      // GodClient's tracking: 0.32 of the font size
    return tmp;
}

// ===================================================================================== the dancer
constexpr int kDancerFrames = 90, kDancerCols = 10, kDancerRows = 9;
constexpr float kDancerCellW = 164.f, kDancerCellH = 220.f;

// The sheet, decoded once from this DLL and kept for the session (HideAndDontSave, held).
void* DancerTexture() {
    static GcRef tex;
    static bool tried = false;
    if (void* t = tex.Get(); Unity::IsAlive(t)) return t;
    if (tried) return nullptr;
    tried = true;
    Ui::Bytes b = Ui::Resource("LOADING_DANCER");
    void* sprite = (b.data && b.size) ? Unity::SpriteFromBytes(b.data, b.size) : nullptr;
    static void* getTex = Il2::FindMethod(OBF("UnityEngine.Sprite"), OBF("get_texture"), 0);
    void* t = (sprite && getTex) ? Il2::Invoke(getTex, sprite, nullptr) : nullptr;
    if (!Unity::IsAlive(t)) { Log::Warn(OBF("[OG Loading] the dancer sheet could not be decoded -- no dancer.")); return nullptr; }
    static void* flags = Il2::FindMethod(OBF("UnityEngine.Object"), OBF("set_hideFlags"), 1);
    int hide = 61;
    if (flags) { void* a[1] = { &hide }; Il2::Invoke(flags, t, a); }
    tex.Set(t);
    Log::Info(OBF("[OG Loading] dancer sheet loaded (90 frames)."));
    return t;
}

// Show frame i: the uvRect of its cell (the sheet's first row is at the TOP of the PNG, and UVs
// count from the bottom).
void DancerFrame(int i) {
    Screen& s = g_s;
    if (i == s.dancerFrame || !s.dancer.gfx) return;
    s.dancerFrame = i;
    float w = 1.f / kDancerCols, h = 1.f / kDancerRows;
    float rect[4] = { (i % kDancerCols) * w, 1.f - (i / kDancerCols + 1) * h, w, h };
    Set1(s.dancer.gfx.Get(), OBF("set_uvRect"), rect);
}

// The GIF's own timing: 30, 40, 30 ms, over and over.
void DancerTick(double now) {
    Screen& s = g_s;
    if (!s.dancer.gfx) return;
    if (s.dancerAt < 0.0 || now < s.dancerAt) { s.dancerAt = now; return; }
    s.dancerAcc += now - s.dancerAt;
    s.dancerAt = now;
    int f = std::max(0, s.dancerFrame);
    for (int guard = 0; guard < 8; ++guard) {
        double d = (f % 3 == 1) ? 0.040 : 0.030;
        if (s.dancerAcc < d) break;
        s.dancerAcc -= d;
        f = (f + 1) % kDancerFrames;
    }
    if (s.dancerAcc > 0.5) s.dancerAcc = 0.0;          // a stall: no fast-forward burst after it
    DancerFrame(f);
}

bool Build() {
    double t0 = Ms();
    DestroyScreen();
    Tm& t = T();
    Screen& s = g_s;

    // Its own overlay canvas: drawn after every camera, over every other overlay, untouched by the
    // HUD being hidden or rebuilt, and kept across scene loads.
    Step("build: root object");
    void* go = Ui::NewRect("VRCA_OGLoading", nullptr);
    if (!go) return false;
    s.root.Set(go);
    Step("build: canvas");
    void* canvas = Unity::AddComponent(go, OBF("UnityEngine.Canvas"));
    if (!canvas) { DestroyScreen(); return false; }
    SetI(canvas, OBF("set_renderMode"), 0);                          // ScreenSpaceOverlay
    SetI(canvas, OBF("set_sortingOrder"), kSorting);
    SetI(canvas, OBF("set_additionalShaderChannels"), 1 | 8 | 16);   // TexCoord1 | Normal | Tangent (TMP)
    if (void* g = Unity::AddComponent(go, OBF("UnityEngine.CanvasGroup"))) {
        s.group.Set(g);
        SetB(g, OBF("set_blocksRaycasts"), false);
        SetB(g, OBF("set_interactable"), false);
        SetF(g, OBF("set_alpha"), 0.f);
    }
    if (t.dontDestroy) { void* a[1] = { go }; Il2::Invoke(t.dontDestroy, nullptr, a); }
    void* tr = Ui::RectOf(go);

    // THE TUNNEL IS GONE (owner: useless, it hid VRChat's own loading screen -- percentage, size,
    // world -- and it crashed): the overlay is the dancer and nothing else, over VRChat's own screen.
    if (kTunnel) {
    Step("build: gradient texture");
    void* gradient = GradientTex();
    Step("build: nebula texture");
    void* nebula   = NebulaTex();
    Step("build: streak texture");
    void* streak   = StreakTex();
    Step("build: bloom texture");
    void* bloom    = BloomTex();
    Step("build: core texture");
    void* core     = CoreTex();
    Step("build: highlight texture");
    void* hilite   = HighlightTex();
    Step("build: ring textures");
    for (int v = 0; v < kVariants; ++v)
        s.ringTex[v] = RingTex(kWidest / std::pow(1.41421356f, static_cast<float>(v)));
    if (!gradient || !nebula || !streak || !bloom || !core || !s.ringTex[kVariants - 1]) {
        Log::Warn(OBF("[OG Loading] textures could not be generated -- no loading screen this session."));
        DestroyScreen();
        return false;
    }

    Step("build: background images");
    if (MakeRaw(s.bg, "Space", tr, gradient, Alpha(kWhite, 0.985f))) Ui::Stretch(s.bg.rect.Get(), 0.f);
    MakeRaw(s.nebula, "Nebula", tr, nebula, kWhite);
    Step("build: stars");

    // STARS: each rides a fixed ray outward (GodClient's hash, value for value), so its turn is set
    // once here and only its distance and length change per frame.
    s.stars.resize(kStars);
    for (int i = 0; i < kStars; ++i) {
        Star& st = s.stars[i];
        float fi = static_cast<float>(i);
        float h1 = std::fmod(std::sin(fi * 12.9898f) * 43758.5453f, 1.f);
        float h2 = std::fmod(std::sin(fi * 78.233f) * 12345.6789f, 1.f);
        st.ang   = std::fabs(h1) * 6.2831853f;
        st.spd   = 0.18f + std::fabs(h2) * 0.35f;
        st.phase = std::fabs(h2) * 7.f;
        st.col   = Mix(Mix(kAccent, kAccent2, std::fabs(h1)), kWhite, 0.55f);
        st.dx    = std::cos(st.ang);
        st.dy    = -std::sin(st.ang);
        if (!MakeRaw(st.el, "Streak", tr, streak, Alpha(st.col, 0.f))) continue;
        void* r = st.el.rect.Get();
        Ui::SetAnchors(r, 0.5f, 0.5f, 0.5f, 0.5f);
        Ui::SetPivot(r, 0.f, 0.5f);                 // the transform's position is the streak's inner end
        Ui::SetSize(r, 1.f, 1.f);                   // length and thickness go through the scale
        // ImGui's y runs down: its angle `ang` is -ang here.
        float q[4] = { 0.f, 0.f, std::sin(-st.ang * 0.5f), std::cos(-st.ang * 0.5f) };
        if (t.setLocalRot) { void* a[1] = { q }; Il2::Invoke(t.setLocalRot, r, a); }
        ElScale(st.el, 0.f, 0.f);
    }

    Step("build: rings");
    s.rings.resize(kRings);
    for (int i = 0; i < kRings; ++i) {
        Ring& rg = s.rings[i];
        if (!MakeRaw(rg.el, "Ring", tr, s.ringTex[0], Alpha(kAccent2, 0.f))) continue;
        rg.variant = 0;
        PlaceC(rg.el.rect.Get(), 0.f, 0.f, static_cast<float>(kRingTex), static_cast<float>(kRingTex));
        ElScale(rg.el, 0.f, 0.f);
    }

    Step("build: core");
    if (MakeRaw(s.bloom, "Bloom", tr, bloom, kWhite)) PlaceC(s.bloom.rect.Get(), 0.f, 0.f, 128.f, 128.f);
    if (MakeRaw(s.core, "Core", tr, core, kWhite))    PlaceC(s.core.rect.Get(), 0.f, 0.f, 18.f, 18.f);

    // LOADING, its shadow first, and the bar under it.
    Step("build: font");
    EnsureFont();
    Step("build: LOADING text");
    if (void* sh = MakeTmp(tr, "Shadow", s.fs)) {
        s.shadow.Set(sh);
        s.shadowGo.Set(Unity::GameObjectOf(sh));
        SetCol(sh, Col{ 0.f, 0.f, 0.f, 150.f / 255.f });
        Ui::SetText(sh, "LOADING");
    }
    if (void* tx = MakeTmp(tr, "Loading", s.fs)) {
        s.text.Set(tx);
        s.textGo.Set(Unity::GameObjectOf(tx));
        SetCol(tx, kWhite);
    }
    Step("build: progress bar");
    if (void* tgo = Ui::NewRect("Track", tr)) {
        void* img = Ui::Image(tgo, nullptr, { 1.f, 1.f, 1.f, 0.08f });
        s.track.go.Set(tgo);
        s.track.rect.Set(Ui::RectOf(tgo));
        s.track.gfx.Set(img);
        Unity::AddComponent(tgo, OBF("UnityEngine.UI.RectMask2D"));     // the highlight slides in and out of it
        if (MakeRaw(s.head, "Highlight", s.track.rect.Get(), hilite, kAccent)) {
            void* r = s.head.rect.Get();
            Ui::SetAnchors(r, 0.5f, 0.5f, 0.5f, 0.5f);
            Ui::SetPivot(r, 0.f, 0.5f);
        }
    }

    }   // kTunnel

    // THE DANCER: the cortisol dance, cut out of its background, from one sheet (10 columns of
    // 164x220 cells, 90 frames) shown through a RawImage whose uvRect steps from cell to cell.
    Step("build: dancer");
    if (void* tex = DancerTexture())
        if (MakeRaw(s.dancer, "Dancer", tr, tex, kWhite)) {
            void* r = s.dancer.rect.Get();
            Ui::SetAnchors(r, 1.f, 0.f, 1.f, 0.f);
            Ui::SetPivot(r, 1.f, 0.f);
            s.dancerFrame = -1;
            DancerFrame(0);
        }

    Unity::SetActive(go, false);
    Log::Writef("Info", OBF("[OG Loading] warp tunnel built: %d streaks, %d rings, %zu texture(s) -- %.1f ms."),
                kStars, kRings, g_assets.size(), Ms() - t0);
    return true;
}

// Positions that depend on the screen size; re-applied when the window changes.
void Layout(float sw, float sh) {
    Screen& s = g_s;
    if (std::fabs(sw - s.sw) < 0.5f && std::fabs(sh - s.sh) < 0.5f) return;
    s.sw = sw; s.sh = sh;
    s.R = std::sqrt(sw * sw + sh * sh) * 0.5f;
    float neb = static_cast<float>(256) * (s.R * 0.55f / 120.f);
    if (void* r = s.nebula.rect.Get()) PlaceC(r, 0.f, 0.f, neb, neb);

    // GodClient's ImGui font was ~16 px at 1080p; keep the word legible on a bigger screen.
    s.fs = 16.f * 1.35f * std::max(1.f, sh / 1080.f);
    float textTop = sh * 0.80f;                       // ImGui's ty, from the top
    s.textY = sh * 0.5f - (textTop + s.fs * 0.5f);
    s.barY  = sh * 0.5f - (textTop + s.fs + 12.f + 1.5f);
    for (GcRef* t : { &s.shadow, &s.text })
        if (void* tmp = t->Get()) {
            Ui::SetFontSize(tmp, s.fs);
            PlaceC(Ui::RectOf(Unity::GameObjectOf(tmp)), t == &s.shadow ? 1.f : 0.f,
                   t == &s.shadow ? s.textY - 1.f : s.textY, std::max(400.f, s.fs * 14.f), s.fs * 1.6f);
        }
    // The word's real width, measured by TextMeshPro on the plain shadow text.
    float tw = s.fs * 6.6f;
    if (void* sh2 = s.shadow.Get())
        if (void* m = On(sh2, OBF("get_preferredWidth"), 0))
            if (void* r = Il2::Invoke(m, sh2, nullptr)) {
                float v = Unbox<float>(r);
                if (v > 10.f && v < 4000.f) tw = v;
            }
    s.barW = std::max(160.f, tw * 1.3f);
    if (void* r = s.track.rect.Get()) PlaceC(r, 0.f, s.barY, s.barW, 3.f);
    if (void* r = s.head.rect.Get()) Ui::SetSize(r, s.barW * 0.28f, 3.f);
    // The dancer: a third of the screen's height, in the bottom-right corner.
    if (void* r = s.dancer.rect.Get()) {
        float dh = sh * 0.34f, dw = dh * kDancerCellW / kDancerCellH;
        Ui::SetSize(r, dw, dh);
        Ui::SetPos(r, -sh * 0.025f, sh * 0.025f);
    }
    Log::Writef("Info", OBF("[OG Loading] layout %dx%d, text %.0f px, bar %.0f px."),
                static_cast<int>(sw), static_cast<int>(sh), s.fs, s.barW);
}

// One frame of the tunnel, GodClient's OnDeferredRender line for line. t = animation time.
void Animate(float t, bool showText) {
    Screen& s = g_s;
    float R = s.R;

    for (Star& st : s.stars) {
        if (!st.el.go) continue;
        float z  = std::fmod(t * st.spd + st.phase, 1.f);
        float d0 = R * z * z * z;
        float d1 = d0 * (1.f + 0.10f + z * 0.35f);
        if (d1 < 4.f) { ElScale(st.el, 0.f, 0.f); continue; }
        ElPos(st.el, st.dx * d0, st.dy * d0);
        // The soft cross-section is 1.4x the line it stands for.
        ElScale(st.el, d1 - d0, (0.8f + z * 1.8f) * 1.4f);
        float qa = std::round((0.15f + 0.75f * z) * 48.f) / 48.f;
        if (qa != st.qa) { st.qa = qa; ElColor(st.el, Alpha(st.col, qa)); }
    }

    for (int i = 0; i < static_cast<int>(s.rings.size()); ++i) {
        Ring& rg = s.rings[i];
        if (!rg.el.go) continue;
        float fi = static_cast<float>(i);
        float z  = std::fmod(fi / kRings + t * 0.22f, 1.f);
        float rr = 18.f / (1.02f - z);
        if (rr > R * 1.15f) { ElScale(rg.el, 0.f, 0.f); continue; }
        float k   = z * z;
        float wob = 0.06f * std::sin(t * 1.3f + fi);
        ElPos(rg.el, std::cos(t * 0.7f + fi) * rr * wob, -std::sin(t * 0.9f + fi) * rr * wob);
        float sc = rr / kRingR;
        ElScale(rg.el, sc, sc);
        // The line GodClient asked for, in texture pixels at this scale: pick the closest width.
        float want = (0.8f + 2.6f * k) / sc;
        int v = static_cast<int>(std::lround(std::log(kWidest / std::max(0.05f, want)) / std::log(1.41421356f)));
        v = std::clamp(v, 0, kVariants - 1);
        if (v != rg.variant) { rg.variant = v; ElTex(rg.el, s.ringTex[v]); }
        ElColor(rg.el, Alpha(Mix(kAccent2, kAccent, z), 0.08f + 0.55f * k));
    }

    // Core: a hot point with bloom.
    float pulse = 0.5f + 0.5f * std::sin(t * 2.4f);
    float bloom = (10.f + pulse * 6.f) / 10.f;
    ElScale(s.bloom, bloom, bloom);
    float core = (5.f + pulse * 2.f) / 7.f;
    ElScale(s.core, core, core);

    if (showText != s.textOn) {
        s.textOn = showText;
        Unity::SetActive(s.textGo.Get(), showText);
        Unity::SetActive(s.shadowGo.Get(), showText);
        ElShow(s.track, showText);
    }
    if (!showText) return;

    // The shimmer wave, letter by letter: colour and a 2 px lift, re-tagged 30 times a second.
    double now = Engine::Time();
    if (void* tx = s.text.Get(); tx && (now - s.textAt >= 1.0 / 30.0 || now < s.textAt)) {
        s.textAt = now;
        static char const kWord[] = "LOADING";
        std::string out;
        out.reserve(320);
        for (int idx = 0; idx < 7; ++idx) {
            float wv = 0.5f + 0.5f * std::sin(t * 3.2f - static_cast<float>(idx) * 0.7f);
            Col lc = Mix(Mix(kAccent, kAccent2, static_cast<float>(idx) / 6.f), kWhite, 0.35f + 0.4f * wv);
            char tag[64];
            std::snprintf(tag, sizeof tag, "<voffset=%.3fem><color=#%02X%02X%02X>%c</color></voffset>",
                          wv * 2.f / s.fs, static_cast<int>(lc.r * 255.f), static_cast<int>(lc.g * 255.f),
                          static_cast<int>(lc.b * 255.f), kWord[idx]);
            out += tag;
        }
        if (out != s.textStr) { s.textStr = std::move(out); Ui::SetText(tx, s.textStr); }
    }

    // Indeterminate progress: a highlight sliding along the track, clipped by it.
    float head = std::fmod(t * 0.55f, 1.f);
    float hw = s.barW * 0.28f;
    ElPos(s.head, -s.barW * 0.5f - hw + (s.barW + hw) * head, 0.f);
    ElColor(s.head, Mix(kAccent, kAccent2, head));
}

// ===================================================================================== the music
OgLoadingScreenModule* g_mod = nullptr;

Audio::Track& LoadingTrack() {
    static auto* t = new Audio::Track("VRCA_LoadingMusic");   // kept for the session, like Music()
    return *t;
}

// VRChat's own loading music (and anything else that plays while the world is away) is muted while
// our song plays, and exactly what WE muted is given back afterwards. A source the game had muted
// itself is never touched.
std::vector<GcRef> g_muted;

std::vector<void*> PlayingSources() {
    std::vector<void*> out;
    static void* byType = Sig(OBF("UnityEngine.Object"), OBF("FindObjectsByType"), { "Type", "FindObjectsSortMode" });
    static void* ofType = Sig(OBF("UnityEngine.Object"), OBF("FindObjectsOfType"), { "Type" });
    static void* sysType = [] {
        void* k = Il2::FindClass(OBF("UnityEngine.AudioSource"));
        auto cgt = reinterpret_cast<void* (*)(void*)>(Il2::Export("il2cpp_class_get_type"));
        auto tgo = reinterpret_cast<void* (*)(void*)>(Il2::Export("il2cpp_type_get_object"));
        void* t = (k && cgt) ? cgt(k) : nullptr;
        return (t && tgo) ? tgo(t) : static_cast<void*>(nullptr);
    }();
    static void* isPlaying = Il2::FindMethod(OBF("UnityEngine.AudioSource"), OBF("get_isPlaying"), 0);
    if (!sysType || !isPlaying || (!byType && !ofType)) return out;
    void* arr = nullptr;
    if (byType) { int none = 0; void* a[2] = { sysType, &none }; arr = Il2::Invoke(byType, nullptr, a); }
    else        { void* a[1] = { sysType }; arr = Il2::Invoke(ofType, nullptr, a); }
    int n = Il2::ArrayLength(arr);
    for (int i = 0; i < n; ++i) {
        void* src = Il2::ArrayAt(arr, i);
        if (!Unity::IsAlive(src) || !Unbox<bool>(Il2::Invoke(isPlaying, src, nullptr))) continue;
        if (Unity::Name(Unity::GameObjectOf(src)).rfind("VRCA_", 0) == 0) continue;   // our own sounds
        out.push_back(src);
    }
    return out;
}

void MuteOthers() {
    static void* getMute = Il2::FindMethod(OBF("UnityEngine.AudioSource"), OBF("get_mute"), 0);
    static void* setMute = Il2::FindMethod(OBF("UnityEngine.AudioSource"), OBF("set_mute"), 1);
    if (!getMute || !setMute) return;
    int muted = 0;
    // VRCHAT'S OWN LOADING MUSIC, BY NAME: the AudioSource on ClassicLoadingScreen (clip
    // CavernDry_final, a loop at 0.15, measured live). It only starts once the load is under way, so
    // the "whatever is playing" sweep below could miss it; it is held muted for the whole load instead.
    // VRChat instantiates its loading screen for every load: the music is on the CLONE,
    // "ClassicLoadingScreen(Clone)", clip PartiallyOffline (measured live). The prefab itself stays
    // silent; both are covered.
    void* cls = Unity::Find("ClassicLoadingScreen(Clone)");
    if (!cls) cls = Unity::Find("ClassicLoadingScreen");
    void* clsSrc = cls ? Unity::GetComponent(cls, OBF("UnityEngine.AudioSource")) : nullptr;
    if (Unity::IsAlive(clsSrc) && !Unbox<bool>(Il2::Invoke(getMute, clsSrc, nullptr))) {
        bool on = true;
        void* a[1] = { &on };
        Il2::Invoke(setMute, clsSrc, a);
        g_muted.emplace_back(clsSrc);
        Log::Writef("Info", OBF("[OG Loading] VRChat's loading music (%s) muted."), Unity::Name(cls).c_str());
    }
    std::vector<void*> playing = PlayingSources();
    // WHAT IS PLAYING DURING A LOAD, said a few times per session: the loading music has not always
    // been found, and this is what names the source it really comes from.
    static int said = 0;
    if (said < 6) {
        ++said;
        static void* getClip = Il2::FindMethod(OBF("UnityEngine.AudioSource"), OBF("get_clip"), 0);
        std::string list;
        for (void* src : playing) {
            void* clip = getClip ? Il2::Invoke(getClip, src, nullptr) : nullptr;
            list += " '" + Unity::Name(Unity::GameObjectOf(src)) + "'(" + (Unity::IsAlive(clip) ? Unity::Name(clip) : std::string("-")) + ")";
        }
        Log::Writef("Info", OBF("[OG Loading] sound check: ClassicLoadingScreen %s; %zu other source(s) playing:%s"),
                    !cls ? "not found" : !Unity::IsAlive(clsSrc) ? "has no AudioSource" : "found",
                    playing.size(), list.empty() ? " none" : list.c_str());
    }
    for (void* src : playing) {
        if (Unbox<bool>(Il2::Invoke(getMute, src, nullptr))) continue;
        bool on = true;
        void* a[1] = { &on };
        Il2::Invoke(setMute, src, a);
        g_muted.emplace_back(src);
        ++muted;
    }
    if (muted) Log::Writef("Info", OBF("[OG Loading] %d sound(s) muted under the loading song."), muted);
}

void RestoreOthers() {
    static void* setMute = Il2::FindMethod(OBF("UnityEngine.AudioSource"), OBF("set_mute"), 1);
    int back = 0;
    for (auto& r : g_muted) {
        void* src = r.Get();
        if (!setMute || !Unity::IsAlive(src)) continue;
        bool off = false;
        void* a[1] = { &off };
        Il2::Invoke(setMute, src, a);
        ++back;
    }
    g_muted.clear();
    if (back) Log::Writef("Info", OBF("[OG Loading] %d sound(s) given back."), back);
}

void MusicStart() {
    // the LOADING DANCER switch is the custom loading screen's switch: dancer AND song (owner, 2026-10-22)
    if (!g_mod || !g_mod->m_music || !g_mod->m_dancer) return;
    void* clip = Audio::ClipFromResource("LOADING_MUSIC", "loading_song");
    if (!clip) return;
    Audio::Track& t = LoadingTrack();
    if (t.IsPlaying()) return;                     // a second signal for the same load
    t.SetLoop(true);
    // VRChat drops AudioListener.volume to 0 and pauses the listener for most of a load (measured
    // live: ~15 s of a 16 s load): the song is played past both, or it is silent for the whole load.
    t.IgnoreListenerVolume(true);
    if (t.Play(clip, 0.f)) Log::Info(OBF("[OG Loading] loading song playing."));
}

void MusicStop() {
    LoadingTrack().Stop();
    RestoreOthers();
}

// ===================================================================================== when
struct State {
    bool   active = false, fading = false, preview = false;
    float  anim = 0.f, fade = 0.f;
    double shownAt = 0.0, last = -1.0, nextPoll = 0.0, previewUntil = 0.0;
    // detection
    bool   primed = false, hadLocal = false, seenNull = false, vrcScreenSeen = false;
    void*  lastSeen = nullptr, *startLocal = nullptr;
    double nullSince = -1.0, backSince = -1.0;
    std::string lastKey;
    bool   buildFailed = false;
    // THE LOOP GUARD: when the log started the overlay (your player never left), with no real departure since.
    std::vector<double> logStarts;
    bool   loopWarned = false;
};
State g_st;

void Begin(char const* why, bool preview) {
    State& st = g_st;
    double now = Engine::Time();
    // Already up: a second signal for the same load (the log's join line follows the unload by a
    // second) only refreshes what "back in a world" will be measured against.
    if (!st.active) {
        // After a fault the overlay stays down for the session, but the song still plays.
        bool overlay = !g_dead && !st.buildFailed;
        if (overlay && !ScreenAlive() && !Build()) { st.buildFailed = true; overlay = false; }
        st.active = true;
        st.anim = 0.f;
        st.fade = 0.f;
        st.shownAt = now;
        g_s.alpha = -1.f;
        g_s.sw = g_s.sh = 0.f;          // re-layout on the first frame
        if (overlay) { Step("show overlay"); Unity::SetActive(g_s.root.Get(), true); }
        Log::Writef("Info", OBF("[OG Loading] up: %s%s."), why, overlay ? "" : " (song only)");
        // THE YOUTUBE LOADING SCREEN first (3.9.633): a resolved video takes the song's place; none ready
        // (option off, still resolving, no yt-dlp, no network) -> the song, as before.
        Step("start the video");
        bool video = g_mod && g_mod->m_video && LoadingVideo::Start(std::clamp(g_mod->m_musicVolume, 0.f, 1.f));
        if (!video) { Step("start the song"); MusicStart(); }
    } else if (st.preview && !preview) {
        Log::Writef("Info", OBF("[OG Loading] a real load took over the preview: %s."), why);
    }
    st.fading = false;
    st.preview = preview;
    st.startLocal = st.lastSeen;
    st.seenNull = Player::LocalApi() == nullptr;
    st.backSince = -1.0;
}

void FadeOut(char const* why) {
    State& st = g_st;
    if (!st.active || st.fading) return;
    st.fading = true;
    Log::Writef("Info", OBF("[OG Loading] fading out after %.1f s: %s."), Engine::Time() - st.shownAt, why);
}

void End() {
    State& st = g_st;
    st.active = st.fading = st.preview = false;
    st.fade = 0.f;
    Unity::SetActive(g_s.root.Get(), false);
    LoadingVideo::Stop();
    MusicStop();
}

// VRCHAT'S LOADING SCREEN, LOOKED FOR WHERE IT LIVES (perf pass, 2026-10-10). GameObject.Find walks every
// active object in every scene: 1.3-2.1 ms five times a second, all session long, outside any load (measured,
// engine [Perf]). Once the clone has been seen, where it lives is known -- a root object, or a child of one
// parent -- and the poll asks only there: GameObject.Find("/name") (root objects only), or the parent's
// Transform.Find (its children) plus the active check GameObject.Find makes. The same object is seen on the
// same poll. A full search still runs every fifth poll (once a second), so a clone VRChat ever builds
// somewhere else is still caught within the second; START 1 and START 2 are untouched.
struct ScreenWhere { bool known = false, root = false; GcRef parent; GcRef name; int polls = 0; };
ScreenWhere g_where;
constexpr char const* kVrcScreen = "ClassicLoadingScreen(Clone)";

bool ActiveInHierarchy(void* go) {
    static void* m = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("get_activeInHierarchy"), 0);
    void* r = (m && go) ? Il2::Invoke(m, go, nullptr) : nullptr;
    return r && *(static_cast<unsigned char*>(r) + 0x10) != 0;
}

void* FindVrcScreen() {
    ScreenWhere& w = g_where;
    bool full = !w.known || (++w.polls % 5) == 0;
    if (!full) {
        if (w.root) return Unity::Find("/ClassicLoadingScreen(Clone)");
        void* parent = w.parent.Get();
        static void* find = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("Find"), 1);
        if (!w.name) w.name.Set(Il2::NewString(kVrcScreen));
        void* nm = w.name.Get();
        if (find && nm && Unity::IsAlive(parent)) {
            void* a[1] = { nm };
            void* tr = Il2::Invoke(find, parent, a);
            void* go = tr ? Unity::GameObjectOf(tr) : nullptr;
            return (go && ActiveInHierarchy(go)) ? go : nullptr;
        }
        // the parent went (a menu rebuild): the full search below finds where it lives now
    }
    void* go = Unity::Find(kVrcScreen);
    if (go) {
        void* tr = Unity::Transform(go);
        void* parent = tr ? Unity::Parent(tr) : nullptr;
        if (!w.known || w.root != (parent == nullptr) || w.parent.Get() != parent)
            Log::Writef("Info", OBF("[OG Loading] VRChat's loading screen lives %s -- polled there from now on."),
                        parent ? ("under '" + Unity::Name(Unity::GameObjectOf(parent)) + "'").c_str() : "at the scene root");
        w.known = true;
        w.root = parent == nullptr;
        w.parent.Set(parent);
    }
    return go;
}

// Five times a second: is a world load starting, or over?
void Poll(OgLoadingScreenModule& m) {
    State& st = g_st;
    double now = Engine::Time();
    void* local = Player::LocalApi();
    std::string key = World::Id();
    if (!key.empty()) key += ":" + World::Instance();

    if (!st.primed) {
        // Whatever is true when the module first looks is the starting point, not news: a mod
        // switched on in the middle of a session must not cover the screen for nothing.
        st.primed = true;
        st.lastKey = key;
        st.hadLocal = local != nullptr;
        st.lastSeen = local;
        return;
    }

    if (local) { st.nullSince = -1.0; st.hadLocal = true; st.lastSeen = local; }
    else if (st.nullSince < 0.0) st.nullSince = now;

    // START 1: your player has been gone for half a second -- VRChat unloads the world before it
    // joins the next one. Half a second, so a single missed read is never a load.
    bool left = st.hadLocal && !local && st.nullSince >= 0.0 && now - st.nullSince >= 0.5;
    // START 2: VRChat's own log says it is joining a world or instance it was not in (also the
    // first world after logging in, when there was no player to lose).
    bool joining = !key.empty() && key != st.lastKey;
    st.lastKey = key;
    if (left) { st.hadLocal = false; st.logStarts.clear(); st.loopWarned = false; }   // one start per departure; a real one resets the guard
    // THE LOOP GUARD (2026-10-07): the log's world changed three times in two minutes while your player
    // never left -- another VRChat's log being read, not loads -- so the log stops starting the overlay
    // until your player really leaves a world. (World follows this process's own log since 3.9.442; this
    // is the belt to those suspenders.)
    if (joining && !left) {
        std::erase_if(st.logStarts, [&](double t) { return now - t > 120.0 || t > now; });
        if (st.logStarts.size() >= 3) {
            if (!st.loopWarned) {
                st.loopWarned = true;
                Log::Warn(OBF("[OG Loading] the VRChat log changed worlds three times in two minutes while your player stayed: "
                          "log-triggered loading screens are paused until your player really leaves a world."));
            }
            joining = false;
        } else {
            st.logStarts.push_back(now);
        }
    }
    // START 3, THE EARLIEST: VRChat's own loading screen is up (it instantiates
    // ClassicLoadingScreen(Clone) at the very start of every load, its music with it) -- seconds
    // before the log line or the player's departure, which is how the song used to start late, after
    // VRChat's music had already played.
    bool vrcScreen = !st.active && FindVrcScreen() != nullptr;
    if (vrcScreen && !st.vrcScreenSeen) { st.vrcScreenSeen = true; Begin("VRChat's loading screen is up", false); }
    if (!vrcScreen && !st.active) st.vrcScreenSeen = false;
    if (left || joining) Begin(left ? "your player left the world" : "VRChat is joining a new world", false);

    if (!st.active || st.fading || st.preview) return;

    // END: your player is back -- a NEW one, or the same one after it was gone -- and has stayed
    // for the hold time.
    if (!local) { st.seenNull = true; st.backSince = -1.0; return; }
    if (st.seenNull || local != st.startLocal) {
        if (st.backSince < 0.0) st.backSince = now;
        if (now - st.backSince >= std::clamp(m.m_hold, 0.5f, 10.f)) FadeOut("you are in the world");
        return;
    }
    // A join line with no world change behind it (your player never left): not a load.
    if (now - st.shownAt > 8.0) FadeOut("no world change followed");
}

} // namespace

// ===================================================================================== module
OgLoadingScreenModule::OgLoadingScreenModule()
    : Module("OG Loading Screen", "the classic VRChat warp tunnel over the screen while a world loads (GodClient)")
{
    // BUILT IN, NOT A SETTING (owner): the loading screen -- song, detection -- is part of the mod.
    // Always on, no card for the module itself, nothing in the app or in mod_config.json can turn it off.
    m_enabled = true;
    m_locked = true;
    g_mod = this;
    // THE DANCER HAS HER OWN SWITCH (3.9.631, owner: "les gens veulent un toggle dans FUNNY pour ca"):
    // the only part of the loading screen people may hide. On by default; the saved value is kept.
    Config::Bool("OG Loading Screen", "Dancer", "the custom loading screen: the dancing Tachyon in the bottom-right corner and the loading song (the LOADING DANCER card in FUNNY)", &m_dancer);
    // THE SKY (3.9.632, owner: "un shader vraiment cool compatible VR et PC lors des chargements"): the client's
    // THE YOUTUBE LOADING SCREEN (3.9.633, owner: "custom loading screen video based, VRChat Archive by default or
    // YouTube"): a YouTube video on a screen in front of you while a world loads, instead of the loading song.
    // Off by default; the URL is a video or a playlist (one entry at random per load). loadingvideo.cpp.
    Config::Bool("OG Loading Screen", "Video", "the YouTube loading screen: the video of the URL below plays on a screen in front of you while a world loads, instead of the loading song (the LOADING VIDEO card in FUNNY); off = the VRChat Archive loading screen", &m_video);
    Config::Text("OG Loading Screen", "VideoUrl", "what the loading screen plays: a YouTube URL (one video; a playlist URL plays a different entry each load; resolved with yt-dlp before each load) or the path of a video file on this PC, played as is", &m_videoUrl);
    // A TEST SWITCH: shows the loading screen for four seconds, then goes back off by itself.
    Config::Bool("OG Loading Screen", "Preview", "test: shows the loading screen (sky, dancer, song) for four seconds, then switches itself back off", &m_preview);
}

namespace {
    // __try lives alone in these: a function holding C++ objects cannot carry one.
    int GuardedTick(OgLoadingScreenModule* m) {
        __try { m->Tick(); return 0; }
        __except (1) { return 1; }
    }
    int GuardedDrop() {
        __try {
            if (void* root = g_s.root.Get(); Unity::IsAlive(root)) { Unity::SetActive(root, false); Unity::Destroy(root); }
            return 0;
        }
        __except (1) { return 1; }
    }
}

void OgLoadingScreenModule::CutSong() {
    if (!g_st.active) return;
    MusicStop();
    FadeOut("the spawn sound takes over");
}

void OgLoadingScreenModule::OnUpdate() {
    if (!GuardedTick(this)) return;
    // A FAULT: say where, take the half-built overlay off the screen at once, and never build it
    // again this session -- the song and the load detection keep running.
    Log::Writef("Error", OBF("[OG Loading] faulted at step '%s' -- the overlay is taken down for this session "
                         "(the loading song keeps playing)."), g_step);
    g_dead = true;
    g_verbose = false;
    GuardedDrop();
}

void OgLoadingScreenModule::Tick() {
    State& st = g_st;
    double now = Engine::Time();
    float dt = (st.last < 0.0 || now < st.last) ? 0.016f : static_cast<float>(std::min(0.25, now - st.last));
    st.last = now;

    if (now >= st.nextPoll || now < st.nextPoll - 1.0) {
        st.nextPoll = now + 0.2;
        g_step = "poll";
        Poll(*this);
        // The YouTube loading screen keeps its next video resolved between loads (a worker thread; nothing
        // when the option is off or a fresh stream is ready).
        if (!st.active) { g_step = "prepare the video"; LoadingVideo::Prepare(m_video, m_videoUrl); }
    }

    // The song is decoded ahead of the first load (4.7 MB of PCM), so the moment a load starts costs
    // nothing more than pressing play.
    static bool warmed = false;
    if (!warmed && !st.active && now > 3.0) { warmed = true; g_step = "warm the song"; Audio::ClipFromResource("LOADING_MUSIC", "loading_song"); }

    // The preview: on for four seconds, then the switch is put back. Over a real load there is
    // nothing to preview, and the switch just goes back off.
    if (m_preview) {
        if (!st.active || (st.preview && st.fading)) {
            Begin("preview", true);
            if (st.active) st.previewUntil = now + 4.0;
            else m_preview = false;
        } else if (!st.preview) {
            m_preview = false;
        }
    }
    if (st.active && st.preview && !st.fading && (!m_preview || now >= st.previewUntil)) {
        m_preview = false;
        FadeOut("preview over");
    }

    if (!st.active) return;
    bool overlay = !g_dead && !st.buildFailed;
    // Torn down under us (it should not be: DontDestroyOnLoad) -- rebuild and carry on.
    if (overlay && !ScreenAlive()) {
        Step("rebuild");
        if (!Build()) { st.buildFailed = true; overlay = false; }
        else { Unity::SetActive(g_s.root.Get(), true); g_s.alpha = -1.f; }
    }
    if (!st.fading && now - st.shownAt > std::clamp(m_maxSeconds, 10.f, 180.f)) FadeOut("time limit");

    if (st.fading) {
        st.fade -= dt * 2.2f;
        if (st.fade <= 0.f) { Step("end"); End(); Log::Info(OBF("[OG Loading] down.")); return; }
    } else if (st.fade < 1.f) {
        st.fade = std::min(1.f, st.fade + dt * 3.f);
    }
    st.anim += dt * std::clamp(m_speed, 0.2f, 3.f);
    float a = SmoothStep(st.fade);

    if (overlay) {
        float sw = 1920.f, sh = 1080.f;
        ScreenUI::ScreenSize(sw, sh);
        if (sw < 1.f || sh < 1.f) { sw = 1920.f; sh = 1080.f; }
        Step("layout");
        Layout(sw, sh);
        Step("fade");
        if (std::fabs(a - g_s.alpha) > 0.002f) { g_s.alpha = a; SetF(g_s.group.Get(), OBF("set_alpha"), a); }
        if (kTunnel) { Step("animate"); Animate(st.anim, m_showText); }
        Step("dancer");
        ElShow(g_s.dancer, m_dancer);
        if (m_dancer) DancerTick(now);
    }

    // THE YOUTUBE LOADING SCREEN: the screen follows the camera and its sound the fade. Switched off
    // mid-load (the LOADING VIDEO card): the video stops and the song takes over. A video that never showed
    // a picture drops itself (loadingvideo.cpp) and the song takes over the same way.
    Step("video");
    bool videoWas = std::strcmp(LoadingVideo::State(), "playing") == 0;
    if (videoWas && !m_video) LoadingVideo::Stop();
    LoadingVideo::Tick(a, std::clamp(m_musicVolume, 0.f, 1.f));
    bool video = std::strcmp(LoadingVideo::State(), "playing") == 0;
    if (videoWas && !video && !st.fading) { Step("song after the video"); MusicStart(); }

    // The song rises and falls with the tunnel; what else plays is held muted under it (re-checked
    // twice a second: the loading music starts after the overlay, and a new world brings sounds).
    // Switched off mid-load (the LOADING DANCER card): the song stops and the other sounds come back.
    if ((!m_dancer || video) && LoadingTrack().IsPlaying()) { Step("song off"); LoadingTrack().Stop(); }
    if (m_music && m_dancer && !video) {
        Step("song volume");
        LoadingTrack().SetVolume(std::clamp(m_musicVolume, 0.f, 1.f) * a);
    }
    if (m_muteOthers && !st.fading && (video || (m_music && m_dancer))) {
        static double nextMute = 0.0;
        if (now >= nextMute || now < nextMute - 1.0) {
            nextMute = now + 0.5;
            Step("mute the other sounds");
            MuteOthers();
        }
    } else if (!m_dancer && !video && !g_muted.empty()) {
        Step("give the sounds back");
        RestoreOthers();
    }
    if (g_verbose) { g_verbose = false; Log::Info(OBF("[OG Loading] first frame fully drawn.")); }
    g_step = "idle";
}

void OgLoadingScreenModule::OnDisable() {
    MusicStop();
    LoadingVideo::Drop();
    DestroyScreen();
    g_st = State{};          // switched back on, it re-primes: nothing seen while off is news
    m_preview = false;
    Log::Info(OBF("[OG Loading] off -- overlay and textures destroyed."));
}

}
