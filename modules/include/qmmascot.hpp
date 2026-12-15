#pragma once
#include "gcref.hpp"
#include "module.hpp"

namespace VRCA {

    // THE QUICKMENU MASCOT: the VRChat+ "thank you" cat that peeks over the top edge of the QuickMenu
    // (ThankYouCharacter/Character: VRCat_Back drawn behind the window, VRCat_Front over its edge) is
    // replaced by Rem holding a heart (owner, 2026-10-08) -- the soundboard's heart picture, already
    // embedded. VRChat swaps the cat's textures with its state (Earmuffs, Hype Train...), so ours is
    // put back whenever it is not the one shown. Built in; switched off, the cat comes back as it was.
    class QmMascotModule : public Module {
    public:
        QmMascotModule();
        void OnUpdate()  override;
        void OnDisable() override;

    private:
        void Restore();

        GcRef  m_front, m_back;            // the two RawImages
        GcRef  m_frontTex, m_frontMat;     // what VRChat had on the front layer (restored when off)
        float  m_frontSize[2] = { 0.f, 0.f };
        bool   m_backWasOn = true;
        bool   m_applied = false, m_said = false;
        double m_next = 0.0;
    };

    // THE WING MASCOT (owner, 2026-10-11: "ajouter spécifiquement ce model animation dans mon mod ... sur le
    // panel de la wings a gauche au dessus de la wings"): Agnes Tachyon, the looping chibi GIF the owner runs
    // in Anima Engine (workshop 'Still in love', 41 frames, played at 35 fps), dances standing on top of the
    // QuickMenu's LEFT wing and follows it as it slides. The GIF is a sprite sheet in the DLL (RCDATA
    // MASCOT_TACHYON, 8 x 6 cells of 219 x 337 with 2 px padding); one RawImage under the menu's Window
    // shows a cell through its uvRect, so a frame costs one uvRect write. On by default, a FUNNY card.
    class WingMascotModule : public Module {
    public:
        WingMascotModule();
        void OnUpdate()  override;
        void OnDisable() override;

    private:
        bool Build();

        GcRef  m_img;                      // the RawImage under QuickMenu/.../Window
        int    m_frame = -1;
        int    m_fails = 0;
        double m_nextTry = 0.0;
        float  m_openW = 0.f;              // the widest the left wing was seen (= open), in Window units
        bool   m_shown = true;             // the picture is on (off while the wing is folded)
    };
}
