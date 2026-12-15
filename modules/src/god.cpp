#include "god.hpp"
#include "obf.hpp"
#include "engine.hpp"
#include "hooks.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "photon.hpp"
#include "player.hpp"
#include "screenui.hpp"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>

namespace VRCA {

namespace {
    std::atomic<bool> g_on{ false };
    std::atomic<long long> g_cancelled{ 0 };

    // THE WORLD'S HANDS ARE UDON'S EXTERNS. A world script never calls VRCPlayerApi.TeleportTo itself: the
    // Udon VM calls a wrapper, VRC.Udon.Wrapper.Modules.Extern<Type>.__TeleportTo__..., and on this build
    // VRChat's compiler INLINED the API into those wrappers (measured live 2026-10-17: the TeleportTo wrapper
    // reads VRCPlayerApi's static delegate and calls it directly). 3.9.604 hooked the API methods and, in
    // Murder 4, cancelled nothing while a script still moved the owner. So the wrappers themselves are hooked.
    //
    // Every wrapper has the same shape -- void(this, IUdonHeap heap, Span<uint> parameterAddresses), the Span
    // (16 bytes) handed by pointer -- so one detour serves them all; skipping it is simply not doing the
    // extern. With GOD on, a script's call that acts on YOU -- moving, freezing, slowing, seating,
    // respawning, resizing, disarming you -- does nothing (see OnYou for who counts as you). Calls made
    // outside a world script (VRChat's own menu, this mod's Click TP, Fly, speeds) never go through here.
    using WrapFn = void (*)(void* self, void* heap, void* span, void* method);
    constexpr int kSlots = 96;

    // WHO THE EXTERN ACTS ON (3.9.608). 3.9.606/607 skipped every call, whoever it was for: in French Vibes
    // the room-audio script sets SetVoiceGain & co. on EVERY player 60-280 times per 5 s and the pool table
    // drops its idle cues 45 times a second -- all "cancelled on you", the world's audio zones dead, a toast
    // every 5 s. Now the target is read from the Udon heap and only what lands on YOU is skipped.
    enum class Target : unsigned char {
        Self,        // VRCPlayerApi externs: the instance (parameter 0) is the player acted on
        Seated,      // VRCStation.UseStation/ExitStation(player): parameter 1 is the player
        Held,        // VRCPickup.Drop: the pickup (parameter 0) counts only while YOU hold it
    };
    struct Slot {
        void* orig = nullptr; void* code = nullptr; char what[96] = {};
        Target target = Target::Self;
        long long hits = 0;
    };
    Slot g_slot[kSlots];
    int  g_count = 0;
    long long g_passedOthers = 0, g_passedClick = 0, g_unreadable = 0;   // game thread only

    // YOUR OWN CLICK IS NOT THE WORLD ACTING ON YOU. A door you click (often after a fade, so a delayed
    // event), a chair you pick, a pickup you fire: what follows within kOwnMs of your Interact or
    // OnPickupUseDown passes. VRChat calls those two on the clicking client only.
    constexpr ULONGLONG kOwnMs = 3000;
    ULONGLONG g_ownUntil = 0;
    using EventFn = void (*)(void* self, void* method);
    EventFn g_interactOrig = nullptr, g_useDownOrig = nullptr;
    void InteractDetour(void* self, void* m)  { g_ownUntil = GetTickCount64() + kOwnMs; g_interactOrig(self, m); }
    void UseDownDetour(void* self, void* m)   { g_ownUntil = GetTickCount64() + kOwnMs; g_useDownOrig(self, m); }

    // The heap slot behind parameter `k`, read raw: Span<uint> = { uint* data, int length } (by pointer,
    // measured in the wrappers' own code), UdonHeap._heap = IStrongBox[], StrongBox<T>.Value at +0x10.
    // POD only -- __try cannot unwind C++ objects. A wrong guess costs one unreadable call, never the game.
    int   g_heapOff = -1;
    void* g_heapClass = nullptr;
    void* SlotRaw(void* heap, void* span, int k) {
        __try {
            auto const* addrs = *reinterpret_cast<std::uint32_t const* const*>(span);
            int len = *reinterpret_cast<int const*>(static_cast<char*>(span) + 8);
            if (!addrs || k >= len) return nullptr;
            std::uint32_t a = addrs[k];
            void* arr = *reinterpret_cast<void* const*>(static_cast<char*>(heap) + g_heapOff);
            if (!arr) return nullptr;
            auto n = *reinterpret_cast<std::uintptr_t const*>(static_cast<char*>(arr) + 0x18);   // max_length
            if (a >= n) return nullptr;
            void* box = reinterpret_cast<void* const*>(static_cast<char*>(arr) + 0x20)[a];
            return box ? *reinterpret_cast<void* const*>(static_cast<char*>(box) + 0x10) : nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }
    void* HeapObject(void* heap, void* span, int k) {
        if (!heap || !span || g_heapOff < 0 || Il2::ClassOfObject(heap) != g_heapClass) return nullptr;
        return SlotRaw(heap, span, k);
    }

    bool HeldByYou(void* pickup, void* local) {
        static void* cur = []() -> void* {
            void* k = Il2::FindClass(OBF("VRC.SDKBase.VRC_Pickup"));
            return k ? Il2::FindMethodIn(k, OBF("get_currentPlayer"), 0) : nullptr;
        }();
        return cur && Il2::Invoke(cur, pickup, nullptr) == local;
    }

    // Skip it? Only when it lands on you and you did not just ask for it. Unreadable = skipped: GOD errs
    // on your side (and says so in its 5 s line).
    bool OnYou(Slot const& s, void* heap, void* span) {
        if (GetTickCount64() < g_ownUntil) { ++g_passedClick; return false; }
        void* target = HeapObject(heap, span, s.target == Target::Seated ? 1 : 0);
        void* local = Player::LocalApi();
        if (!target || !local) { ++g_unreadable; return true; }
        bool you = s.target == Target::Held ? HeldByYou(target, local) : target == local;
        if (!you) ++g_passedOthers;
        return you;
    }

    template <int I> void Wrap(void* self, void* heap, void* span, void* m) {
        if (g_on.load(std::memory_order_relaxed) && OnYou(g_slot[I], heap, span)) {
            ++g_slot[I].hits;
            g_cancelled.fetch_add(1, std::memory_order_relaxed);
            return;                                   // the extern simply does not happen
        }
        reinterpret_cast<WrapFn>(g_slot[I].orig)(self, heap, span, m);
    }
    template <std::size_t... I> std::array<void*, sizeof...(I)> Table(std::index_sequence<I...>) {
        return { reinterpret_cast<void*>(&Wrap<static_cast<int>(I)>)... };
    }
    std::array<void*, kSlots> const& Detours() {
        static std::array<void*, kSlots> const t = Table(std::make_index_sequence<kSlots>{});
        return t;
    }

    // Which externs of which wrapper class are the world acting on a player. Matched by name PREFIX, so
    // every overload is caught (TeleportTo has three, Respawn two).
    // `alt`: the other SDK's name for a class listed just before -- one of the two exists, so its absence is
    // not news (3.9.607 reported the SDKBase station/pickup wrappers "missing" on every start).
    struct Want { char const* klass; Target target; bool alt; char const* prefixes[24]; };
    Want const kWants[] = {
        { "VRC.Udon.Wrapper.Modules.ExternVRCSDKBaseVRCPlayerApi", Target::Self, false,
          { "__TeleportTo__", "__SetVelocity__", "__Immobilize__", "__SetWalkSpeed__", "__SetRunSpeed__",
            "__SetStrafeSpeed__", "__SetJumpImpulse__", "__SetGravityStrength__", "__UseLegacyLocomotion__",
            "__Respawn__", "__SetAvatarEyeHeight", "__SetManualAvatarScalingAllowed__", "__CombatSet", "__CombatSetup__",
            "__PlayHapticEventInHand__", "__EnablePickups__", "__SetSilencedTo", "__SetVoice", "__SetAvatarAudio",
            nullptr } },
        // Being sat in a chair, or thrown out of one.
        { "VRC.Udon.Wrapper.Modules.ExternVRCSDK3ComponentsVRCStation", Target::Seated, false, { "__UseStation__", "__ExitStation__", nullptr } },
        { "VRC.Udon.Wrapper.Modules.ExternVRCSDKBaseVRCStation", Target::Seated, true, { "__UseStation__", "__ExitStation__", nullptr } },
        // What you hold, dropped out of your hand.
        { "VRC.Udon.Wrapper.Modules.ExternVRCSDK3ComponentsVRCPickup", Target::Held, false, { "__Drop__", nullptr } },
        { "VRC.Udon.Wrapper.Modules.ExternVRCSDKBaseVRC_Pickup", Target::Held, true, { "__Drop__", nullptr } },
    };

    int HookWrappers(std::string& list, std::string& missing) {
        // What OnYou reads: the heap class the wrappers are handed, and where it keeps its slots.
        if (!g_heapClass) {
            g_heapClass = Il2::FindClass(OBF("VRC.Udon.Common.UdonHeap"));
            g_heapOff = g_heapClass ? Il2::FieldOffset(g_heapClass, OBF("_heap")) : -1;
            Log::Writef(g_heapOff > 0 ? "Info" : "Warning",
                        OBF("[God] Udon heap %s: what a script acts on is %s."), g_heapOff > 0 ? "found" : "NOT found",
                        g_heapOff > 0 ? "read, only actions on you are cancelled" : "unreadable, every guarded action is cancelled");
        }
        if (!g_interactOrig) {
            bool a = Hooks::DetourMethod(OBF("VRC.Udon.UdonBehaviour"), OBF("Interact"), 0,
                                         reinterpret_cast<void*>(&InteractDetour), reinterpret_cast<void**>(&g_interactOrig)) && g_interactOrig;
            bool b = Hooks::DetourMethod(OBF("VRC.Udon.UdonBehaviour"), OBF("OnPickupUseDown"), 0,
                                         reinterpret_cast<void*>(&UseDownDetour), reinterpret_cast<void**>(&g_useDownOrig)) && g_useDownOrig;
            Log::Writef(a ? "Info" : "Warning", OBF("[God] your own clicks: Interact %s, OnPickupUseDown %s -- what they start passes for %d s."),
                        a ? "ok" : "MISSING", b ? "ok" : "MISSING", static_cast<int>(kOwnMs / 1000));
        }
        int made = 0;
        for (auto const& w : kWants) {
            void* k = Il2::FindClass(w.klass);
            char const* shortName = std::strrchr(w.klass, '.') ? std::strrchr(w.klass, '.') + 1 : w.klass;
            if (!k) { if (!w.alt) missing += (missing.empty() ? "" : ", ") + std::string(shortName); continue; }
            void* it = nullptr;
            while (void* m = Il2::NextMethod(k, &it)) {
                char const* mn = Il2::MethodName(m);
                if (!mn || Il2::MethodParamCount(m) != 2) continue;
                bool want = false;
                for (char const* const* p = w.prefixes; *p && !want; ++p) want = std::strncmp(mn, *p, std::strlen(*p)) == 0;
                if (!want || g_count >= kSlots) continue;
                void* code = Il2::MethodPointer(m);
                if (!code) continue;
                bool dup = false;
                for (int j = 0; j < g_count && !dup; ++j) dup = g_slot[j].code == code;   // two externs, one body
                if (dup) continue;
                Slot& s = g_slot[g_count];
                if (!Hooks::Create(code, Detours()[static_cast<std::size_t>(g_count)], &s.orig) || !s.orig) continue;
                s.code = code;
                s.target = w.target;
                // "__TeleportTo__UnityEngineVector3_..." -> "TeleportTo"
                std::string nice = mn + 2;
                nice = nice.substr(0, nice.find("__"));
                std::snprintf(s.what, sizeof(s.what), "%s", nice.c_str());
                ++g_count;
                ++made;
                if (list.find(nice) == std::string::npos) list += (list.empty() ? "" : ", ") + nice;
            }
        }
        return made;
    }
}

GodModule::GodModule()
    : Module("God", "GOD: other players' Udon events and sync dropped, and nothing a world script does to you "
                    "(teleport, speed, gravity, freeze, respawn, chairs, size, combat, dropping what you hold) takes effect "
                    "-- unless you clicked it yourself") {}

void GodModule::OnEnable() {
    g_on.store(true, std::memory_order_relaxed);
    Photon::SetGod(true);
    Log::Info(OBF("[God] ON -- other players' Udon traffic dropped, world scripts cannot act on you."));
}

void GodModule::OnDisable() {
    g_on.store(false, std::memory_order_relaxed);
    Photon::SetGod(false);
    Log::Info(OBF("[God] OFF -- the world and the network act on you again."));
}

void GodModule::OnUpdate() {
    double now = Engine::Time();
    if (!m_hooked && m_tries < 20 && now >= m_nextTry) {
        m_nextTry = now + 3.0;
        ++m_tries;
        std::string list, missing;
        int made = HookWrappers(list, missing);
        if (made > 0 || m_tries == 20) {
            m_hooked = true;
            Log::Writef(made ? "Info" : "Warning", OBF("[God] %d world-script action(s) guarded at Udon's externs: %s."), made, list.c_str());
            if (!missing.empty()) Log::Writef("Info", OBF("[God] wrapper classes not on this build: %s."), missing.c_str());
        }
    }

    // What GOD did, at most every 5 s and only when something happened; and every 30 s the inbound events
    // per code, so the network half can be checked against what this VRChat build really sends.
    if (now >= m_nextSay) {
        m_nextSay = now + 5.0;
        long long c = g_cancelled.load(std::memory_order_relaxed), d = Photon::GodDropped();
        long long others = g_passedOthers - m_saidOthers, click = g_passedClick - m_saidClick, blind = g_unreadable - m_saidBlind;
        if (c != m_saidCancelled || d != m_saidDropped || others || click) {
            std::string which;
            for (int i = 0; i < g_count; ++i)
                if (g_slot[i].hits > 0) {
                    which += (which.empty() ? "" : ", ") + std::string(g_slot[i].what) + " x" + std::to_string(g_slot[i].hits);
                    g_slot[i].hits = 0;
                }
            std::string passed;
            if (others) passed += ", " + std::to_string(others) + " aimed at other players or things nobody holds passed";
            if (click)  passed += ", " + std::to_string(click) + " from your own clicks passed";
            if (blind)  passed += ", " + std::to_string(blind) + " of the cancelled unreadable";
            Log::Writef("Info", OBF("[God] %lld world action(s) on you cancelled%s%s, %lld Udon event(s) from others dropped%s."),
                        c - m_saidCancelled, which.empty() ? "" : ": ", which.c_str(), d - m_saidDropped, passed.c_str());
            if (c != m_saidCancelled)
                ScreenUI::Toast("GOD: " + std::to_string(c - m_saidCancelled) + " world action(s) on you cancelled");
            m_saidCancelled = c;
            m_saidDropped = d;
            m_saidOthers = g_passedOthers;
            m_saidClick = g_passedClick;
            m_saidBlind = g_unreadable;
        }
    }
    if (now >= m_nextCodes) {
        m_nextCodes = now + 30.0;
        long long cur[256];
        Photon::EventCounts(cur);
        std::string line;
        for (int i = 0; i < 256; ++i) {
            long long delta = cur[i] - m_codes[i];
            if (m_codesSeen && delta > 0) line += (line.empty() ? "" : ", ") + std::to_string(i) + " x" + std::to_string(delta);
            m_codes[i] = cur[i];
        }
        if (m_codesSeen && !line.empty()) Log::Writef("Info", OBF("[God] inbound events per code, last 30 s: %s."), line.c_str());
        m_codesSeen = true;
    }
}

}
