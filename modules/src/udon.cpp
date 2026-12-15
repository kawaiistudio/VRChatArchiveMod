#include "udon.hpp"
#include "obf.hpp"
#include "world.hpp"
#include "bridge.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "player.hpp"
#include "screenui.hpp"
#include "unity.hpp"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace VRCA {

namespace {
    #define kUdon OBF("VRC.Udon.UdonBehaviour")

    std::string J(std::string const& s) {
        std::string o = "\"";
        for (unsigned char c : s) {
            switch (c) {
                case '"':  o += "\\\""; break;
                case '\\': o += "\\\\"; break;
                case '\n': o += "\\n";  break;
                case '\r': o += "\\r";  break;
                case '\t': o += "\\t";  break;
                default:
                    if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); o += b; }
                    else o += static_cast<char>(c);
            }
        }
        return o + "\"";
    }

    int InstanceIdOf(void* unityObject) {
        static void* m = Il2::FindMethod(OBF("UnityEngine.Object"), OBF("GetInstanceID"), 0);
        if (!unityObject || !m) return 0;
        void* r = Il2::Invoke(m, unityObject, nullptr);
        return r ? *reinterpret_cast<int*>(static_cast<char*>(r) + 0x10) : 0;
    }

    // The full path of a transform in the hierarchy -- what makes one of two hundred identical
    // "Door" scripts identifiable in the client's table.
    std::string PathOf(void* transform) {
        std::vector<std::string> parts;
        int guard = 0;
        for (void* t = transform; t && guard++ < 32; t = Unity::Parent(t))
            parts.push_back(Unity::Name(Unity::GameObjectOf(t)));
        std::string out;
        for (size_t i = parts.size(); i-- > 0; ) {
            if (!out.empty()) out += '/';
            out += parts[i];
        }
        return out;
    }

    std::vector<void*> AllUdon() {
        std::vector<void*> out;
        static void* findAll = Il2::FindMethod(OBF("UnityEngine.Resources"), OBF("FindObjectsOfTypeAll"), 1);
        void* k = Il2::FindClass(kUdon);
        if (!findAll || !k) return out;
        static void* cgt = Il2::Export("il2cpp_class_get_type");
        static void* tgo = Il2::Export("il2cpp_type_get_object");
        if (!cgt || !tgo) return out;
        using CGT = void*(*)(void*); using TGO = void*(*)(void*);
        void* ty = reinterpret_cast<CGT>(cgt)(k);
        void* sysType = ty ? reinterpret_cast<TGO>(tgo)(ty) : nullptr;
        if (!sysType) return out;
        void* a[1] = { sysType };
        void* arr = Il2::Invoke(findAll, nullptr, a);
        int n = Il2::ArrayLength(arr);
        out.reserve(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i) if (void* b = Il2::ArrayAt(arr, i)) out.push_back(b);
        return out;
    }


    // Names the first link of the variable chain that failed, exactly once per session: "no
    // variables" and "no symbol table" look identical from the outside and must not.
    void Step(char const* why) {
        static bool said = false;
        if (said) return;
        said = true;
        Log::Writef("Warning", OBF("[Udon] variables unavailable: %s."), why);
    }


    // AN ARRAY THAT IS NOT AN ARRAY.
    //
    // GetPrograms hands back an ImmutableArray<string>, and GetSymbols does the same on this
    // build: a STRUCT whose single field is the real array. Boxed, that field sits right after the
    // 0x10 object header. Measuring the box itself gives zero, which is how a perfectly good
    // symbol table read as empty. A List<T> is unwrapped the same way (items at +0x10), so one
    // helper covers every shape these calls have taken.
    void* UnwrapArray(void* maybe) {
        if (!maybe) return nullptr;

        // ASK WHAT IT IS, DO NOT GUESS FROM ITS LENGTH. Reading the length field of a boxed
        // ImmutableArray gives whatever bytes happen to sit there, so "is this length plausible?"
        // is not a test -- it answered differently for the same object between two runs. An
        // il2cpp array's class name ends in "[]"; anything else is a wrapper whose single field
        // is the real array, sitting right after the 0x10 object header.
        void* k = Il2::ClassOfObject(maybe);
        char const* n = k ? Il2::ClassName(k) : nullptr;
        size_t len = n ? std::strlen(n) : 0;
        if (len >= 2 && n[len - 2] == '[' && n[len - 1] == ']') return maybe;

        void* inner = *reinterpret_cast<void**>(static_cast<char*>(maybe) + 0x10);
        if (!inner) return nullptr;
        void* ik = Il2::ClassOfObject(inner);
        char const* in = ik ? Il2::ClassName(ik) : nullptr;
        size_t ilen = in ? std::strlen(in) : 0;
        if (ilen >= 2 && in[ilen - 2] == '[' && in[ilen - 1] == ']') return inner;
        return nullptr;          // neither is an array: better nothing than a wild read
    }

    void* NewString(std::string const& s) {
        static void* fn = Il2::Export("il2cpp_string_new");
        if (!fn) return nullptr;
        using F = void*(*)(char const*);
        return reinterpret_cast<F>(fn)(s.c_str());
    }

    // THE PLAIN OVERLOAD, NOT THE GENERIC ONE.
    //
    // UdonBehaviour declares SetProgramVariable<T>(string, T) right BEFORE SetProgramVariable(string,
    // object), and GetProgramVariable<T>(string) before GetProgramVariable(string) -> object. A lookup
    // by name and argument count returns the first, which is the open generic definition: its code is
    // a shared stub that only throws, so every write "succeeded" without writing and every read came
    // back null. The plain one is told apart by the System.Object it takes (objectAt >= 0) or returns
    // (objectAt = -1).
    void* PlainOverload(char const* name, int argc, int objectAt) {
        void* k = Il2::FindClass(kUdon);
        if (!k) return nullptr;
        void* it = nullptr;
        while (void* m = Il2::NextMethod(k, &it)) {
            char const* mn = Il2::MethodName(m);
            if (!mn || std::strcmp(mn, name) != 0 || Il2::MethodParamCount(m) != argc) continue;
            void* c = objectAt < 0 ? Il2::MethodReturnClass(m) : Il2::MethodParamClass(m, objectAt);
            char const* cn = c ? Il2::ClassName(c) : nullptr;
            char const* ns = c ? Il2::ClassNamespace(c) : nullptr;
            if (cn && ns && std::strcmp(cn, "Object") == 0 && std::strcmp(ns, "System") == 0) return m;
        }
        Log::Writef("Warning", OBF("[Udon] no plain %s(%d) overload on this build."), name, argc);
        return nullptr;
    }
    void* SetVarMethod() { static void* m = PlainOverload(OBF("SetProgramVariable"), 2, 1);  return m; }
    void* GetVarMethod() { static void* m = PlainOverload(OBF("GetProgramVariable"), 1, -1); return m; }

    // "<id>|<event>" is what the client sends (ModLink.UdonRun / UdonRunGlobal / UdonRunOwner /
    // UdonRunDiff); "<id>:<event>" is what an older client sent. The bar is looked for first.
    bool SplitIdEvent(std::string const& v, int& id, std::string& ev) {
        size_t c = v.find('|');
        if (c == std::string::npos) c = v.find(':');
        if (c == std::string::npos || c == 0) return false;
        id = std::atoi(v.substr(0, c).c_str());
        ev = v.substr(c + 1);
        return true;
    }

    // VRC.SDKBase.Networking.SyncType, read off the live enum: Unknown 0, None 1, Continuous 2,
    // Manual 3. Only the last two give a script the network state an ownership transfer needs.
    constexpr int kSyncContinuous = 2;
    constexpr int kSyncManual     = 3;
}

UdonModule::UdonModule()
    : Module("Udon", "see, switch off and trigger the world's Udon scripts")
{
    // THE ANSWERS GO OUT AT THE ROOT, under "udon", each delivered once (Actions::PostOnce, see
    // Answer): the client treats a missing key as "nothing changed", so an idle sync leaves the page's
    // table alone.

    Actions::Register("udonScan", [](std::string const&, void* u) {
        auto* m = static_cast<UdonModule*>(u);
        m->Rescan();
        m->Answer("items", m->ItemsJson());
    }, this);

    Actions::Register("udonRestore", [](std::string const&, void* u) {
        auto* m = static_cast<UdonModule*>(u);
        m->RestoreAll();
        m->Answer("items", m->ItemsJson());
    }, this);

    // "<instanceId>:1" -- switch one script on or off in THIS client.
    Actions::Register("udonToggle", [](std::string const& v, void* u) {
        auto* m = static_cast<UdonModule*>(u);
        size_t c = v.rfind(':');
        if (c == std::string::npos || c == 0) return;
        int id = std::atoi(v.substr(0, c).c_str());
        bool on = v.substr(c + 1) == "1";
        if (auto* e = m->ById(id)) m->SetBehaviourEnabled(*e, on);
        m->Answer("items", m->ItemsJson());
    }, this);

    // "1:id,id,id" -- the same switch over a selection, in one go.
    Actions::Register("udonMany", [](std::string const& v, void* u) {
        auto* m = static_cast<UdonModule*>(u);
        size_t c = v.find(':');
        if (c == std::string::npos || c == 0) return;
        bool on = v.substr(0, c) == "1";
        std::string rest = v.substr(c + 1);
        size_t start = 0;
        while (start <= rest.size()) {
            size_t comma = rest.find(',', start);
            std::string tok = rest.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            if (!tok.empty())
                if (auto* e = m->ById(std::atoi(tok.c_str()))) m->SetBehaviourEnabled(*e, on);
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
        m->Answer("items", m->ItemsJson());
    }, this);

    Actions::Register("udonInteract", [](std::string const& v, void* u) {
        auto* m = static_cast<UdonModule*>(u);
        if (auto* e = m->ById(std::atoi(v.c_str()))) {
            bool ok = m->Interact(*e);
            m->m_status = ok ? "interact on " + e->shortName : "interact unavailable on this build";
            m->Answer(nullptr, std::string());
        } else {
            Log::Writef("Warning", OBF("[Udon] interact: id %s not found."), v.c_str());
            ScreenUI::Toast("Udon: this object no longer exists");
        }
    }, this);

    Actions::Register("udonEvents", [](std::string const& v, void* u) {
        auto* m = static_cast<UdonModule*>(u);
        m->Answer("events", m->EventsJson(std::atoi(v.c_str())));
    }, this);

    Actions::Register("udonOwn", [](std::string const& v, void* u) {
        auto* m = static_cast<UdonModule*>(u);
        if (auto* e = m->ById(std::atoi(v.c_str()))) {
            bool ok = m->TakeOwnership(*e);
            m->m_status = ok ? "you own " + e->shortName
                             : e->shortName + " has no network state -- ownership refused";
            m->Answer(nullptr, std::string());
        } else ScreenUI::Toast("Udon: this object no longer exists");
    }, this);

    // "<id>|<event>" (or the older "<id>:<event>") -- run on THIS client only.
    Actions::Register("udonRun", [](std::string const& v, void* u) {
        auto* m = static_cast<UdonModule*>(u);
        int id = 0; std::string ev;
        if (!SplitIdEvent(v, id, ev)) return;
        auto* e = m->ById(id);
        if (!e) { ScreenUI::Toast("Udon: this object no longer exists"); return; }
        bool ok = m->RunLocal(*e, ev);
        m->m_status = ok ? "ran '" + ev + "' locally on " + e->shortName : "'" + ev + "' not sent";
        m->Answer(nullptr, std::string());
    }, this);

    Actions::Register("udonVars", [](std::string const& v, void* u) {
        auto* m = static_cast<UdonModule*>(u);
        m->Answer("vars", m->VarsJson(std::atoi(v.c_str())));
    }, this);

    Actions::Register("udonEventsAll", [](std::string const&, void* u) {
        auto* m = static_cast<UdonModule*>(u);
        m->Answer("eventsAll", m->AllEventsJson());
    }, this);

    // "<id>|<name>|<value>" -- write a variable. The Sync form pushes it to everyone afterwards.
    Actions::Register("udonSetVar", [](std::string const& v, void* u) {
        size_t p1 = v.find('|');
        if (p1 == std::string::npos || p1 == 0) return;
        size_t p2 = v.find('|', p1 + 1);
        if (p2 == std::string::npos) return;
        auto* m = static_cast<UdonModule*>(u);
        if (auto* e = m->ById(std::atoi(v.substr(0, p1).c_str())))
            m->SetVariable(*e, v.substr(p1 + 1, p2 - p1 - 1), v.substr(p2 + 1));
        else ScreenUI::Toast("Udon: this object no longer exists");
    }, this);
    Actions::Register("udonSetVarSync", [](std::string const& v, void* u) {
        size_t p1 = v.find('|');
        if (p1 == std::string::npos || p1 == 0) return;
        size_t p2 = v.find('|', p1 + 1);
        if (p2 == std::string::npos) return;
        auto* m = static_cast<UdonModule*>(u);
        auto* e = m->ById(std::atoi(v.substr(0, p1).c_str()));
        if (!e) { ScreenUI::Toast("Udon: this object no longer exists"); return; }

        std::string name = v.substr(p1 + 1, p2 - p1 - 1);
        std::string value = v.substr(p2 + 1);

        // UdonSynced? The CLIENT promises "sent to everyone": if the variable isn't marked, the
        // promise cannot be kept however much we RequestSerialization afterwards -- say so plainly
        // instead of claiming success. nullopt means "could not tell" (an unsynced program, no table).
        std::optional<bool> synced = UdonModule::IsVariableSynced(e->behaviour, name);

        // TAKEN FIRST, as the client promises: a value written on an object somebody else owns is
        // put back by their next serialization and nobody else ever hears it.
        bool owned = m->TakeOwnership(*e);
        if (!m->SetVariable(*e, name, value)) return;    // SetVariable already said why

        if (synced.has_value() && !*synced) {
            m->m_status = "'" + name + "' isn't [UdonSynced] -- written locally only on " + e->shortName;
            ScreenUI::Toast("Udon: '" + name + "' isn't marked [UdonSynced]");
        } else if (!owned) {
            m->m_status = "written locally only -- " + e->shortName + " has no network state";
            ScreenUI::Toast("Udon: " + e->shortName + " has no network state -- stays local");
        } else {
            m->RequestSerialization(*e);
            m->m_status = synced.has_value()
                              ? "written and sent to everyone: " + e->shortName
                              : "written and serialized (sync status unknown): " + e->shortName;
        }
        m->Answer(nullptr, std::string());
    }, this);

    // "<id>|<name>|<value>|<sync 0/1>" -- hold a variable at a value (see FreezeTick).
    Actions::Register("udonFreeze", [](std::string const& v, void* u) {
        size_t p1 = v.find('|');
        if (p1 == std::string::npos || p1 == 0) return;
        size_t p2 = v.find('|', p1 + 1);
        if (p2 == std::string::npos) return;
        size_t p3 = v.find('|', p2 + 1);
        auto* m = static_cast<UdonModule*>(u);
        int id = std::atoi(v.substr(0, p1).c_str());
        std::string name = v.substr(p1 + 1, p2 - p1 - 1);
        std::string value = p3 == std::string::npos ? v.substr(p2 + 1) : v.substr(p2 + 1, p3 - p2 - 1);
        bool sync = p3 != std::string::npos && v.substr(p3 + 1) == "1";
        Entry* e = m->ById(id);
        if (!e) { ScreenUI::Toast("Udon: this object no longer exists"); return; }
        if (!m->SetVariable(*e, name, value)) return;          // says why (type, value) itself
        if (sync && m->TakeOwnership(*e)) m->RequestSerialization(*e);
        bool found = false;
        for (auto& f : m->m_frozen)
            if (f.id == id && f.name == name) { f.value = value; f.sync = sync; found = true; }
        if (!found) m->m_frozen.push_back({ id, name, value, sync });
        m->WakeForWork();
        m->m_status = "'" + name + "' held at " + value + (sync ? " for everyone" : "") + " on " + e->shortName;
        Log::Writef("Info", OBF("[Udon] freeze %s.%s = %s%s."), e->shortName.c_str(), name.c_str(), value.c_str(), sync ? " (synced)" : "");
        m->Answer("frozen", m->FrozenJson());
    }, this);
    // "<id>|<name>" -- let go of it ("0|" lets go of every held variable).
    Actions::Register("udonUnfreeze", [](std::string const& v, void* u) {
        auto* m = static_cast<UdonModule*>(u);
        size_t p1 = v.find('|');
        int id = std::atoi(v.substr(0, p1 == std::string::npos ? v.size() : p1).c_str());
        std::string name = p1 == std::string::npos ? std::string() : v.substr(p1 + 1);
        size_t before = m->m_frozen.size();
        m->m_frozen.erase(std::remove_if(m->m_frozen.begin(), m->m_frozen.end(), [&](Frozen const& f) {
            return id == 0 || (f.id == id && (name.empty() || f.name == name));
        }), m->m_frozen.end());
        m->m_status = std::to_string(before - m->m_frozen.size()) + " variable(s) let go";
        m->Answer("frozen", m->FrozenJson());
    }, this);
    // "<words>" -- every variable whose name holds one of the words ("hp|health money"), world-wide.
    Actions::Register("udonFindVar", [](std::string const& v, void* u) {
        auto* m = static_cast<UdonModule*>(u);
        m->m_findTerms.clear();
        std::string cur;
        for (char ch : v + "|") {
            if (ch == '|' || ch == ',' || ch == ';' || std::isspace(static_cast<unsigned char>(ch))) {
                for (char& c : cur) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (cur.size() >= 2) m->m_findTerms.push_back(cur);
                cur.clear();
            } else cur += ch;
        }
        if (m->m_findTerms.empty()) { ScreenUI::Toast("Udon: type at least two letters to look for"); return; }
        m->m_findQuery = v;
        m->m_findIdx = 0;
        m->m_findHits = m->m_findScripts = 0;
        m->m_findOut.clear();
        m->m_finding = true;
        m->m_status = "looking for '" + v + "' in every script...";
        m->WakeForWork();
        m->Answer(nullptr, std::string());
    }, this);

    // "<id>|<event>" -- meant for the object's OWNER. Ownership is TAKEN first and the event is then
    // broadcast: it lands on us as owner, which is what the client's button means.
    Actions::Register("udonRunOwner", [](std::string const& v, void* u) {
        auto* m = static_cast<UdonModule*>(u);
        int id = 0; std::string ev;
        if (!SplitIdEvent(v, id, ev)) return;
        auto* e = m->ById(id);
        if (!e) { ScreenUI::Toast("Udon: this object no longer exists"); return; }
        bool ok = m->RunAsOwner(*e, ev);
        m->m_status = ok ? "'" + ev + "' sent as owner of " + e->shortName : "'" + ev + "' not sent";
        m->Answer(nullptr, std::string());
    }, this);

    // "<id>|<event>" -- run locally, then report what the variables became. The client diffs it.
    Actions::Register("udonRunDiff", [](std::string const& v, void* u) {
        auto* m = static_cast<UdonModule*>(u);
        int id = 0; std::string ev;
        if (!SplitIdEvent(v, id, ev)) return;
        auto* e = m->ById(id);
        if (!e) { ScreenUI::Toast("Udon: this object no longer exists"); return; }
        // Snapshot FIRST: the diff is the point of this button.
        std::vector<Var> before = m->Variables(*e);
        m->RunLocal(*e, ev);
        m->Answer("runDiff", m->DiffJson(id, ev, before));
    }, this);

    // "<uid>|<scope>|<match>|<event>|<by>|<byVar>|<pattern>". A client that has not been updated
    // sends SIX and lands in the old shape with no byVar -- which is right: the two geometric
    // modes never needed one. The pattern stays last because a world object's name may contain '|'.
    Actions::Register("udonPlayerEvent", [](std::string const& v, void* u) {
        auto* m = static_cast<UdonModule*>(u);
        std::vector<std::string> p;
        size_t start = 0;
        for (int i = 0; i < 6; ++i) {
            size_t bar = v.find('|', start);
            if (bar == std::string::npos) break;
            p.push_back(v.substr(start, bar - start));
            start = bar + 1;
        }
        p.push_back(v.substr(start));
        if (p.size() < 6) return;
        std::string byVar   = p.size() >= 7 ? p[5] : std::string();
        std::string pattern = p.size() >= 7 ? p[6] : p[5];
        m->RunOnPlayer(p[0], p[1], p[2], p[3], p[4], byVar, pattern);
        m->Answer(nullptr, std::string());     // the PLAYERS page shows what it resolved to
    }, this);

    // "<scope>|<match>|<event>|<pattern>" -- the client's world presets.
    Actions::Register("udonRunMatch", [](std::string const& v, void* u) {
        auto* m = static_cast<UdonModule*>(u);
        std::vector<std::string> p;
        size_t start = 0;
        for (int i = 0; i < 3; ++i) {
            size_t bar = v.find('|', start);
            if (bar == std::string::npos) return;
            p.push_back(v.substr(start, bar - start));
            start = bar + 1;
        }
        p.push_back(v.substr(start));        // the pattern may itself contain a '|', so it is last
        m->RunMatching(p[0], p[1], p[2], p[3]);
    }, this);

    // "<id>|<event>" (or the older "<id>:<event>") -- broadcast to the whole instance.
    // THE QUICKMENU'S UDON SECTION (3.9.528). What reaches EVERYONE asks for a second tap within 3 s
    // (the client asks the same through a confirm box); the local run and STOP go at once.
    Actions::Register("udonRunAllGlobal", [](std::string const&, void* u) {
        static double armed = -10.0;
        double now = Engine::Time();
        if (now - armed > 3.0 || now < armed) {
            armed = now;
            ScreenUI::Toast("Tap again to run EVERY global Udon event for everyone in the instance");
            return;
        }
        armed = -10.0;
        static_cast<UdonModule*>(u)->RunAllEvents(true);
    }, this);
    Actions::Register("udonRunAllLocal", [](std::string const&, void* u) {
        static_cast<UdonModule*>(u)->RunAllEvents(false);
    }, this);
    Actions::Register("udonOwnAll", [](std::string const&, void* u) {
        static double armed = -10.0;
        double now = Engine::Time();
        if (now - armed > 3.0 || now < armed) {
            armed = now;
            ScreenUI::Toast("Tap again to take ownership of EVERY networked Udon script");
            return;
        }
        armed = -10.0;
        static_cast<UdonModule*>(u)->OwnAll();
    }, this);
    Actions::Register("udonStopQueue", [](std::string const&, void* u) {
        static_cast<UdonModule*>(u)->StopBulk();
    }, this);
    Actions::Register("udonRunGlobal", [](std::string const& v, void* u) {
        auto* m = static_cast<UdonModule*>(u);
        int id = 0; std::string ev;
        if (!SplitIdEvent(v, id, ev)) return;
        auto* e = m->ById(id);
        if (!e) { ScreenUI::Toast("Udon: this object no longer exists"); return; }
        bool ok = m->RunGlobal(*e, ev);
        m->m_status = ok ? "'" + ev + "' sent to everyone on " + e->shortName : "'" + ev + "' not sent";
        m->Answer(nullptr, std::string());
    }, this);
}

void UdonModule::OnDisable() {
    // Switched off mid-preset: the rest of it is dropped, not fired later behind the user's back.
    if (!m_pending.empty())
        Log::Writef("Info", OBF("[Udon] preset stopped: %zu object(s) left unfired."), m_pending.size());
    m_pending.clear();
    m_pumpOnly = false;
    if (!m_frozen.empty()) Log::Writef("Info", OBF("[Udon] %zu held variable(s) let go."), m_frozen.size());
    m_frozen.clear();
    m_finding = false;
    RestoreAll();
}

void UdonModule::Rescan() {
    void* api = Player::LocalApi();
    Player::Vec3 me = api ? Player::Position(api) : Player::Vec3{};

    // Entries we switched off keep their flag across a rescan, or restore would lose track of
    // which ones were ours and the world would be left half-broken.
    std::vector<Entry> fresh;
    for (void* b : AllUdon()) {
        if (!Unity::IsAlive(b)) continue;
        Entry e;
        e.behaviour = b;
        e.id        = InstanceIdOf(b);
        void* go    = Unity::GameObjectOf(b);
        void* tr    = go ? Unity::Transform(go) : nullptr;
        e.shortName = Unity::Name(go);
        e.path      = tr ? PathOf(tr) : e.shortName;
        float p[3];
        if (tr && Unity::GetPosition(tr, p)) {
            float dx = p[0] - me.x, dy = p[1] - me.y, dz = p[2] - me.z;
            e.dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        }
        e.offByUs = m_ourOff.count(e.id) != 0;
        fresh.push_back(std::move(e));
    }
    std::sort(fresh.begin(), fresh.end(),
              [](Entry const& a, Entry const& b) { return a.dist < b.dist; });
    m_items.swap(fresh);
    m_lastScan = Engine::Time();
    m_status = std::to_string(m_items.size()) + " script(s)";
    Log::Writef("Info", OBF("[Udon] %zu script(s) found, %zu cut by us."),
                m_items.size(), m_ourOff.size());

    // PROVE THE READS ONCE, ON A REAL SCRIPT.
    //
    // Entry points and variables are only ever asked for by the desktop client, so a chain that
    // does not resolve stays invisible until someone clicks a button and gets an empty list. One
    // probe on the nearest script says in the log whether both actually work on this build.
    if (!m_selfTested && !m_items.empty()) {
        m_selfTested = true;
        // Over several scripts, not one: plenty of Udon behaviours legitimately have no
        // variables at all, and judging the whole chain on the nearest one is how a working
        // reader gets reported as broken.
        size_t bestEvents = 0, bestVars = 0;
        std::string bestName;
        for (size_t i = 0; i < m_items.size() && i < 12; ++i) {
            Entry& e = m_items[i];
            if (!Unity::IsAlive(e.behaviour)) continue;
            size_t ev = EntryPoints(e).size();
            size_t vr = Variables(e).size();
            if (vr > bestVars || (bestName.empty() && ev)) {
                bestEvents = ev; bestVars = vr; bestName = e.shortName;
            }
            if (bestVars) break;
        }
        Log::Writef((bestEvents || bestVars) ? "Info" : "Warning",
                    OBF("[Udon] check on '%s': %zu event(s), %zu variable(s)."),
                    bestName.empty() ? "?" : bestName.c_str(), bestEvents, bestVars);
    }
}

UdonModule::Entry* UdonModule::ById(int id) {
    for (auto& e : m_items)
        if (e.id == id) return Unity::IsAlive(e.behaviour) ? &e : nullptr;
    return nullptr;   // the world changed underneath the client: the honest answer is "gone"
}

void UdonModule::SetBehaviourEnabled(Entry& e, bool on) {
    if (!Unity::IsAlive(e.behaviour)) return;
    Unity::SetBehaviourEnabled(e.behaviour, on);
    if (on) { m_ourOff.erase(e.id); e.offByUs = false; }
    else    { m_ourOff.insert(e.id); e.offByUs = true; }
    Log::Writef("Info", OBF("[Udon] %s -> %s"), e.shortName.c_str(), on ? "ON" : "OFF");
}

void UdonModule::RestoreAll() {
    int n = 0;
    for (auto& e : m_items) {
        if (!e.offByUs || !Unity::IsAlive(e.behaviour)) continue;
        Unity::SetBehaviourEnabled(e.behaviour, true);
        e.offByUs = false;
        ++n;
    }
    m_ourOff.clear();
    if (n) Log::Writef("Info", OBF("[Udon] %d script(s) switched back on -- the world works again."), n);
}

bool UdonModule::Interact(Entry& e) {
    static void* m = nullptr;
    static bool looked = false;
    if (!looked) { looked = true; if (void* k = Il2::FindClass(kUdon)) m = Il2::FindMethodIn(k, OBF("Interact"), 0); }
    if (!m || !Unity::IsAlive(e.behaviour)) {
        Log::Warn(OBF("[Udon] Interact unavailable on this build."));
        return false;
    }
    Il2::Invoke(m, e.behaviour, nullptr);
    Log::Writef("Info", OBF("[Udon] Interact on %s"), e.path.c_str());
    return true;
}

// RUNS THE EVENT ON THIS CLIENT ONLY. Nothing is transmitted and the world's networked state stays
// whatever its owner says it is -- which is what makes it a debugging tool: you see what a script
// does from your side, and leaving the instance undoes it.
bool UdonModule::RunLocal(Entry& e, std::string const& ev) {
    if (!SendLocal(e.behaviour, ev)) return false;
    Log::Writef("Info", OBF("[Udon] local event '%s' on %s"), ev.c_str(), e.path.c_str());
    return true;
}

bool UdonModule::SendLocal(void* behaviour, std::string const& ev) {
    static void* m = nullptr;
    static bool looked = false;
    if (!looked) { looked = true; if (void* k = Il2::FindClass(kUdon)) m = Il2::FindMethodIn(k, OBF("SendCustomEvent"), 1); }
    if (!m || ev.empty() || !Unity::IsAlive(behaviour)) return false;
    void* s = NewString(ev);
    if (!s) return false;
    void* a[1] = { s };
    Il2::Invoke(m, behaviour, a);
    return Il2::LastException() == nullptr;
}

// RUNS IT FOR EVERYONE, over VRChat's own networking -- the same path a world's own scripts use.
//
// VRChat REFUSES this for '_'-prefixed events: the Udon lifecycle hooks and anything the author
// prefixed can only run on the client that owns them. That refusal is enforced here too rather
// than being left to fail silently in the game.
bool UdonModule::RunGlobal(Entry& e, std::string const& ev) {
    if (ev.empty() || ev[0] == '_') {
        Log::Writef("Warning", OBF("[Udon] '%s' starts with '_': VRChat forbids broadcasting it."),
                    ev.c_str());
        ScreenUI::Toast("VRChat forbids broadcasting a '_' event");
        return false;
    }
    static void* m = nullptr;
    static void* targetClass = nullptr;
    static bool looked = false;
    if (!looked) {
        looked = true;
        if (void* k = Il2::FindClass(kUdon)) m = Il2::FindMethodIn(k, OBF("SendCustomNetworkEvent"), 2);
        if (m) targetClass = Il2::MethodParamClass(m, 0);
    }
    if (!m || !Unity::IsAlive(e.behaviour)) {
        Log::Warn(OBF("[Udon] SendCustomNetworkEvent unavailable on this build."));
        return false;
    }
    // VRChat throws on broadcasts from a non-syncing UdonBehaviour -- the event never leaves and the
    // player sees nothing happen. Check up front so the status line can SAY why instead of a silent miss.
    if (!IsNetworked(e.behaviour)) {
        Log::Writef("Warning", OBF("[Udon] '%s' NOT broadcast: %s has no SyncMethod -- VRChat refuses "
                                   "SendCustomNetworkEvent on an unsynced script."), ev.c_str(), e.path.c_str());
        m_status = "'" + ev + "' not broadcast -- " + e.shortName + " isn't synced";
        ScreenUI::Toast("Udon: " + e.shortName + " isn't synced -- VRChat drops the event");
        Answer(nullptr, std::string());
        return false;
    }
    // NetworkEventTarget is an enum, so the argument is its underlying int by value. All = 0.
    (void)targetClass;
    int all = 0;
    void* s = NewString(ev);
    if (!s) return false;
    void* a[2] = { &all, s };
    Il2::Invoke(m, e.behaviour, a);
    // Any throw from VRChat (an unknown event, a disabled behaviour, a world's own refusal) came
    // back silent before -- the status line said success and nothing happened in game.
    if (void* exc = Il2::LastException()) {
        std::string why = Il2::DescribeException(exc);
        Log::Writef("Warning", OBF("[Udon] GLOBAL '%s' refused on %s: %s"), ev.c_str(), e.path.c_str(), why.c_str());
        m_status = "'" + ev + "' refused on " + e.shortName + ": " + why;
        ScreenUI::Toast("Udon: '" + ev + "' refused -- " + why);
        Answer(nullptr, std::string());
        return false;
    }
    Log::Writef("Info", OBF("[Udon] GLOBAL event '%s' on %s"), ev.c_str(), e.path.c_str());
    return true;
}

bool UdonModule::TakeOwnership(Entry& e) {
    if (!Unity::IsAlive(e.behaviour)) return false;
    if (!IsNetworked(e.behaviour)) {
        Log::Writef("Warning", OBF("[Udon] %s has no network state -- ownership NOT requested "
                               "(SetOwner there kills the game)."), e.path.c_str());
        return false;
    }
    bool ok = TakeOwnershipOf(e.behaviour);
    if (ok) Log::Writef("Info", OBF("[Udon] ownership taken on %s"), e.path.c_str());
    return ok;
}

bool UdonModule::RunAsOwner(Entry& e, std::string const& ev) {
    bool owned = TakeOwnership(e);
    if (!ev.empty() && ev[0] == '_') {
        if (owned) return RunLocal(e, ev);       // ours now: the owner's run is this client's run
        Log::Writef("Warning", OBF("[Udon] '%s' is owner-only and %s could not be taken -- not sent."),
                    ev.c_str(), e.path.c_str());
        ScreenUI::Toast("Udon: could not take this object to run '" + ev + "'");
        return false;
    }
    return RunGlobal(e, ev);
}

// WHAT MAY BE HANDED TO US. Networking.SetOwner on an object with no network state makes VRChat
// dereference state that was never allocated and the process dies -- no handler can catch it
// (objects.cpp learned it first). Two things give an object that state: a VRC_Pickup / VRCObjectSync
// on the object itself (objects.cpp's own test), or an UdonBehaviour that SYNCS, Manual or
// Continuous -- the case of every video player and most world logic, which carry no ObjectSync.
bool UdonModule::IsNetworked(void* behaviour) {
    if (!Unity::IsAlive(behaviour)) return false;
    static void* getSync = nullptr;
    static bool looked = false;
    if (!looked) { looked = true; if (void* k = Il2::FindClass(kUdon)) getSync = Il2::FindMethodIn(k, OBF("get_SyncMethod"), 0); }
    if (getSync) {
        void* r = Il2::Invoke(getSync, behaviour, nullptr);
        int sm = r ? *reinterpret_cast<int*>(static_cast<char*>(r) + 0x10) : 0;
        if (sm == kSyncContinuous || sm == kSyncManual) return true;
    }
    void* go = Unity::GameObjectOf(behaviour);
    if (!Unity::IsAlive(go)) return false;
    for (char const* cls : { OBF("VRC.SDKBase.VRC_Pickup"), OBF("VRC.SDK3.Components.VRCObjectSync"),
                             OBF("VRC.SDKBase.VRC_ObjectSync") })
        if (Unity::IsAlive(Unity::GetComponent(go, cls))) return true;
    return false;
}

// The SDK's own call, asked only after IsNetworked said yes. Already ours: nothing is sent.
bool UdonModule::TakeOwnershipOf(void* behaviour) {
    static void* setOwner = nullptr;
    static void* isOwner  = nullptr;
    static bool looked = false;
    if (!looked) {
        looked = true;
        if (void* k = Il2::FindClass(OBF("VRC.SDKBase.Networking"))) {
            setOwner = Il2::FindMethodIn(k, OBF("SetOwner"), 2);
            isOwner  = Il2::FindMethodIn(k, OBF("IsOwner"), 2);
        }
        if (!setOwner) Log::Warn(OBF("[Udon] Networking.SetOwner unavailable on this build."));
    }
    if (!setOwner || !IsNetworked(behaviour)) return false;
    void* api = Player::LocalApi();
    void* go  = Unity::GameObjectOf(behaviour);
    if (!api || !Unity::IsAlive(go)) return false;
    void* a[2] = { api, go };
    if (isOwner) {
        void* r = Il2::Invoke(isOwner, nullptr, a);
        if (r && *reinterpret_cast<unsigned char*>(static_cast<char*>(r) + 0x10)) return true;
    }
    Il2::Invoke(setOwner, nullptr, a);
    return Il2::LastException() == nullptr;
}

bool UdonModule::SerializeNow(void* behaviour) {
    static void* m = nullptr;
    static bool looked = false;
    if (!looked) { looked = true; if (void* k = Il2::FindClass(kUdon)) m = Il2::FindMethodIn(k, OBF("RequestSerialization"), 0); }
    if (!m || !Unity::IsAlive(behaviour)) return false;
    Il2::Invoke(m, behaviour, nullptr);
    return Il2::LastException() == nullptr;
}

std::vector<std::string> UdonModule::ProgramEvents(void* behaviour) {
    std::vector<std::string> out;
    static void* getPrograms = nullptr;
    static bool looked = false;
    if (!looked) { looked = true; if (void* k = Il2::FindClass(kUdon)) getPrograms = Il2::FindMethodIn(k, OBF("GetPrograms"), 0); }
    if (!getPrograms || !Unity::IsAlive(behaviour)) return out;
    void* real = UnwrapArray(Il2::Invoke(getPrograms, behaviour, nullptr));
    if (!real) return out;
    int n = Il2::ArrayLength(real);
    for (int i = 0; i < n && i < 400; ++i) {
        std::string s = Il2::ReadString(Il2::ArrayAt(real, i));
        if (!s.empty()) out.push_back(std::move(s));
    }
    return out;
}

// The program's symbol table, by the same chain Variables() walks (see there for why each link is
// found the way it is). An UdonSharp video player carries over a thousand symbols, so no cap short of
// that: the one that matters is rarely in the first few hundred.
std::vector<std::string> UdonModule::ProgramSymbols(void* behaviour) {
    std::vector<std::string> out;
    if (!Unity::IsAlive(behaviour)) return out;
    static int   programOff = -2;
    static void* getTable   = nullptr;
    static void* getSymbols = nullptr;
    if (programOff == -2) {
        programOff = -1;
        if (void* ub = Il2::FindClass(kUdon)) {
            void* fit = nullptr;
            while (void* f = Il2::NextField(ub, &fit)) {
                if (Il2::FieldIsStatic(f)) continue;
                void* fc = Il2::FieldClass(f);
                char const* fn = fc ? Il2::ClassName(fc) : nullptr;
                if (!fn || !std::strstr(fn, "UdonProgram")) continue;
                if (std::strstr(fn, "Source") || std::strstr(fn, "Asset")) continue;
                programOff = Il2::FieldOffsetOf(f);
                break;
            }
        }
    }
    if (programOff <= 0) return out;
    void* program = *reinterpret_cast<void**>(static_cast<char*>(behaviour) + programOff);
    if (!program) return out;
    if (!getTable)
        for (void* k = Il2::ClassOfObject(program); k && !getTable; k = Il2::ClassParent(k))
            getTable = Il2::FindMethodIn(k, OBF("get_SymbolTable"), 0);
    void* table = getTable ? Il2::Invoke(getTable, program, nullptr) : nullptr;
    if (!table) return out;
    if (!getSymbols)
        for (void* k = Il2::ClassOfObject(table); k && !getSymbols; k = Il2::ClassParent(k))
            getSymbols = Il2::FindMethodIn(k, OBF("GetSymbols"), 0);
    void* arr = getSymbols ? UnwrapArray(Il2::Invoke(getSymbols, table, nullptr)) : nullptr;
    int n = Il2::ArrayLength(arr);
    out.reserve(static_cast<size_t>(n > 0 ? n : 0));
    for (int i = 0; i < n && i < 4000; ++i) {
        std::string s = Il2::ReadString(Il2::ArrayAt(arr, i));
        if (!s.empty()) out.push_back(std::move(s));
    }
    return out;
}

// Marked [UdonSynced]? Reads the program's SyncMetadataTable the same way Variables() does.
// Returns nullopt when the program can't be reached (an unsynced script has no table at all,
// which is distinct from a program whose table says "not synced for this one symbol").
std::optional<bool> UdonModule::IsVariableSynced(void* behaviour, std::string const& symbol) {
    if (!Unity::IsAlive(behaviour) || symbol.empty()) return std::nullopt;

    static int   programOff = -2;
    static void* getSyncTable = nullptr;
    static void* getSyncMeta  = nullptr;

    if (programOff == -2) {
        programOff = -1;
        if (void* ub = Il2::FindClass(kUdon)) {
            void* fit = nullptr;
            while (void* f = Il2::NextField(ub, &fit)) {
                if (Il2::FieldIsStatic(f)) continue;
                void* fc = Il2::FieldClass(f);
                char const* fn = fc ? Il2::ClassName(fc) : nullptr;
                if (!fn || !std::strstr(fn, "UdonProgram")) continue;
                if (std::strstr(fn, "Source") || std::strstr(fn, "Asset")) continue;
                programOff = Il2::FieldOffsetOf(f);
                break;
            }
        }
    }
    if (programOff <= 0) return std::nullopt;

    void* program = *reinterpret_cast<void**>(static_cast<char*>(behaviour) + programOff);
    if (!program) return std::nullopt;

    if (!getSyncTable)
        for (void* k = Il2::ClassOfObject(program); k && !getSyncTable; k = Il2::ClassParent(k))
            getSyncTable = Il2::FindMethodIn(k, OBF("get_SyncMetadataTable"), 0);
    void* syncTable = getSyncTable ? Il2::Invoke(getSyncTable, program, nullptr) : nullptr;
    if (!syncTable) return std::nullopt;

    if (!getSyncMeta)
        for (void* k = Il2::ClassOfObject(syncTable); k && !getSyncMeta; k = Il2::ClassParent(k))
            getSyncMeta = Il2::FindMethodIn(k, OBF("GetSyncMetadataFromSymbol"), 1);
    if (!getSyncMeta) return std::nullopt;

    void* ns = NewString(symbol);
    if (!ns) return std::nullopt;
    void* a[1] = { ns };
    void* meta = Il2::Invoke(getSyncMeta, syncTable, a);
    if (Il2::LastException()) return std::nullopt;
    return meta != nullptr;
}

std::string UdonModule::SymbolTypeName(void* behaviour, std::string const& symbol) {
    static void* getType = nullptr;
    static bool looked = false;
    if (!looked) { looked = true; if (void* k = Il2::FindClass(kUdon)) getType = Il2::FindMethodIn(k, OBF("GetProgramVariableType"), 1); }
    static void* fromSys = Il2::Export("il2cpp_class_from_system_type");
    if (!getType || !fromSys || !Unity::IsAlive(behaviour) || symbol.empty()) return {};
    void* ns = NewString(symbol);
    if (!ns) return {};
    void* a[1] = { ns };
    void* sysType = Il2::Invoke(getType, behaviour, a);
    if (!sysType) return {};
    using FS = void*(*)(void*);
    void* k = reinterpret_cast<FS>(fromSys)(sysType);
    char const* n = k ? Il2::ClassName(k) : nullptr;
    return n ? std::string(n) : std::string();
}

bool UdonModule::WriteVariable(void* behaviour, std::string const& symbol, void* value) {
    void* setVar = SetVarMethod();
    if (!setVar || !Unity::IsAlive(behaviour) || symbol.empty()) return false;
    void* ns = NewString(symbol);
    if (!ns) return false;
    void* a[2] = { ns, value };
    Il2::Invoke(setVar, behaviour, a);
    return Il2::LastException() == nullptr;
}

std::vector<std::string> UdonModule::EntryPoints(Entry& e) {
    return ProgramEvents(e.behaviour);
}

// VALUES AS TEXT, AND BACK (3.9.517, a user's ask: "support values so we can change money and stuff
// like that ... make the boss HP 1"). Every number type Udon keeps -- money and health are as often
// Int64 / Double / UInt32 as the Int32 / Single 3.9.4xx knew -- plus Vector2 / Vector3 ("x, y, z").
// Anything else is shown by its type (an array with its length) and left read-only: calling
// ToString() on an arbitrary world object is not worth the risk.
namespace {
    bool IsArrayType(std::string const& t) { return t.size() >= 2 && t[t.size() - 2] == '[' && t.back() == ']'; }

    std::string VarNum(double d) {
        char b[48];
        std::snprintf(b, sizeof b, "%.7g", d);
        for (char& ch : b) if (ch == ',') ch = '.';
        return b;
    }

    std::string FormatValue(void* val, std::string& type, bool& editable) {
        editable = false;
        if (!val) return "(null)";
        void* vk = Il2::ClassOfObject(val);
        char const* tn = vk ? Il2::ClassName(vk) : nullptr;
        type = tn ? tn : "";
        char const* p = static_cast<char const*>(val) + 0x10;       // a boxed value's payload
        editable = true;
        if (type == "String")  return Il2::ReadString(val);
        if (type == "Boolean") return *reinterpret_cast<unsigned char const*>(p) ? "True" : "False";
        if (type == "Int32")   return std::to_string(*reinterpret_cast<int32_t const*>(p));
        if (type == "UInt32")  return std::to_string(*reinterpret_cast<uint32_t const*>(p));
        if (type == "Int64")   return std::to_string(*reinterpret_cast<int64_t const*>(p));
        if (type == "UInt64")  return std::to_string(*reinterpret_cast<uint64_t const*>(p));
        if (type == "Int16")   return std::to_string(*reinterpret_cast<int16_t const*>(p));
        if (type == "UInt16")  return std::to_string(*reinterpret_cast<uint16_t const*>(p));
        if (type == "Byte")    return std::to_string(*reinterpret_cast<uint8_t const*>(p));
        if (type == "SByte")   return std::to_string(*reinterpret_cast<int8_t const*>(p));
        if (type == "Single")  return VarNum(*reinterpret_cast<float const*>(p));
        if (type == "Double")  return VarNum(*reinterpret_cast<double const*>(p));
        int floats = type == "Vector2" ? 2 : type == "Vector3" ? 3
                   : (type == "Vector4" || type == "Quaternion" || type == "Color") ? 4 : 0;
        if (floats) {
            editable = floats <= 3;
            std::string s;
            for (int i = 0; i < floats; ++i) { if (i) s += ", "; s += VarNum(reinterpret_cast<float const*>(p)[i]); }
            return s;
        }
        editable = false;
        if (IsArrayType(type))
            return "<" + type.substr(0, type.size() - 2) + "[" + std::to_string(Il2::ArrayLength(val)) + "]>";
        return "<" + type + ">";
    }

    std::string VarTrim(std::string s) {
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
        size_t a = 0;
        while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
        return s.substr(a);
    }

    // Text -> a fresh boxed value of class `vk` (named `tn`), or null when the text is not one.
    void* BoxFromText(void* vk, std::string const& tn, std::string const& text) {
        if (tn == "String") return NewString(text);
        static auto newObj = reinterpret_cast<void* (*)(void*)>(Il2::Export("il2cpp_object_new"));
        if (!newObj || !vk) return nullptr;
        std::string t = VarTrim(text);
        if (t.empty()) return nullptr;
        void* boxed = newObj(vk);
        if (!boxed) return nullptr;
        char* p = static_cast<char*>(boxed) + 0x10;
        char* end = nullptr;
        if (tn == "Boolean") {
            std::string l = t;
            for (char& ch : l) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            *reinterpret_cast<unsigned char*>(p) = (l == "1" || l == "true" || l == "on" || l == "yes") ? 1 : 0;
            return boxed;
        }
        bool isSigned = tn == "Int32" || tn == "Int64" || tn == "Int16" || tn == "SByte";
        bool isUnsigned = tn == "UInt32" || tn == "UInt64" || tn == "UInt16" || tn == "Byte";
        if (isSigned || isUnsigned) {
            // "1e6" or "2.5" typed into a whole number is taken as that number, rounded.
            std::string d = t;
            for (char& ch : d) if (ch == ',') ch = '.';
            double asDouble = std::strtod(d.c_str(), &end);
            if (end == d.c_str()) return nullptr;
            long long sv = isSigned ? std::strtoll(t.c_str(), &end, 10) : 0;
            unsigned long long uv = isUnsigned ? std::strtoull(t.c_str(), &end, 10) : 0;
            bool plain = end && *end == '\0';
            if (!plain) { sv = static_cast<long long>(std::llround(asDouble)); uv = asDouble <= 0.0 ? 0ull : static_cast<unsigned long long>(std::llround(asDouble)); }
            if (tn == "Int32")       *reinterpret_cast<int32_t*>(p)  = static_cast<int32_t>(std::clamp<long long>(sv, INT32_MIN, INT32_MAX));
            else if (tn == "Int64")  *reinterpret_cast<int64_t*>(p)  = sv;
            else if (tn == "Int16")  *reinterpret_cast<int16_t*>(p)  = static_cast<int16_t>(std::clamp<long long>(sv, INT16_MIN, INT16_MAX));
            else if (tn == "SByte")  *reinterpret_cast<int8_t*>(p)   = static_cast<int8_t>(std::clamp<long long>(sv, INT8_MIN, INT8_MAX));
            else if (tn == "UInt32") *reinterpret_cast<uint32_t*>(p) = static_cast<uint32_t>(std::min<unsigned long long>(uv, UINT32_MAX));
            else if (tn == "UInt64") *reinterpret_cast<uint64_t*>(p) = uv;
            else if (tn == "UInt16") *reinterpret_cast<uint16_t*>(p) = static_cast<uint16_t>(std::min<unsigned long long>(uv, UINT16_MAX));
            else                     *reinterpret_cast<uint8_t*>(p)  = static_cast<uint8_t>(std::min<unsigned long long>(uv, UINT8_MAX));
            return boxed;
        }
        if (tn == "Single" || tn == "Double") {
            std::string d = t;
            for (char& ch : d) if (ch == ',') ch = '.';
            double v = std::strtod(d.c_str(), &end);
            if (end == d.c_str()) return nullptr;
            if (tn == "Single") *reinterpret_cast<float*>(p) = static_cast<float>(v);
            else                *reinterpret_cast<double*>(p) = v;
            return boxed;
        }
        if (tn == "Vector2" || tn == "Vector3") {
            // "x, y, z" -- commas, semicolons or spaces between the numbers, dots for decimals.
            int need = tn == "Vector2" ? 2 : 3;
            std::string d = t;
            for (char& ch : d) if (ch == ',' || ch == ';' || ch == '(' || ch == ')') ch = ' ';
            char const* s = d.c_str();
            for (int i = 0; i < need; ++i) {
                double v = std::strtod(s, &end);
                if (end == s) return nullptr;
                reinterpret_cast<float*>(p)[i] = static_cast<float>(v);
                s = end;
            }
            return boxed;
        }
        return nullptr;
    }

    // UdonSharp's own temporaries ("__intnl_", "__const_", "__lcl_", "__gintnl_", "__0_..."): a big
    // script carries hundreds of them, and they used to fill the 400 rows before its real fields.
    bool IsInternalSymbol(std::string const& s) { return s.size() >= 2 && s[0] == '_' && s[1] == '_'; }

    // The class a symbol is DECLARED as, for a variable that holds nothing yet (a null string).
    void* SymbolClass(void* behaviour, std::string const& symbol) {
        static void* getType = nullptr;
        static bool looked = false;
        if (!looked) { looked = true; if (void* k = Il2::FindClass(kUdon)) getType = Il2::FindMethodIn(k, OBF("GetProgramVariableType"), 1); }
        static auto fromSys = reinterpret_cast<void* (*)(void*)>(Il2::Export("il2cpp_class_from_system_type"));
        if (!getType || !fromSys || !Unity::IsAlive(behaviour) || symbol.empty()) return nullptr;
        void* a[1] = { NewString(symbol) };
        void* sysType = a[0] ? Il2::Invoke(getType, behaviour, a) : nullptr;
        return sysType && !Il2::LastException() ? fromSys(sysType) : nullptr;
    }

    std::string VarLower(std::string s) {
        for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        return s;
    }
}

// ONE VARIABLE AS TEXT (3.9.646, the F7 explorer's ANALYSE: an UdonSharp script's class name sits in its
// "__refl_typename" symbol). Ask only for a symbol ProgramSymbols listed. Empty when it holds nothing.
std::string UdonModule::VariableText(void* behaviour, std::string const& symbol) {
    void* getVar = GetVarMethod();
    if (!getVar || !Unity::IsAlive(behaviour) || symbol.empty()) return {};
    void* ns = NewString(symbol);
    if (!ns) return {};
    void* a[1] = { ns };
    void* val = Il2::Invoke(getVar, behaviour, a);
    if (!val || Il2::LastException()) return {};
    std::string type;
    bool editable = false;
    return FormatValue(val, type, editable);
}

// THE SYMBOL TABLE, the only safe way to list a script's variables.
//
// UdonBehaviour -> its IUdonProgram -> SymbolTable -> GetSymbols() hands back a plain string[],
// which can be indexed. The public-variable table's VariableSymbols is a Dictionary.KeyCollection,
// and walking THAT through an enumerator is what took the game down in the C# mod. An array
// cannot do that.
//
// EVERY variable the script keeps, its private fields included (3.9.517: a world's money or a boss's
// health is nearly always private) -- only UdonSharp's own temporaries are left out (counted in
// m_lastHidden). Each is marked SYNCED when the program's sync table lists it.
//
// The VRC.Udon.* names survive obfuscation (the class lookup for UdonBehaviour proves it), so the
// chain is resolved by name; only the member HOLDING the program is found by RETURN TYPE, because
// that one is renamed.
std::vector<UdonModule::Var> UdonModule::Variables(Entry& e) {
    std::vector<Var> out;
    m_lastHidden = 0;
    m_syncKnown = false;
    if (!Unity::IsAlive(e.behaviour)) return out;

    // THE PROGRAM IS A FIELD, NOT A GETTER.
    //
    // UdonBehaviour's member names survive obfuscation on this build, and the dump settled it:
    // there is no 0-arg method returning a program at all -- `_program` is a FIELD of type
    // IUdonProgram at a fixed offset. Looking for a getter found nothing and reported the whole
    // variable reader as broken. It is still located by TYPE rather than by name, so a later
    // build that renames the field keeps working.
    static void* getSymbols  = nullptr;
    static void* getVar      = nullptr;
    static int   programOff  = -1;
    static void* getTable    = nullptr;
    static void* getSyncTable = nullptr;
    static void* getSyncMeta  = nullptr;
    static bool  looked = false;
    if (!looked) {
        looked = true;
        void* ub = Il2::FindClass(kUdon);
        if (ub) {
            getVar = GetVarMethod();      // the plain overload: by name alone it is the generic stub
            void* fit = nullptr;
            while (void* f = Il2::NextField(ub, &fit)) {
                if (Il2::FieldIsStatic(f)) continue;
                void* fc = Il2::FieldClass(f);
                char const* fn = fc ? Il2::ClassName(fc) : nullptr;
                if (!fn || !std::strstr(fn, "UdonProgram")) continue;
                if (std::strstr(fn, "Source") || std::strstr(fn, "Asset")) continue;  // the ASSET, not the program
                programOff = Il2::FieldOffsetOf(f);
                break;
            }
            Log::Writef("Info", OBF("[Udon] program: field IUdonProgram @%d, GetProgramVariable=%s"),
                        programOff, getVar ? "ok" : "missing");
        }
    }
    if (programOff <= 0 || !getVar) { Step(OBF("IUdonProgram field not found on UdonBehaviour")); return out; }

    void* program = *reinterpret_cast<void**>(static_cast<char*>(e.behaviour) + programOff);
    if (!program) { Step("this script has not loaded its program yet"); return out; }

    if (!getTable) {
        for (void* k = Il2::ClassOfObject(program); k; k = Il2::ClassParent(k))
            if ((getTable = Il2::FindMethodIn(k, OBF("get_SymbolTable"), 0)) != nullptr) break;
    }
    if (!getTable) { Step("get_SymbolTable missing from the program"); return out; }
    void* table = Il2::Invoke(getTable, program, nullptr);
    if (!table) { Step("the program has no symbol table"); return out; }

    if (!getSymbols) {
        for (void* k = Il2::ClassOfObject(table); k; k = Il2::ClassParent(k)) {
            getSymbols = Il2::FindMethodIn(k, OBF("GetSymbols"), 0);
            if (!getSymbols) getSymbols = Il2::FindMethodIn(k, OBF("GetExportedSymbols"), 0);
            if (getSymbols) break;
        }
    }
    if (!getSymbols) { Step("GetSymbols missing from the table"); return out; }

    // SYNCED OR NOT: the program's sync metadata table names every [UdonSynced] variable. Best effort --
    // without it every variable reads "not known" and the client offers SET & SYNC on networked scripts.
    if (!getSyncTable)
        for (void* k = Il2::ClassOfObject(program); k && !getSyncTable; k = Il2::ClassParent(k))
            getSyncTable = Il2::FindMethodIn(k, OBF("get_SyncMetadataTable"), 0);
    void* syncTable = getSyncTable ? Il2::Invoke(getSyncTable, program, nullptr) : nullptr;
    if (syncTable && !getSyncMeta)
        for (void* k = Il2::ClassOfObject(syncTable); k && !getSyncMeta; k = Il2::ClassParent(k))
            getSyncMeta = Il2::FindMethodIn(k, OBF("GetSyncMetadataFromSymbol"), 1);
    m_syncKnown = syncTable && getSyncMeta;

    void* arr = UnwrapArray(Il2::Invoke(getSymbols, table, nullptr));
    int n = Il2::ArrayLength(arr);
    if (n <= 0) Step("empty symbol table");
    for (int i = 0; i < n && out.size() < 3000; ++i) {
        std::string name = Il2::ReadString(Il2::ArrayAt(arr, i));
        if (name.empty()) continue;
        if (IsInternalSymbol(name)) { ++m_lastHidden; continue; }
        Var v;
        v.name = name;
        void* ns = NewString(name);
        void* a[1] = { ns };
        void* val = ns ? Il2::Invoke(getVar, e.behaviour, a) : nullptr;
        if (val) {
            v.value = FormatValue(val, v.type, v.editable);
        } else {
            void* k = SymbolClass(e.behaviour, name);
            char const* tn = k ? Il2::ClassName(k) : nullptr;
            v.type = tn ? tn : "";
            v.value = "(null)";
            v.editable = v.type == "String";
        }
        if (m_syncKnown && ns) {
            void* sa[1] = { ns };
            void* meta = Il2::Invoke(getSyncMeta, syncTable, sa);
            v.synced = meta && !Il2::LastException();
        }
        out.push_back(std::move(v));
    }
    // The script's own fields first, alphabetically: what a person looks for is rarely in table order.
    std::stable_sort(out.begin(), out.end(), [](Var const& a, Var const& b) { return VarLower(a.name) < VarLower(b.name); });
    return out;
}

// WRITING A VARIABLE. The value arrives as text, so it is boxed to the type the variable ALREADY
// holds (or is declared as, when it holds nothing): writing a string into an int variable is how a
// world's logic gets corrupted rather than driven. quiet: no toast and no journal line -- the freeze
// writes ten times a second.
bool UdonModule::SetVariable(Entry& e, std::string const& name, std::string const& value, bool quiet) {
    if (!Unity::IsAlive(e.behaviour) || name.empty()) return false;
    void* setVar = SetVarMethod();
    void* getVar = GetVarMethod();
    if (!setVar || !getVar) {
        if (!quiet) Log::Warn(OBF("[Udon] SetProgramVariable unavailable on this build."));
        return false;
    }

    void* ns = NewString(name);
    if (!ns) return false;
    void* ga[1] = { ns };
    void* current = Il2::Invoke(getVar, e.behaviour, ga);
    void* vk = current ? Il2::ClassOfObject(current) : SymbolClass(e.behaviour, name);
    if (!vk) {
        if (!quiet) {
            Log::Writef("Warning", OBF("[Udon] '%s' has no value and no declared type -- write refused."), name.c_str());
            ScreenUI::Toast("Udon: unknown type for this variable");
        }
        return false;
    }
    char const* tnc = Il2::ClassName(vk);
    std::string tn = tnc ? tnc : "";

    void* boxed = BoxFromText(vk, tn, value);
    if (!boxed) {
        if (!quiet) {
            Log::Writef("Warning", OBF("[Udon] '%s' is %s: '%s' cannot be written into it."), name.c_str(), tn.c_str(), value.c_str());
            ScreenUI::Toast("Udon: '" + value + "' is not a valid " + tn);
        }
        return false;
    }

    void* sa[2] = { ns, boxed };
    Il2::Invoke(setVar, e.behaviour, sa);
    if (Il2::LastException()) {
        if (!quiet) Log::Writef("Warning", OBF("[Udon] %s.%s refused the value."), e.shortName.c_str(), name.c_str());
        return false;
    }
    if (!quiet) Log::Writef("Info", OBF("[Udon] %s.%s = %s"), e.shortName.c_str(), name.c_str(), value.c_str());
    return true;
}

// FREEZE (3.9.517): a variable held at a value -- written again ten times a second, so the world's
// own code (a timer counting money down, damage taking health) never keeps a different value for
// long. sync: you are made the owner once, and a Manual-sync script is asked to send every second,
// so everyone sees the held value. Ends by itself when the script disappears (a world change).
void UdonModule::FreezeTick(double now) {
    if (m_frozen.empty() || (now < m_nextFreeze && now >= m_nextFreeze - 5.0)) return;
    m_nextFreeze = now + 0.1;
    bool push = now >= m_nextFreezeSync || now < m_nextFreezeSync - 10.0;
    if (push) m_nextFreezeSync = now + 1.0;
    bool dropped = false;
    for (auto it = m_frozen.begin(); it != m_frozen.end();) {
        Entry* e = ById(it->id);
        if (!e || !Unity::IsAlive(e->behaviour) || !SetVariable(*e, it->name, it->value, true)) {
            Log::Writef("Info", OBF("[Udon] freeze on '%s' ended: the script is gone or refused '%s'."),
                        it->name.c_str(), it->value.c_str());
            it = m_frozen.erase(it);
            dropped = true;
            continue;
        }
        if (it->sync && push) SerializeNow(e->behaviour);
        ++it;
    }
    if (dropped) Answer("frozen", FrozenJson());
}

std::string UdonModule::FrozenJson() const {
    std::string out = "[";
    for (size_t i = 0; i < m_frozen.size(); ++i) {
        if (i) out += ',';
        out += "{\"id\":" + std::to_string(m_frozen[i].id) + ",\"n\":" + J(m_frozen[i].name) +
               ",\"v\":" + J(m_frozen[i].value) + ",\"s\":" + (m_frozen[i].sync ? "true" : "false") + "}";
    }
    return out + "]";
}

// FIND A VALUE (3.9.517): every script's variable NAMES searched for any of the words ("hp|health|
// money"), a few dozen scripts a frame so a 1300-script world never hitches; the matches come back
// with their values in one "varFind" answer, 300 at most.
void UdonModule::FindTick() {
    if (!m_finding) return;
    if (m_items.empty() && m_findIdx == 0) Rescan();
    void* getVar = GetVarMethod();
    int budget = 40;
    while (m_findIdx < m_items.size() && budget-- > 0 && m_findHits < 300) {
        Entry& e = m_items[m_findIdx++];
        if (!Unity::IsAlive(e.behaviour)) continue;
        ++m_findScripts;
        for (auto const& s : ProgramSymbols(e.behaviour)) {
            if (IsInternalSymbol(s)) continue;
            std::string low = VarLower(s);
            bool hit = false;
            for (auto const& t : m_findTerms) if (low.find(t) != std::string::npos) { hit = true; break; }
            if (!hit) continue;
            std::string type, value = "(null)";
            bool editable = false;
            void* ns = NewString(s);
            void* a[1] = { ns };
            void* val = (getVar && ns) ? Il2::Invoke(getVar, e.behaviour, a) : nullptr;
            if (val) value = FormatValue(val, type, editable);
            else if (void* k = SymbolClass(e.behaviour, s)) { char const* tn = Il2::ClassName(k); type = tn ? tn : ""; editable = type == "String"; }
            if (!m_findOut.empty()) m_findOut += ',';
            m_findOut += "{\"id\":" + std::to_string(e.id) + ",\"sn\":" + J(e.shortName) + ",\"n\":" + J(s) +
                         ",\"v\":" + J(value) + ",\"t\":" + J(type) + ",\"e\":" + (editable ? "true" : "false") + "}";
            if (++m_findHits >= 300) break;
        }
    }
    if (m_findIdx < m_items.size() && m_findHits < 300) return;
    m_finding = false;
    m_status = std::to_string(m_findHits) + " variable(s) matching '" + m_findQuery + "' in " +
               std::to_string(m_findScripts) + " script(s)" + (m_findHits >= 300 ? " -- first 300 shown" : "");
    Log::Writef("Info", OBF("[Udon] find '%s': %s."), m_findQuery.c_str(), m_status.c_str());
    Answer("varFind", "{\"q\":" + J(m_findQuery) + ",\"capped\":" + (m_findHits >= 300 ? "true" : "false") +
                      ",\"list\":[" + m_findOut + "]}");
    m_findOut.clear();
}

void UdonModule::WakeForWork() {
    if (!Enabled()) { m_pumpOnly = true; SetEnabled(true); }
}

// A Manual-sync script never pushes on its own: this is what makes a written value reach the other
// clients instead of staying local.
bool UdonModule::RequestSerialization(Entry& e) {
    if (SerializeNow(e.behaviour)) return true;
    Log::Writef("Warning", OBF("[Udon] RequestSerialization refused on %s."), e.path.c_str());
    return false;
}

// ONE EVENT ON EVERY SCRIPT WHOSE OBJECT NAME MATCHES -- the engine behind the client's world
// presets. "Break Doors" is one event on every object called Door*.
//
// IT NEVER INVENTS A NAME: the pattern is matched against the names the LAST SCAN actually found,
// so a preset whose object is not in this world simply hits nothing and says so, and can never
// fire the wrong event at the wrong object.
//
// PACED, NOT BURSTED. A preset in a 200-door world is 200 network events, and firing them in one
// frame is the burst that disconnects you. They are queued and fired a few per second.
void UdonModule::RunMatching(std::string const& scope, std::string const& match,
                             std::string const& ev, std::string const& pattern) {
    auto refuse = [&](std::string const& why) {
        m_status = why;
        Log::Writef("Warning", OBF("[Udon] preset refused: %s"), why.c_str());
        ScreenUI::Toast("Udon: " + why);
        Answer(nullptr, std::string());
    };
    if (scope != "global" && scope != "local" && scope != "owner" && scope != "interact")
        return refuse("unknown scope '" + scope + "'");
    if (scope != "interact" && ev.empty())
        return refuse("no event named in this preset");
    // Refused up front rather than once per object: VRChat will not network a '_' event at all.
    if (scope == "global" && ev[0] == '_')
        return refuse("'" + ev + "' starts with '_' -- VRChat forbids broadcasting it");

    auto hit = [&](std::string const& name) {
        if (pattern.empty()) return false;
        if (match == "exact")  return name == pattern;
        if (match == "prefix") return name.rfind(pattern, 0) == 0;
        if (match == "suffix") return name.size() >= pattern.size() &&
                                      name.compare(name.size() - pattern.size(), pattern.size(), pattern) == 0;
        return name.find(pattern) != std::string::npos;   // "contains", the default
    };

    // A FRESH LIST. Nothing rescans while this module is off, so the table the client last asked for
    // can belong to a world we have since left -- every id in it dead, and the preset "matching
    // nothing" in a world full of doors.
    if (m_items.empty() || m_lastScan < 0.0 || Engine::Time() - m_lastScan > 5.0) Rescan();

    m_pending.clear();
    for (auto const& e : m_items)
        if (Unity::IsAlive(e.behaviour) && hit(e.shortName)) m_pending.push_back(e.id);

    if (m_pending.empty()) {
        m_status = "no object matches '" + pattern + "' in this world -- nothing sent";
        Log::Writef("Warning", OBF("[Udon] no object matches '%s' -- nothing sent."), pattern.c_str());
        ScreenUI::Toast("Udon: no object '" + pattern + "' in this world");
        Answer(nullptr, std::string());
        return;
    }
    m_pendingEvent   = ev;
    m_pendingScope   = scope;
    m_pendingPattern = pattern;
    m_pendingTotal   = static_cast<int>(m_pending.size());
    m_pendingDone    = 0;
    m_pendingOk      = 0;
    m_nextFire       = 0.0;
    std::string what = scope == "interact" ? std::string("interact") : "'" + ev + "'";
    m_status = what + " (" + scope + ") on " + std::to_string(m_pendingTotal) +
               " object(s) matching '" + pattern + "' -- firing";
    Log::Writef("Info", OBF("[Udon] %s on %d object(s) matching '%s' (%s), paced."),
                what.c_str(), m_pendingTotal, pattern.c_str(), scope.c_str());
    Answer(nullptr, std::string());

    // The queue drains from OnUpdate, which only runs while this module is on.
    if (!Enabled()) { m_pumpOnly = true; SetEnabled(true); }
}

// One object of a preset, or of a per-player event.
bool UdonModule::Fire(Entry& e, std::string const& scope, std::string const& ev) {
    if (scope == "interact") return Interact(e);
    if (scope == "local")    return RunLocal(e, ev);
    if (scope == "owner")    return RunAsOwner(e, ev);
    if (scope == "global")   return RunGlobal(e, ev);
    m_status = "unknown scope '" + scope + "'";
    return false;
}

bool UdonModule::RunOnPlayer(std::string const& userId, std::string const& scope,
                             std::string const& match, std::string const& ev,
                             std::string const& by, std::string const& byVar,
                             std::string const& pattern) {
    // Same reason as RunMatching: the last table the client asked for may be from another world.
    if (m_items.empty() || m_lastScan < 0.0 || Engine::Time() - m_lastScan > 5.0) Rescan();

    Player::Info const* who = nullptr;
    auto roster = Player::All();
    for (auto const& p : roster) if (p.userId == userId) { who = &p; break; }
    if (!who) {
        m_status = "this player is no longer in the instance";
        ScreenUI::Toast("Udon: this player has left");
        return false;
    }

    auto fire = [&](Entry& e) { return Fire(e, scope, ev); };

    auto nameHit = [&](std::string const& name) {
        if (pattern.empty()) return true;                 // no pattern: every script is a candidate
        if (match == "exact")  return name == pattern;
        if (match == "prefix") return name.rfind(pattern, 0) == 0;
        if (match == "suffix") return name.size() >= pattern.size() &&
                                      name.compare(name.size() - pattern.size(), pattern.size(), pattern) == 0;
        return name.find(pattern) != std::string::npos;
    };

    // BY VARIABLE -- ASK THE OBJECT, DO NOT MEASURE IT.
    //
    // A world that keeps thirty per-player nodes in one folder has them all at effectively one
    // place, each naming its person in a VARIABLE. "Nearest node" there resolves to an arbitrary
    // one, so an event aimed at somebody would hit somebody else AND report success. Either a
    // candidate's variable holds this player's id or none does; if none does, the honest answer
    // is that the world has no node for them right now.
    if (by == "var") {
        if (byVar.empty()) {
            m_status = "'var' mode with no variable name";
            ScreenUI::Toast("Udon: the variable name is missing");
            return false;
        }
        std::string wantId = std::to_string(who->id);
        for (auto& e : m_items) {
            if (!Unity::IsAlive(e.behaviour) || !nameHit(e.shortName)) continue;
            for (auto const& v : Variables(e)) {
                if (v.name != byVar) continue;
                if (v.value != wantId) break;
                bool ok = fire(e);
                m_status = ok ? "'" + ev + "' -> " + who->name + " via " + e.shortName
                              : "'" + ev + "' not sent to " + who->name;
                Log::Writef("Info", OBF("[Udon] player event %s '%s' -> %s via %s (%s=%s)"),
                            scope.c_str(), ev.c_str(), who->name.c_str(), e.shortName.c_str(),
                            byVar.c_str(), v.value.c_str());
                return ok;
            }
        }
        m_status = "no object whose " + byVar + " is " + wantId;
        ScreenUI::Toast("Udon: no object for this player");
        return false;
    }

    // GEOMETRIC. A player still resolving after a join reports no position, and aiming at the
    // ORIGIN would hit whatever sits there -- another player's node, a shared manager -- and call
    // it a success. Refused instead.
    if (!who->hasPos) {
        m_status = who->name + " has no position yet";
        ScreenUI::Toast("Udon: player position not known yet");
        return false;
    }
    float tx = who->pos.x, ty = who->pos.y, tz = who->pos.z;

    Entry* best = nullptr;
    float bestD = 1e30f;
    for (auto& e : m_items) {
        if (!Unity::IsAlive(e.behaviour) || !nameHit(e.shortName)) continue;
        void* go = Unity::GameObjectOf(e.behaviour);
        void* tr = go ? Unity::Transform(go) : nullptr;
        float p[3];
        if (!tr || !Unity::GetPosition(tr, p)) continue;
        float dx = p[0] - tx, dy = p[1] - ty, dz = p[2] - tz;
        float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (d < bestD) { bestD = d; best = &e; }
    }

    // A DISTANCE FLOOR. "Nearest" with no limit means "the one and only such object, wherever it
    // is": aiming at two different players would hit the same shared node and call both a
    // success. Past this radius the object is not theirs.
    constexpr float kMaxReach = 30.f;
    if (!best || bestD > kMaxReach) {
        m_status = best ? "the nearest object is at " + std::to_string(static_cast<int>(bestD))
                              + " m from " + who->name + " -- not theirs, nothing sent"
                        : "no script in this world near " + who->name;
        Log::Writef("Warning", OBF("[Udon] %s"), m_status.c_str());
        ScreenUI::Toast("Udon: no object close enough to this player");
        return false;
    }

    bool ok = fire(*best);
    m_status = ok ? "'" + ev + "' -> " + who->name + " via " + best->shortName
                  : "'" + ev + "' not sent to " + who->name;
    Log::Writef("Info", OBF("[Udon] player event %s '%s' -> %s via %s (%.1f m)"),
                scope.c_str(), ev.c_str(), who->name.c_str(), best->shortName.c_str(),
                static_cast<double>(bestD));
    return ok;
}

void UdonModule::PumpPending() {
    if (m_pending.empty()) return;
    double now = Engine::Time();
    if (now < m_nextFire) return;
    m_nextFire = now + 0.08;          // ~12 a second: fast to watch, far under the burst that drops you

    int id = m_pending.front();
    m_pending.erase(m_pending.begin());
    ++m_pendingDone;
    if (Entry* e = ById(id))
        if (Fire(*e, m_pendingScope, m_pendingEvent)) ++m_pendingOk;
    if (!m_pending.empty()) return;

    // THE LAST ONE FIRED: say what it came to, through the same status line that said it started.
    std::string what = m_pendingScope == "interact" ? std::string("interact") : "'" + m_pendingEvent + "'";
    m_status = what + " (" + m_pendingScope + ") done on " + std::to_string(m_pendingOk) + "/" +
               std::to_string(m_pendingTotal) + " object(s) matching '" + m_pendingPattern + "'";
    Log::Writef("Info", OBF("[Udon] preset done: %d/%d object(s) reached."), m_pendingOk, m_pendingTotal);
    Answer(nullptr, std::string());
}

// THE FIELD NAMES ARE THE CLIENT'S, NOT OURS. Each row is read as {id, n, p, d, on, ours, o, m}
// and each variable as {n, t, v, e, s}; anything else arrives as an empty cell, which is exactly
// how a working scan came out as a blank table.
std::string UdonModule::VarsJson(int id) {
    Entry* e = ById(id);
    if (!e) return "{\"id\":" + std::to_string(id) + ",\"canWrite\":false,\"list\":[]}";
    auto vars = Variables(*e);
    std::string out = "{\"id\":" + std::to_string(id) + ",\"canWrite\":true,\"hidden\":" + std::to_string(m_lastHidden)
                    + ",\"syncKnown\":" + (m_syncKnown ? "true" : "false") + ",\"list\":[";
    bool first = true;
    for (auto const& v : vars) {
        if (!first) out += ',';
        first = false;
        // e = the mod can write a line of text into it; s = [UdonSynced] (false when not known).
        out += "{\"n\":" + J(v.name) + ",\"v\":" + J(v.value) + ",\"t\":" + J(v.type)
             + ",\"e\":" + (v.editable ? "true" : "false") + ",\"s\":" + (v.synced ? "true" : "false") + "}";
    }
    return out + "]}";
}

// Every script's entry points in one answer -- the client builds its world presets from this.
// GLOBAL ones go in "g", local ones in "l": VRChat refuses to network an event whose name starts
// with '_', so that prefix IS the boundary.
std::string UdonModule::AllEventsJson() {
    std::string out = "[";
    bool first = true;
    for (auto& e : m_items) {
        if (!Unity::IsAlive(e.behaviour)) continue;
        auto evs = EntryPoints(e);
        if (evs.empty()) continue;
        if (!first) out += ',';
        first = false;
        std::string g, l;
        for (auto const& ev : evs) {
            bool global = !ev.empty() && ev[0] != '_';
            std::string& dst = global ? g : l;
            if (!dst.empty()) dst += ',';
            dst += J(ev);
        }
        out += "{\"id\":" + std::to_string(e.id) + ",\"g\":[" + g + "],\"l\":[" + l + "]}";
    }
    return out + "]";
}

std::string UdonModule::ItemsJson() {
    std::string out = "[";
    bool first = true;
    for (auto& e : m_items) {
        if (!Unity::IsAlive(e.behaviour)) continue;
        if (!first) out += ',';
        first = false;
        char d[32];
        std::snprintf(d, sizeof d, "%.1f", static_cast<double>(e.dist));
        for (char& c : d) if (c == ',') c = '.';
        out += "{\"id\":" + std::to_string(e.id)
             + ",\"n\":" + J(e.shortName)
             + ",\"p\":" + J(e.path)
             + ",\"d\":" + std::string(d)
             + ",\"on\":" + (Unity::BehaviourEnabled(e.behaviour) ? "true" : "false")
             // "ours" is the client's word for "this one is off because WE switched it off", which
             // is what tells Restore from a script the world turned off by itself.
             + ",\"ours\":" + (e.offByUs ? "true" : "false")
             + ",\"o\":\"\",\"m\":false}";
    }
    return out + "]";
}

std::string UdonModule::EventsJson(int id) {
    Entry* e = ById(id);
    if (!e) return "{\"id\":" + std::to_string(id) + ",\"list\":[]}";
    std::string out = "{\"id\":" + std::to_string(id) + ",\"list\":[";
    bool first = true;
    for (auto const& ev : EntryPoints(*e)) {
        if (!first) out += ',';
        first = false;
        out += "{\"n\":" + J(ev) + ",\"g\":" + (ev.empty() || ev[0] == '_' ? "false" : "true") + "}";
    }
    return out + "]}";
}

// WHAT THE EVENT ACTUALLY CHANGED. Read the variables before, run, read them after, and report
// only the ones whose value moved -- a full dump of a hundred variables says nothing about which
// one the event touched, which is the whole question the page is asking.
std::string UdonModule::DiffJson(int id, std::string const& ev, std::vector<Var> const& before) {
    std::string out = "{\"id\":" + std::to_string(id) + ",\"event\":" + J(ev) + ",\"changes\":[";
    Entry* e = ById(id);
    if (e) {
        bool first = true;
        for (auto const& a : Variables(*e)) {
            std::string was;
            bool known = false;
            for (auto const& b : before)
                if (b.name == a.name) { was = b.value; known = true; break; }
            if (known && was == a.value) continue;
            if (!first) out += ',';
            first = false;
            out += "{\"n\":" + J(a.name) + ",\"b\":" + J(known ? was : std::string("(new)"))
                 + ",\"a\":" + J(a.value) + "}";
        }
    }
    return out + "]}";
}

// THE HEADER EVERY ANSWER CARRIES, so the page can state what it is looking at even when the one
// block it asked for is empty.
void UdonModule::Answer(char const* key, std::string const& body) {
    int total = 0, off = 0;
    for (auto& e : m_items) {
        if (!Unity::IsAlive(e.behaviour)) continue;
        ++total;
        if (!Unity::BehaviourEnabled(e.behaviour)) ++off;
    }
    // Each field delivered on its own (Actions::PostOnce): an events answer posted right after a scan
    // used to REPLACE the scan's list before it went out.
    Actions::PostOnce("udon", "status", J(m_status));
    Actions::PostOnce("udon", "worldId", J(World::Id()));
    Actions::PostOnce("udon", "worldName", J(World::Name()));
    Actions::PostOnce("udon", "total", std::to_string(total));
    Actions::PostOnce("udon", "shown", std::to_string(total));
    Actions::PostOnce("udon", "off", std::to_string(off));
    if (key && *key && !body.empty()) Actions::PostOnce("udon", key, body);
}

void UdonModule::OnUpdate() {
    PumpPending();     // a matched preset fires a few objects a second, never all at once
    double now = Engine::Time();
    PumpBulk(now);     // the QuickMenu's RUN ALL / TAKE OWNERSHIP ALL, paced the same way
    FreezeTick(now);   // held variables
    FindTick();        // a variable search in progress

    // On only for background work (a preset, a held variable, a search): back off once all of it is
    // done. The flag is cleared directly rather than through SetEnabled(false), whose OnDisable would
    // switch back on every script the user switched off -- a preset finishing must not undo that.
    if (m_pumpOnly) {
        if (m_pending.empty() && m_frozen.empty() && !m_finding && m_bulk.empty()) { m_pumpOnly = false; m_enabled = false; }
        return;
    }

    // A slow rescan keeps the client's table honest as the world streams objects in and out,
    // without paying a Resources sweep every frame.
    if (now < m_nextScan) return;
    m_nextScan = now + 15.0;
    Rescan();
}


// ===================================================================== the QuickMenu's bulk runs
// (3.9.528) The client's NETWORK ACTIONS panel, in game. One task per (script, event) or per script,
// drained from OnUpdate at a pace the network takes: 12 broadcasts or 10 ownership requests a second
// (the preset's rate), local runs faster since they stay on this client.
bool UdonModule::RunAllEvents(bool global) {
    if (m_items.empty() || m_lastScan < 0.0 || Engine::Time() - m_lastScan > 5.0) Rescan();
    m_bulk.clear();
    for (auto& e : m_items) {
        if (!Unity::IsAlive(e.behaviour)) continue;
        for (auto const& ev : EntryPoints(e)) {
            if (ev.empty()) continue;
            if (global && ev[0] == '_') continue;        // VRChat never broadcasts these
            m_bulk.push_back({ e.id, ev, global ? 'g' : 'l' });
        }
    }
    if (m_bulk.empty()) {
        ScreenUI::Toast(global ? "Udon: no global event in this world" : "Udon: no event in this world");
        return false;
    }
    m_bulkKind = global ? 'g' : 'l';
    m_bulkTotal = static_cast<int>(m_bulk.size());
    m_bulkOk = 0;
    m_nextBulk = 0.0;
    m_status = std::string(global ? "RUN GLOBAL EVENT ALL" : "RUN LOCAL EVENT ALL") + ": " +
               std::to_string(m_bulkTotal) + " event(s) queued";
    Log::Writef("Info", OBF("[Udon] %s: %d event(s) on %zu script(s), paced."), global ? "global run all" : "local run all",
                m_bulkTotal, m_items.size());
    ScreenUI::Toast(std::string(global ? "Udon: running every global event" : "Udon: running every event locally") +
                    " (" + std::to_string(m_bulkTotal) + ") -- STOP UDON QUEUE ends it");
    Answer(nullptr, std::string());
    WakeForWork();
    return true;
}

bool UdonModule::OwnAll() {
    if (m_items.empty() || m_lastScan < 0.0 || Engine::Time() - m_lastScan > 5.0) Rescan();
    m_bulk.clear();
    // Only scripts with network state: SetOwner on anything else kills the game (TakeOwnership).
    for (auto& e : m_items)
        if (Unity::IsAlive(e.behaviour) && IsNetworked(e.behaviour)) m_bulk.push_back({ e.id, std::string(), 'o' });
    if (m_bulk.empty()) { ScreenUI::Toast("Udon: no networked script in this world"); return false; }
    m_bulkKind = 'o';
    m_bulkTotal = static_cast<int>(m_bulk.size());
    m_bulkOk = 0;
    m_nextBulk = 0.0;
    m_status = "TAKE OWNERSHIP ALL: " + std::to_string(m_bulkTotal) + " script(s) queued";
    Log::Writef("Info", OBF("[Udon] take ownership all: %d networked script(s), paced."), m_bulkTotal);
    ScreenUI::Toast("Udon: taking ownership of " + std::to_string(m_bulkTotal) + " networked script(s)");
    Answer(nullptr, std::string());
    WakeForWork();
    return true;
}

void UdonModule::StopBulk() {
    if (m_bulk.empty()) { ScreenUI::Toast("Udon: nothing queued"); return; }
    size_t left = m_bulk.size();
    m_bulk.clear();
    m_status = "queue stopped: " + std::to_string(left) + " left unsent";
    Log::Writef("Info", OBF("[Udon] bulk queue stopped: %zu left unsent."), left);
    ScreenUI::Toast("Udon queue stopped (" + std::to_string(left) + " left unsent)");
    Answer(nullptr, std::string());
}

void UdonModule::PumpBulk(double now) {
    if (m_bulk.empty()) return;
    if (now < m_nextBulk && now >= m_nextBulk - 1.0) return;
    BulkTask t = std::move(m_bulk.front());
    m_bulk.pop_front();
    m_nextBulk = now + (t.kind == 'l' ? 0.03 : t.kind == 'o' ? 0.1 : 0.08);
    std::string who = "(gone)";
    bool ok = false;
    if (Entry* e = ById(t.id)) {
        who = e->shortName;
        ok = t.kind == 'g' ? RunGlobal(*e, t.ev)
           : t.kind == 'l' ? RunLocal(*e, t.ev)
           : TakeOwnership(*e);
        if (ok) ++m_bulkOk;
    }
    // LIVE, ONE BY ONE (owner, 2026-10-10: "je veux voir ... tous les events qui passent 1 par 1"): the pill
    // shows each script and event as it goes -- Toast replaces the line in place, nothing piles up.
    {
        int done = m_bulkTotal - static_cast<int>(m_bulk.size());
        std::string line = std::string("Udon ") + (t.kind == 'g' ? "global" : t.kind == 'l' ? "local" : "ownership") +
                           " " + std::to_string(done) + "/" + std::to_string(m_bulkTotal) + "  \xC2\xB7  " + who;
        if (t.kind != 'o') line += "." + t.ev;
        if (!ok) line += "  (refused)";
        ScreenUI::Toast(line);
    }
    if (!m_bulk.empty()) return;
    char const* what = m_bulkKind == 'g' ? "global events sent" : m_bulkKind == 'l' ? "local events run" : "scripts now yours";
    m_status = std::string("done: ") + std::to_string(m_bulkOk) + "/" + std::to_string(m_bulkTotal) + " " + what;
    Log::Writef("Info", OBF("[Udon] bulk done: %d/%d %s."), m_bulkOk, m_bulkTotal, what);
    ScreenUI::Toast("Udon: " + std::to_string(m_bulkOk) + "/" + std::to_string(m_bulkTotal) + " " + what);
    Answer(nullptr, std::string());
}

}
