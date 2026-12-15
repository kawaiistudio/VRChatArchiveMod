#include "identity.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "hooks.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "obf.hpp"
#include "photon.hpp"
#include "player.hpp"

#include <array>
#include <cstring>
#include <string>
#include <utility>

namespace VRCA {

namespace {
    // The switches. Config writes straight to them; every detour reads the live value.
    bool g_master = false, g_moderator = false, g_owner = false, g_super = false;
    bool g_vrLocal = false, g_vrNet = false;

    void* volatile g_localApi = nullptr;      // your VRCPlayerApi, refreshed once a second

    #define kApi OBF("VRC.SDKBase.VRCPlayerApi")
    #define kNet OBF("VRC.SDKBase.Networking")

    bool IsBoolClass(void* k) {
        char const* n = k ? Il2::ClassName(k) : nullptr;
        return n && std::strcmp(n, "Boolean") == 0;
    }

    // ================================================================= YOUR OWN VRCPlayerApi
    // Instance bool getters, answered yes for your player only (self compared by pointer, never
    // followed). One slot per compiled address.
    struct Slot {
        void* code = nullptr;
        unsigned char (*orig)(void*, void*) = nullptr;
        bool const* sw = nullptr;
        char const* what = "";
        void* method = nullptr;        // the getter's MethodInfo, for the self-check read-back
        bool  lastOn = false;
    };
    constexpr int kSlots = 6;
    Slot g_slot[kSlots];
    int  g_slots = 0;
    int  g_vrSlot = -1;                // the IsUserInVR slot, read past the spoof by RealLocalVr

    template <int N> unsigned char Guard(void* self, void* method) {
        Slot const& s = g_slot[N];
        if (self && self == g_localApi && s.sw && *s.sw) return 1;
        return s.orig ? s.orig(self, method) : 0;
    }
    template <size_t... I>
    std::array<void*, sizeof...(I)> MakeGuards(std::index_sequence<I...>) {
        return { { reinterpret_cast<void*>(&Guard<static_cast<int>(I)>)... } };
    }
    std::array<void*, kSlots> const g_guards = MakeGuards(std::make_index_sequence<kSlots>{});

    // A FIELD instead of a getter (a build may store the flag plainly): held on your player each tick,
    // the original value put back when the switch goes off.
    struct Hold { int off = -1; bool const* sw = nullptr; void* api = nullptr; unsigned char orig = 0; bool applied = false; char const* what = ""; };
    Hold g_hold[kSlots];
    int  g_holds = 0;
    int  g_vrHold = -1;

    void HoldTick() {
        void* api = g_localApi;
        for (int i = 0; i < g_holds; ++i) {
            Hold& h = g_hold[i];
            if (h.off <= 0 || !api) continue;
            auto* f = reinterpret_cast<unsigned char*>(static_cast<char*>(api) + h.off);
            if (api != h.api) { h.api = api; h.orig = *f; h.applied = false; }   // a new player object: its own value first
            bool want = h.sw && *h.sw;
            if (want) { if (*f != 1) *f = 1; h.applied = true; }
            else if (h.applied) { *f = h.orig; h.applied = false; }
        }
    }

    bool HookLocal(void* apiC, char const* getter, char const* field, bool const* sw, char const* what) {
        if (void* m = Il2::FindMethodIn(apiC, getter, 0)) {
            if (!Il2::MethodIsStatic(m) && IsBoolClass(Il2::MethodReturnClass(m))) {
                void* code = Il2::MethodPointer(m);
                for (int i = 0; code && i < g_slots; ++i)
                    if (g_slot[i].code == code) {
                        // Two identity questions compiled to ONE body: an answer for one would be an
                        // answer for both, so the second is refused rather than guessed.
                        Log::Writef("Warning", OBF("[Identity] %s shares its compiled body with %s -- not hooked (would answer for both)."), what, g_slot[i].what);
                        return false;
                    }
                if (code && g_slots < kSlots) {
                    Slot& s = g_slot[g_slots];
                    s.code = code; s.sw = sw; s.what = what; s.method = m;
                    if (Hooks::Create(code, g_guards[g_slots], reinterpret_cast<void**>(&s.orig))) {
                        if (sw == &g_vrLocal) g_vrSlot = g_slots;
                        ++g_slots;
                        Log::Writef("Info", OBF("[Identity] %s: VRCPlayerApi getter hooked for your player."), what);
                        return true;
                    }
                    s.code = nullptr;
                }
            }
        }
        if (field) {
            std::string backing = std::string("<") + field + ">k__BackingField";
            int off = Il2::FieldOffset(apiC, field);
            if (off <= 0) off = Il2::FieldOffset(apiC, backing.c_str());
            if (off > 0 && g_holds < kSlots) {
                if (sw == &g_vrLocal) g_vrHold = g_holds;
                Hold& h = g_hold[g_holds++];
                h.off = off; h.sw = sw; h.what = what;
                Log::Writef("Info", OBF("[Identity] %s: VRCPlayerApi field @%d held on your player."), what, off);
                return true;
            }
        }
        Log::Writef("Warning", OBF("[Identity] %s: VRCPlayerApi has neither the getter nor the field on this build."), what);
        return false;
    }

    // ================================================================= UDON'S STATIC QUESTIONS
    // VRC.SDKBase.Networking.IsMaster / IsInstanceOwner are static wrappers round a delegate the client
    // installs (_IsMaster, _IsInstanceOwner). A thin static wrapper can be inlined into its callers
    // (the store hooks of vrcplus.cpp found that out), so the DELEGATE'S TARGET is hooked as well: it
    // is what every caller reaches through a pointer. Static: nothing to guard with, so a body two
    // different questions share is refused. The detour passes both leading registers through, which
    // covers a static target (MethodInfo*) and a closure target (this, MethodInfo*) alike.
    struct SSlot {
        void* code = nullptr;
        unsigned char (*orig)(void*, void*) = nullptr;
        bool const* sw = nullptr;
        char const* what = "";
    };
    constexpr int kSSlots = 4;
    SSlot g_sslot[kSSlots];
    int   g_sslots = 0;

    template <int N> unsigned char SGuard(void* a, void* b) {
        SSlot const& s = g_sslot[N];
        if (s.sw && *s.sw) return 1;
        return s.orig ? s.orig(a, b) : 0;
    }
    template <size_t... I>
    std::array<void*, sizeof...(I)> MakeSGuards(std::index_sequence<I...>) {
        return { { reinterpret_cast<void*>(&SGuard<static_cast<int>(I)>)... } };
    }
    std::array<void*, kSSlots> const g_sguards = MakeSGuards(std::make_index_sequence<kSSlots>{});

    bool HookStatic(void* code, bool const* sw, char const* what) {
        if (!code) return false;
        for (int i = 0; i < g_slots; ++i) if (g_slot[i].code == code) return false;
        for (int i = 0; i < g_sslots; ++i)
            if (g_sslot[i].code == code) {
                if (g_sslot[i].sw == sw) return true;    // the same question through another door
                Log::Writef("Warning", OBF("[Identity] %s shares its compiled body with %s -- not hooked (would answer for both)."), what, g_sslot[i].what);
                return false;
            }
        if (g_sslots >= kSSlots) return false;
        SSlot& s = g_sslot[g_sslots];
        s.code = code; s.sw = sw; s.what = what;
        if (!Hooks::Create(code, g_sguards[g_sslots], reinterpret_cast<void**>(&s.orig))) { s.code = nullptr; return false; }
        ++g_sslots;
        return true;
    }

    void* g_staticWrapper[2] = { nullptr, nullptr };   // Networking.get_IsMaster / get_IsInstanceOwner, for the self-check
    bool  g_staticLastOn[2] = { false, false };

    // THE SELF-CHECK (owner, 2026-10-16: "jsp si ca marche pour de vrai"): when a switch goes on, the mod
    // reads the very getter the world reads, through il2cpp's own invoke (so through the detour), and
    // writes what it got. "reads true for you" in the journal is the proof; "reads false" names a miss.
    bool ReadBool(void* method, void* obj) {
        void* r = method ? Il2::Invoke(method, obj, nullptr) : nullptr;
        return r && !Il2::LastException() && *reinterpret_cast<unsigned char*>(static_cast<char*>(r) + 0x10) != 0;
    }
    void SelfCheck() {
        void* api = g_localApi;
        for (int i = 0; i < g_slots; ++i) {
            Slot& s = g_slot[i];
            bool on = s.sw && *s.sw;
            if (on == s.lastOn) continue;
            if (!on) { s.lastOn = false; continue; }
            if (!api) continue;                      // checked once your player is up
            s.lastOn = true;
            bool v = ReadBool(s.method, api);
            Log::Writef(v ? "Info" : "Warning", OBF("[Identity] self-check: VRCPlayerApi.%s reads %s for you."), s.what, v ? "true" : "false");
        }
        bool const* sws[2] = { &g_master, &g_owner };
        for (int i = 0; i < 2; ++i) {
            bool on = *sws[i];
            if (on == g_staticLastOn[i]) continue;
            if (!on) { g_staticLastOn[i] = false; continue; }
            if (!g_staticWrapper[i]) continue;
            g_staticLastOn[i] = true;
            bool v = ReadBool(g_staticWrapper[i], nullptr);
            // the name produced fresh at point of use (an OBF buffer must never be stored across calls)
            char const* name = (i == 0) ? OBF("Networking.IsMaster") : OBF("Networking.IsInstanceOwner");
            Log::Writef(v ? "Info" : "Warning", OBF("[Identity] self-check: %s reads %s (what a world's Udon gets)."), name, v ? "true" : "false");
        }
    }

    void* ReadStatic(void* klass, char const* field) {
        static void* getStatic = Il2::Export("il2cpp_field_static_get_value");
        void* f = getStatic ? Il2::FindField(klass, field) : nullptr;
        if (!f) return nullptr;
        void* v = nullptr;
        reinterpret_cast<void (*)(void*, void*)>(getStatic)(f, &v);
        return v;
    }

    // The code behind a delegate: its MethodInfo's entry point, else its raw method_ptr.
    void* DelegateCode(void* del) {
        static void* delC = Il2::FindClass(OBF("System.Delegate"));
        static int miOff = delC ? Il2::FieldOffset(delC, OBF("method")) : -1;
        static int mpOff = delC ? Il2::FieldOffset(delC, OBF("method_ptr")) : -1;
        if (!del) return nullptr;
        void* mi = miOff > 0 ? *reinterpret_cast<void**>(static_cast<char*>(del) + miOff) : nullptr;
        void* code = mi ? Il2::MethodPointer(mi) : nullptr;
        if (!code && mpOff > 0) code = *reinterpret_cast<void**>(static_cast<char*>(del) + mpOff);
        return code;
    }

    bool g_staticDone[2] = { false, false };
    void HookNetworking(void* netC, int which, char const* getter, char const* delegateField, bool const* sw, char const* what) {
        if (g_staticDone[which]) return;
        int got = 0;
        if (void* m = Il2::FindMethodIn(netC, getter, 0))
            if (Il2::MethodIsStatic(m) && IsBoolClass(Il2::MethodReturnClass(m)) && HookStatic(Il2::MethodPointer(m), sw, what)) { ++got; g_staticWrapper[which] = m; }
        void* del = ReadStatic(netC, delegateField);
        if (!del) return;                                   // the client installs it a little later: tried again
        if (HookStatic(DelegateCode(del), sw, what)) ++got;
        g_staticDone[which] = true;
        Log::Writef(got ? "Info" : "Warning", OBF("[Identity] %s: Networking's static question hooked at %d point(s)."), what, got);
    }

    // ================================================================= VR FOR EVERYONE ELSE
    // Your Photon player's custom property "inVRMode", the flag the other clients read for the VR icon.
    // Sent through the room client's own OpSetCustomPropertiesOfActor; VRChat may write its own value
    // back on its schedule, so the spoof is re-sent every 10 s while it is on.
    struct Net {
        bool  looked = false;
        void* opSet = nullptr;        // (actorNr, props[, expected[, webFlags]]) -> Boolean
        int   opArgs = 0;
        void* peerGetter = nullptr;   // set when the op lives on the client's PEER, not on the client
        int   opMatches = 0;
        void* hashC = nullptr;
        void* hashCtor = nullptr;
        void* hashAdd = nullptr;      // Add(object, object) or set_Item(object, object)
        void* boolC = nullptr;
        void* getId = nullptr;        // VRCPlayerApi.get_playerId
        void* isDeviceActive = nullptr;   // UnityEngine.XR.XRSettings.get_isDeviceActive: the real VR state
        double nextSend = 0.0;
        bool  wasOn = false;
        int   sent = 0, failed = 0;
    };
    Net g_net;

    void* MethodUp(void* klass, char const* name, int argc) {
        for (void* k = klass; k; k = Il2::ClassParent(k))
            if (void* m = Il2::FindMethodIn(k, name, argc)) return m;
        return nullptr;
    }

    bool IsNamed(void* k, char const* n) {
        char const* c = k ? Il2::ClassName(k) : nullptr;
        return c && std::strcmp(c, n) == 0;
    }

    // Photon's client classes are RENAMED on this build (verified live 2026-10-16: no LoadBalancingClient,
    // no OpSetCustomPropertiesOfActor by name; only PhotonHashtable keeps its name), so the property op
    // is found by SHAPE: an instance method taking (Int32 actorNr, PhotonHashtable properties
    // [, PhotonHashtable expected[, WebFlags]]) and answering Boolean -- on the room client's class
    // chain (LoadBalancingClient.OpSetCustomPropertiesOfActor on stock Photon), else on its peer's
    // (LoadBalancingPeer.OpSetPropertiesOfActor). The most derived class with a match wins; among its
    // matches, the one with the most parameters.
    void* FindPropsOp(void* klass, int& argc, int& matches) {
        void* found = nullptr;
        argc = 0; matches = 0;
        for (void* k = klass; k; k = Il2::ClassParent(k)) {
            void* it = nullptr;
            while (void* m = Il2::NextMethod(k, &it)) {
                if (Il2::MethodIsStatic(m)) continue;
                int n = Il2::MethodParamCount(m);
                if (n < 2 || n > 4) continue;
                if (!IsBoolClass(Il2::MethodReturnClass(m))) continue;
                if (!IsNamed(Il2::MethodParamClass(m, 0), "Int32")) continue;
                if (!IsNamed(Il2::MethodParamClass(m, 1), OBF("PhotonHashtable"))) continue;
                if (n >= 3 && !IsNamed(Il2::MethodParamClass(m, 2), OBF("PhotonHashtable"))) continue;
                ++matches;
                if (!found || n > argc) { found = m; argc = n; }
            }
            if (found) break;
        }
        return found;
    }

    // The client's peer: a 0-arg instance getter on the client's class chain returning a class whose
    // chain includes Photon.Client.PhotonPeer (the same route as Photon::RoundTripTime).
    void* FindPeerGetter(void* clientClass) {
        void* photonPeer = Il2::FindClass(OBF("Photon.Client.PhotonPeer"));
        if (!photonPeer) photonPeer = Il2::FindClass(OBF("ExitGames.Client.Photon.PhotonPeer"));
        if (!photonPeer) return nullptr;
        auto isPeer = [&](void* k) { for (; k; k = Il2::ClassParent(k)) if (k == photonPeer) return true; return false; };
        for (void* k = clientClass; k; k = Il2::ClassParent(k)) {
            void* it = nullptr;
            while (void* m = Il2::NextMethod(k, &it)) {
                if (Il2::MethodIsStatic(m) || Il2::MethodParamCount(m) != 0) continue;
                if (isPeer(Il2::MethodReturnClass(m))) return m;
            }
        }
        return nullptr;
    }

    void NetLook() {
        if (g_net.looked) return;
        void* client = Photon::Client();
        if (!client) return;                                // nothing connected yet
        g_net.looked = true;
        void* cls = Il2::ClassOfObject(client);
        g_net.opSet = FindPropsOp(cls, g_net.opArgs, g_net.opMatches);
        if (!g_net.opSet) {
            g_net.peerGetter = FindPeerGetter(cls);
            void* peer = g_net.peerGetter ? Il2::Invoke(g_net.peerGetter, client, nullptr) : nullptr;
            if (peer && !Il2::LastException()) g_net.opSet = FindPropsOp(Il2::ClassOfObject(peer), g_net.opArgs, g_net.opMatches);
            if (!g_net.opSet) g_net.peerGetter = nullptr;
        }
        for (char const* n : { OBF("Photon.Client.PhotonHashtable"), OBF("ExitGames.Client.Photon.Hashtable") })
            if (!g_net.hashC) g_net.hashC = Il2::FindClass(n);
        if (g_net.hashC) {
            g_net.hashCtor = Il2::FindMethodIn(g_net.hashC, OBF(".ctor"), 0);
            g_net.hashAdd = MethodUp(g_net.hashC, OBF("Add"), 2);
            if (!g_net.hashAdd) g_net.hashAdd = MethodUp(g_net.hashC, OBF("set_Item"), 2);
        }
        g_net.boolC = Il2::FindClass(OBF("System.Boolean"));
        g_net.getId = Il2::FindMethod(kApi, OBF("get_playerId"), 0);
        g_net.isDeviceActive = Il2::FindMethod(OBF("UnityEngine.XR.XRSettings"), OBF("get_isDeviceActive"), 0);
        char const* cn = cls ? Il2::ClassName(cls) : "?";
        char const* on = g_net.opSet ? Il2::MethodName(g_net.opSet) : nullptr;
        Log::Writef(g_net.opSet && g_net.hashC && g_net.hashAdd && g_net.boolC && g_net.getId ? "Info" : "Warning",
                    OBF("[Identity] VR for everyone: client %s, property op %s%s (%d args, %d shape match(es), on the %s), hashtable %s (ctor %s, add %s), playerId %s."),
                    cn, g_net.opSet ? "found: " : "MISSING", on ? on : "", g_net.opArgs, g_net.opMatches, g_net.peerGetter ? "peer" : "client",
                    g_net.hashC ? Il2::ClassName(g_net.hashC) : "MISSING", g_net.hashCtor ? "ok" : "none",
                    g_net.hashAdd ? "ok" : "MISSING", g_net.getId ? "ok" : "MISSING");
    }

    bool ReallyInVR() {
        if (!g_net.isDeviceActive) return false;
        void* r = Il2::Invoke(g_net.isDeviceActive, nullptr, nullptr);
        return r && *reinterpret_cast<unsigned char*>(static_cast<char*>(r) + 0x10) != 0;
    }

    // One property write: inVRMode = value on your actor. True when the op was called without a thrown
    // exception (Photon's own return code is not read). `why` names the step that stopped a failed one.
    bool SendInVR(bool value, char const*& why) {
        why = "";
        if (!g_net.opSet || !g_net.hashC || !g_net.hashAdd || !g_net.boolC || !g_net.getId) { why = "the Photon pieces were not all found"; return false; }
        void* client = Photon::Client();
        void* api = g_localApi;
        if (!client) { why = "no room client yet"; return false; }
        if (!api) { why = "your player object is not up yet"; return false; }
        void* idBox = Il2::Invoke(g_net.getId, api, nullptr);
        if (!idBox) { why = "playerId unreadable"; return false; }
        int actor = *reinterpret_cast<int*>(static_cast<char*>(idBox) + 0x10);
        if (actor <= 0) { why = "no actor number yet (not in a room)"; return false; }
        static void* objNew = Il2::Export("il2cpp_object_new");
        static void* box = Il2::Export("il2cpp_value_box");
        if (!objNew || !box) { why = "object_new / value_box exports missing"; return false; }
        void* ht = reinterpret_cast<void* (*)(void*)>(objNew)(g_net.hashC);
        if (!ht) { why = "hashtable could not be made"; return false; }
        if (g_net.hashCtor) { Il2::Invoke(g_net.hashCtor, ht, nullptr); if (Il2::LastException()) { why = "hashtable ctor threw"; return false; } }
        void* key = Il2::NewString(OBF("inVRMode"));
        unsigned char v = value ? 1 : 0;
        void* val = reinterpret_cast<void* (*)(void*, void*)>(box)(g_net.boolC, &v);
        if (!key || !val) { why = "key/value could not be made"; return false; }
        { void* a[2] = { key, val }; Il2::Invoke(g_net.hashAdd, ht, a); if (Il2::LastException()) { why = "hashtable Add threw"; return false; } }
        if (g_net.opArgs < 2 || g_net.opArgs > 4) { why = "unexpected op arity"; return false; }
        // (actorNr, properties[, expectedProperties[, webFlags]]): a value argument is passed by
        // address, a reference one as the object itself, the optional trailing ones as null.
        void* args[4] = { &actor, ht, nullptr, nullptr };
        void* target = client;
        if (g_net.peerGetter) {
            target = Il2::Invoke(g_net.peerGetter, client, nullptr);
            if (!target || Il2::LastException()) { why = "peer unreachable"; return false; }
        }
        Il2::Invoke(g_net.opSet, target, args);
        if (void* exc = Il2::LastException()) {
            static std::string s_why;
            s_why = "the property write threw: " + Il2::DescribeException(exc);
            why = s_why.c_str();
            return false;
        }
        return true;
    }

    void NetTick(double now) {
        static double nextReport = 0.0;
        if (g_vrNet) {
            if (!g_net.wasOn) { g_net.wasOn = true; g_net.nextSend = 0.0; nextReport = now + 60.0; g_net.sent = g_net.failed = 0; }
            if (now >= nextReport) {
                nextReport = now + 60.0;
                Log::Writef("Info", OBF("[Identity] VR for everyone: inVRMode = true sent %d time(s), %d failed, in the last minute."), g_net.sent, g_net.failed);
                g_net.sent = g_net.failed = 0;
            }
            if (now < g_net.nextSend) return;
            g_net.nextSend = now + 10.0;
            NetLook();
            char const* why = "";
            static int said = 0;
            if (SendInVR(true, why)) {
                if (++g_net.sent == 1 && said++ == 0) Log::Info(OBF("[Identity] VR for everyone: inVRMode = true sent on your player (re-sent every 10 s). Whether VRChat's server relays it to the others is for a friend to confirm (the VR icon next to your name)."));
            } else if (++g_net.failed <= 3) Log::Writef("Warning", OBF("[Identity] VR for everyone: inVRMode not sent -- %s."), why);
        } else if (g_net.wasOn) {
            g_net.wasOn = false;
            bool real = ReallyInVR();
            char const* why = "";
            if (SendInVR(real, why)) Log::Writef("Info", OBF("[Identity] VR for everyone: off -- inVRMode = %s sent (your real state)."), real ? "true" : "false");
            else Log::Writef("Warning", OBF("[Identity] VR for everyone: off -- the real inVRMode could not be sent (%s); VRChat sends its own on the next room."), why);
        }
    }
}

bool IdentityModule::RealLocalVr(void* api, bool& inVr) {
    if (!api) return false;
    if (g_vrSlot >= 0) {
        Slot const& s = g_slot[g_vrSlot];
        if (s.orig) { inVr = s.orig(api, s.method) != 0; return true; }     // VRChat's own body, never the guard
    }
    if (g_vrHold >= 0) {
        Hold const& h = g_hold[g_vrHold];
        if (h.applied && h.api == api) { inVr = h.orig != 0; return true; }   // the value before the spoof held it
    }
    return false;
}

IdentityModule::IdentityModule()
    : Module("Identity", "be treated as master, moderator, instance owner, super or a VR user by the worlds on your game; show as a VR user to everyone")
{
    // USER-FACING TEXT ONLY: these descriptions travel to the app in clear, so they name no game internals.
    Config::Bool("Identity", "Master",        "MASTER SPOOF: worlds running on your game treat you as the instance master", &g_master);
    Config::Bool("Identity", "Moderator",     "MODERATOR SPOOF: worlds running on your game treat you as a moderator", &g_moderator);
    Config::Bool("Identity", "InstanceOwner", "INSTANCE OWNER SPOOF: worlds running on your game treat you as the instance owner", &g_owner);
    Config::Bool("Identity", "Super",         "SUPER SPOOF: worlds running on your game treat you as a super user", &g_super);
    Config::Bool("Identity", "VrLocal",       "VR SPOOF (LOCAL): worlds running on your game treat you as a VR user", &g_vrLocal);
    Config::Bool("Identity", "VrNetwork",     "VR SPOOF: shows you as a VR user to everyone (the VR icon next to your name)", &g_vrNet);
    m_enabled = true;      // the module always ticks; the switches gate the spoofs
}

void IdentityModule::OnDisable() {
    // Switched off as a whole: everything local is answered by the originals (the switches stay as
    // they are), and the VR flag everyone sees goes back to the real value.
    if (g_net.wasOn) { g_net.wasOn = false; char const* why = ""; SendInVR(ReallyInVR(), why); }
}

void IdentityModule::Discover() {
    void* apiC = Il2::FindClass(kApi);
    void* netC = Il2::FindClass(kNet);
    if (!apiC) return;
    static bool localDone = false;
    if (!localDone) {
        localDone = true;
        HookLocal(apiC, OBF("get_isMaster"),        OBF("isMaster"),        &g_master,    "master");
        HookLocal(apiC, OBF("get_isModerator"),     OBF("isModerator"),     &g_moderator, "moderator");
        HookLocal(apiC, OBF("get_isInstanceOwner"), OBF("isInstanceOwner"), &g_owner,     "instance owner");
        HookLocal(apiC, OBF("get_isSuper"),         OBF("isSuper"),         &g_super,     "super");
        HookLocal(apiC, OBF("IsUserInVR"),          nullptr,                &g_vrLocal,   "VR (local)");
    }
    if (netC) {
        HookNetworking(netC, 0, OBF("get_IsMaster"),        OBF("_IsMaster"),        &g_master, "master");
        HookNetworking(netC, 1, OBF("get_IsInstanceOwner"), OBF("_IsInstanceOwner"), &g_owner,  "instance owner");
    }
}

void IdentityModule::OnUpdate() {
    double now = Engine::Time();
    if (now >= m_next) { m_next = now + 1.0; g_localApi = Player::LocalApi(); }
    if (now >= m_nextDiscover && m_tries < 30) {
        m_nextDiscover = now + 5.0;
        ++m_tries;
        Discover();
        if (g_staticDone[0] && g_staticDone[1]) m_tries = 30;
    }
    HoldTick();
    static double nextCheck = 0.0;
    if (now >= nextCheck) { nextCheck = now + 1.0; SelfCheck(); }
    NetTick(now);
}

}
