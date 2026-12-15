#include "radar.hpp"
#include "obf.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "esp.hpp"
#include "gcref.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "panelskin.hpp"
#include "player.hpp"
#include "screenui.hpp"
#include "unity.hpp"
#include "vatags.hpp"
#include "wings.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// THE GODCLIENT RADAR, NATIVE.
//
// GodClient drew it with ImGui on its own D3D11 hook: circles, fans and text pushed into a draw list
// every frame. There is no draw list here -- everything on screen is a Unity UI element -- so the
// same picture is rebuilt from pieces that are MOVED rather than redrawn:
//
//   panel, header, footer pill, frame, glow    9-sliced rounded sprites generated in code
//   range rings + spokes                       one texture, baked at the panel's exact size
//   the sweep                                  one fan texture, rotated per frame
//   view cone, your arrow, the pulse ring      generated sprites; the pulse is scaled per frame
//   a blip                                     body (tinted) + cap (dark ring, shine) + chevron + name
//
// The panel is its own nested Canvas under VRChat's HUD canvas, so a blip moving every frame
// rebatches the radar's own quads, never the HUD's (the ESP pool lives there too). Sprites are made
// at the exact pixel size they are shown at: no scaling, no shimmer, no mipmaps needed.
namespace VRCA {

namespace {

constexpr float kPi      = 3.14159265f;
constexpr float kFont    = 15.f;     // GodClient's ImGui font size, in HUD units
constexpr int   kRound   = 14;       // corner radius of the panel: the HUD panels' own (PanelSkin::kFrameRadius)
constexpr size_t kMaxBlips = 96;

double Ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

// ===================================================================================== il2cpp
template <typename T> T Unbox(void* boxed) {
    return boxed ? *reinterpret_cast<T*>(static_cast<char*>(boxed) + 0x10) : T{};
}

// A method by class, name and exact parameter class names: UnityEngine has same-arity overloads
// (Sprite.Create, the Texture2D constructors) and the first one found is not always it.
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

// A method resolved on the object's REAL class chain (VRChat subclasses Image and the TMP text, and
// TMP overrides set_color), cached per (class, name). A small linear cache: a handful of classes and
// names, looked up every frame without a single allocation.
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

// Reference arguments go in as the object pointer itself, value arguments as a pointer to the value.
void Set1(void* obj, char const* name, void* arg) {
    if (!obj) return;
    if (void* m = On(obj, name, 1)) { void* a[1] = { arg }; Il2::Invoke(m, obj, a); }
}
void SetB(void* o, char const* n, bool v)  { Set1(o, n, &v); }
void SetI(void* o, char const* n, int v)   { Set1(o, n, &v); }
void SetF(void* o, char const* n, float v) { Set1(o, n, &v); }
void* Call0(void* obj, char const* name) {
    void* m = obj ? On(obj, name, 0) : nullptr;
    return m ? Il2::Invoke(m, obj, nullptr) : nullptr;
}

struct Tm {
    void* setLocalPos = nullptr, *setLocalRot = nullptr, *setLocalScale = nullptr;
    void* setPos = nullptr, *setRot = nullptr, *getForward = nullptr;
    void* setAsLast = nullptr, *getSibling = nullptr;
    void* goGetLayer = nullptr, *goSetLayer = nullptr, *goCtor = nullptr;
    void* camMain = nullptr, *compTransform = nullptr, *objNew = nullptr;
    bool  ready = false;
};
Tm& T() {
    static Tm t;
    if (t.ready) return t;
    t.ready = true;
    t.setLocalPos   = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localPosition"), 1);
    t.setLocalRot   = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localRotation"), 1);
    t.setLocalScale = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localScale"), 1);
    t.setPos        = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_position"), 1);
    t.setRot        = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_rotation"), 1);
    t.getForward    = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("get_forward"), 0);
    t.setAsLast     = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("SetAsLastSibling"), 0);
    t.getSibling    = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("GetSiblingIndex"), 0);
    t.goGetLayer    = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("get_layer"), 0);
    t.goSetLayer    = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("set_layer"), 1);
    t.goCtor        = Sig(OBF("UnityEngine.GameObject"), OBF(".ctor"), { "String" });
    t.camMain       = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_main"), 0);
    t.compTransform = Il2::FindMethod(OBF("UnityEngine.Component"), OBF("get_transform"), 0);
    t.objNew        = Il2::Export("il2cpp_object_new");
    return t;
}

void* ObjNew(void* klass) {
    Tm& t = T();
    return (t.objNew && klass) ? reinterpret_cast<void* (*)(void*)>(t.objNew)(klass) : nullptr;
}

void* NewGameObject(char const* name) {
    Tm& t = T();
    void* go = ObjNew(Il2::FindClass(OBF("UnityEngine.GameObject")));
    if (!go || !t.goCtor) return nullptr;
    void* a[1] = { Il2::NewString(name) };
    Il2::Invoke(t.goCtor, go, a);
    return Unity::IsAlive(go) ? go : nullptr;
}

void Vec3(void* method, void* obj, float x, float y, float z) {
    if (!method || !obj) return;
    float v[3] = { x, y, z };
    void* a[1] = { v };
    Il2::Invoke(method, obj, a);
}
void Quat(void* method, void* obj, float x, float y, float z, float w) {
    if (!method || !obj) return;
    float q[4] = { x, y, z, w };
    void* a[1] = { q };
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

// GodClient's radar, in THE C# MOD'S HUD PALETTE (Core/Hud.cs): pink -> violet on a near-black navy
// (owner: "comme le GodClient, avec les couleurs du mod C#, mon mauve violet rose"). The low alphas
// GodClient used vanished here (VRChat's canvases blend in linear space and the world map sits under
// them), so the grid, sweep and cone are drawn stronger.
constexpr Col kWhite       { 1.f, 1.f, 1.f, 1.f };
constexpr Col kBlack       { 0.f, 0.f, 0.f, 1.f };
constexpr Col kAccent      = Hex(0xB57BFF);                     // Hud.Pink
constexpr Col kAccent2     = Hex(0x8143E6);                     // Hud.Violet
constexpr Col kMauve       = Hex(0xC08BFF);                     // between them: rings and labels
constexpr Col kBg          { 0.043f, 0.043f, 0.078f, 0.95f };   // Hud.Body (alpha raised for linear blending)
constexpr Col kHead        { 0.086f, 0.075f, 0.137f, 0.97f };   // Hud.Head
constexpr Col kFrame       { 0.85f, 0.42f, 0.92f, 0.70f };      // pink-violet border
constexpr Col kLocal       = Hex(0xB57BFF);                     // you: the pink
constexpr Col kBlipDefault { 0.84f, 0.84f, 0.88f, 1.f };
constexpr Col kGold        { 1.f, 0.84f, 0.2f, 1.f };
constexpr Col kPosText     = Hex(0xE3C6FF);                     // pale mauve
constexpr Col kHeadText    { 0.827f, 0.643f, 1.000f, 1.f };     // the count in pink, as Hud.Panel drew it

// The rank colour the desktop client draws (Player::TrustHex), or the neutral blip colour.
Col RankCol(std::string const& trust) {
    std::string hex = Player::TrustHex(trust);
    if (hex.size() == 7 && hex[0] == '#')
        return Hex(static_cast<int>(std::strtoul(hex.c_str() + 1, nullptr, 16)));
    return kBlipDefault;
}

std::string HexTag(Col c) {
    char tag[24];
    std::snprintf(tag, sizeof tag, "<color=#%02X%02X%02X>", static_cast<int>(std::lround(c.r * 255.f)),
                  static_cast<int>(std::lround(c.g * 255.f)), static_cast<int>(std::lround(c.b * 255.f)));
    return tag;
}

// ===================================================================================== the ESP's rainbow
// THE RAINBOW IS THE ESP'S SIGNATURE, DECIDED THE SAME WAY: Archive Legendary members (while the
// ESP's LegendaryRainbow switch is on) and the ids listed in ESP/RainbowUsers, at the ESP's speed.
EspModule* Esp() {
    static EspModule* e = nullptr;
    static bool looked = false;
    if (!looked) {
        looked = true;
        for (Module* m : Engine::Modules())
            if (m->Name() == "ESP") { e = static_cast<EspModule*>(m); break; }
    }
    return e;
}

std::string Lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

bool RainbowFor(std::string const& userId) {
    if (userId.empty()) return false;
    EspModule* e = Esp();
    if ((!e || e->m_legendary) && VaTagsModule::IsLegendary(userId)) return true;
    if (e && !e->m_rainbowUsers.empty())
        return Lower(e->m_rainbowUsers).find(Lower(userId)) != std::string::npos;
    return false;
}

double RainbowBase() {
    EspModule* e = Esp();
    return Engine::Time() * static_cast<double>(e ? e->m_rainbowSpeed : 0.35f);
}
Col HueCol(double h) { return Hsv(static_cast<float>(h - std::floor(h)), 0.80f, 1.f); }

// "<color=#RRGGBB>x</color>" per character, the spectrum running along the word (as the ESP draws it).
std::string RainbowText(std::string const& s, double base) {
    std::string out;
    size_t n = 0;
    for (size_t i = 0; i < s.size(); ++n) {
        size_t len = 1;
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= 0xF0) len = 4; else if (c >= 0xE0) len = 3; else if (c >= 0xC0) len = 2;
        out += HexTag(HueCol(base + static_cast<double>(n) * 0.06));
        out.append(s, i, std::min(len, s.size() - i));
        out += "</color>";
        i += len;
    }
    return out;
}

// Counts code points, not bytes: cutting a UTF-8 name mid-sequence drew a garbage glyph before the
// ellipsis (GodClient's own note).
std::string Shorten(std::string const& s, int n) {
    if (n <= 1) return {};
    int cps = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) continue;
        if (++cps == n) return s.substr(0, i) + "\xE2\x80\xA6";
    }
    return s;
}

// ===================================================================================== bitmaps
float Clamp01(float v) { return v < 0.f ? 0.f : (v > 1.f ? 1.f : v); }

// Straight RGBA floats, rows bottom-up (Unity's order). Transparent pixels keep a base colour, so a
// bilinear sample at an edge never pulls in black.
struct Bitmap {
    int w = 0, h = 0;
    std::vector<float> px;
    Bitmap(int w_, int h_, Col base) : w(w_), h(h_), px(static_cast<size_t>(w_) * static_cast<size_t>(h_) * 4) {
        for (size_t i = 0; i < px.size(); i += 4) { px[i] = base.r; px[i + 1] = base.g; px[i + 2] = base.b; px[i + 3] = 0.f; }
    }
    // c painted over the pixel with `cover` of its alpha: the same blend Unity's UI shader does.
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
    std::vector<unsigned char> Bytes() const {
        std::vector<unsigned char> out(px.size());
        for (size_t i = 0; i < px.size(); ++i) out[i] = static_cast<unsigned char>(std::lround(Clamp01(px[i]) * 255.f));
        return out;
    }
};

// How much of the pixel [d-0.5, d+0.5] the band [c-w/2, c+w/2] covers. Exact in one dimension, so a
// line thinner than a pixel comes out fainter instead of vanishing or doubling.
float Band(float d, float c, float w) {
    return Clamp01(std::min(d + 0.5f, c + w * 0.5f) - std::max(d - 0.5f, c - w * 0.5f));
}
float Inside(float sd) { return Clamp01(0.5f - sd); }   // coverage of a shape, from its signed distance

// Signed distance to a rounded box (negative inside).
float BoxSd(float px, float py, float cx, float cy, float hx, float hy, float r) {
    float qx = std::fabs(px - cx) - hx + r, qy = std::fabs(py - cy) - hy + r;
    float ox = std::max(qx, 0.f), oy = std::max(qy, 0.f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.f) - r;
}

// Distance INTO a triangle (positive inside, negative outside), whatever its winding.
float TriIn(float px, float py, float ax, float ay, float bx, float by, float cx, float cy) {
    if ((bx - ax) * (cy - ay) - (by - ay) * (cx - ax) < 0.f) { std::swap(bx, cx); std::swap(by, cy); }
    auto edge = [&](float x0, float y0, float x1, float y1) {
        float ex = x1 - x0, ey = y1 - y0, len = std::sqrt(ex * ex + ey * ey);
        return len > 0.f ? (ex * (py - y0) - ey * (px - x0)) / len : 0.f;
    };
    return std::min({ edge(ax, ay, bx, by), edge(bx, by, cx, cy), edge(cx, cy, ax, ay) });
}

void PaintDisc(Bitmap& b, float cx, float cy, float r, Col c) {
    for (int y = 0; y < b.h; ++y)
        for (int x = 0; x < b.w; ++x) {
            float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
            float cov = Clamp01(r - std::sqrt(dx * dx + dy * dy) + 0.5f);
            if (cov > 0.f) b.Over(x, y, c, cov);
        }
}

// ===================================================================================== textures
// Every texture and sprite made here, destroyed with the panel: they are flagged HideAndDontSave so a
// world change cannot unload them under a live Image, which also means nothing else ever frees them.
std::vector<GcRef> g_assets;

void* NewTexture(Bitmap const& b) {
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
    bool mips = false;
    void* ca[4] = { &w, &h, &fmt, &mips };
    Il2::Invoke(ctor, tex, ca);
    if (!Unity::IsAlive(tex)) return nullptr;
    g_assets.emplace_back(tex);
    std::vector<unsigned char> bytes = b.Bytes();
    void* arr = arrNew(Il2::FindClass(OBF("System.Byte")), bytes.size());
    if (!arr) return nullptr;
    std::memcpy(static_cast<char*>(arr) + 0x20, bytes.data(), bytes.size());
    void* la[1] = { arr };
    Il2::Invoke(load, tex, la);
    if (wrap)   { int m = 1; void* a[1] = { &m }; Il2::Invoke(wrap, tex, a); }      // Clamp
    if (filter) { int m = 1; void* a[1] = { &m }; Il2::Invoke(filter, tex, a); }    // Bilinear
    bool updateMips = false, noLongerReadable = true;                               // drop the CPU copy
    void* aa[2] = { &updateMips, &noLongerReadable };
    Il2::Invoke(apply, tex, aa);
    if (flags) { int hide = 61; void* a[1] = { &hide }; Il2::Invoke(flags, tex, a); }
    return tex;
}

// A sprite and the size it is meant to be shown at (one texture pixel = one HUD unit).
struct Spr { void* sp = nullptr; float w = 0.f, h = 0.f; };

Spr MakeSprite(Bitmap const& b, float border) {
    static void* create = Sig(OBF("UnityEngine.Sprite"), "Create",
                              { "Texture2D", "Rect", "Vector2", "Single", "UInt32", "SpriteMeshType", "Vector4" });
    static void* flags  = Il2::FindMethod(OBF("UnityEngine.Object"), OBF("set_hideFlags"), 1);
    Spr s;
    s.w = static_cast<float>(b.w);
    s.h = static_cast<float>(b.h);
    void* tex = NewTexture(b);
    if (!tex || !create) return s;
    float rect[4] = { 0.f, 0.f, s.w, s.h };
    float pivot[2] = { 0.5f, 0.5f };
    float ppu = 100.f;
    unsigned int extrude = 0;
    int meshType = 0;                                   // FullRect: a quad, no tight mesh
    float bord[4] = { border, border, border, border };
    void* a[7] = { tex, rect, pivot, &ppu, &extrude, &meshType, bord };
    void* sp = Il2::Invoke(create, nullptr, a);
    if (!Unity::IsAlive(sp)) return s;
    if (flags) { int hide = 61; void* f[1] = { &hide }; Il2::Invoke(flags, sp, f); }
    g_assets.emplace_back(sp);
    s.sp = sp;
    return s;
}

void DestroyAssets() {
    for (auto& a : g_assets)
        if (void* o = a.Get(); Unity::IsAlive(o)) Unity::Destroy(o);
    g_assets.clear();
}

// ---------------------------------------------------------------------------------- the sprites
enum Corner { kTL = 1, kTR = 2, kBL = 4, kBR = 8, kAll = 15, kTop = kTL | kTR, kBottom = kBL | kBR };

// GodClient's Ui::Surface: a rounded rectangle, 9-sliceable, filled -- or only an inner stroke of
// `stroke` px (the frame and the pill's rim). Corners not in the mask stay square.
Spr RoundSprite(int R, int corners, float stroke) {
    int n = 2 * R + 4;
    Bitmap b(n, n, kWhite);
    float c = n * 0.5f;
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            float px = x + 0.5f, py = y + 0.5f;
            bool top = py >= c, left = px < c;
            int bit = top ? (left ? kTL : kTR) : (left ? kBL : kBR);
            float r = (corners & bit) ? static_cast<float>(R) : 0.f;
            float sd = BoxSd(px, py, c, c, c, c, r);
            float a = Inside(sd);
            if (stroke > 0.f) a -= Inside(sd + stroke);
            if (a > 0.f) b.Over(x, y, kWhite, a);
        }
    return MakeSprite(b, static_cast<float>(R + 1));
}

// GodClient's Ui::Shadow / Ui::GlowRect: light OUTSIDE a rounded rectangle, fading over `spread` px,
// nothing inside. Laid `spread` px larger than the rectangle on every side.
Spr HaloSprite(int R, int spread) {
    int n = 2 * (R + spread) + 4;
    Bitmap b(n, n, kWhite);
    float c = n * 0.5f, half = c - static_cast<float>(spread);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            float sd = BoxSd(x + 0.5f, y + 0.5f, c, c, half, half, static_cast<float>(R));
            if (sd <= -0.5f) continue;
            float f = Clamp01(1.f - sd / static_cast<float>(spread));
            float a = f * f * Clamp01(sd + 0.5f);
            if (a > 0.f) b.Over(x, y, kWhite, a);
        }
    return MakeSprite(b, static_cast<float>(R + spread + 1));
}

Spr DiscSprite(float r) {
    int n = 2 * static_cast<int>(std::ceil(r)) + 4;
    Bitmap b(n, n, kWhite);
    PaintDisc(b, n * 0.5f, n * 0.5f, r, kWhite);
    return MakeSprite(b, 0.f);
}

Spr RingSprite(float r, float w) {
    int n = 2 * static_cast<int>(std::ceil(r + w)) + 4;
    Bitmap b(n, n, kWhite);
    float c = n * 0.5f;
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            float dx = x + 0.5f - c, dy = y + 0.5f - c;
            float cov = Band(std::sqrt(dx * dx + dy * dy), r, w);
            if (cov > 0.f) b.Over(x, y, kWhite, cov);
        }
    return MakeSprite(b, 0.f);
}

// GodClient's AccentRule: a hairline that fades out toward both ends.
Spr RuleSprite() {
    Bitmap b(64, 2, kWhite);
    for (int y = 0; y < 2; ++y)
        for (int x = 0; x < 64; ++x) {
            float u = std::fabs((x + 0.5f) / 32.f - 1.f);
            b.Over(x, y, kWhite, Clamp01((1.f - u) * 3.f));
        }
    return MakeSprite(b, 0.f);
}

// THE C# HUD'S SIGNATURE (Hud.AccentBar): a pink -> violet rule across the top of the panel, solid.
Spr AccentBarSprite() {
    Bitmap b(64, 2, kAccent);
    for (int y = 0; y < 2; ++y)
        for (int x = 0; x < 64; ++x) b.Over(x, y, Mix(kAccent, kAccent2, (x + 0.5f) / 64.f), 1.f);
    return MakeSprite(b, 0.f);
}

// A blip's BODY, tinted with the player's colour: the two glow discs (0.10, then 0.18 over it) and
// the solid core, exactly GodClient's stack.
Spr BlipBodySprite(float bs) {
    int n = static_cast<int>(std::ceil(2.f * (bs + 5.f))) + 4;
    Bitmap b(n, n, kWhite);
    float c = n * 0.5f;
    PaintDisc(b, c, c, bs + 5.f, Alpha(kWhite, 0.10f));
    PaintDisc(b, c, c, bs + 2.5f, Alpha(kWhite, 0.18f));
    PaintDisc(b, c, c, bs, kWhite);
    return MakeSprite(b, 0.f);
}

// A blip's CAP, never tinted: the dark ring around the core and the small white shine on it. The
// same size as the body, so both centre on the blip.
Spr BlipCapSprite(float bs) {
    int n = static_cast<int>(std::ceil(2.f * (bs + 5.f))) + 4;
    Bitmap b(n, n, kBlack);
    float c = n * 0.5f;
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            float dx = x + 0.5f - c, dy = y + 0.5f - c, d = std::sqrt(dx * dx + dy * dy);
            float ring = Clamp01(bs + 1.2f - d + 0.5f) - Clamp01(bs - d + 0.5f);
            if (ring > 0.f) b.Over(x, y, Alpha(kBlack, 0.6f), ring);
        }
    PaintDisc(b, c - bs * 0.3f, c + bs * 0.3f, bs * 0.35f, Alpha(kWhite, 0.45f));
    return MakeSprite(b, 0.f);
}

// The height chevron, pointing up (flipped for a player below): a 7 px base, 3.5 px tall.
Spr ChevronSprite() {
    Bitmap b(9, 6, kWhite);
    for (int y = 0; y < 6; ++y)
        for (int x = 0; x < 9; ++x) {
            float cov = Clamp01(TriIn(x + 0.5f, y + 0.5f, 4.5f, 4.75f, 1.f, 1.25f, 8.f, 1.25f) + 0.5f);
            if (cov > 0.f) b.Over(x, y, kWhite, cov);
        }
    return MakeSprite(b, 0.f);
}

// The grid: faint crosshair spokes and three range rings, baked at the map's exact size.
Spr DialSprite(int S, float lim) {
    Bitmap b(S, S, kMauve);
    float c = S * 0.5f, edge = static_cast<float>(S) - 6.f;
    for (int y = 0; y < S; ++y)
        for (int x = 0; x < S; ++x) {
            float px = x + 0.5f, py = y + 0.5f;
            float sp = 0.f;
            if (px >= 6.f && px <= edge) sp = std::max(sp, Band(py, c, 1.f));
            if (py >= 6.f && py <= edge) sp = std::max(sp, Band(px, c, 1.f));
            if (sp > 0.f) b.Over(x, y, Alpha(kMauve, 0.16f), sp);
            float dx = px - c, dy = py - c, d = std::sqrt(dx * dx + dy * dy);
            for (int i = 1; i <= 3; ++i) {
                // The outer ring is the radar's edge: brighter and a little thicker.
                float ring = Band(d, lim * static_cast<float>(i) / 3.f, i == 3 ? 1.6f : 1.2f);
                if (ring > 0.f) b.Over(x, y, Alpha(kMauve, i == 3 ? 0.60f : 0.38f), ring);
            }
        }
    return MakeSprite(b, 0.f);
}

// The sweep, leading edge along +X: a fan whose alpha trails off counter-clockwise behind the edge
// (GodClient's 18 triangles, drawn continuous), plus the bright edge line. Rotated clockwise per frame.
Spr SweepSprite(float lim) {
    constexpr float kArc = 0.9f;
    int n = 2 * static_cast<int>(std::ceil(lim)) + 4;
    Bitmap b(n, n, kAccent);
    float c = n * 0.5f;
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            float dx = x + 0.5f - c, dy = y + 0.5f - c, d = std::sqrt(dx * dx + dy * dy);
            float rim = Clamp01(lim - d + 0.5f);
            if (rim <= 0.f) continue;
            float phi = std::atan2(dy, dx);
            if (phi >= 0.f && phi <= kArc) {
                float k = 1.f - phi / kArc;
                b.Over(x, y, Alpha(Mix(kAccent, kAccent2, phi / kArc), 0.26f * k * k), rim);   // pink edge, violet tail
            }
            if (dx >= 0.f) {
                float line = Band(dy, 0.f, 1.6f) * rim;
                if (line > 0.f) b.Over(x, y, Alpha(kAccent, 0.90f), line);
            }
        }
    return MakeSprite(b, 0.f);
}

// Your view cone: a triangle 1.24 rad wide, fading out from you (GodClient recoloured its vertices
// by distance; here the fade is baked).
Spr ConeSprite(float len) {
    int n = 2 * static_cast<int>(std::ceil(len)) + 4;
    Bitmap b(n, n, kLocal);
    float c = n * 0.5f, sx = std::sin(0.62f) * len, cy = std::cos(0.62f) * len;
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            float px = x + 0.5f, py = y + 0.5f;
            float cov = Clamp01(TriIn(px, py, c, c, c - sx, c + cy, c + sx, c + cy) + 0.5f);
            if (cov <= 0.f) continue;
            float d = std::sqrt((px - c) * (px - c) + (py - c) * (py - c));
            float k = 1.f - std::min(1.f, d / len);
            b.Over(x, y, Alpha(kLocal, 0.38f * k), cov);
        }
    return MakeSprite(b, 0.f);
}

// You: a dark arrow under a cyan one, pointing up.
Spr ArrowSprite() {
    constexpr int n = 22;
    Bitmap b(n, n, kLocal);
    float c = n * 0.5f;
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            float px = x + 0.5f, py = y + 0.5f;
            float dark = Clamp01(TriIn(px, py, c, c + 8.f, c - 5.5f, c - 5.f, c + 5.5f, c - 5.f) + 0.5f);
            if (dark > 0.f) b.Over(x, y, Alpha(kBlack, 0.7f), dark);
            float lit = Clamp01(TriIn(px, py, c, c + 6.5f, c - 4.f, c - 3.8f, c + 4.f, c - 3.8f) + 0.5f);
            // Pink, lightening toward the tip so the arrow reads as one shape on the pink cone.
            if (lit > 0.f) b.Over(x, y, Mix(kLocal, kWhite, Clamp01((py - (c - 3.8f)) / 10.3f) * 0.6f), lit);
        }
    return MakeSprite(b, 0.f);
}

// ===================================================================================== UI pieces
int g_layer = 5;     // the HUD's own layer: a camera-space HUD (VR) only draws what sits on it

void Layer(void* go) {
    Tm& t = T();
    if (!go || !t.goSetLayer) return;
    int l = g_layer;
    void* a[1] = { &l };
    Il2::Invoke(t.goSetLayer, go, a);
}

void* NewGo(char const* name, void* parentTr) {
    void* go = Ui::NewRect(name, parentTr);
    if (go) Layer(go);
    return go;
}

// A piece that may be written every frame: the last state applied is kept, so a frame where nothing
// changed costs no call at all.
struct El {
    GcRef go, rect, gfx;
    float x = 1e9f, y = 1e9f, sx = 1e9f, sy = 1e9f, rot = 1e9f;
    Col   c{ -1.f, -1.f, -1.f, -1.f };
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
void ElRot(El& e, float rad) {
    if (std::fabs(rad - e.rot) < 0.0005f) return;
    e.rot = rad;
    Quat(T().setLocalRot, e.rect.Get(), 0.f, 0.f, std::sin(rad * 0.5f), std::cos(rad * 0.5f));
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
void ElShow(El& e, bool on) {
    if (e.on == on) return;
    e.on = on;
    Unity::SetActive(e.go.Get(), on);
}

// Top-left placement in the panel's own coordinates, y DOWN (GodClient's ImGui layout, number for
// number).
void PlaceTL(void* rect, float x, float y, float w, float h) {
    Ui::SetAnchors(rect, 0.f, 1.f, 0.f, 1.f);
    Ui::SetPivot(rect, 0.f, 1.f);
    Ui::SetSize(rect, w, h);
    Ui::SetPos(rect, x, -y);
}
// Centred on a point, y DOWN from the panel's top-left.
void PlaceAt(void* rect, float cx, float cy, float w, float h) {
    Ui::SetAnchors(rect, 0.f, 1.f, 0.f, 1.f);
    Ui::SetPivot(rect, 0.5f, 0.5f);
    Ui::SetSize(rect, w, h);
    Ui::SetPos(rect, cx, -cy);
}
// Centred on a point relative to the parent's centre, y UP (the map's own frame).
void PlaceC(void* rect, float x, float y, float w, float h) {
    Ui::SetAnchors(rect, 0.5f, 0.5f, 0.5f, 0.5f);
    Ui::SetPivot(rect, 0.5f, 0.5f);
    Ui::SetSize(rect, w, h);
    Ui::SetPos(rect, x, y);
}

void* MakeImage(El& e, char const* name, void* parentTr, Spr const& s, Col c, bool sliced) {
    void* go = NewGo(name, parentTr);
    if (!go) return nullptr;
    void* img = Ui::Image(go, s.sp, { c.r, c.g, c.b, c.a });
    if (img && sliced) Ui::SetSliced(img);
    e.go.Set(go);
    e.rect.Set(Ui::RectOf(go));
    e.gfx.Set(img);
    e.c = c;
    return img;
}

void* MakeText(void* parentTr, char const* name, float size, int align, bool outlined, Col c) {
    void* tmp = Ui::Text(parentTr, name, size, align, outlined);
    if (!tmp) return nullptr;
    Layer(Unity::GameObjectOf(tmp));
    SetCol(tmp, c);
    return tmp;
}

// ===================================================================================== roster
// What the radar knows about a player. Identity (name, rank, friendship, rainbow) is resolved a few
// players per pass and re-checked every ten seconds; positions are sampled at 10 Hz and glide.
struct Track {
    std::string name, shortName, userId, trust;
    int    shortLen = -1;
    bool   known = false, isFriend = false, rainbow = false;
    double at = -99.0;
    Col    rank = kBlipDefault;
    float  wx = 0.f, wy = 0.f, wz = 0.f;      // latest sample, world position
    float  sx = 0.f, sz = 0.f;                // smoothed world position
    bool   snap = true;
    unsigned seen = 0;
};
std::unordered_map<void*, Track> g_tracks;
std::vector<void*> g_order;          // remote players in the latest sample
void*        g_local = nullptr;
Player::Vec3 g_me;                   // latest sample of your position
float        g_meX = 0.f, g_meZ = 0.f;   // ... smoothed like the blips
bool         g_meSnap = true;
unsigned     g_sampleNo = 0;
double       g_nextSample = 0.0, g_nextRoster = 0.0;

void Sample() {
    void* local = Player::LocalApi();
    if (local != g_local) {
        // Another instance (or none): every api seen before belongs to a world that is gone.
        g_tracks.clear();
        g_meSnap = true;
    }
    g_local = local;
    g_order.clear();
    if (!local) return;
    g_me = Player::Position(local);
    ++g_sampleNo;
    for (void* api : Player::AllApis()) {
        if (api == local) continue;
        if (g_order.size() >= kMaxBlips) break;
        Player::Vec3 p = Player::Position(api);
        if (p.x == 0.f && p.y == 0.f && p.z == 0.f) continue;     // a player whose objects are not built
        Track& t = g_tracks[api];
        t.wx = p.x; t.wy = p.y; t.wz = p.z;
        t.seen = g_sampleNo;
        g_order.push_back(api);
    }
    for (auto it = g_tracks.begin(); it != g_tracks.end();)
        it = it->second.seen == g_sampleNo ? std::next(it) : g_tracks.erase(it);
}

// INCREMENTAL, like the ESP's roster: Player::Trust walks the player's objects, so it is never asked
// for everybody at once. New players first (three per pass), then the oldest re-checks.
void Roster() {
    double now = Engine::Time();
    int budget = 3;
    auto resolve = [&](void* api, Track& t) {
        if (t.name.empty()) t.name = Player::DisplayName(api);
        if (t.userId.empty()) t.userId = Player::UserId(api);
        t.trust = Player::Trust(api);
        t.rank = RankCol(t.trust);
        t.isFriend = !t.userId.empty() && Player::IsFriend(t.userId);
        t.rainbow = RainbowFor(t.userId);
        t.shortLen = -1;
        t.known = !t.name.empty();          // a player still loading has no name yet: ask again soon
        t.at = now;
    };
    for (void* api : g_order) {
        if (budget <= 0) break;
        auto it = g_tracks.find(api);
        if (it != g_tracks.end() && !it->second.known) { resolve(api, it->second); --budget; }
    }
    for (void* api : g_order) {
        if (budget <= 0) break;
        auto it = g_tracks.find(api);
        if (it == g_tracks.end()) continue;
        Track& t = it->second;
        if (now - t.at > 10.0 || now < t.at) { resolve(api, t); --budget; }
    }
}

Col BlipColour(RadarModule const& m, Track const& t, double base) {
    if (t.rainbow) return HueCol(base);
    if (!m.m_rankColors) return kBlipDefault;
    if (m.m_friendGold && t.isFriend) return kGold;
    return t.rank;
}

// ===================================================================================== the panel
struct Layout {
    int   size = 0, headH = 0, footH = 0;
    int   width = 0;                   // the panel's width: the map square, or the VR HUD dock's full width
    float blip = 0.f;
    bool  grid = false;
    bool operator==(Layout const&) const = default;
};

struct BlipEl {
    El     root, body, cap, chev;
    GcRef  name, nameGo;
    std::string nameText;
    Col    nameCol{ -1.f, -1.f, -1.f, -1.f };
    double nameHue = -1.0;
    bool   nameOn = true;
    int    chevState = 2;          // -1 below you, 0 none, 1 above you; 2 = not applied yet
};

struct Panel {
    GcRef  root, rootRect, group, mapTr, blipsTr;
    El     sweep, cone, pulse, arrow, dotHalo, frameB, mapImg;
    GcRef  headRight, foot;
    GcRef  ringLbl[3];
    std::vector<BlipEl> blips;
    Layout layout;
    Spr    body, cap, chev;        // the blip sprites, shared by every blip
    std::string headRightText, footText;
    float  lblRange = -1.f, opacity = -1.f, offX = -1e9f, offY = -1e9f;
    int    corner = -1;
    unsigned footSample = 0;
    bool   shown = false;
    double siblingAt = -10.0;
};
Panel g_ui;

// THE HOST: VRChat's always-on HUD canvas -- the one the ESP draws on. Re-found at most every two
// seconds while it is missing (it does not exist outside a world).
GcRef  g_host;
bool   g_docked = false;               // VR HUD: with the INSTANCE LOG panel (a dock under it or its section)
bool   g_inside = false;               // ...as its bottom section (VrHud/Inside)
double g_hostAt = -10.0;
float  g_hostH = 1080.f;
double g_hostHAt = -10.0;

void* Host() {
    void* h = g_host.Get();
    if (Unity::IsAlive(h)) return h;
    // VR HUD (VrHudModule): the right dock in the QuickMenu, under the INSTANCE LOG panel -- on the
    // menu's own layer, so the headset draws it with the menu.
    if (g_docked) {
        void* d = VrHudModule::Dock(false);
        if (!d) return nullptr;
        g_host.Set(d);
        Tm& t = T();
        if (t.goGetLayer)
            if (void* r = Il2::Invoke(t.goGetLayer, Unity::GameObjectOf(d), nullptr)) g_layer = Unbox<int>(r);
        Ui::EnsureFont(Unity::GameObjectOf(d));
        Log::Writef("Info", OBF("[Radar] VR HUD dock found (layer %d) -- the panel is drawn under the INSTANCE LOG."), g_layer);
        return d;
    }
    double now = Engine::Time();
    if (now - g_hostAt < 2.0 && now >= g_hostAt) return nullptr;
    g_hostAt = now;
    void* ui = Unity::Find("UserInterface");
    void* hud = ui ? Unity::FindChild(Unity::Transform(ui), "UnscaledUI/HudContent") : nullptr;
    void* canvasTr = hud ? Unity::ChildByName(hud, "Canvas") : nullptr;
    if (!hud) return nullptr;                           // the font comes from it, whatever the host
    // ON DESKTOP, THE MOD'S OWN OVERLAY (ScreenUI::OverlayHost): VRChat switches its HUD off while the
    // QuickMenu is open, and the radar went with it (owner: "quand j'ouvre mon quick menu le HUD se
    // désactive"). In VR, VRChat's HUD (camera space) is the only canvas the headset sees.
    void* own = ScreenUI::OverlayHost();
    h = own ? own : (canvasTr ? canvasTr : hud);
    g_host.Set(h);
    Tm& t = T();
    if (!own && t.goGetLayer)
        if (void* r = Il2::Invoke(t.goGetLayer, Unity::GameObjectOf(h), nullptr)) g_layer = Unbox<int>(r);
    // The font every text here uses, borrowed from a live VRChat text (Ui::Text's own rule).
    if (!Ui::EnsureFont(Unity::GameObjectOf(hud))) Ui::EnsureFont(ui);
    g_hostHAt = -10.0;
    Log::Writef("Info", OBF("[Radar] %s found (layer %d) -- the panel is drawn there."),
                own ? "own overlay canvas" : "HUD canvas", g_layer);
    return h;
}

void MapTeardown(char const* why);

void DestroyPanel() {
    MapTeardown("panel destroyed");
    PanelSkin::UnregisterFrame(g_ui.frameB.gfx.Get());
    if (void* root = g_ui.root.Get(); Unity::IsAlive(root)) Unity::Destroy(root);
    g_ui = Panel{};
    DestroyAssets();
}

// The VR HUD's dock and section are exactly the docked radar: its header (its own, or the side
// panels' 46 inside), the full-width square and the readout.
static_assert(static_cast<int>(kFont + 12.f) + static_cast<int>(PanelSkin::kSideW) +
              static_cast<int>(kFont + 10.f) == static_cast<int>(VrHudModule::kDockH),
              "VrHudModule::kDockH is the docked radar's height");
static_assert(static_cast<int>(VrHudModule::kSectionHeadH) + static_cast<int>(PanelSkin::kSideW) +
              static_cast<int>(kFont + 10.f) == static_cast<int>(VrHudModule::kSectionH),
              "VrHudModule::kSectionH is the radar section's height");

Layout Wanted(RadarModule const& m, void* host) {
    double now = Engine::Time();
    if (now - g_hostHAt > 1.0 || now < g_hostHAt) {
        g_hostHAt = now;
        // get_rect is a RectTransform icall: never hand it a plain Transform.
        static void* rtClass = Il2::FindClass(OBF("UnityEngine.RectTransform"));
        float w = 0.f, h = 0.f;
        if (rtClass && Il2::ClassOfObject(host) == rtClass && Ui::RectSize(host, w, h) && h > 100.f) g_hostH = h;
    }
    Layout L;
    // Inside, the header is the side panels' own (PanelSkin's 46), so the section reads as theirs.
    L.headH = m.m_header ? static_cast<int>(g_inside ? VrHudModule::kSectionHeadH : kFont + 12.f) : 0;
    L.footH = m.m_position ? static_cast<int>(kFont + 10.f) : 0;
    float size = m.m_size;
    if (size < 1.f) size = std::clamp(g_hostH * 0.30f, 240.f, 460.f);      // GodClient's auto size
    size = std::clamp(size, 160.f, 700.f);
    // VR HUD: a TRUE SQUARE (owner: "pas un vrai carré pur") the INSTANCE LOG's full width.
    if (g_docked) size = PanelSkin::kSideW;
    L.size  = static_cast<int>(size + 0.5f) & ~1;     // even: the centre falls on a pixel corner
    L.width = L.size;
    L.blip  = std::clamp(std::round(m.m_blipSize * 4.f) / 4.f, 2.f, 10.f);
    L.grid  = m.m_grid;
    return L;
}

// "RADAR" in the accent gradient, letter by letter, bold.
std::string Title() {
    static char const kWord[] = "RADAR";
    constexpr int n = 5;
    std::string out = "<b>";
    for (int i = 0; i < n; ++i) {
        out += HexTag(Mix(Mix(kAccent, kAccent2, static_cast<float>(i) / (n - 1)), kWhite, 0.25f));
        out += kWord[i];
        out += "</color>";
    }
    return out + "</b>";
}

bool AddBlip() {
    Panel& p = g_ui;
    void* parent = p.blipsTr.Get();
    if (!Unity::IsAlive(parent) || !p.body.sp) return false;
    BlipEl b;
    void* go = NewGo("Blip", parent);
    if (!go) return false;
    b.root.go.Set(go);
    b.root.rect.Set(Ui::RectOf(go));
    void* tr = b.root.rect.Get();
    PlaceC(tr, 0.f, 0.f, 1.f, 1.f);
    float bs = p.layout.blip;
    MakeImage(b.body, "Body", tr, p.body, kWhite, false);
    PlaceC(b.body.rect.Get(), 0.f, 0.f, p.body.w, p.body.h);
    MakeImage(b.cap, "Cap", tr, p.cap, kWhite, false);
    PlaceC(b.cap.rect.Get(), 0.f, 0.f, p.cap.w, p.cap.h);
    MakeImage(b.chev, "Chevron", tr, p.chev, kWhite, false);
    PlaceC(b.chev.rect.Get(), 0.f, 0.f, p.chev.w, p.chev.h);
    if (void* tmp = MakeText(tr, "Name", kFont * 0.82f, Ui::kAlignLeft, true, kWhite)) {
        void* nr = Ui::RectOf(Unity::GameObjectOf(tmp));
        Ui::SetAnchors(nr, 0.5f, 0.5f, 0.5f, 0.5f);
        Ui::SetPivot(nr, 0.f, 0.5f);
        Ui::SetSize(nr, 220.f, 18.f);
        Ui::SetPos(nr, bs + 4.f, 0.f);
        b.name.Set(tmp);
        b.nameGo.Set(Unity::GameObjectOf(tmp));
    }
    p.blips.push_back(std::move(b));
    return true;
}

bool Build(Layout const& L, void* host) {
    double t0 = Ms();
    DestroyPanel();
    Panel& p = g_ui;
    p.layout = L;
    float S = static_cast<float>(L.size), headH = static_cast<float>(L.headH), footH = static_cast<float>(L.footH);
    float W = static_cast<float>(std::max(L.width, L.size));     // the map square sits in the middle
    float totalH = headH + S + footH;
    float radius = S * 0.5f, lim = radius - 6.f;

    void* rootGo = NewGo("VRCA_Radar", host);
    if (!rootGo) return false;
    void* rootRect = Ui::RectOf(rootGo);
    p.root.Set(rootGo);
    p.rootRect.Set(rootRect);
    Ui::SetSize(rootRect, W, totalH);
    // A NESTED CANVAS: everything the radar moves per frame rebatches this canvas only. NOT ON THE VR
    // HUD DOCK: in the QuickMenu's world-space canvas a nested canvas is drawn under the parent's own
    // graphics, and the card vanished behind the INSTANCE LOG it lies over (3.9.524, measured live:
    // built, active, in place, invisible). There it is drawn in the menu's canvas, like EVENTS.
    if (!g_docked)
        if (void* cv = Unity::AddComponent(rootGo, OBF("UnityEngine.Canvas")))
            SetI(cv, OBF("set_additionalShaderChannels"), 1 | 8 | 16);      // TexCoord1 | Normal | Tangent (TMP)
    if (void* g = Unity::AddComponent(rootGo, OBF("UnityEngine.CanvasGroup"))) {
        p.group.Set(g);
        SetB(g, OBF("set_blocksRaycasts"), false);
        SetB(g, OBF("set_interactable"), false);
    }
    void* tr = rootRect;
    El tmp;     // static pieces: built and left alone (the root owns them)

    // NO SHADOW OF ITS OWN: the three HUD panels wear nothing but their frame, and the radar's dark
    // halo underneath made its edge read heavier than theirs (owner: "les mêmes bords que les 3
    // autres HUD"). The glow is the frame's, laid last -- see "Frame" below.
    (void)totalH;

    // Header: tinted bar, accent rule, pulsing dot, RADAR, range and count. DOCKED (the VR HUD), it
    // is the INSTANCE LOG's own section: straight across (the accent line divides the two), the side
    // panels' header size, white title, and no frame of its own -- the panel's frame encloses it.
    bool sec = g_inside;
    if (L.headH > 0) {
        if (Spr s = RoundSprite(kRound, sec ? 0 : kTop, 0.f); s.sp) {
            MakeImage(tmp, "Header", tr, s, kHead, true);
            PlaceTL(tmp.rect.Get(), 0.f, 0.f, W, headH);
        }
        if (Spr s = AccentBarSprite(); s.sp) {
            MakeImage(tmp, "AccentBar", tr, s, kWhite, false);
            if (sec) PlaceTL(tmp.rect.Get(), 7.f, 0.f, W - 14.f, 3.f);      // PanelSkin's accent
            else PlaceTL(tmp.rect.Get(), kRound * 0.5f, 0.f, W - kRound, 2.f);
        }
        if (Spr s = RuleSprite(); s.sp) {
            MakeImage(tmp, "Rule", tr, s, Alpha(kMauve, 0.55f), false);
            PlaceTL(tmp.rect.Get(), 0.f, headH - 1.f, W, 1.f);
        }
        float dotX = sec ? 16.5f : 12.f;                                      // PanelSkin's 9-unit dot at 12
        if (Spr s = DiscSprite(sec ? 7.f : 4.f); s.sp) {
            MakeImage(p.dotHalo, "DotHalo", tr, s, Alpha(kAccent, 0.35f), false);
            PlaceAt(p.dotHalo.rect.Get(), dotX, headH * 0.5f, s.w, s.h);
        }
        if (Spr s = DiscSprite(sec ? 4.5f : 2.5f); s.sp) {
            MakeImage(tmp, "Dot", tr, s, kAccent, false);
            PlaceAt(tmp.rect.Get(), dotX, headH * 0.5f, s.w, s.h);
        }
        if (void* t = MakeText(tr, "Title", sec ? 22.f : kFont * 0.92f, Ui::kAlignLeft, sec, kWhite)) {
            if (sec) PlaceTL(Ui::RectOf(Unity::GameObjectOf(t)), 30.f, 0.f, 200.f, headH);
            else PlaceTL(Ui::RectOf(Unity::GameObjectOf(t)), 22.f, 0.f, 120.f, headH);
            Ui::SetText(t, sec ? std::string("<color=#F2F5FC><b>RADAR</b></color>") : Title());
        }
        if (void* t = MakeText(tr, "Range", sec ? 19.f : kFont * 0.85f, Ui::kAlignRight, sec, kHeadText)) {
            if (sec) PlaceTL(Ui::RectOf(Unity::GameObjectOf(t)), W - 12.f - 220.f, 0.f, 220.f, headH);
            else PlaceTL(Ui::RectOf(Unity::GameObjectOf(t)), W - 10.f - 160.f, 0.f, 160.f, headH);
            p.headRight.Set(t);
        }
    }

    // The map square: body, then everything that lives in the map's own frame (centre origin, y up),
    // clipped to the square like GodClient's PushClipRect.
    if (Spr s = RoundSprite(kRound, L.headH > 0 ? kBottom : kAll, 0.f); s.sp) {
        MakeImage(tmp, "Body", tr, s, kBg, true);
        PlaceTL(tmp.rect.Get(), 0.f, headH, W, S);
    }
    void* mapGo = NewGo("Map", tr);
    if (!mapGo) return false;
    void* mapR = Ui::RectOf(mapGo);
    PlaceAt(mapR, W * 0.5f, headH + S * 0.5f, S, S);
    Unity::AddComponent(mapGo, OBF("UnityEngine.UI.RectMask2D"));
    p.mapTr.Set(mapR);

    // The world map (hidden until a first render). Laid out a diagonal wide so it can turn with you
    // and still cover the square.
    if (void* mgo = NewGo("WorldMap", mapR)) {
        void* raw = Unity::AddComponent(mgo, OBF("UnityEngine.UI.RawImage"));
        p.mapImg.go.Set(mgo);
        p.mapImg.rect.Set(Ui::RectOf(mgo));
        p.mapImg.gfx.Set(raw);
        if (raw) SetB(raw, OBF("set_raycastTarget"), false);
        PlaceC(p.mapImg.rect.Get(), 0.f, 0.f, S * 1.4143f, S * 1.4143f);
        ElShow(p.mapImg, false);
    }

    if (L.grid) {
        if (Spr s = DialSprite(L.size, lim); s.sp) {
            MakeImage(tmp, "Dial", mapR, s, kWhite, false);
            PlaceC(tmp.rect.Get(), 0.f, 0.f, s.w, s.h);
        }
        for (int i = 0; i < 3; ++i) {
            float rr = lim * static_cast<float>(i + 1) / 3.f;
            if (void* t = MakeText(mapR, "RingLabel", kFont * 0.7f, 257 /* TopLeft */, false, Alpha(Mix(kMauve, kWhite, 0.3f), 0.85f))) {
                void* lr = Ui::RectOf(Unity::GameObjectOf(t));
                Ui::SetAnchors(lr, 0.5f, 0.5f, 0.5f, 0.5f);
                Ui::SetPivot(lr, 0.f, 1.f);
                Ui::SetSize(lr, 48.f, 14.f);
                Ui::SetPos(lr, 3.f, rr - 1.f);
                p.ringLbl[i].Set(t);
            }
        }
        if (Spr s = SweepSprite(lim); s.sp) {
            MakeImage(p.sweep, "Sweep", mapR, s, kWhite, false);
            PlaceC(p.sweep.rect.Get(), 0.f, 0.f, s.w, s.h);
        }
    }

    if (Spr s = ConeSprite(lim * 0.55f); s.sp) {
        MakeImage(p.cone, "Cone", mapR, s, kWhite, false);
        PlaceC(p.cone.rect.Get(), 0.f, 0.f, s.w, s.h);
    }

    if (void* bgo = NewGo("Blips", mapR)) {
        void* br = Ui::RectOf(bgo);
        PlaceC(br, 0.f, 0.f, S, S);
        p.blipsTr.Set(br);
    }
    p.body = BlipBodySprite(L.blip);
    p.cap  = BlipCapSprite(L.blip);
    p.chev = ChevronSprite();

    // You, over the blips: the expanding pulse ring and the arrow.
    if (Spr s = RingSprite(19.f, 1.4f); s.sp) {
        MakeImage(p.pulse, "Pulse", mapR, s, kLocal, false);
        PlaceC(p.pulse.rect.Get(), 0.f, 0.f, s.w, s.h);
    }
    if (Spr s = ArrowSprite(); s.sp) {
        MakeImage(p.arrow, "You", mapR, s, kWhite, false);
        PlaceC(p.arrow.rect.Get(), 0.f, 0.f, s.w, s.h);
    }

    // THE FRAME IS THE PANELS' OWN (PanelSkin::FrameSprite): the crisp pink-to-violet border and the
    // violet halo the INSTANCE LOG and PLAYERS wear, baked at this panel's size -- owner: "le contour
    // de l'instance panel est good, pas celui du radar". Laid last, so it draws over everything.
    if (void* fs = sec ? nullptr : PanelSkin::FrameSprite(static_cast<int>(W), static_cast<int>(headH + S))) {
        float b = PanelSkin::kFrameBleed;
        Spr s{ fs, W + 2.f * b, headH + S + 2.f * b };
        MakeImage(p.frameB, "Frame", tr, s, kWhite, false);
        PlaceTL(p.frameB.rect.Get(), -b, -b, W + 2.f * b, headH + S + 2.f * b);
        // Kept in step with the HUD panels' frames: the rainbow flow while the rainbow menu runs,
        // the pink-violet border otherwise (PanelSkin::RainbowFrames handles both).
        PanelSkin::RegisterFrame(p.frameB.gfx.Get(), static_cast<int>(W), static_cast<int>(headH + S));
    }

    // The position readout: a pill under the panel.
    if (L.footH > 0) {
        float py = headH + S + 4.f, ph = kFont + 6.f;
        int pr = static_cast<int>(ph * 0.5f);
        float px = sec ? 10.f : 0.f;          // inside: clear of the panel's rounded bottom corners
        if (Spr s = RoundSprite(pr, kAll, 0.f); s.sp) {
            MakeImage(tmp, "Pill", tr, s, Alpha(kBg, kBg.a * 0.9f), true);
            PlaceTL(tmp.rect.Get(), px, py, W - 2.f * px, ph);
        }
        if (Spr s = RoundSprite(pr, kAll, 1.f); s.sp) {
            MakeImage(tmp, "PillRim", tr, s, Alpha(kAccent2, 0.70f), true);
            PlaceTL(tmp.rect.Get(), px, py, W - 2.f * px, ph);
        }
        if (void* t = MakeText(tr, "Position", kFont * 0.85f, 514 /* Center */, false, kPosText)) {
            PlaceTL(Ui::RectOf(Unity::GameObjectOf(t)), px, py, W - 2.f * px, ph);
            p.foot.Set(t);
        }
    }

    Tm& t = T();
    if (t.setAsLast) Il2::Invoke(t.setAsLast, rootRect, nullptr);
    p.shown = true;
    Log::Writef("Info", OBF("[Radar] panel built: %d px (%d wide%s), header %s, readout %s, grid %s, blip %.2f px, "
                "%zu texture(s) -- %.1f ms."), L.size, static_cast<int>(W), g_docked ? ", VR HUD dock" : "",
                L.headH ? "on" : "off", L.footH ? "on" : "off",
                L.grid ? "on" : "off", L.blip, g_assets.size() / 2, Ms() - t0);
    return true;
}

void ShowPanel(bool on) {
    Panel& p = g_ui;
    if (p.shown == on) return;
    p.shown = on;
    Unity::SetActive(p.root.Get(), on);
}

void Place(RadarModule const& m) {
    Panel& p = g_ui;
    // 4: the VR HUD section, from the panel's bottom edge; 5: the dock under the panel, from its top.
    int c = g_inside ? 4 : g_docked ? 5 : std::clamp(m.m_corner, 0, 3);
    float ox = m.m_offsetX, oy = m.m_offsetY;
    if (c != p.corner || ox != p.offX || oy != p.offY) {
        p.corner = c; p.offX = ox; p.offY = oy;
        void* r = p.rootRect.Get();
        if (c == 4) {
            Ui::SetAnchors(r, 0.5f, 0.f, 0.5f, 0.f);       // the section's bottom: the panel's bottom edge
            Ui::SetPivot(r, 0.5f, 0.f);
            Ui::SetPos(r, 0.f, 0.f);
        } else if (c == 5) {
            Ui::SetAnchors(r, 0.5f, 1.f, 0.5f, 1.f);
            Ui::SetPivot(r, 0.5f, 1.f);
            Ui::SetPos(r, 0.f, 0.f);
        } else {
            float ax = (c == 1 || c == 3) ? 1.f : 0.f, ay = (c == 0 || c == 1) ? 1.f : 0.f;
            Ui::SetAnchors(r, ax, ay, ax, ay);
            Ui::SetPivot(r, ax, ay);
            Ui::SetPos(r, ax > 0.5f ? -ox : ox, ay > 0.5f ? -oy : oy);
        }
    }
    float op = std::clamp(m.m_opacity, 0.1f, 1.f);
    if (std::fabs(op - p.opacity) > 0.002f) {
        p.opacity = op;
        SetF(p.group.Get(), OBF("set_alpha"), op);
    }
}

// ===================================================================================== camera yaw
// Camera.main's horizontal facing. The camera itself is re-asked once a second (a photo camera or a
// VR switch can change it); its forward vector every frame.
bool Forward(float& fx, float& fz) {
    static GcRef camTr;
    static double at = -10.0;
    Tm& t = T();
    double now = Engine::Time();
    void* tr = camTr.Get();
    if (!Unity::IsAlive(tr) || now - at > 1.0 || now < at) {
        at = now;
        void* cam = t.camMain ? Il2::Invoke(t.camMain, nullptr, nullptr) : nullptr;
        tr = (Unity::IsAlive(cam) && t.compTransform) ? Il2::Invoke(t.compTransform, cam, nullptr) : nullptr;
        if (!Unity::IsAlive(tr)) tr = nullptr;
        camTr.Set(tr);
    }
    if (!tr || !t.getForward) return false;
    void* r = Il2::Invoke(t.getForward, tr, nullptr);
    if (!r) return false;
    auto const* f = reinterpret_cast<float const*>(static_cast<char*>(r) + 0x10);
    float len = std::sqrt(f[0] * f[0] + f[2] * f[2]);
    if (len < 1e-4f) return false;            // looking straight up or down: keep the last facing
    fx = f[0] / len;
    fz = f[2] / len;
    return true;
}

float g_fwdX = 0.f, g_fwdZ = 1.f;     // last good facing

// ===================================================================================== world map
// GodClient's world view, without the D3D11 plumbing: Unity renders the camera into a RenderTexture
// and a RawImage shows it. NORTH-UP, ALWAYS: the image is turned and slid with you every frame, so
// the costly render only has to keep up with the world, not with your mouse.
struct MapCam {
    GcRef  go, cam, tr, rt;
    void*  local = nullptr;
    int    res = 0;
    double next = 0.0;
    float  cx = 0.f, cz = 0.f;           // world point the last render was centred on
    float  cy = 0.f;                     // ...its height
    float  half = 0.f, height = 0.f;     // the view it was rendered with (range, camera height)
    double lastRender = -10.0;
    bool   rendered = false, failed = false;
};
MapCam g_map;

// What the map shows: the world, never players, UI or mirrors (a mirror would render the world a
// second time). GodClient's "World only" preset, layer for layer.
int WorldMask() {
    int m = (1 << 0) | (1 << 4) | (1 << 8) | (1 << 11) | (1 << 13) | (1 << 14) | (1 << 17);
    m &= ~((1 << 5) | (1 << 12) | (1 << 9) | (1 << 10) | (1 << 15) | (1 << 16) | (1 << 18));
    return m;
}

void MapTeardown(char const* why) {
    bool had = static_cast<bool>(g_map.go) || static_cast<bool>(g_map.rt);
    if (void* raw = g_ui.mapImg.gfx.Get(); Unity::IsAlive(raw)) Set1(raw, OBF("set_texture"), nullptr);
    ElShow(g_ui.mapImg, false);
    if (void* cam = g_map.cam.Get(); Unity::IsAlive(cam)) Set1(cam, OBF("set_targetTexture"), nullptr);
    if (void* rt = g_map.rt.Get(); Unity::IsAlive(rt)) {
        Call0(rt, "Release");
        Unity::Destroy(rt);
    }
    if (void* go = g_map.go.Get(); Unity::IsAlive(go)) Unity::Destroy(go);
    bool failed = g_map.failed;
    g_map = MapCam{};
    g_map.failed = failed;
    if (had) Log::Writef("Info", OBF("[Radar] world map camera torn down (%s)."), why);
}

bool MapEnsure(RadarModule const& m) {
    int res = std::clamp(m.m_mapRes, 128, 1024);
    if (Unity::IsAlive(g_map.cam.Get()) && Unity::IsAlive(g_map.rt.Get()) && g_map.res == res) return true;
    if (g_map.go || g_map.rt) MapTeardown(g_map.res != res ? "resolution changed" : "lost");
    if (g_map.failed) return false;

    auto fail = [](char const* what) {
        g_map.failed = true;
        Log::Writef("Warning", OBF("[Radar] world map unavailable: %s -- the blips still work."), what);
        MapTeardown("failed");
        return false;
    };
    // NOT DontDestroyOnLoad: the camera belongs to the world it looks at and goes with it.
    void* go = NewGameObject("VRCA_RadarMapCamera");
    if (!go) return fail("could not create the camera object");
    g_map.go.Set(go);
    void* cam = Unity::AddComponent(go, OBF("UnityEngine.Camera"));
    if (!cam) return fail("could not add a Camera");
    g_map.cam.Set(cam);
    g_map.tr.Set(Unity::Transform(go));
    SetB(cam, OBF("set_enabled"), false);               // rendered by hand, never by Unity's own loop
    SetB(cam, OBF("set_orthographic"), true);
    SetF(cam, OBF("set_nearClipPlane"), 0.3f);
    SetI(cam, OBF("set_clearFlags"), 2);                // SolidColor
    float bg[4] = { 0.03f, 0.03f, 0.05f, 1.f };
    Set1(cam, OBF("set_backgroundColor"), bg);
    SetI(cam, OBF("set_cullingMask"), WorldMask());
    SetB(cam, OBF("set_useOcclusionCulling"), false);
    SetB(cam, OBF("set_allowHDR"), false);
    SetB(cam, OBF("set_allowMSAA"), false);
    SetF(cam, OBF("set_depth"), -100.f);

    static void* rtCtor = Sig(OBF("UnityEngine.RenderTexture"), OBF(".ctor"), { "Int32", "Int32", "Int32" });
    void* rt = rtCtor ? ObjNew(Il2::FindClass(OBF("UnityEngine.RenderTexture"))) : nullptr;
    if (!rt) return fail("RenderTexture(int, int, int) missing");
    int w = res, h = res, depth = 16;
    void* ra[3] = { &w, &h, &depth };
    Il2::Invoke(rtCtor, rt, ra);
    if (!Unity::IsAlive(rt)) return fail("RenderTexture refused");
    g_map.rt.Set(rt);
    SetI(rt, OBF("set_hideFlags"), 61);
    SetI(rt, OBF("set_filterMode"), 1);
    Call0(rt, "Create");
    Set1(cam, OBF("set_targetTexture"), rt);
    if (void* raw = g_ui.mapImg.gfx.Get()) Set1(raw, OBF("set_texture"), rt);
    g_map.res = res;
    g_map.local = g_local;
    g_map.rendered = false;
    Log::Writef("Info", OBF("[Radar] world map camera built (%dx%d, layer mask 0x%X)."), res, res, WorldMask());
    return true;
}

// Game thread, the main tick (a camera render inside the canvas pass is asking for trouble).
void MapTick(RadarModule& m) {
    bool want = m.m_worldMap && g_local && Unity::IsAlive(g_ui.root.Get()) && g_ui.mapImg.gfx;
    if (!want) {
        if (g_map.go || g_map.rt) MapTeardown(m.m_worldMap ? "not in a world" : "switched off");
        if (!m.m_worldMap) g_map.failed = false;    // switching it off and on is the retry
        return;
    }
    if (g_map.local && g_map.local != g_local) MapTeardown("world changed");
    // Docked in the closed QuickMenu, nobody sees the map: no render (the camera is kept for the next open).
    if (g_docked && !VrHudModule::Open()) return;
    if (!MapEnsure(m)) return;

    double now = Engine::Time();
    double period = 1.0 / static_cast<double>(std::clamp(m.m_mapRefresh, 1, 30));
    if (now < g_map.next && now >= g_map.next - 2.0) return;
    g_map.next = now + period;

    void* cam = g_map.cam.Get();
    void* tr = g_map.tr.Get();
    if (!Unity::IsAlive(cam) || !Unity::IsAlive(tr)) { MapTeardown("camera destroyed"); return; }
    Panel const& p = g_ui;
    float S = static_cast<float>(p.layout.size);
    float lim = S * 0.5f - 6.f;
    float scale = lim / std::max(5.f, m.m_range);                // HUD units per metre
    float half = (S * 0.5f * 1.4143f) / scale;                   // metres from the centre to the image edge
    float height = std::clamp(m.m_mapHeight, 10.f, 300.f);

    // STANDING STILL, THE SAME VIEW (perf pass, owner: "plus optimisé, aucune différence pour le joueur").
    // Between renders the image already slides and turns with you; within 25 cm of where it was rendered,
    // with the same range and height, a new render draws exactly the same view -- it would only refresh
    // what moves in the world (a door, a thrown pickup). Those keep Radar/MapStillRefresh renders a second;
    // the moment you move, every refresh renders as before.
    if (g_map.rendered && m.m_mapStillRefresh > 0 && half == g_map.half && height == g_map.height &&
        std::fabs(g_me.x - g_map.cx) < 0.25f && std::fabs(g_me.z - g_map.cz) < 0.25f &&
        std::fabs(g_me.y - g_map.cy) < 0.25f) {
        double still = 1.0 / static_cast<double>(std::clamp(m.m_mapStillRefresh, 1, 30));
        if (now - g_map.lastRender < still && now >= g_map.lastRender) return;
    }
    Tm& t = T();
    Vec3(t.setPos, tr, g_me.x, g_me.y + height, g_me.z);
    Quat(t.setRot, tr, 0.70710678f, 0.f, 0.f, 0.70710678f);      // Euler(90, 0, 0): straight down, north up
    SetF(cam, OBF("set_orthographicSize"), half);
    SetF(cam, OBF("set_farClipPlane"), height + std::max(50.f, half));
    double t0 = Ms();
    Call0(cam, "Render");
    double ms = Ms() - t0;
    g_map.cx = g_me.x;
    g_map.cz = g_me.z;
    g_map.cy = g_me.y;
    g_map.half = half;
    g_map.height = height;
    g_map.lastRender = now;
    if (!g_map.rendered) {
        g_map.rendered = true;
        Log::Writef("Info", OBF("[Radar] world map: first render %.1f ms (%d per second)."), ms, std::clamp(m.m_mapRefresh, 1, 30));
    }
    static double slowAt = -100.0;
    if (ms > 8.0 && now - slowAt > 30.0) {
        slowAt = now;
        Log::Writef("Warning", OBF("[Radar] world map render took %.1f ms -- lower Radar/MapRefresh or MapResolution "
                    "if frames suffer."), ms);
    }
}

// ===================================================================================== drawing
double g_lastDraw = -1.0;
Layout g_want;
double g_wantAt = 0.0, g_buildAt = -10.0;
bool   g_buildSaid = false;
struct Cost { double sum = 0.0, max = 0.0; int n = 0; double at = -1.0; } g_cost;

void Draw(RadarModule& m) {
    double t0 = Ms();
    double now = Engine::Time();
    float dt = (g_lastDraw < 0.0 || now < g_lastDraw) ? 0.016f : static_cast<float>(std::min(0.1, now - g_lastDraw));
    g_lastDraw = now;

    if (now >= g_nextSample || now < g_nextSample - 1.0) { g_nextSample = now + 0.1; Sample(); }
    if (now >= g_nextRoster || now < g_nextRoster - 1.0) { g_nextRoster = now + 0.2; Roster(); }

    // A DESKTOP <-> VR HUD switch, or between its two layouts (VrHudModule), rebuilds the panel on
    // the other host.
    bool docked = VrHudModule::Dock(false) != nullptr;
    bool inside = docked && VrHudModule::Inside();
    if (docked != g_docked || inside != g_inside) {
        g_docked = docked;
        g_inside = inside;
        DestroyPanel();
        g_host.Set(nullptr);
        g_hostAt = -10.0;
        g_buildAt = -10.0;
    }
    if (!g_local) { ShowPanel(false); return; }        // not in a world: nothing to show, nothing to look up
    void* host = Host();
    if (!host) { ShowPanel(false); return; }
    // Docked, the panel is part of the QuickMenu: nothing on screen to move while it is closed.
    if (g_docked && !VrHudModule::Open()) return;

    // BUILD, AND REBUILD ONLY WHEN THE LAYOUT CHANGES -- and only once a slider has settled, so a
    // dragged size does not regenerate every texture on every frame of the drag.
    Layout want = Wanted(m, host);
    bool alive = Unity::IsAlive(g_ui.root.Get());
    if (!alive || !(want == g_ui.layout)) {
        if (!(want == g_want)) { g_want = want; g_wantAt = now; }
        bool settled = now - g_wantAt >= 0.3 || now < g_wantAt;
        if (!alive || settled) {
            if (now - g_buildAt < 2.0 && now >= g_buildAt && !alive) return;
            g_buildAt = now;
            if (!Build(want, host)) {
                if (!g_buildSaid) { g_buildSaid = true; Log::Warn(OBF("[Radar] the panel could not be built on the HUD.")); }
                DestroyPanel();
                return;
            }
        }
    }
    Panel& p = g_ui;
    ShowPanel(true);
    Place(m);

    // Stay on top of the HUD's own children (the ESP adds lines to the same canvas as it grows).
    if (now - p.siblingAt > 2.0 || now < p.siblingAt) {
        p.siblingAt = now;
        Tm& t = T();
        void* rr = p.rootRect.Get();
        if (t.getSibling && t.setAsLast && rr &&
            Unbox<int>(Il2::Invoke(t.getSibling, rr, nullptr)) != Unity::ChildCount(host) - 1)
            Il2::Invoke(t.setAsLast, rr, nullptr);
    }

    Layout const& L = p.layout;
    float S = static_cast<float>(L.size), lim = S * 0.5f - 6.f;
    float range = std::max(5.f, m.m_range);
    float scale = lim / range;
    float bs = L.blip;
    float follow = 1.f - std::exp(-14.f * dt);
    float tm = static_cast<float>(now);

    // ---- texts that change rarely
    if (void* hr = p.headRight.Get()) {
        char buf[64];
        // Inside, bold like the side panels' counts.
        std::snprintf(buf, sizeof buf, g_inside ? "<b>%d m  \xC2\xB7  %d</b>" : "%d m  \xC2\xB7  %d",
                      static_cast<int>(range + 0.5f), static_cast<int>(g_order.size()));
        if (p.headRightText != buf) { p.headRightText = buf; Ui::SetText(hr, p.headRightText); }
    }
    if (std::fabs(range - p.lblRange) > 0.01f) {
        p.lblRange = range;
        for (int i = 0; i < 3; ++i)
            if (void* lt = p.ringLbl[i].Get()) {
                char buf[16];
                std::snprintf(buf, sizeof buf, "%.0f", range * static_cast<float>(i + 1) / 3.f);
                Ui::SetText(lt, buf);
            }
    }
    if (void* ft = p.foot.Get(); ft && p.footSample != g_sampleNo) {
        p.footSample = g_sampleNo;
        char buf[96];
        std::snprintf(buf, sizeof buf, "X %.1f   Y %.1f   Z %.1f", g_me.x, g_me.y, g_me.z);
        if (p.footText != buf) { p.footText = buf; Ui::SetText(ft, p.footText); }
    }

    // ---- your facing: forward is up unless north-up
    float fx = g_fwdX, fz = g_fwdZ;
    if (Forward(fx, fz)) { g_fwdX = fx; g_fwdZ = fz; }
    float yaw = std::atan2(g_fwdX, g_fwdZ);
    float fwdX = 0.f, fwdZ = 1.f;
    if (!m.m_northUp) { fwdX = g_fwdX; fwdZ = g_fwdZ; }
    float rightX = fwdZ, rightZ = -fwdX;
    float youRot = m.m_northUp ? -yaw : 0.f;

    // ---- animation
    if (p.sweep.go) ElRot(p.sweep, -std::fmod(tm * 1.6f, 2.f * kPi));
    if (p.pulse.go) {
        float pulse = std::fmod(tm * 0.8f, 1.f);
        ElScale(p.pulse, (5.f + pulse * 14.f) / 19.f, (5.f + pulse * 14.f) / 19.f);
        ElColor(p.pulse, Alpha(kLocal, 0.5f * (1.f - pulse)));
    }
    if (p.dotHalo.go) {
        float hp = 0.5f + 0.5f * std::sin(tm * 3.f);
        ElScale(p.dotHalo, (3.f + hp) / 4.f, (3.f + hp) / 4.f);
    }
    // (The frame is never tinted here: its sprite carries the colours, PanelSkin swaps them.)
    if (p.cone.go)  ElRot(p.cone, youRot);
    if (p.arrow.go) ElRot(p.arrow, youRot);

    // ---- you, smoothed like everybody else
    if (g_meSnap || std::fabs(g_me.x - g_meX) > 30.f || std::fabs(g_me.z - g_meZ) > 30.f) {
        g_meX = g_me.x; g_meZ = g_me.z; g_meSnap = false;
    } else {
        g_meX += (g_me.x - g_meX) * follow;
        g_meZ += (g_me.z - g_meZ) * follow;
    }

    // ---- the world map image, turned and slid to where its render was taken
    if (g_map.rendered && p.mapImg.go) {
        float ex = g_map.cx - g_meX, ez = g_map.cz - g_meZ;
        ElShow(p.mapImg, true);
        ElPos(p.mapImg, (ex * rightX + ez * rightZ) * scale, (ex * fwdX + ez * fwdZ) * scale);
        ElRot(p.mapImg, m.m_northUp ? 0.f : yaw);
        ElColor(p.mapImg, Alpha(kWhite, std::clamp(m.m_mapOpacity, 0.05f, 1.f)));
    }

    // ---- blips
    double base = RainbowBase();
    double hq = std::floor(base * 40.0) / 40.0;     // the rainbow text is re-tagged 40 times a loop, not per frame
    int nameLen = std::clamp(m.m_nameMaxLen, 4, 30);
    size_t slot = 0;
    int made = 0;
    for (void* api : g_order) {
        auto it = g_tracks.find(api);
        if (it == g_tracks.end()) continue;
        Track& tk = it->second;
        if (slot >= p.blips.size()) {
            if (made >= 6 || !AddBlip()) break;     // a join wave is spread over a few frames
            ++made;
        }
        BlipEl& b = p.blips[slot++];

        if (tk.snap) { tk.sx = tk.wx; tk.sz = tk.wz; tk.snap = false; }
        else { tk.sx += (tk.wx - tk.sx) * follow; tk.sz += (tk.wz - tk.sz) * follow; }
        float ex = tk.sx - g_meX, ez = tk.sz - g_meZ, ey = tk.wy - g_me.y;
        float rx = (ex * rightX + ez * rightZ) * scale, ry = (ex * fwdX + ez * fwdZ) * scale;
        bool pinned = std::fabs(rx) > lim || std::fabs(ry) > lim;
        float px = std::clamp(rx, -lim, lim), py = std::clamp(ry, -lim, lim);

        float alpha = pinned ? 0.55f : 1.f;
        bool other = m.m_heightTint && std::fabs(ey) > 2.f;
        if (other) alpha *= std::max(0.45f, 1.f - (std::fabs(ey) - 2.f) * 0.05f);
        Col c = BlipColour(m, tk, base);

        ElShow(b.root, true);
        ElPos(b.root, px, py);
        ElColor(b.body, Alpha(c, alpha));
        ElColor(b.cap, Alpha(kWhite, alpha));

        int chev = other ? (ey > 0.f ? 1 : -1) : 0;
        if (chev != b.chevState) {
            b.chevState = chev;
            ElShow(b.chev, chev != 0);
            if (chev) {
                float cy = bs + 5.f + 1.75f;
                ElPos(b.chev, 0.f, chev > 0 ? cy : -cy);
                ElScale(b.chev, 1.f, chev > 0 ? 1.f : -1.f);
            }
        }
        if (chev) ElColor(b.chev, Alpha(c, alpha));

        // Names: never for a blip pinned to the rim, where they would pile into a smear.
        if (tk.shortLen != nameLen) { tk.shortName = Shorten(tk.name, nameLen); tk.shortLen = nameLen; }
        bool showName = m.m_names && !pinned && !tk.shortName.empty() && b.name;
        if (showName != b.nameOn) { b.nameOn = showName; Unity::SetActive(b.nameGo.Get(), showName); }
        if (showName) {
            if (tk.rainbow) {
                if (hq != b.nameHue || b.nameText.empty()) {
                    b.nameHue = hq;
                    std::string text = RainbowText(tk.shortName, hq);
                    if (text != b.nameText) { b.nameText = std::move(text); Ui::SetText(b.name.Get(), b.nameText); }
                }
            } else if (b.nameText != tk.shortName) {
                b.nameText = tk.shortName;
                b.nameHue = -1.0;
                Ui::SetText(b.name.Get(), b.nameText);
            }
            Col nc = tk.rainbow ? Alpha(kWhite, alpha) : Alpha(Mix(c, kWhite, 0.35f), alpha);
            if (!Same(nc, b.nameCol)) { b.nameCol = nc; SetCol(b.name.Get(), nc); }
        }
    }
    for (size_t j = slot; j < p.blips.size(); ++j) ElShow(p.blips[j].root, false);

    // ---- the cost, said once a minute while the radar is on (GodClient's "22 fps" lesson)
    double ms = Ms() - t0;
    g_cost.sum += ms; ++g_cost.n;
    if (ms > g_cost.max) g_cost.max = ms;
    if (g_cost.at < 0.0 || now < g_cost.at) g_cost.at = now;
    if (now - g_cost.at >= 60.0) {
        Log::Writef("Info", OBF("[Radar] cost per frame over 60 s: avg %.3f ms, max %.2f ms, %zu blip(s)."),
                    g_cost.n ? g_cost.sum / g_cost.n : 0.0, g_cost.max, slot);
        g_cost = Cost{};
        g_cost.at = now;
    }
}

} // namespace

// ===================================================================================== module
RadarModule::RadarModule()
    : Module("Radar", "top-down minimap of nearby players, turning with your view (GodClient's radar)")
{
    m_enabled = true;      // on by default (owner); its on/off is then kept in mod_config.json
    Config::Float("Radar", "Range", "How far the radar reaches, in metres from you to the outer ring.",
                  &m_range, 5.f, 200.f);
    Config::Float("Radar", "Size",
                  "Size of the radar square in pixels. 0 = scale with the screen (30% of its height, 240-460).",
                  &m_size, 0.f, 700.f);
    Config::Int("Radar", "Corner", "Screen corner: 0 = top left, 1 = top right, 2 = bottom left, 3 = bottom right.",
                &m_corner, 0, 3);
    Config::Float("Radar", "OffsetX", "Distance from the side of the screen, in pixels.", &m_offsetX, 0.f, 2000.f);
    Config::Float("Radar", "OffsetY", "Distance from the top or bottom of the screen, in pixels.", &m_offsetY, 0.f, 2000.f);
    Config::Float("Radar", "Opacity", "Opacity of the whole radar panel.", &m_opacity, 0.1f, 1.f);
    Config::Bool("Radar", "Names",
                 "Each player's name beside their blip. Hidden for blips pinned to the rim, where names would pile up.",
                 &m_names);
    Config::Int("Radar", "NameLength", "Longest name shown, in characters; longer names end with an ellipsis.",
                &m_nameMaxLen, 4, 30);
    Config::Bool("Radar", "NorthUp",
                 "Keep north up instead of turning with you; your view cone then shows where you face.", &m_northUp);
    Config::Bool("Radar", "HeightMarkers",
                 "Fade players above or below you and mark them with a small chevron pointing their way.", &m_heightTint);
    Config::Bool("Radar", "RankColors", "Colour each blip by trust rank (off: one neutral colour).", &m_rankColors);
    Config::Bool("Radar", "FriendGold", "Friends are drawn gold, over their rank colour.", &m_friendGold);
    Config::Float("Radar", "BlipSize", "Radius of a player's blip, in pixels.", &m_blipSize, 2.f, 10.f);
    Config::Bool("Radar", "Grid", "Range rings with their distances, crosshair spokes and the rotating sweep.", &m_grid);
    Config::Bool("Radar", "Header", "The RADAR title bar with the range and the player count.", &m_header);
    Config::Bool("Radar", "Position", "Your X / Y / Z position under the radar.", &m_position);
    Config::Bool("Radar", "WorldMap",
                 "A top-down picture of the world under the blips, from a second camera parked above you (the C# "
                 "radar's map). The one part of the radar that costs frames: switch it off in a heavy world.", &m_worldMap);
    Config::Int("Radar", "MapStillRefresh",
                "World map renders per second while you stand still (the view is the same; it only refreshes "
                "what moves in the world). 0 = always MapRefresh.", &m_mapStillRefresh, 0, 30);
    Config::Int("Radar", "MapRefresh",
                "World map renders per second. The image turns and slides with you between renders, so a low "
                "value stays smooth.", &m_mapRefresh, 1, 30);
    Config::Int("Radar", "MapResolution", "World map texture size in pixels (higher is sharper and slower).",
                &m_mapRes, 128, 1024);
    Config::Float("Radar", "MapHeight",
                  "How high above you the map camera sits, in metres (lower it to see under a roof).",
                  &m_mapHeight, 10.f, 300.f);
    Config::Float("Radar", "MapOpacity", "Opacity of the world map under the blips.", &m_mapOpacity, 0.05f, 1.f);
}

void RadarModule::OnUpdate() {
    MapTick(*this);
    // Without the late phase on this build, the panel is drawn from here instead -- a frame behind
    // the camera beats nothing at all.
    if (!Engine::LateTicking()) Draw(*this);
}

void RadarModule::OnLateUpdate() {
    Draw(*this);
}

void RadarModule::OnDisable() {
    DestroyPanel();
    g_tracks.clear();
    g_order.clear();
    g_local = nullptr;
    g_meSnap = true;
    g_lastDraw = -1.0;
    g_buildAt = -10.0;
    g_map.failed = false;
    Log::Info(OBF("[Radar] off -- panel, textures and world map destroyed."));
}

}
