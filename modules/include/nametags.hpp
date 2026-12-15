#pragma once
#include "gcref.hpp"
#include "module.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace VRCA {

    // NAMEPLATE TAGS -- FewTags and VRChat Archive tags floating above each player's nameplate,
    // ported from the C# mod's FewTagsModule + VaTagsModule.
    //
    // DATA. FewTags: the public community database by Fewdys (13k+ records), fetched on a worker
    // every few minutes. VaTags: the table VaTagsModule already keeps ({text,color,b,i,u,fx}).
    //
    // WHERE THEY ARE DRAWN (mapped live with the inspector). Each player owns a
    // NameplateManager/NameplateContainer whose component holds that player's VRCPlayer. Under it,
    // PlayerNameplate/Canvas/NameplateGroup/NameplateFragment/ExpandedInfo is the group pill above the
    // name -- the panel the C# FewTags cloned. Each tag line is a clone of it, hung from the same
    // parent, icons hidden, label rewritten: VRChat's own pill, font and billboarding.
    //
    // DATA PLATES (3.9.470, owner: "comme les tags va et fewtag mais designer pour de la data en
    // ESP"; 3.9.471: "toute la data d'un joueur au complet", "la position", "visible a travers les
    // murs pareil pour les tag"). Under the tags, right above the nameplate, bottom to top: the
    // badges (rank, FRIEND, MASTER, OWNER, VRC+, 18+, PC / QUEST, VR), the position (distance and
    // X Y Z, live), the account (#id, date joined, pronouns, status), the avatar (name, PUBLIC /
    // PRIVATE). Their text is rewritten in place each second; the plates are rebuilt only when the
    // number of lines changes. Switched from the ESP section (ESP/DataPlates and one per line).
    //
    // THROUGH WALLS (ESP/TagsThroughWalls, data plates AND tags). Not TMP's isOverlay -- that swaps
    // in an overlay shader this build does not ship (white blobs, 3.9.397). Each plate graphic gets
    // a COPY of its own material, one copy per source shared by every plate, with the UI depth test
    // set to Always (unity_GUIZTestMode = 8) and a late render queue: VRChat's shader, no depth.
    //
    // EFFECTS. The C# engine, glyph for glyph: scroll, cyln, lbl, rain/rainbow, sr, pulse/wave, jump,
    // shake, gt, blink, glitch, grad, glow -- recomposed at 15 Hz, only for animated plates. A
    // FewTags tag that carries its own markup stays static (per-glyph spans would cut it apart).
    class NameTagsModule : public Module {
    public:
        NameTagsModule();
        ~NameTagsModule() override;
        void OnUpdate()  override;
        void OnDisable() override;

        struct Tag {
            std::string text, color;      // color "#rrggbb" or ""
            bool b = false, i = false, u = false;
            std::string fx = "none";
        };

    private:
        struct Plate {
            GcRef go, tmp;
            GcRef pill;                   // GroupPill: VRChat switches it off on nameplate state changes
            Tag   tag;
            std::vector<std::string> glyphs;
            bool  animated = false, built = false, rawMarkup = false;
            bool  data = false;           // a data plate: its text is rewritten in place
            std::string shown;            // last text written, to skip identical rewrites
        };
        struct Set {
            std::string sig;              // what the stack was built from
            std::vector<std::unique_ptr<Plate>> plates;
        };
        struct Owner { GcRef comp; int off = -1; };

        void Worker();
        void ApplyPass();
        void Animate(double t);
        void Drop(Set& s);
        void DropAll();
        void* OwnerOf(void* containerGo);
        bool  MakePlate(void* container, int line, std::string const& text, Plate& out);

        // settings (bound to the client)
        bool  m_few = true, m_va = true, m_header = true, m_big = true, m_filter = true;
        bool  m_background = true;
        bool  m_data = true, m_dataAvatar = true;      // the data plates (ESP section)
        bool  m_dataPos = true, m_dataAccount = true;
        bool  m_xray = true, m_xrayBuilt = true;       // through walls; what the plates were built with
        void  Xray(void* plateGo);
        int   m_maxTags = 5, m_updateMinutes = 10;
        float m_baseY = 205.f, m_spacing = 0.f;       // nameplate canvas units; spacing 0 = 1.7 x font size
        std::string m_fewUrl = "https://raw.githubusercontent.com/Fewdys/FewTags/main/FewTags.json";

        std::unordered_map<std::string, Set> m_sets;              // by user id
        std::unordered_map<void*, Owner>     m_owners;            // by container GameObject
        double m_nextApply = 0.0, m_nextAnim = 0.0, m_nextKeep = 0.0;
        void KeepVisible();
        int    m_lastShown = -1;
        bool   m_saidNoManager = false, m_saidTemplate = false;

        std::thread       m_worker;
        std::atomic<bool> m_stop{ false };
        std::atomic<bool> m_fetchNow{ true };
        // The URL setting is a string the bridge thread may rewrite: the worker reads this copy,
        // refreshed on the game thread, never the setting itself.
        std::mutex        m_urlLock;
        std::string       m_urlForWorker;
    };
}
