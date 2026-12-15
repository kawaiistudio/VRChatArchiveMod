#pragma once
#include "module.hpp"

namespace VRCA {

    // THE GREY PANEL BEHIND THE AVATAR PREVIEW of the QuickMenu's avatar details page -- the owner
    // calls it a bug. While on, that panel's GameObject is switched off (and switched off again
    // whenever VRChat re-enables it on a refresh); off puts it back as found.
    //
    // Found by NAME, not by a fixed path from the menu root (a name survives a prefab reorder):
    //   <QuickMenu>/.../Panel_AvatarDetailsCompact/Panel/PanelBG      (build 25686233)
    class PreviewBackdropModule : public Module {
    public:
        PreviewBackdropModule();
        void OnUpdate()  override;
        void OnDisable() override;

    private:
        void* m_bg = nullptr;          // PanelBG GameObject
        bool  m_wasActive = true;
        double m_next = 0.0;
        int   m_misses = 0;
        bool  m_logged = false;
    };
}
