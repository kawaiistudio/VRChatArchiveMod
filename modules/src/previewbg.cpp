#include "previewbg.hpp"
#include "obf.hpp"
#include "engine.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "unity.hpp"

#include <string>

namespace VRCA {

namespace {
    constexpr char const* kQmName   = "Canvas_QuickMenu(Clone)";
    constexpr char const* kPanel    = "Panel_AvatarDetailsCompact";
    constexpr char const* kBgPath   = "Panel/PanelBG";

    // The QuickMenu root, re-found only when gone (a world change can rebuild it).
    void* QuickMenuRoot() {
        static void* cached = nullptr;
        static double nextTry = 0.0;
        if (Unity::IsAlive(cached)) return cached;
        cached = nullptr;
        double now = Engine::Time();
        if (now < nextTry) return nullptr;
        nextTry = now + 2.0;
        void* go = nullptr;
        if (void* ui = Unity::Find("UserInterface"))
            if (void* t = Unity::ChildByName(Unity::Transform(ui), kQmName)) go = Unity::GameObjectOf(t);
        if (!go) go = Unity::Find(kQmName);
        cached = Unity::IsAlive(go) ? go : nullptr;
        return cached;
    }

    // On screen = its Canvas component is enabled (closing the menu disables it).
    bool Shown(void* root) {
        if (!root) return false;
        static void* enabled = Il2::FindMethod(OBF("UnityEngine.Behaviour"), OBF("get_enabled"), 0);
        void* canvas = Unity::GetComponent(root, OBF("UnityEngine.Canvas"));
        void* r = (canvas && enabled) ? Il2::Invoke(enabled, canvas, nullptr) : nullptr;
        return r && *(static_cast<unsigned char*>(r) + 0x10) != 0;
    }
}

PreviewBackdropModule::PreviewBackdropModule()
    : Module("PreviewBackdrop", "no grey panel behind the avatar preview of the QuickMenu's avatar details")
{
    m_enabled = true;
}

void PreviewBackdropModule::OnDisable() {
    if (Unity::IsAlive(m_bg)) Unity::SetActive(m_bg, m_wasActive);
    m_bg = nullptr;
    m_misses = 0;
    Log::Info(OBF("[PreviewBackdrop] avatar preview backdrop restored."));
}

void PreviewBackdropModule::OnUpdate() {
    double now = Engine::Time();
    if (now < m_next) return;
    m_next = now + 2.0;                    // gentle: the page is rebuilt rarely, re-enabled seldom
    void* qm = QuickMenuRoot();
    if (!Shown(qm)) return;

    if (Unity::IsAlive(m_bg)) {
        if (Unity::ActiveSelf(m_bg)) Unity::SetActive(m_bg, false);   // VRChat re-enabled it on a refresh
        return;
    }
    m_bg = nullptr;
    if (m_misses > 60) return;             // the page never appeared: stop looking this session

    // The details page exists only once opened; FindDeep sees inactive objects.
    void* panel = Unity::FindDeep(Unity::Transform(qm), kPanel);
    void* bgTr  = panel ? Unity::FindChild(panel, kBgPath) : nullptr;
    void* bg    = bgTr ? Unity::GameObjectOf(bgTr) : nullptr;
    if (!Unity::IsAlive(bg)) { ++m_misses; return; }
    m_bg = bg;
    m_wasActive = Unity::ActiveSelf(bg);
    Unity::SetActive(bg, false);
    if (!m_logged) { m_logged = true; Log::Info(OBF("[PreviewBackdrop] avatar preview backdrop (PanelBG) switched off.")); }
}

}
