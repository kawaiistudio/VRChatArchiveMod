#include "qmmascot.hpp"
#include "obf.hpp"
#include "engine.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "panelskin.hpp"
#include "unity.hpp"

#include <algorithm>

namespace VRCA {

namespace {
    void* Getter(void* obj, char const* name) {
        for (void* k = obj ? Il2::ClassOfObject(obj) : nullptr; k; k = Il2::ClassParent(k))
            if (void* m = Il2::FindMethodIn(k, name, 0)) return Il2::Invoke(m, obj, nullptr);
        return nullptr;
    }
    void Setter(void* obj, char const* name, void* arg) {
        for (void* k = obj ? Il2::ClassOfObject(obj) : nullptr; k; k = Il2::ClassParent(k))
            if (void* m = Il2::FindMethodIn(k, name, 1)) { void* a[1] = { arg }; Il2::Invoke(m, obj, a); return; }
    }

    // Rem's texture: the soundboard heart picture (SB_ICON_HEART), through the shared sprite cache.
    void* RemTexture() {
        void* sp = Ui::SpriteFromImage(Ui::Resource("SB_ICON_HEART"));
        return sp ? Getter(sp, OBF("get_texture")) : nullptr;
    }

    bool SizeOf(void* rt, float out[2]) {
        void* r = rt ? Getter(rt, OBF("get_sizeDelta")) : nullptr;
        if (!r) return false;
        out[0] = *reinterpret_cast<float*>(static_cast<char*>(r) + 0x10);
        out[1] = *reinterpret_cast<float*>(static_cast<char*>(r) + 0x14);
        return true;
    }
}

QmMascotModule::QmMascotModule()
    : Module("QM Mascot", "Rem with her heart peeks over the QuickMenu instead of VRChat+'s thank-you cat")
{
    m_enabled = true;
    m_locked = true;
}

void QmMascotModule::Restore() {
    void* front = m_front.Get();
    if (m_applied && front && Unity::IsAlive(front)) {
        Setter(front, OBF("set_texture"), m_frontTex.Get());
        Setter(front, OBF("set_material"), m_frontMat.Get());
        if (m_frontSize[0] > 0.f) Ui::SetSize(Ui::RectOf(Unity::GameObjectOf(front)), m_frontSize[0], m_frontSize[1]);
    }
    void* back = m_back.Get();
    if (m_applied && back && Unity::IsAlive(back)) Unity::SetBehaviourEnabled(back, m_backWasOn);
    m_applied = false;
    m_front.Reset(); m_back.Reset(); m_frontTex.Reset(); m_frontMat.Reset();
}

void QmMascotModule::OnDisable() { Restore(); }

void QmMascotModule::OnUpdate() {
    double now = Engine::Time();
    if (now < m_next && now >= m_next - 10.0) return;
    m_next = now + 0.5;

    // The live layers, found again whenever VRChat rebuilt the QuickMenu.
    void* front = m_front.Get();
    if (!front || !Unity::IsAlive(front)) {
        m_applied = false;
        m_front.Reset(); m_back.Reset();
        void* qm = Unity::Find("Canvas_QuickMenu(Clone)");
        void* ch = qm ? Unity::FindChild(Unity::Transform(qm), "CanvasGroup/Container/ThankYouCharacter/Character") : nullptr;
        if (!ch) return;
        void* frontTr = Unity::FindChild(ch, "VRCat_Front");
        void* backTr  = Unity::FindChild(ch, "VRCat_Back");
        front = frontTr ? Unity::GetComponent(Unity::GameObjectOf(frontTr), OBF("UnityEngine.UI.RawImage")) : nullptr;
        void* back = backTr ? Unity::GetComponent(Unity::GameObjectOf(backTr), OBF("UnityEngine.UI.RawImage")) : nullptr;
        if (!front) return;
        m_front.Set(front);
        if (back) m_back.Set(back);
    }

    void* rem = RemTexture();
    if (!rem) {
        if (!m_said) { m_said = true; Log::Warn(OBF("[QmMascot] the Rem picture could not be made into a texture -- the cat stays.")); }
        return;
    }

    void* cur = Getter(front, OBF("get_texture"));
    if (cur != rem) {
        // What VRChat put there (its state textures change): kept for the switch-off, then ours.
        if (!m_applied) {
            m_frontTex.Set(cur);
            m_frontMat.Set(Getter(front, OBF("get_material")));
            SizeOf(Ui::RectOf(Unity::GameObjectOf(front)), m_frontSize);
            if (void* back = m_back.Get()) m_backWasOn = Unity::BehaviourEnabled(back);
        }
        Setter(front, OBF("set_texture"), rem);
        Setter(front, OBF("set_material"), nullptr);                 // the default UI material: the cat's own shader is not for her
        Ui::SetColor(front, { 1.f, 1.f, 1.f, 1.f });
        // Her picture is square; the cat's front layer is 160 x 187.5. Square, as tall as the layer.
        float side = m_frontSize[1] > 0.f ? m_frontSize[1] : 180.f;
        Ui::SetSize(Ui::RectOf(Unity::GameObjectOf(front)), side, side);
        if (!m_applied) Log::Info(OBF("[QmMascot] Rem with her heart peeks over the QuickMenu (VRChat+'s cat replaced)."));
        m_applied = true;
    }
    // The cat's back half (drawn behind the window) stays hidden.
    if (void* back = m_back.Get(); back && Unity::IsAlive(back) && Unity::BehaviourEnabled(back))
        Unity::SetBehaviourEnabled(back, false);
}

// ===================================================================== the wing mascot
namespace {
    // The sheet tachyon_sheet.png (tools: scratchpad gif_to_sheet.py on the workshop GIF): cells left to
    // right, top to bottom.
    constexpr int   kFrames = 41, kCols = 8, kRows = 6;
    constexpr float kCellW = 219.f, kCellH = 337.f, kPad = 2.f, kSheetW = 1784.f, kSheetH = 2046.f;
    constexpr double kFrameSeconds = 1.0 / 35.0;     // owner: "a 35 fps" (the GIF itself says 30 ms)
    static_assert(kFrames <= kCols * kRows, "the sheet holds every frame");

    void* WindowTr(void*& wingTr) {
        wingTr = nullptr;
        void* qm = Unity::Find("Canvas_QuickMenu(Clone)");
        if (!qm)
            if (void* ui = Unity::Find("UserInterface"))
                if (void* t = Unity::ChildByName(Unity::Transform(ui), "Canvas_QuickMenu(Clone)")) qm = Unity::GameObjectOf(t);
        void* window = qm ? Unity::FindChild(Unity::Transform(qm), "CanvasGroup/Container/Window") : nullptr;
        if (window) wingTr = Unity::ChildByName(window, "Wing_Left");
        return window;
    }
}

WingMascotModule::WingMascotModule()
    : Module("Tachyon Mascot", "Agnes Tachyon dances on top of the QuickMenu's left wing")
{
    m_enabled = true;
}

void WingMascotModule::OnDisable() {
    if (void* img = m_img.Get(); img && Unity::IsAlive(img)) Unity::Destroy(Unity::GameObjectOf(img));
    m_img.Reset();
    m_frame = -1;
}

bool WingMascotModule::Build() {
    void* wingTr = nullptr;
    void* window = WindowTr(wingTr);
    if (!window || !wingTr) return false;
    void* sp = Ui::SpriteFromImage(Ui::Resource("MASCOT_TACHYON"));
    void* tex = sp ? Getter(sp, OBF("get_texture")) : nullptr;
    if (!tex) {
        Log::Warn(OBF("[WingMascot] the Tachyon sheet could not be made into a texture."));
        m_fails = 1000;                              // a missing resource does not come back: stop trying
        return false;
    }
    if (void* old = Unity::ChildByName(window, "VA_WingMascot")) Unity::Destroy(Unity::GameObjectOf(old));
    void* go = Ui::NewRect("VA_WingMascot", window);
    if (!go) return false;
    void* img = Unity::AddComponent(go, OBF("UnityEngine.UI.RawImage"));
    if (!img) { Unity::Destroy(go); return false; }
    Setter(img, OBF("set_texture"), tex);
    Ui::SetColor(img, { 1.f, 1.f, 1.f, 1.f });
    Ui::SetRaycast(img, false);                      // clicks go to the menu under her
    void* rt = Ui::RectOf(go);
    Ui::SetAnchors(rt, 0.5f, 0.5f, 0.5f, 0.5f);      // Window's pivot is its centre: positions are from there
    Ui::SetPivot(rt, 0.5f, 0.f);                     // her feet
    static void* last = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("SetAsLastSibling"), 0);
    if (last) Il2::Invoke(last, Unity::Transform(go), nullptr);   // drawn over the wing
    m_img.Set(img);
    m_frame = -1;
    m_openW = 0.f;
    m_shown = true;
    Log::Info(OBF("[WingMascot] Agnes Tachyon is on the QuickMenu's left wing."));
    return true;
}

void WingMascotModule::OnUpdate() {
    double now = Engine::Time();
    void* img = m_img.Get();
    if (!img || !Unity::IsAlive(img)) {
        m_img.Reset();
        if (now < m_nextTry && now >= m_nextTry - 5.0) return;
        m_nextTry = now + 3.0;
        if (m_fails > 40) return;
        if (!Build()) { ++m_fails; return; }
        m_fails = 0;
        img = m_img.Get();
    }
    void* go = Unity::GameObjectOf(img);
    // only while the QuickMenu is open
    static void* activeIn = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("get_activeInHierarchy"), 0);
    if (activeIn) {
        void* r = Il2::Invoke(activeIn, go, nullptr);
        if (!r || *(static_cast<unsigned char*>(r) + 0x10) == 0) return;
    }

    // STANDING ON THE WING, EXACTLY AS THE OWNER PLACED HER (his screenshot, 2026-10-11): 1.07 x the open
    // wing's width tall, centred over it 3% of that width to the left, her feet 2.5% of her height above
    // its top edge. Sized off the widest the wing was seen OPEN, so the slide never shrinks her.
    // FOLDED WING, NO MASCOT (owner: "se desactiver quand le panel se replie"): under 60% of that width
    // the picture is switched off, and back on when the wing opens again.
    void* tr = Unity::Transform(go);
    void* window = Unity::Parent(tr);
    void* wingTr = window ? Unity::ChildByName(window, "Wing_Left") : nullptr;
    float minX = 0.f, maxX = 0.f, minY = 0.f, maxY = 0.f;
    if (!wingTr || !PanelSkin::RectIn(wingTr, window, minX, maxX, minY, maxY)) return;
    float wide = maxX - minX;
    if (wide > m_openW) m_openW = wide;
    bool open = m_openW > 120.f && wide >= m_openW * 0.6f;
    if (open != m_shown) {
        m_shown = open;
        Unity::SetBehaviourEnabled(img, open);
    }
    if (!open) return;
    float h = m_openW * 1.07f;
    Ui::SetSize(Ui::RectOf(go), h * kCellW / kCellH, h);
    Ui::SetPos(Ui::RectOf(go), (minX + maxX) * 0.5f - m_openW * 0.03f, maxY + h * 0.025f);

    // THE ANIMATION: one cell of the sheet through uvRect (origin bottom-left), written on a new frame only
    int f = static_cast<int>(now / kFrameSeconds) % kFrames;
    if (f == m_frame) return;
    m_frame = f;
    int c = f % kCols, r = f / kCols;
    float px = c * (kCellW + 2.f * kPad) + kPad;
    float pyTop = r * (kCellH + 2.f * kPad) + kPad;
    float uv[4] = { px / kSheetW, 1.f - (pyTop + kCellH) / kSheetH, kCellW / kSheetW, kCellH / kSheetH };
    static void* setUv = Il2::FindMethod(OBF("UnityEngine.UI.RawImage"), OBF("set_uvRect"), 1);
    if (setUv) { void* a[1] = { uv }; Il2::Invoke(setUv, img, a); }
}

}
