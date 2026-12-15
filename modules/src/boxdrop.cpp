#include "boxdrop.hpp"
#include "bridge.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "gcref.hpp"
#include "hooks.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "obf.hpp"
#include "player.hpp"
#include "screenui.hpp"
#include "unity.hpp"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace VRCA {

namespace {
    // ============================================================================ SHARED STATE
    bool   g_active   = false;
    bool   g_hooked   = false;
    float  g_offset[3] = { 0.f, -12.f, 0.f };   // straight down, under the floor
    std::atomic<long long> g_mutated{ 0 };

    // WHICH SEAM IS LIVE. The C# era serializer method when the build still has it, otherwise the
    // physics-sync encode this build serialises your capsule through (see THE SEAM ON THIS BUILD).
    enum class Seam { None, Legacy, SyncPhysics };
    Seam g_seam = Seam::None;

    // Why nothing is hooked yet, in words, so the journal says it instead of a silent "off".
    std::string g_whyNot = "not looked up yet";

    // A failure retrying cannot fix (refused detour, ambiguous shape): stays failed across toggles.
    bool g_hardFail = false;

    // Applied in its own function: __try may not share a scope with anything that unwinds, and a
    // bad pointer here must leave the send untouched rather than take the frame down.
    bool OffsetGuarded(float* v) {
        __try {
            v[0] += g_offset[0];
            v[1] += g_offset[1];
            v[2] += g_offset[2];
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool ReadGuarded(float const* v, float out[3]) {
        __try {
            out[0] = v[0]; out[1] = v[1]; out[2] = v[2];
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool WriteGuarded(float* v, float const in[3]) {
        __try {
            v[0] = in[0]; v[1] = in[1]; v[2] = in[2];
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Code address -> RVA in GameAssembly, so a journal line can be matched against a dump.
    unsigned long long Rva(void* code) {
        static uintptr_t const base = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"GameAssembly.dll"));
        uintptr_t const c = reinterpret_cast<uintptr_t>(code);
        return (base && c > base) ? static_cast<unsigned long long>(c - base) : 0ull;
    }

    char const* NameOfClass(void* k) {
        char const* n = k ? Il2::ClassName(k) : nullptr;
        return n ? n : "";
    }

    // Parameter i of m is of class `name` (and, when given, in namespace `ns`).
    bool ParamIs(void* m, int i, char const* name, char const* ns = nullptr) {
        void* c = Il2::MethodParamClass(m, i);
        if (!c || std::strcmp(NameOfClass(c), name) != 0) return false;
        if (!ns) return true;
        char const* cns = Il2::ClassNamespace(c);
        return cns && std::strcmp(cns, ns) == 0;
    }

    // ====================================================== LEGACY SEAM (C# ERA SERIALIZER)
    //
    // The build the C# mod ran on had VRC.Networking.FlatBufferNetworkSerializer with a method
    // taking (Player, Vector3, Vector3, String, Int32). Still tried FIRST, by name: if VRChat ever
    // ships that shape again, it is the cheapest and best-proven seam.
    //
    // MSVC x64: a Vector3 is 12 bytes, which is not 1/2/4/8, so it is passed BY REFERENCE. The
    // two Vector3 parameters therefore arrive as POINTERS we can write through in place -- which
    // is the whole reason the offset can be applied without rebuilding the call.
    //   rcx = this, rdx = Player*, r8 = Vector3* , r9 = Vector3*, stack: String*, int32, MethodInfo*
    using LegacySendFn = void (*)(void* self, void* player, float* a, float* b,
                                  void* str, int32_t n, void* method);

    LegacySendFn g_legacyOrig = nullptr;
    int    g_legacyRecon = 0;
    int    g_legacyPosArg = -1;   // which of the two Vector3s is the position; -1 until proven

    void LegacySendDetour(void* self, void* player, float* a, float* b,
                          void* str, int32_t n, void* method) {
        // RECON FIRST. Which Vector3 is the position is READ, not assumed: a position moves with
        // the player and sits at world scale, while a velocity hovers near zero when standing
        // still. The first few sends are logged, and the one that looks like a world position is
        // the one that gets offset.
        if (g_legacyRecon < 5) {
            ++g_legacyRecon;
            float va[3]{}, vb[3]{};
            bool oka = a && ReadGuarded(a, va);
            bool okb = b && ReadGuarded(b, vb);
            Log::Writef("Info", OBF("[BoxDrop] send %d: A=(%.2f %.2f %.2f) B=(%.2f %.2f %.2f)"),
                        g_legacyRecon,
                        static_cast<double>(oka ? va[0] : 0), static_cast<double>(oka ? va[1] : 0),
                        static_cast<double>(oka ? va[2] : 0),
                        static_cast<double>(okb ? vb[0] : 0), static_cast<double>(okb ? vb[1] : 0),
                        static_cast<double>(okb ? vb[2] : 0));
            if (g_legacyPosArg < 0 && oka && okb) {
                float ma = std::fabs(va[0]) + std::fabs(va[1]) + std::fabs(va[2]);
                float mb = std::fabs(vb[0]) + std::fabs(vb[1]) + std::fabs(vb[2]);
                // The bigger magnitude over several standing-still sends is the world position.
                if (g_legacyRecon >= 3) {
                    g_legacyPosArg = (ma >= mb) ? 0 : 1;
                    Log::Writef("Info", OBF("[BoxDrop] the position field is argument %c."),
                                g_legacyPosArg == 0 ? 'A' : 'B');
                }
            }
        }

        if (g_active && g_legacyPosArg >= 0) {
            float* v = (g_legacyPosArg == 0) ? a : b;
            if (v && OffsetGuarded(v)) g_mutated.fetch_add(1, std::memory_order_relaxed);
        }

        g_legacyOrig(self, player, a, b, str, n, method);
    }

    void* LegacySerializerClass() {
        void* ser = Il2::FindClass(OBF("VRC.Networking.FlatBufferNetworkSerializer"));
        if (!ser) ser = Il2::FindClass(OBF("FlatBufferNetworkSerializer"));
        return ser;
    }

    // The legacy seam, by SIGNATURE on the named class: a 5-argument instance method taking
    // (Player, Vector3, Vector3, String, Int32).
    void* FindLegacySeam() {
        void* ser = LegacySerializerClass();
        if (!ser) return nullptr;

        for (void* k = ser; k; k = Il2::ClassParent(k)) {
            void* it = nullptr;
            while (void* m = Il2::NextMethod(k, &it)) {
                if (Il2::MethodParamCount(m) != 5) continue;
                char const* p0 = nullptr;
                void* c0 = Il2::MethodParamClass(m, 0);
                if (c0) p0 = Il2::ClassName(c0);
                if (!p0 || !std::strstr(p0, "Player")) continue;

                auto named = [&](int i, char const* want) {
                    void* c = Il2::MethodParamClass(m, i);
                    char const* n = c ? Il2::ClassName(c) : nullptr;
                    return n && std::strcmp(n, want) == 0;
                };
                if (!named(1, "Vector3") || !named(2, "Vector3")) continue;
                if (!named(3, "String") || !named(4, "Int32")) continue;
                return m;
            }
        }
        return nullptr;
    }

    // ================================================================ THE SEAM ON THIS BUILD
    //
    // The serializer class is renamed AND rebuilt: it no longer takes the pose as managed Vector3
    // parameters at all. What it does now (measured in game, build 25686233):
    //
    //   * The renamed FlatBufferNetworkSerializer on VRCPlayer[Local] (the RequireFastRate class)
    //     raises event 12 and holds an IVRC_FlatBufferSerializer[] of exactly two parts: the
    //     AnimationController's pose serializer and a PHYSICS-SYNC component on the rig root.
    //   * That physics-sync component implements VRC.Core.Networking.ISyncPhysics (interface and
    //     member names survive obfuscation: EncodeSparseRotation, CanEncodeSparseRotation, ...).
    //     Its Encode(Google.FlatBuffers8.FlatBufferBuilder) hands its current sample to a STATIC
    //     writer (FlatBufferBuilder, Vector3T, QuaternionT, Byte) in VRC.Core.Networking, which
    //     copies Vector3T.X/Y/Z raw into the SyncPhysicsData it builds. That Vector3T is your
    //     capsule's WORLD POSITION: read live, it held your rig's coordinates, while the sample's
    //     other Vector3T (the one the writer never receives) sat at zero standing still.
    //
    // So the offset goes on the writer's Vector3T -- the only Vector3 in its signature, the value
    // that is serialised, before quantisation. Two hooks, both found by SHAPE, never by a name:
    //
    //   1. Encode on the ISyncPhysics class: tells "this encode is YOUR rig's" (self compared to
    //      the component found on VRCPlayer[Local]). Pickups and object syncs you own share this
    //      code and the writer, so without this filter they would drop under the map too.
    //   2. The static writer: while (1) is on the stack of this thread, the Vector3T is offset,
    //      the original runs, and the vector is put back -- the sample is your own live state.
    //
    // The sparse-rotation pair (EncodeSparseRotation + the 5-argument writer) is hooked the same
    // way when present, so a switch to sparse sends does not quietly stop the drop.
    using EncodeFn       = uint64_t (*)(void* self, void* builder, void* method);
    using EncodeSparseFn = uint64_t (*)(void* self, void* builder, uint64_t extra, void* method);
    using WriteFn        = uint64_t (*)(void* builder, void* pos, void* rot, uint64_t flags,
                                        void* method);
    using WriteSparseFn  = uint64_t (*)(void* builder, void* pos, void* rot, uint64_t flags,
                                        uint64_t extra, void* method);

    EncodeFn       g_encodeOrig       = nullptr;
    EncodeSparseFn g_encodeSparseOrig = nullptr;
    WriteFn        g_writeOrig        = nullptr;
    WriteSparseFn  g_writeSparseOrig  = nullptr;

    void* g_rigClass = nullptr;       // the component's own class, to re-find it after a respawn
    int   g_vecOff   = -1;            // Vector3T: offset of X; Y and Z follow it

    // Your rig's sync component: held through a GC handle (its address can never be handed to
    // another object while we compare against it), mirrored raw for the hot detours.
    GcRef g_localRef;
    std::atomic<void*> g_localSync{ nullptr };

    // Set while YOUR component's encode is on this thread's stack. Thread-local because the writer
    // is shared by every synced object, and only the call nested inside your encode is yours.
    thread_local int t_localEncode = 0;

    // RECON. The writer's Vector3T is the position by its TYPE; that it tracks YOUR capsule is
    // still READ, not assumed: the first sends are compared to the rig root's world position
    // (sampled on the game thread), and the offset arms only after several agree.
    constexpr float kMatchMeters   = 3.0f;   // a send lags the transform by at most one tick
    constexpr int   kMatchesNeeded = 3;
    constexpr int   kReconBudget   = 40;
    std::atomic<float> g_rig[3];
    std::atomic<bool>  g_rigValid{ false };
    std::atomic<int>   g_reconSeen{ 0 };
    std::atomic<int>   g_reconMatch{ 0 };
    std::atomic<bool>  g_posConfirmed{ false };
    std::atomic<bool>  g_reconFailed{ false };
    std::atomic<long long> g_localEncodes{ 0 };

    GcRef  g_rootRef;                 // the rig root Transform the component was found on
    double g_nextResolve = 0.0;
    double g_hookedAt = 0.0;
    bool   g_watchdogSaid = false;

    float* VecOf(void* vector3T) {
        return reinterpret_cast<float*>(static_cast<char*>(vector3T) + g_vecOff);
    }

    void Recon(float const v[3]) {
        if (g_posConfirmed.load(std::memory_order_relaxed) ||
            g_reconFailed.load(std::memory_order_relaxed)) return;
        int n = g_reconSeen.fetch_add(1, std::memory_order_relaxed) + 1;
        bool rigOk = g_rigValid.load(std::memory_order_relaxed);
        float r[3] = { g_rig[0].load(std::memory_order_relaxed), g_rig[1].load(std::memory_order_relaxed),
                       g_rig[2].load(std::memory_order_relaxed) };
        float dx = v[0] - r[0], dy = v[1] - r[1], dz = v[2] - r[2];
        float dist = std::sqrt(dx * dx + dy * dy + dz * dz);

        if (n <= 5) {
            if (rigOk)
                Log::Writef("Info", OBF("[BoxDrop] send %d: encoded position (%.2f %.2f %.2f), your rig "
                                    "(%.2f %.2f %.2f), %.2f m apart."), n,
                            static_cast<double>(v[0]), static_cast<double>(v[1]), static_cast<double>(v[2]),
                            static_cast<double>(r[0]), static_cast<double>(r[1]), static_cast<double>(r[2]),
                            static_cast<double>(dist));
            else
                Log::Writef("Info", OBF("[BoxDrop] send %d: encoded position (%.2f %.2f %.2f), your rig "
                                    "position not sampled yet."), n,
                            static_cast<double>(v[0]), static_cast<double>(v[1]), static_cast<double>(v[2]));
        }

        if (rigOk && dist <= kMatchMeters &&
            g_reconMatch.fetch_add(1, std::memory_order_relaxed) + 1 >= kMatchesNeeded &&
            !g_posConfirmed.exchange(true)) {
            Log::Writef("Info", OBF("[BoxDrop] position field CONFIRMED: the encoded vector tracks your "
                                "rig (%d of %d sends within %.0f m). Offset armed."),
                        g_reconMatch.load(), n, static_cast<double>(kMatchMeters));
            return;
        }
        if (n >= kReconBudget && !g_posConfirmed.load() && !g_reconFailed.exchange(true))
            Log::Writef("Warning", OBF("[BoxDrop] the encoded vector did NOT track your rig over %d sends "
                                   "(%d matched) -- the offset stays disarmed, sends go out untouched."),
                        n, g_reconMatch.load());
    }

    // Puts the vector back when the original returns -- or unwinds: it is your own live sample,
    // and it must never stay moved.
    struct Restore {
        float* v = nullptr;
        float  saved[3]{};
        ~Restore() { if (v) WriteGuarded(v, saved); }
    };

    struct LocalScope {
        LocalScope()  { ++t_localEncode; }
        ~LocalScope() { --t_localEncode; }
    };

    // Recon, then the offset when armed. Every failure leaves the vector as it was.
    void Prepare(void* pos, Restore& r) {
        if (!pos || g_vecOff < 0) return;
        float* v = VecOf(pos);
        float cur[3];
        if (!ReadGuarded(v, cur)) return;
        Recon(cur);
        if (!g_active || !g_posConfirmed.load(std::memory_order_relaxed)) return;
        float moved[3] = { cur[0] + g_offset[0], cur[1] + g_offset[1], cur[2] + g_offset[2] };
        if (!WriteGuarded(v, moved)) return;
        r.v = v;
        r.saved[0] = cur[0]; r.saved[1] = cur[1]; r.saved[2] = cur[2];
        g_mutated.fetch_add(1, std::memory_order_relaxed);
    }

    uint64_t WriteDetour(void* builder, void* pos, void* rot, uint64_t flags, void* method) {
        if (t_localEncode <= 0) return g_writeOrig(builder, pos, rot, flags, method);
        Restore r;
        Prepare(pos, r);
        return g_writeOrig(builder, pos, rot, flags, method);
    }

    uint64_t WriteSparseDetour(void* builder, void* pos, void* rot, uint64_t flags, uint64_t extra,
                               void* method) {
        if (t_localEncode <= 0) return g_writeSparseOrig(builder, pos, rot, flags, extra, method);
        Restore r;
        Prepare(pos, r);
        return g_writeSparseOrig(builder, pos, rot, flags, extra, method);
    }

    uint64_t EncodeDetour(void* self, void* builder, void* method) {
        if (self && self == g_localSync.load(std::memory_order_relaxed)) {
            g_localEncodes.fetch_add(1, std::memory_order_relaxed);
            LocalScope scope;
            return g_encodeOrig(self, builder, method);
        }
        return g_encodeOrig(self, builder, method);
    }

    uint64_t EncodeSparseDetour(void* self, void* builder, uint64_t extra, void* method) {
        if (self && self == g_localSync.load(std::memory_order_relaxed)) {
            g_localEncodes.fetch_add(1, std::memory_order_relaxed);
            LocalScope scope;
            return g_encodeSparseOrig(self, builder, extra, method);
        }
        return g_encodeSparseOrig(self, builder, extra, method);
    }

    // THE ISYNCPHYSICS SHAPE. On the component's own class chain (stopping at Unity types), the
    // first class declaring BOTH EncodeSparseRotation(FlatBufferBuilder8, Byte) -- an ISyncPhysics
    // member whose name survives -- and Encode(FlatBufferBuilder8). Only that class and the
    // interface itself carry EncodeSparseRotation on this build.
    bool SyncShape(void* klass, void** encode, void** sparse) {
        std::string const encName = OBF("Encode");
        std::string const spName  = OBF("EncodeSparseRotation");
        std::string const fb      = OBF("FlatBufferBuilder");
        std::string const fbNs    = OBF("Google.FlatBuffers8");
        for (void* k = klass; k; k = Il2::ClassParent(k)) {
            char const* kn = NameOfClass(k);
            if (std::strcmp(kn, "MonoBehaviour") == 0 || std::strcmp(kn, "Behaviour") == 0) break;
            void* enc = nullptr;
            void* sp = nullptr;
            void* it = nullptr;
            while (void* m = Il2::NextMethod(k, &it)) {
                if (Il2::MethodIsStatic(m)) continue;
                char const* mn = Il2::MethodName(m);
                if (!mn) continue;
                int pc = Il2::MethodParamCount(m);
                if (pc == 1 && std::strcmp(mn, encName.c_str()) == 0 && ParamIs(m, 0, fb.c_str(), fbNs.c_str()))
                    enc = m;
                else if (pc == 2 && std::strcmp(mn, spName.c_str()) == 0 &&
                         ParamIs(m, 0, fb.c_str(), fbNs.c_str()) && ParamIs(m, 1, "Byte", "System"))
                    sp = m;
            }
            if (enc && sp) { *encode = enc; *sparse = sp; return true; }
        }
        return false;
    }

    // Unity objects compared by their NATIVE object (m_CachedPtr), not by the managed wrapper.
    bool SameUnityObject(void* a, void* b) {
        if (!a || !b) return false;
        if (a == b) return true;
        return Unity::IsAlive(a) && Unity::IsAlive(b) &&
               *reinterpret_cast<void**>(static_cast<char*>(a) + 0x10) ==
               *reinterpret_cast<void**>(static_cast<char*>(b) + 0x10);
    }

    // The sync component sitting on the rig ROOT itself (never one deeper in the avatar): by the
    // ISyncPhysics shape before hooking, by the class already hooked afterwards.
    void* RigSyncComponent(void* go, void* wantClass, void** encode, void** sparse) {
        for (void* c : Unity::ComponentsInChildren(go, OBF("UnityEngine.MonoBehaviour"), true)) {
            if (!Unity::IsAlive(c) || !SameUnityObject(Unity::GameObjectOf(c), go)) continue;
            void* k = Il2::ClassOfObject(c);
            if (wantClass) { if (k == wantClass) return c; continue; }
            if (SyncShape(k, encode, sparse)) return c;
        }
        return nullptr;
    }

    // A class in the writer's assembly that also takes SyncPhysicsData -- the codec, where the
    // writer and its decoder live together. Used only to break a tie.
    bool ClassTakesSyncData(void* k) {
        std::string const want = OBF("SyncPhysicsData");
        void* it = nullptr;
        while (void* m = Il2::NextMethod(k, &it)) {
            int pc = Il2::MethodParamCount(m);
            for (int i = 0; i < pc; ++i)
                if (ParamIs(m, i, want.c_str())) return true;
        }
        return false;
    }

    // One (method, declaring class) out of the candidates, or nulls: a tie is broken by the codec
    // test above, and a tie that survives it is refused -- two writers is not an identification.
    using Candidate = std::pair<void*, void*>;
    Candidate PickOne(std::vector<Candidate> const& cands) {
        if (cands.size() == 1) return cands[0];
        Candidate pick{ nullptr, nullptr };
        int n = 0;
        for (auto const& c : cands)
            if (ClassTakesSyncData(c.second)) { pick = c; ++n; }
        return n == 1 ? pick : Candidate{ nullptr, nullptr };
    }

    // THE STATIC POSE WRITERS, by parameter shape in VRC.Core.Networking:
    //   (Google.FlatBuffers8.FlatBufferBuilder, Vector3T, QuaternionT, Byte)        -- full rotation
    //   (Google.FlatBuffers8.FlatBufferBuilder, Vector3T, QuaternionT, Byte, Byte)  -- sparse
    void FindWriters(Candidate* w4, int* n4, Candidate* w5, int* n5) {
        std::string const asmName = OBF("VRC.Core.Networking");
        std::string const fb      = OBF("FlatBufferBuilder");
        std::string const fbNs    = OBF("Google.FlatBuffers8");
        std::string const v3      = OBF("Vector3T");
        std::string const quat    = OBF("QuaternionT");
        std::vector<Candidate> four, five;   // (method, declaring class)
        for (void* k : Il2::AssemblyClasses(asmName.c_str())) {
            void* it = nullptr;
            while (void* m = Il2::NextMethod(k, &it)) {
                if (!Il2::MethodIsStatic(m)) continue;
                int pc = Il2::MethodParamCount(m);
                if (pc != 4 && pc != 5) continue;
                if (!ParamIs(m, 0, fb.c_str(), fbNs.c_str()) || !ParamIs(m, 1, v3.c_str()) ||
                    !ParamIs(m, 2, quat.c_str()) || !ParamIs(m, 3, "Byte", "System")) continue;
                if (pc == 5 && !ParamIs(m, 4, "Byte", "System")) continue;
                (pc == 4 ? four : five).emplace_back(m, k);
            }
        }
        *n4 = static_cast<int>(four.size());
        *n5 = static_cast<int>(five.size());
        *w4 = PickOne(four);
        *w5 = PickOne(five);
    }

    // Hooks the writer(s) and the encode(s). Hooked from the game thread, which is the one that
    // runs the network update: nothing is inside these functions while they are patched.
    // False = a HARD failure (no writer, ambiguous, refused detour): retrying will not change it.
    bool InstallSyncSeam(void* comp, void* encode, void* sparse) {
        Candidate c4{ nullptr, nullptr }, c5{ nullptr, nullptr };
        int n4 = 0, n5 = 0;
        FindWriters(&c4, &n4, &c5, &n5);
        void* w4 = c4.first;
        void* w5 = c5.first;
        if (!w4) {
            g_whyNot = n4 ? OBF("several pose writers match the shape -- refusing to guess")
                          : OBF("no pose writer (FlatBufferBuilder, Vector3T, QuaternionT, Byte) on this build");
            Log::Writef("Warning", OBF("[BoxDrop] %s (%d candidate(s))."), g_whyNot.c_str(), n4);
            return false;
        }

        // Vector3T's layout, by its field names (they are not obfuscated): three contiguous floats.
        void* vk = Il2::MethodParamClass(w4, 1);
        int x = Il2::FieldOffset(vk, OBF("<X>k__BackingField"));
        int y = Il2::FieldOffset(vk, OBF("<Y>k__BackingField"));
        int z = Il2::FieldOffset(vk, OBF("<Z>k__BackingField"));
        if (x <= 0 || y != x + 4 || z != x + 8) {
            g_whyNot = "the Vector3T layout is not three contiguous floats";
            Log::Writef("Warning", OBF("[BoxDrop] %s (X@%d Y@%d Z@%d) -- not hooking."), g_whyNot.c_str(), x, y, z);
            return false;
        }
        g_vecOff = x;

        void* wCode = Il2::MethodPointer(w4);
        void* eCode = Il2::MethodPointer(encode);
        if (!wCode || !eCode) {
            g_whyNot = "the encode or the writer has no compiled body";
            Log::Writef("Warning", OBF("[BoxDrop] %s."), g_whyNot.c_str());
            return false;
        }

        // Writer first: until the encode is hooked too, the writer only ever forwards.
        if (!Hooks::Create(wCode, reinterpret_cast<void*>(&WriteDetour), reinterpret_cast<void**>(&g_writeOrig))) {
            g_whyNot = "the pose-writer detour was refused";
            Log::Writef("Warning", OBF("[BoxDrop] %s."), g_whyNot.c_str());
            return false;
        }
        if (!Hooks::Create(eCode, reinterpret_cast<void*>(&EncodeDetour), reinterpret_cast<void**>(&g_encodeOrig))) {
            g_whyNot = "the sync-encode detour was refused";
            Log::Writef("Warning", OBF("[BoxDrop] %s (the writer hook stays, forwarding only)."), g_whyNot.c_str());
            return false;
        }

        // THE SPARSE PAIR, optional: without it the full-rotation path still works, so a miss
        // here is reported, not fatal.
        bool sparseOk = false;
        void* w5Code = (w5 && Il2::MethodParamClass(w5, 1) == vk) ? Il2::MethodPointer(w5) : nullptr;
        void* sCode  = sparse ? Il2::MethodPointer(sparse) : nullptr;
        if (w5Code && sCode &&
            Hooks::Create(w5Code, reinterpret_cast<void*>(&WriteSparseDetour), reinterpret_cast<void**>(&g_writeSparseOrig)))
            sparseOk = Hooks::Create(sCode, reinterpret_cast<void*>(&EncodeSparseDetour),
                                     reinterpret_cast<void**>(&g_encodeSparseOrig));

        g_rigClass = Il2::ClassOfObject(comp);
        g_localRef.Set(comp);
        g_localSync.store(comp);

        char const* wName = Il2::MethodName(w4);
        Log::Writef("Info", OBF("[BoxDrop] seam hooked on this build: Encode(FlatBufferBuilder8) of the "
                            "ISyncPhysics component '%s' (RVA 0x%llX) + the pose writer '%s.%s'(FlatBufferBuilder, "
                            "Vector3T, QuaternionT, Byte) (RVA 0x%llX), Vector3T.X @%d."),
                    NameOfClass(g_rigClass), Rva(eCode), NameOfClass(c4.second), wName ? wName : "?",
                    Rva(wCode), g_vecOff);
        Log::Writef(sparseOk ? "Info" : "Warning",
                    sparseOk ? "[BoxDrop] sparse-rotation sends covered too (%d writer candidate(s))."
                             : "[BoxDrop] sparse-rotation sends NOT covered (%d writer candidate(s)) -- "
                               "only full-rotation sends are offset.", n5);
        Log::Info(OBF("[BoxDrop] only sends from YOUR rig are touched; the first ones are logged against your "
                  "rig position to confirm the field before anything is offset."));
        return true;
    }

    // ONCE HOOKED, every frame while on: keep the rig component current (a respawn or a world change
    // makes a new one) and, until the field is confirmed, the rig position the recon compares to.
    void TrackLocalRig(double now) {
        if (now >= g_nextResolve) {
            g_nextResolve = now + 1.0;
            void* root = Player::LocalRoot();
            if (!Unity::IsAlive(root)) {
                g_localSync.store(nullptr);
                g_rigValid.store(false);
            } else {
                void* go = Unity::GameObjectOf(root);
                void* cur = g_localRef.Get();
                bool still = cur && Unity::IsAlive(cur) && Il2::ClassOfObject(cur) == g_rigClass &&
                             SameUnityObject(Unity::GameObjectOf(cur), go);
                if (!still) {
                    void* enc = nullptr;
                    void* sp = nullptr;
                    void* c = Unity::IsAlive(go) ? RigSyncComponent(go, g_rigClass, &enc, &sp) : nullptr;
                    if (c) {
                        g_localRef.Set(c);
                        g_localSync.store(c);
                        Log::Writef("Info", OBF("[BoxDrop] tracking the sync component on '%s'."), Unity::Name(go).c_str());
                    } else {
                        g_localRef.Reset();
                        g_localSync.store(nullptr);
                    }
                }
                g_rootRef.Set(root);
            }

            // WATCHDOG. Hooked and on for a while but your component never encoded, or encoded
            // without ever reaching the writer: say so instead of looking like a quiet success.
            if (!g_watchdogSaid && now - g_hookedAt > 15.0 && g_localSync.load()) {
                long long enc = g_localEncodes.load();
                int seen = g_reconSeen.load();
                if (enc == 0 || seen == 0) {
                    g_watchdogSaid = true;
                    Log::Writef("Warning", enc == 0
                        ? "[BoxDrop] your sync component has not encoded a send in 15 s -- the pose may "
                          "leave through another path on this build; nothing is offset."
                        : "[BoxDrop] your sync component encoded %lld time(s) but never reached the pose "
                          "writer -- nothing is offset.", enc);
                }
            }
        }

        if (!g_posConfirmed.load() && !g_reconFailed.load()) {
            void* root = g_rootRef.Get();
            float p[3];
            if (root && Unity::IsAlive(root) && Unity::GetPosition(root, p)) {
                g_rig[0].store(p[0]); g_rig[1].store(p[1]); g_rig[2].store(p[2]);
                g_rigValid.store(true);
            }
        }
    }

    bool Armed() {
        if (!g_hooked) return false;
        return g_seam == Seam::Legacy ? g_legacyPosArg >= 0 : g_posConfirmed.load();
    }
}

BoxDropModule::BoxDropModule()
    : Module("Box Drop", "your network box drops under the map while you play normally")
{
    Actions::Register("boxDrop", [](std::string const&, void* u) {
        auto* m = static_cast<BoxDropModule*>(u);
        m->SetEnabled(!m->Enabled());
        ScreenUI::Toast(m->Enabled() ? "Box drop ON" : "Box drop OFF");
    }, this);
    Actions::Register("boxDropX", [](std::string const& v, void*) { SetAxis('x', static_cast<float>(atof(v.c_str()))); });
    Actions::Register("boxDropY", [](std::string const& v, void*) { SetAxis('y', static_cast<float>(atof(v.c_str()))); });
    Actions::Register("boxDropZ", [](std::string const& v, void*) { SetAxis('z', static_cast<float>(atof(v.c_str()))); });

    Actions::RegisterState([](std::string& out, void* u) {
        auto* m = static_cast<BoxDropModule*>(u);
        out += ",\"boxDrop\":" + Json::Bool(m->Enabled());
        // Says what is really happening: "on" is not "moved" until the seam is hooked and the
        // position field is confirmed.
        std::string status;
        if (!m->Enabled())                  status = "inactive";
        else if (!g_hooked)                 status = "looking for the send path";
        else if (Armed())                   status = "box sent to " + Json::Num(g_offset[0]) + " / "
                                                     + Json::Num(g_offset[1]) + " / " + Json::Num(g_offset[2]);
        else if (g_reconFailed.load())      status = "position field not confirmed -- box not moved";
        else                                status = "confirming the position field";
        out += ",\"boxDropStatus\":" + Json::Str(status);
    }, this);

    Config::Float("Box Drop", "OffsetX", "offset sent on X", &g_offset[0], -200.f, 200.f);
    Config::Float("Box Drop", "OffsetY", "offset sent on Y (negative = under the map)", &g_offset[1], -200.f, 200.f);
    Config::Float("Box Drop", "OffsetZ", "offset sent on Z", &g_offset[2], -200.f, 200.f);
}

void BoxDropModule::SetAxis(char axis, float v) {
    switch (axis) {
        case 'x': g_offset[0] = v; break;
        case 'y': g_offset[1] = v; break;
        case 'z': g_offset[2] = v; break;
        default: return;
    }
    Log::Writef("Info", OBF("[BoxDrop] offset (%.1f %.1f %.1f)"), static_cast<double>(g_offset[0]),
                static_cast<double>(g_offset[1]), static_cast<double>(g_offset[2]));
}

void BoxDropModule::OnEnable() {
    g_active = true;
    // A search that merely ran out of time (rig still loading) gets a fresh budget; a hard failure
    // (refused detour, ambiguous shape) stays failed through g_hardFail.
    if (!g_hooked) m_attempts = 0;
    g_nextResolve = 0.0;
    Log::Info(OBF("[BoxDrop] ON"));
}

void BoxDropModule::OnDisable() {
    // The hooks STAY. A detour removed and re-added is the risky operation, not a branch that is
    // not taken: with g_active false the detours cost one test and forward.
    g_active = false;
    g_localSync.store(nullptr);
    g_localRef.Reset();
    Log::Writef("Info", OBF("[BoxDrop] OFF -- %lld send(s) were offset."), g_mutated.load());
}

void BoxDropModule::OnUpdate() {
    double now = Engine::Time();
    if (g_hooked) {
        if (g_seam == Seam::SyncPhysics) TrackLocalRig(now);
        return;
    }
    if (now < m_next) return;
    m_next = now + 1.0;

    // A HARD FAILURE, or the budget spent. Say what was looked for and what was missing, so the
    // journal names the gap instead of the feature reading dead.
    auto giveUp = [this]() {
        Log::Writef("Warning", OBF("[BoxDrop] no seam: %s. Legacy serializer class %s; ISyncPhysics "
                               "component on your rig %s. Module disabled."),
                    g_whyNot.c_str(), LegacySerializerClass() ? "found (signature absent)" : "absent",
                    g_rigClass ? "found" : "not found");
        SetEnabled(false);       // nothing to hook: do not pretend to be on
    };
    if (g_hardFail) { giveUp(); return; }

    // 1. THE LEGACY SEAM, by name and signature -- the first try, and it needs no player.
    if (void* seam = FindLegacySeam()) {
        void* code = Il2::MethodPointer(seam);
        void* tramp = nullptr;
        if (!code || !Hooks::Create(code, reinterpret_cast<void*>(&LegacySendDetour), &tramp)) {
            g_whyNot = code ? "the legacy send-method detour was refused"
                            : "the legacy send method has no compiled body";
            g_hardFail = true;
            giveUp();
            return;
        }
        g_legacyOrig = reinterpret_cast<LegacySendFn>(tramp);
        g_seam = Seam::Legacy;
        g_hooked = true;
        Log::Writef("Info", OBF("[BoxDrop] legacy seam hooked: %s (RVA 0x%llX). The first sends are logged "
                            "to confirm the position field instead of guessing it."),
                    Il2::MethodName(seam), Rva(code));
        return;
    }

    // 2. THIS BUILD'S SEAM lives on your rig, so it needs your player: waiting for a world to
    // load is not a failure and does not spend the budget.
    void* root = Player::LocalRoot();
    void* go = Unity::IsAlive(root) ? Unity::GameObjectOf(root) : nullptr;
    if (!Unity::IsAlive(go)) {
        g_whyNot = "waiting for your player (not in a world yet)";
        return;
    }

    if (++m_attempts > 30) { giveUp(); return; }

    void* encode = nullptr;
    void* sparse = nullptr;
    void* comp = RigSyncComponent(go, nullptr, &encode, &sparse);
    if (!comp) {
        g_whyNot = "no component on your rig carries the ISyncPhysics shape (Encode + EncodeSparseRotation)";
        return;
    }
    g_rigClass = Il2::ClassOfObject(comp);
    if (!InstallSyncSeam(comp, encode, sparse)) {
        g_hardFail = true;       // retrying finds the same shape and fails the same way
        giveUp();
        return;
    }
    g_rootRef.Set(root);
    g_seam = Seam::SyncPhysics;
    g_hooked = true;
    g_hookedAt = now;
    g_nextResolve = now + 1.0;
}

}
