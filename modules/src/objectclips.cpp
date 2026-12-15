#include "objectclips.hpp"
#include "obf.hpp"
#include "audio.hpp"
#include "engine.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "objects.hpp"
#include "player.hpp"
#include "screenui.hpp"
#include "unity.hpp"
#include "worldobjects.hpp"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <new>
#include <string_view>

namespace VRCA {

namespace {
    constexpr int   kNetStep = 3;        // baked frames per network art frame: 3 x 33 ms ~ 10 fps
    constexpr int   kNetFrameCap = 12;   // hard cap on moves issued in one frame (bursts are what the wire punishes)
    constexpr float kFigure = 16.f;      // a coarse cell at or above this mean level is "dark"

    // ------------------------------------------------------------------ small vector helpers

    inline float Dot(float const a[3], float const b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
    inline float Dist2(float const a[3], float const b[3]) {
        float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
        return x * x + y * y + z * z;
    }

    // ------------------------------------------------------------------ files

    std::string BepInExDir() {
        char buf[MAX_PATH]{};
        GetModuleFileNameA(nullptr, buf, MAX_PATH);
        std::string exe = buf;
        size_t cut = exe.find_last_of("\\/");
        return (cut == std::string::npos ? std::string(".") : exe.substr(0, cut)) + "\\BepInEx";
    }

    bool FileExists(std::string const& p) {
        DWORD a = GetFileAttributesA(p.c_str());
        return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    }

    bool ReadAll(std::string const& p, std::vector<unsigned char>& out) {
        std::ifstream f(p, std::ios::binary);
        if (!f) return false;
        out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        return true;
    }

    std::string Lower(std::string s) {
        for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return s;
    }

    bool EndsWithNoCase(std::string const& s, char const* suffix) {
        size_t n = std::strlen(suffix);
        return s.size() >= n && Lower(s.substr(s.size() - n)) == suffix;
    }

    // A clip name comes from the client: a plain file name, never a path.
    bool SafeName(std::string const& n) {
        if (n.empty() || n.size() > 120) return false;
        if (n.find("..") != std::string::npos) return false;
        for (char c : n) if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '"' ||
                             c == '<' || c == '>' || c == '|' || static_cast<unsigned char>(c) < 0x20) return false;
        return true;
    }

    // An RCDATA resource of this DLL, or null.
    bool Resource(char const* name, unsigned char const*& data, size_t& len) {
        HMODULE self = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&Resource), &self);
        HRSRC r = self ? FindResourceA(self, name, MAKEINTRESOURCEA(10)) : nullptr;   // RT_RCDATA
        if (!r) return false;
        HGLOBAL g = LoadResource(self, r);
        data = g ? static_cast<unsigned char const*>(LockResource(g)) : nullptr;
        len = SizeofResource(self, r);
        return data && len > 0;
    }

    // ------------------------------------------------------------------ gzip (RFC 1952 / 1951)
    //
    // The clips are gzip text and this DLL links no zlib, so inflate lives here: a straight
    // canonical-Huffman decoder after Mark Adler's puff. Small and slow-ish (bit at a time), which is
    // fine for a clip that is decoded once and cached.
    namespace Gz {
        struct Fail {};

        struct Huffman {
            short count[16]{};
            short symbol[288]{};
        };

        struct State {
            unsigned char const* in = nullptr;
            size_t inLen = 0, inPos = 0;
            unsigned bitBuf = 0;
            int bitCnt = 0;
            std::vector<unsigned char>* out = nullptr;

            int Bits(int need) {
                unsigned long long val = bitBuf;
                while (bitCnt < need) {
                    if (inPos >= inLen) throw Fail{};
                    val |= static_cast<unsigned long long>(in[inPos++]) << bitCnt;
                    bitCnt += 8;
                }
                bitBuf = static_cast<unsigned>(val >> need);
                bitCnt -= need;
                return static_cast<int>(val & ((1ull << need) - 1));
            }
        };

        int Decode(State& s, Huffman const& h) {
            int code = 0, first = 0, index = 0;
            for (int len = 1; len <= 15; ++len) {
                code |= s.Bits(1);
                int count = h.count[len];
                if (code - count < first) return h.symbol[index + (code - first)];
                index += count;
                first += count;
                first <<= 1;
                code <<= 1;
            }
            throw Fail{};
        }

        // 0 = complete code, > 0 = incomplete, < 0 = over-subscribed.
        int Construct(Huffman& h, short const* length, int n) {
            for (int len = 0; len <= 15; ++len) h.count[len] = 0;
            for (int sym = 0; sym < n; ++sym) h.count[length[sym]]++;
            if (h.count[0] == n) return 0;
            int left = 1;
            for (int len = 1; len <= 15; ++len) {
                left <<= 1;
                left -= h.count[len];
                if (left < 0) return left;
            }
            short offs[16]{};
            for (int len = 1; len < 15; ++len) offs[len + 1] = static_cast<short>(offs[len] + h.count[len]);
            for (int sym = 0; sym < n; ++sym)
                if (length[sym] != 0) h.symbol[offs[length[sym]]++] = static_cast<short>(sym);
            return left;
        }

        void Codes(State& s, Huffman const& lencode, Huffman const& distcode) {
            static constexpr short kLens[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                                 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
            static constexpr short kLext[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                                 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
            static constexpr short kDists[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                                                  257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
                                                  8193, 12289, 16385, 24577 };
            static constexpr short kDext[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
                                                 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
            auto& out = *s.out;
            for (;;) {
                int sym = Decode(s, lencode);
                if (sym < 256) { out.push_back(static_cast<unsigned char>(sym)); continue; }
                if (sym == 256) return;
                sym -= 257;
                if (sym >= 29) throw Fail{};
                int len = kLens[sym] + s.Bits(kLext[sym]);
                int dsym = Decode(s, distcode);
                if (dsym >= 30) throw Fail{};
                size_t dist = static_cast<size_t>(kDists[dsym] + s.Bits(kDext[dsym]));
                if (dist > out.size()) throw Fail{};
                size_t from = out.size() - dist;
                for (int i = 0; i < len; ++i) out.push_back(out[from + static_cast<size_t>(i)]);
            }
        }

        void Stored(State& s) {
            s.bitBuf = 0;
            s.bitCnt = 0;
            if (s.inPos + 4 > s.inLen) throw Fail{};
            unsigned len  = s.in[s.inPos] | (static_cast<unsigned>(s.in[s.inPos + 1]) << 8);
            unsigned nlen = s.in[s.inPos + 2] | (static_cast<unsigned>(s.in[s.inPos + 3]) << 8);
            s.inPos += 4;
            if (len != (~nlen & 0xFFFFu)) throw Fail{};
            if (s.inPos + len > s.inLen) throw Fail{};
            s.out->insert(s.out->end(), s.in + s.inPos, s.in + s.inPos + len);
            s.inPos += len;
        }

        void Fixed(State& s) {
            static Huffman lencode, distcode;
            static bool built = false;
            if (!built) {
                short lengths[288];
                int sym = 0;
                for (; sym < 144; ++sym) lengths[sym] = 8;
                for (; sym < 256; ++sym) lengths[sym] = 9;
                for (; sym < 280; ++sym) lengths[sym] = 7;
                for (; sym < 288; ++sym) lengths[sym] = 8;
                Construct(lencode, lengths, 288);
                for (sym = 0; sym < 30; ++sym) lengths[sym] = 5;
                Construct(distcode, lengths, 30);
                built = true;
            }
            Codes(s, lencode, distcode);
        }

        void Dynamic(State& s) {
            static constexpr short kOrder[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
            short lengths[286 + 30]{};
            int nlen  = s.Bits(5) + 257;
            int ndist = s.Bits(5) + 1;
            int ncode = s.Bits(4) + 4;
            if (nlen > 286 || ndist > 30) throw Fail{};
            int index = 0;
            for (; index < ncode; ++index) lengths[kOrder[index]] = static_cast<short>(s.Bits(3));
            for (; index < 19; ++index) lengths[kOrder[index]] = 0;
            Huffman lencode, distcode;
            if (Construct(lencode, lengths, 19) != 0) throw Fail{};
            index = 0;
            while (index < nlen + ndist) {
                int sym = Decode(s, lencode);
                if (sym < 16) { lengths[index++] = static_cast<short>(sym); continue; }
                short len = 0;
                int rep;
                if (sym == 16) {
                    if (index == 0) throw Fail{};
                    len = lengths[index - 1];
                    rep = 3 + s.Bits(2);
                } else if (sym == 17) {
                    rep = 3 + s.Bits(3);
                } else {
                    rep = 11 + s.Bits(7);
                }
                if (index + rep > nlen + ndist) throw Fail{};
                while (rep--) lengths[index++] = len;
            }
            if (lengths[256] == 0) throw Fail{};
            int err = Construct(lencode, lengths, nlen);
            if (err < 0 || (err > 0 && nlen != lencode.count[0] + lencode.count[1])) throw Fail{};
            err = Construct(distcode, lengths + nlen, ndist);
            if (err < 0 || (err > 0 && ndist != distcode.count[0] + distcode.count[1])) throw Fail{};
            Codes(s, lencode, distcode);
        }

        // One gzip member -> its bytes. False on anything malformed.
        bool Gunzip(unsigned char const* p, size_t n, std::vector<unsigned char>& out) {
            if (n < 18 || p[0] != 0x1F || p[1] != 0x8B || p[2] != 8) return false;
            unsigned flg = p[3];
            size_t pos = 10;
            if (flg & 4) { if (pos + 2 > n) return false; pos += 2 + (p[pos] | (static_cast<size_t>(p[pos + 1]) << 8)); }
            if (flg & 8)  { while (pos < n && p[pos]) ++pos; ++pos; }     // file name
            if (flg & 16) { while (pos < n && p[pos]) ++pos; ++pos; }     // comment
            if (flg & 2) pos += 2;                                       // header crc
            if (pos >= n) return false;

            size_t isize = static_cast<size_t>(p[n - 4]) | (static_cast<size_t>(p[n - 3]) << 8) |
                           (static_cast<size_t>(p[n - 2]) << 16) | (static_cast<size_t>(p[n - 1]) << 24);
            out.clear();
            if (isize > 0 && isize < (512u << 20)) out.reserve(isize);

            State s;
            s.in = p + pos;
            s.inLen = n - pos;
            s.out = &out;
            try {
                int last;
                do {
                    last = s.Bits(1);
                    int type = s.Bits(2);
                    if (type == 0) Stored(s);
                    else if (type == 1) Fixed(s);
                    else if (type == 2) Dynamic(s);
                    else return false;
                } while (!last);
            } catch (Fail const&) {
                return false;
            } catch (std::bad_alloc const&) {
                return false;
            }
            return true;
        }
    }

    // ------------------------------------------------------------------ clip text -> levels

    // Header "<w> <h> <intervalMs> <sep>", then one line per frame of w*h base-32 digits. Lines of the
    // wrong length are skipped, as the C# reader did.
    bool ParseClip(std::string_view text, Clips::Clip& c, std::string& why) {
        size_t eol = text.find('\n');
        std::string header(text.substr(0, eol == std::string_view::npos ? text.size() : eol));
        char const* at = header.c_str();
        char* next = nullptr;
        int w = static_cast<int>(std::strtol(at, &next, 10));
        int h = next != at ? static_cast<int>(std::strtol(at = next, &next, 10)) : 0;
        int iv = next != at ? static_cast<int>(std::strtol(at = next, &next, 10)) : 0;
        if (next == at || w < 4 || h < 3 || iv <= 0 ||
            static_cast<long long>(w) * h > (1 << 20)) {
            why = "unreadable clip header '" + header.substr(0, 40) + "'";
            return false;
        }
        c.w = w; c.h = h; c.intervalMs = iv;
        size_t cells = static_cast<size_t>(w) * static_cast<size_t>(h);
        c.levels.clear();
        c.levels.reserve((text.size() / (cells + 1) + 1) * cells);
        size_t pos = eol == std::string_view::npos ? text.size() : eol + 1;
        while (pos < text.size()) {
            size_t end = text.find('\n', pos);
            if (end == std::string_view::npos) end = text.size();
            size_t len = end - pos;
            if (len > 0 && text[pos + len - 1] == '\r') --len;
            if (len == cells) {
                for (size_t i = 0; i < cells; ++i) {
                    char d = text[pos + i];
                    int v = d <= '9' ? d - '0' : (d >= 'a' ? d - 'a' + 10 : d - 'A' + 10);
                    c.levels.push_back(static_cast<unsigned char>(v < 0 ? 0 : (v > 31 ? 31 : v)));
                }
            }
            pos = end + 1;
        }
        c.count = c.levels.size() / cells;
        if (c.count == 0) { why = "the clip holds no frame of " + std::to_string(w) + "x" + std::to_string(h); return false; }
        return true;
    }

    bool LoadBytes(std::vector<unsigned char> const& raw, bool gz, Clips::Clip& c, std::string& why) {
        if (!gz) return ParseClip(std::string_view(reinterpret_cast<char const*>(raw.data()), raw.size()), c, why);
        std::vector<unsigned char> text;
        if (!Gz::Gunzip(raw.data(), raw.size(), text)) { why = "the gzip data did not decode"; return false; }
        return ParseClip(std::string_view(reinterpret_cast<char const*>(text.data()), text.size()), c, why);
    }

    // ------------------------------------------------------------------ the music
    //
    // The show's soundtrack, through the mod's audio layer: the embedded badapple.wav for the
    // built-in clip, <clips>\<name>.wav for a local one. The AudioSource position is the clock.
    float g_musicVolume = 0.7f;

    bool MusicPlay(std::string const& clip, float volume);
    void MusicStop();
    float MusicTime();          // seconds into the track, -1 when nothing is playing
    void MusicSeek(float seconds);

    // ------------------------------------------------------------------ Unity calls

    void* M(char const* cls, char const* name, int argc) { return Il2::FindMethod(cls, name, argc); }

    bool GetBool(void* obj, void* m) {
        if (!obj || !m) return false;
        void* r = Il2::Invoke(m, obj, nullptr);
        return r && *reinterpret_cast<unsigned char*>(static_cast<char*>(r) + 0x10) != 0;
    }
    void SetBool(void* obj, void* m, bool v) {
        if (!obj || !m) return;
        bool b = v; void* a[1] = { &b };
        Il2::Invoke(m, obj, a);
    }
    void SetVec(void* obj, void* m, float x, float y, float z) {
        if (!obj || !m) return;
        float v[3] = { x, y, z }; void* a[1] = { v };
        Il2::Invoke(m, obj, a);
    }

    struct Rb {
        void *getKin, *setKin, *getGrav, *setGrav, *getInterp, *setInterp, *movePos, *setVel, *setAng;
    };
    Rb const& Body() {
        static Rb r{};
        static bool done = false;
        if (!done) {
            done = true;
            r.getKin    = M(OBF("UnityEngine.Rigidbody"), OBF("get_isKinematic"), 0);
            r.setKin    = M(OBF("UnityEngine.Rigidbody"), OBF("set_isKinematic"), 1);
            r.getGrav   = M(OBF("UnityEngine.Rigidbody"), OBF("get_useGravity"), 0);
            r.setGrav   = M(OBF("UnityEngine.Rigidbody"), OBF("set_useGravity"), 1);
            r.getInterp = M(OBF("UnityEngine.Rigidbody"), OBF("get_interpolation"), 0);
            r.setInterp = M(OBF("UnityEngine.Rigidbody"), OBF("set_interpolation"), 1);
            r.movePos   = M(OBF("UnityEngine.Rigidbody"), "MovePosition", 1);
            // Unity 6 renamed velocity to linearVelocity; the old name may still be there.
            r.setVel    = M(OBF("UnityEngine.Rigidbody"), OBF("set_linearVelocity"), 1);
            if (!r.setVel) r.setVel = M(OBF("UnityEngine.Rigidbody"), OBF("set_velocity"), 1);
            r.setAng    = M(OBF("UnityEngine.Rigidbody"), OBF("set_angularVelocity"), 1);
        }
        return r;
    }

    void ZeroVelocity(void* body) {
        if (!Unity::IsAlive(body)) return;
        SetVec(body, Body().setVel, 0.f, 0.f, 0.f);
        SetVec(body, Body().setAng, 0.f, 0.f, 0.f);
    }

    bool GetRot(void* tr, float out4[4]) {
        static void* get = M(OBF("UnityEngine.Transform"), OBF("get_rotation"), 0);
        if (!tr || !get) return false;
        void* b = Il2::Invoke(get, tr, nullptr);
        if (!b) return false;
        auto const* f = reinterpret_cast<float const*>(static_cast<char*>(b) + 0x10);
        out4[0] = f[0]; out4[1] = f[1]; out4[2] = f[2]; out4[3] = f[3];
        return true;
    }
    void SetRot(void* tr, float const in4[4]) {
        static void* set = M(OBF("UnityEngine.Transform"), OBF("set_rotation"), 1);
        if (!tr || !set) return;
        float v[4] = { in4[0], in4[1], in4[2], in4[3] };
        void* a[1] = { v };
        Il2::Invoke(set, tr, a);
    }

    void* RigidbodyOf(void* go) {
        void* b = Unity::GetComponent(go, OBF("UnityEngine.Rigidbody"));
        if (Unity::IsAlive(b)) return b;
        b = Unity::GetComponentInChildren(go, OBF("UnityEngine.Rigidbody"), false);
        return Unity::IsAlive(b) ? b : nullptr;
    }

    // The VRC_Pickup at or above this transform -- the one that says somebody is holding it.
    void* PickupOf(void* tr) {
        int guard = 0;
        for (void* p = tr; p && guard++ < 32; p = Unity::Parent(p)) {
            void* pick = Unity::GetComponent(Unity::GameObjectOf(p), OBF("VRC.SDKBase.VRC_Pickup"));
            if (Unity::IsAlive(pick)) return pick;
        }
        return nullptr;
    }

    bool PickupHeld(void* pick) {
        static void* isHeld = M(OBF("VRC.SDKBase.VRC_Pickup"), OBF("get_IsHeld"), 0);
        return Unity::IsAlive(pick) && GetBool(pick, isHeld);
    }

    void* ObjectSyncOf(void* go) {
        void* s = Unity::GetComponent(go, OBF("VRC.SDK3.Components.VRCObjectSync"));
        return Unity::IsAlive(s) ? s : nullptr;
    }

    // The world's respawn plane: an owned pickup that falls through it is respawned by VRChat and
    // the pixel is gone, so parking must not be below it.
    float RespawnHeight() {
        static void* inst = M(OBF("VRC.SDKBase.VRC_SceneDescriptor"), OBF("get_Instance"), 0);
        static int off = -2;
        if (off == -2) {
            void* k = Il2::FindClass(OBF("VRC.SDKBase.VRC_SceneDescriptor"));
            off = k ? Il2::FieldOffset(k, OBF("RespawnHeightY")) : -1;
        }
        if (!inst || off <= 0) return -100.f;
        void* sd = Il2::Invoke(inst, nullptr, nullptr);
        if (!Unity::IsAlive(sd)) return -100.f;
        return *reinterpret_cast<float*>(static_cast<char*>(sd) + off);
    }

    float ArtSizeOf(ObjectClipPlayer::Settings const& s) {
        return s.artSize <= 0.f ? 0.f : (std::min)((std::max)(s.artSize, 0.5f), 200.f);
    }
}

// ============================================================================== ART

namespace Art {

bool Take(void* transform, unsigned flags, ArtObject& a) {
    if (!Unity::IsAlive(transform)) return false;
    void* go = Unity::GameObjectOf(transform);
    if (!Unity::IsAlive(go)) return false;
    a.tr.Set(transform);
    a.go.Set(go);
    Unity::GetPosition(transform, a.pos);
    GetRot(transform, a.rot);
    a.size = MeasureSize(transform);

    void* body = RigidbodyOf(go);
    Rb const& r = Body();
    if (body) {
        a.body.Set(body);
        a.hadBody = true;
        a.wasKinematic = GetBool(body, r.getKin);
        a.wasGravity   = GetBool(body, r.getGrav);
        if ((flags & kInterpolate) && r.getInterp && r.setInterp) {
            void* v = Il2::Invoke(r.getInterp, body, nullptr);
            a.wasInterp = v ? *reinterpret_cast<int*>(static_cast<char*>(v) + 0x10) : 0;
            int interp = 1;                                   // RigidbodyInterpolation.Interpolate
            void* args[1] = { &interp };
            Il2::Invoke(r.setInterp, body, args);
            a.interpSet = true;
        }
        if (flags & kFreeze) { SetBool(body, r.setKin, true); a.frozen = true; }
    }
    if (flags & kPickup) if (void* p = PickupOf(transform)) a.pickup.Set(p);

    // LOCAL MEANS LOCAL. If we happen to own the object (the instance master owns every world
    // object by default), moving it "locally" still goes out through its ObjectSync -- the owner saw
    // others watching his LOCAL show. So its ObjectSync is off for the duration, and back on restore.
    if (flags & kMuteSync) {
        if (void* sync = ObjectSyncOf(go)) {
            a.sync.Set(sync);
            a.syncWas = Unity::BehaviourEnabled(sync);
            Unity::SetBehaviourEnabled(sync, false);
            // ObjectSync owns the body's kinematic state while it runs; switching it off can hand the
            // body back to physics, so the freeze is asserted again right after.
            if (body && a.frozen) { SetBool(body, r.setKin, true); ZeroVelocity(body); }
        }
    }
    return true;
}

void Restore(ArtObject& a) {
    void* go = a.go.Get();
    void* tr = a.tr.Get();
    if (!Unity::IsAlive(go) || !Unity::IsAlive(tr)) return;     // destroyed under us: nothing to put back
    Unity::SetPosition(tr, a.pos);
    SetRot(tr, a.rot);
    if (void* sync = a.sync.Get(); Unity::IsAlive(sync)) Unity::SetBehaviourEnabled(sync, a.syncWas);
    a.sync.Reset();
    void* body = a.body.Get();
    if (a.hadBody && Unity::IsAlive(body)) {
        Rb const& r = Body();
        if (a.interpSet && r.setInterp) {
            int v = a.wasInterp; void* args[1] = { &v };
            Il2::Invoke(r.setInterp, body, args);
        }
        SetBool(body, r.setKin, a.wasKinematic);
        SetBool(body, r.setGrav, a.wasGravity);
        if (!a.wasKinematic) ZeroVelocity(body);
    }
}

void Move(ArtObject const& a, float const p[3]) {
    void* body = a.body.Get();
    Rb const& r = Body();
    if (a.frozen && r.movePos && Unity::IsAlive(body)) {
        float v[3] = { p[0], p[1], p[2] };
        void* args[1] = { v };
        Il2::Invoke(r.movePos, body, args);
        return;
    }
    if (void* tr = a.tr.Get(); Unity::IsAlive(tr)) Unity::SetPosition(tr, p);
}

// THE ROOM SAW OBJECTS DRIFTING, NOT BAD APPLE (owner, 2026-10-07: "en local c'est incroyable, les
// autres disent que c'est random"). VRCObjectSync interpolates every remote copy between the positions
// it receives, so a pixel jumping to its new cell was drawn sliding across the picture on every other
// screen, and with ten frames a second nothing ever settled. FlagDiscontinuity (VRChat's own SDK call,
// measured present on this build) makes the next sync of that object a teleport.
void Jump(ArtObject const& a) {
    static void* flag = Il2::FindMethod(OBF("VRC.SDK3.Components.VRCObjectSync"), OBF("FlagDiscontinuity"), 0);
    void* s = a.netSync.Get();
    if (flag && Unity::IsAlive(s)) Il2::Invoke(flag, s, nullptr);
}

bool Alive(ArtObject const& a) { return Unity::IsAlive(a.go.Get()) && Unity::IsAlive(a.tr.Get()); }

bool Held(ArtObject const& a) { return PickupHeld(a.pickup.Get()); }

bool Refreeze(ArtObject const& a) {
    void* body = a.body.Get();
    if (!a.frozen || !Unity::IsAlive(body)) return false;
    Rb const& r = Body();
    if (GetBool(body, r.getKin)) return false;
    SetBool(body, r.setKin, true);
    ZeroVelocity(body);
    return true;
}

float MeasureSize(void* transform) {
    static void* bounds = M(OBF("UnityEngine.Renderer"), OBF("get_bounds"), 0);
    void* go = Unity::GameObjectOf(transform);
    void* rnd = Unity::IsAlive(go) ? Unity::GetComponentInChildren(go, OBF("UnityEngine.Renderer"), false) : nullptr;
    if (bounds && Unity::IsAlive(rnd)) {
        if (void* b = Il2::Invoke(bounds, rnd, nullptr)) {
            auto const* f = reinterpret_cast<float const*>(static_cast<char*>(b) + 0x10);   // center, extents
            float m = 2.f * (std::max)(f[3], (std::max)(f[4], f[5]));
            if (m > 0.005f && std::isfinite(m)) return m;
        }
    }
    return 0.3f;
}

float MedianSize(std::vector<ArtObject> const& art) {
    std::vector<float> sizes;
    sizes.reserve(art.size());
    for (auto const& a : art) if (a.size > 0.005f) sizes.push_back(a.size);
    if (sizes.empty()) return 0.3f;
    std::nth_element(sizes.begin(), sizes.begin() + static_cast<long long>(sizes.size() / 2), sizes.end());
    return (std::min)((std::max)(sizes[sizes.size() / 2], 0.02f), 10.f);
}

void FacingRight(float right[3]) {
    right[0] = 1.f; right[1] = 0.f; right[2] = 0.f;
    static void* mainCam = M(OBF("UnityEngine.Camera"), OBF("get_main"), 0);
    static void* getTr   = M(OBF("UnityEngine.Component"), OBF("get_transform"), 0);
    static void* getRt   = M(OBF("UnityEngine.Transform"), OBF("get_right"), 0);
    if (!mainCam || !getTr || !getRt) return;
    void* cam = Il2::Invoke(mainCam, nullptr, nullptr);
    if (!Unity::IsAlive(cam)) return;
    void* tr = Il2::Invoke(getTr, cam, nullptr);
    void* r = tr ? Il2::Invoke(getRt, tr, nullptr) : nullptr;
    if (!r) return;
    auto const* rr = reinterpret_cast<float const*>(static_cast<char*>(r) + 0x10);
    float x = rr[0], z = rr[2];                  // level: a tilted head must not tip the picture over
    float len = std::sqrt(x * x + z * z);
    if (len < 0.01f) return;
    right[0] = x / len; right[2] = z / len;
}

}   // namespace Art

// ============================================================================== OWNERSHIP QUEUE

void OwnQueue::Push(void* go) {
    if (!Unity::IsAlive(go)) return;
    m_q.emplace_back(go);
}

bool OwnQueue::Drain(double now) {
    if (m_q.empty()) return false;
    if (now < m_next && now >= m_next - 1.0) return false;
    m_next = now + 0.1;
    for (int i = 0; i < 20 && !m_q.empty(); ++i) {
        void* go = m_q.front().Get();
        m_q.pop_front();
        if (Unity::IsAlive(go)) Ownership::Take(go);      // refuses anything that is not networked
    }
    return m_q.empty();
}

// ============================================================================== CLIPS

namespace Clips {

namespace {
    // Decoded clips, per name. Failures are NOT cached: a clip the client bakes while the game runs
    // must be playable on the next press, and a miss costs a couple of file checks.
    std::unordered_map<std::string, std::shared_ptr<Clip const>> g_cache;

    // THE BUILT-IN CLIP. The HD bake (64x48, 33 ms) the C# mod embedded as badapple_hd.frames.gz:
    // the RCDATA resource BADAPPLE_HD when the build carries it, else the same file dropped beside
    // the mod. The chatbox bake (15x12, 50 ms) is the last resort -- a picture, if a coarse one.
    bool LoadBuiltIn(Clip& c, std::string& why) {
        unsigned char const* data = nullptr;
        size_t len = 0;
        if (Resource("BADAPPLE_HD", data, len)) {
            std::vector<unsigned char> raw(data, data + len);
            if (LoadBytes(raw, true, c, why)) return true;
            Log::Writef("Warning", OBF("[ObjectClips] embedded HD bake unusable: %s"), why.c_str());
        }
        std::vector<std::string> hd = { BepInExDir() + "\\VRChatArchive\\badapple_hd.frames.gz" };
        for (auto const& d : Dirs()) hd.push_back(d + "\\badapple_hd.frames.gz");
        for (auto const& p : hd) {
            std::vector<unsigned char> raw;
            if (!FileExists(p) || !ReadAll(p, raw)) continue;
            if (LoadBytes(raw, true, c, why)) return true;
            Log::Writef("Warning", OBF("[ObjectClips] %s unusable: %s"), p.c_str(), why.c_str());
        }
        // The chatbox bake (the file badapple.cpp reads, else its embedded BADAPPLE_FRAMES): its cells
        // are characters, twice as tall as they are wide.
        std::string lowRes = BepInExDir() + "\\VRChatArchive\\badapple.frames";
        std::vector<unsigned char> raw;
        bool got = FileExists(lowRes) && ReadAll(lowRes, raw) && LoadBytes(raw, false, c, why);
        if (!got && Resource("BADAPPLE_FRAMES", data, len)) {
            raw.assign(data, data + len);
            got = LoadBytes(raw, false, c, why);
        }
        if (got) {
            c.squareCells = false;
            Log::Info(OBF("[ObjectClips] HD bake missing -- falling back to the chatbox bake (coarse picture)."));
            return true;
        }
        why = "Bad Apple frames not available (no BADAPPLE_HD resource, no badapple_hd.frames.gz)";
        return false;
    }
}

std::vector<std::string> Dirs() {
    std::string root = BepInExDir();
    return { root + "\\VRChatArchive\\clips", root + "\\VRChatArchiveMod\\clips" };
}

std::shared_ptr<Clip const> Load(std::string const& nameIn, std::string& why) {
    std::string name = nameIn.empty() ? std::string("badapple") : nameIn;
    std::string key = Lower(name);
    if (auto hit = g_cache.find(key); hit != g_cache.end()) return hit->second;

    auto clip = std::make_shared<Clip>();
    bool ok = false;
    if (key == "badapple") {
        ok = LoadBuiltIn(*clip, why);
    } else if (!SafeName(name)) {
        why = "'" + name + "' is not a clip name";
    } else {
        why = "clip '" + name + "' not found in the clips folders";
        for (auto const& d : Dirs()) {
            std::string gz = d + "\\" + name + ".frames.gz", plain = d + "\\" + name + ".frames";
            std::vector<unsigned char> raw;
            if (FileExists(gz) && ReadAll(gz, raw))         ok = LoadBytes(raw, true, *clip, why);
            else if (FileExists(plain) && ReadAll(plain, raw)) ok = LoadBytes(raw, false, *clip, why);
            else continue;
            if (!ok) why = "clip '" + name + "': " + why;
            break;
        }
    }
    if (!ok) {
        Log::Writef("Warning", OBF("[ObjectClips] %s"), why.c_str());
        return nullptr;
    }
    Log::Writef("Info", OBF("[ObjectClips] clip '%s': %zu frame(s) %dx%d @ %d ms."), name.c_str(), clip->count,
                clip->w, clip->h, clip->intervalMs);
    std::shared_ptr<Clip const> done = clip;
    g_cache[key] = done;
    return done;
}

std::vector<std::string> List() {
    std::vector<std::string> out{ "badapple" };
    auto have = [&](std::string const& n) {
        for (auto const& o : out) if (Lower(o) == Lower(n)) return true;
        return false;
    };
    for (auto const& d : Dirs()) {
        WIN32_FIND_DATAA fd{};
        HANDLE h = FindFirstFileA((d + "\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::string n = fd.cFileName;
            if (EndsWithNoCase(n, ".frames.gz")) n.resize(n.size() - 10);
            else if (EndsWithNoCase(n, ".frames")) n.resize(n.size() - 7);
            else continue;
            if (!n.empty() && !have(n)) out.push_back(n);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    return out;
}

std::string WavPath(std::string const& name) {
    if (!SafeName(name)) return {};
    for (auto const& d : Dirs()) {
        std::string p = d + "\\" + name + ".wav";
        if (FileExists(p)) return p;
    }
    return {};
}

}   // namespace Clips

// ============================================================================== THE PLAYER

bool ObjectClipPlayer::Start(bool networked, std::string const& clip, float const mark[3], Settings const& s) {
    if (m_playing || m_restoring) Stop(true);
    m_clipName = clip.empty() ? std::string("badapple") : clip;
    std::string why;
    m_clip = Clips::Load(m_clipName, why);
    if (!m_clip) {
        ScreenUI::Toast("Object clip: " + why);
        return false;
    }
    m_mark[0] = mark[0]; m_mark[1] = mark[1]; m_mark[2] = mark[2];
    m_musicWas = s.music;
    m_lastTick = Engine::Time();
    return networked ? StartNet(mark, s) : StartLocal(mark, s);
}

// ---- LOCAL: every loose object, parked under the picture, the bake's full frame rate.

bool ObjectClipPlayer::StartLocal(float const mark[3], Settings const& s) {
    RestoreArt();
    float around[3] = { mark[0], mark[1], mark[2] };
    if (void* me = Player::LocalApi()) {
        Player::Vec3 p = Player::Position(me);
        around[0] = p.x; around[1] = p.y; around[2] = p.z;
    }
    // Everything, everywhere: object count and range are unlimited for the picture.
    auto found = WorldObjects::Collect(around, 100000.f, 5000, false);
    if (found.size() < 8) {
        ScreenUI::Toast("Object clip: need at least 8 loose objects in this world (found " +
                        std::to_string(found.size()) + ")");
        return false;
    }
    Art::FacingRight(m_right);
    float park[3] = { mark[0], mark[1] - 40.f, mark[2] };
    int muted = 0;
    m_art.reserve(found.size());
    for (auto const& f : found) {
        ArtObject a;
        if (!Art::Take(f.transform, Art::kFreeze | Art::kMuteSync, a)) continue;
        if (a.sync) ++muted;
        Unity::SetPosition(a.tr.Get(), park);            // park everything under the picture
        m_art.push_back(std::move(a));
    }
    if (m_art.size() < 8) {
        RestoreArt();
        ScreenUI::Toast("Object clip: could not take the objects");
        return false;
    }
    ChooseResolution(static_cast<int>(m_art.size()));
    m_autoCell = Art::MedianSize(m_art) * 1.05f;
    m_net = false; m_restoring = false; m_netInfo.clear();
    m_playing = true; m_start = Engine::Time(); m_lastIdx = -1;
    // LOCAL has no ownership hand-over to wait for: the first frame draws on the next tick, so the
    // song starts here.
    StartShowAudio(s);
    float width = ArtSizeOf(s) > 0.f ? ArtSizeOf(s) : m_autoCell * static_cast<float>(m_cw);
    Log::Writef("Info", OBF("[ObjectClips] '%s' (local): %zu objects, grid %dx%d (down x%d), %.1f m; %d ObjectSync "
                "component(s) muted so nothing leaves this client."), m_clipName.c_str(), m_art.size(), m_cw, m_ch,
                m_down, static_cast<double>(width), muted);
    char line[160];
    std::snprintf(line, sizeof line, "Object clip '%s' -- %zu objects as pixels, %dx%d, %.1f m wide (local)",
                  m_clipName.c_str(), m_art.size(), m_cw, m_ch, static_cast<double>(width));
    ScreenUI::Toast(line);
    return true;
}

void ObjectClipPlayer::Stop(bool restore) {
    m_ownQ.Clear();
    if (!m_playing && !m_restoring) { if (restore) RestoreArt(); return; }
    m_playing = false; m_restoring = false; m_net = false; m_restoreIdx = 0; m_netInfo.clear();
    MusicStop();
    if (restore) RestoreArt();
}

void ObjectClipPlayer::Forget() {
    if (m_playing) MusicStop();
    m_art.clear();
    m_ownQ.Clear();
    m_playing = false; m_restoring = false; m_net = false; m_restoreIdx = 0; m_netInfo.clear();
}

void ObjectClipPlayer::RestoreArt() {
    for (auto& a : m_art) Art::Restore(a);
    m_art.clear();
    m_restoring = false;
    m_restoreIdx = 0;
}

// THE SONG IS THE CLOCK, when there is one. Reading the AudioSource's position makes the picture
// follow the sample being played: it cannot drift from what you hear, and after a stall it lands on
// the frame that belongs to the music instead of replaying the backlog. While the song plays the
// wall clock is re-based on it every frame, so when the song ends (or is switched off) the picture
// carries on from exactly where it was.
float ObjectClipPlayer::ShowSeconds() {
    double now = Engine::Time();
    float t = MusicTime();
    if (t >= 0.f) { m_start = now - t; return t; }
    return static_cast<float>(now - m_start);
}

void ObjectClipPlayer::StartShowAudio(Settings const& s) {
    if (!s.music) return;
    m_start = Engine::Time();
    MusicPlay(m_clipName, (std::min)((std::max)(s.musicVolume, 0.f), 1.f));
}

// THE MUSIC SWITCH IS LIVE: off mid-show silences the song and the picture carries on, on mid-show
// brings it back at the picture's position rather than from the top.
void ObjectClipPlayer::MusicEdge(Settings const& s) {
    g_musicVolume = (std::min)((std::max)(s.musicVolume, 0.f), 1.f);
    if (s.music == m_musicWas) return;
    m_musicWas = s.music;
    if (!s.music) {
        (void)ShowSeconds();                             // re-base the wall clock on the song first
        MusicStop();
        return;
    }
    if (m_net && m_lastIdx < 0) return;                  // still holding frame 0: the song starts with it
    float at = static_cast<float>(Engine::Time() - m_start);
    if (MusicPlay(m_clipName, g_musicVolume)) MusicSeek(at);
}

void ObjectClipPlayer::Update(float const mark[3], Settings const& s) {
    double now = Engine::Time();
    double dt = now - m_lastTick;
    m_dt = static_cast<float>(dt < 0.001 ? 0.001 : (dt > 0.1 ? 0.1 : dt));
    m_lastTick = now;
    if (m_playing) {
        MusicEdge(s);
        m_ownQ.Drain(now);
        if (m_net) NetUpdate(s); else LocalUpdate(mark, s);
    } else if (m_restoring) {
        RestoreUpdate(s);
    }
}

void ObjectClipPlayer::LocalUpdate(float const mark[3], Settings const& s) {
    // Nothing left to draw (the objects went away under us): the show is over, and so is the song.
    if (!m_clip || m_clip->count == 0 || m_art.empty()) { MusicStop(); m_playing = false; return; }
    float elapsedMs = ShowSeconds() * 1000.f;
    int idx = static_cast<int>(elapsedMs / static_cast<float>((std::max)(1, m_clip->intervalMs)));
    if (idx < 0) idx = 0;
    if (static_cast<size_t>(idx) >= m_clip->count) {
        Stop(true);
        ScreenUI::Toast("Object clip '" + m_clipName + "' -- done");
        return;
    }
    if (idx == m_lastIdx) return;
    m_lastIdx = idx;

    int n = static_cast<int>(m_art.size());
    if (static_cast<int>(m_cells.size()) != m_cw * m_ch || m_cellObj.empty() ||
        static_cast<int>(m_objCell.size()) < n)
        ChooseResolution(n);
    ComputeWant(m_clip->Frame(static_cast<size_t>(idx)), n);
    int cells = static_cast<int>(m_cells.size());

    // STABLE ASSIGNMENT: an object stays on its cell while that cell is wanted; only the ones whose
    // cell went dark move, onto the cells that just lit up. That is what makes it read as a video.
    m_free.clear(); m_newCells.clear();
    for (int o = 0; o < n; ++o) {
        int cc = m_objCell[o];
        if (cc >= 0 && (cc >= cells || !m_want[cc])) { if (cc < cells) m_cellObj[cc] = -1; m_objCell[o] = -1; cc = -1; }
        if (cc < 0) m_free.push_back(o);
    }
    for (int i = 0; i < cells; ++i) if (m_want[i] && m_cellObj[i] < 0) m_newCells.push_back(i);

    float size = ArtSizeOf(s);
    float cell = size > 0.f ? size / static_cast<float>(m_cw) : m_autoCell;
    float cellH = m_clip->squareCells ? cell : cell * 2.f;
    float width = cell * static_cast<float>(m_cw);
    float origin[3] = { mark[0] - m_right[0] * width * 0.5f,
                        mark[1] + 0.3f + static_cast<float>(m_ch) * cellH,
                        mark[2] - m_right[2] * width * 0.5f };
    size_t k = 0;
    for (; k < m_newCells.size() && k < m_free.size(); ++k) {
        int o = m_free[k], ci = m_newCells[k];
        m_cellObj[ci] = o; m_objCell[o] = ci; m_parked[o] = 0;
        float cx = (static_cast<float>(ci % m_cw) + 0.5f) * cell;
        float cy = (static_cast<float>(ci / m_cw) + 0.5f) * cellH;
        float p[3] = { origin[0] + m_right[0] * cx, origin[1] - cy, origin[2] + m_right[2] * cx };
        Art::Move(m_art[static_cast<size_t>(o)], p);
    }
    for (; k < m_free.size(); ++k) {
        int o = m_free[k];
        if (m_parked[o]) continue;
        m_parked[o] = 1;
        float px = static_cast<float>(o % 20) * 0.3f, pz = static_cast<float>((o / 20) % 20) * 0.3f;
        float p[3] = { mark[0] + m_right[0] * px, mark[1] - 40.f, mark[2] + m_right[2] * px + pz };
        Art::Move(m_art[static_cast<size_t>(o)], p);
    }
}

// Wanted cells = the figure (after the per-frame polarity choice), thinned evenly when there are
// more of them than objects. Shared by both renderers.
void ObjectClipPlayer::ComputeWant(unsigned char const* f, int n) {
    bool invert = false;
    int figure = Coarsen(f, m_down, m_cw, m_ch, m_cells.data(), invert);
    int cells = static_cast<int>(m_cells.size());
    float stride = figure > n ? static_cast<float>(figure) / static_cast<float>((std::max)(1, n)) : 1.f;
    float acc = 0.f;
    int seen = 0;
    for (int i = 0; i < cells; ++i) {
        bool on = invert ? m_cells[i] < kFigure : m_cells[i] >= kFigure;
        if (on && stride > 1.f) {
            if (static_cast<float>(seen++) < acc) on = false;
            else acc += stride;
        }
        m_want[i] = on ? 1 : 0;
    }
}

// ---- the pixel grid

// Average level per coarse cell; returns the figure count after the per-frame polarity choice (Bad
// Apple flips black-on-white / white-on-black: the figure is the minority side).
int ObjectClipPlayer::Coarsen(unsigned char const* f, int d, int cw, int ch, float* into, bool& invert) const {
    int W = m_clip->w;
    int dark = 0, total = cw * ch;
    float inv = 1.f / static_cast<float>(d * d);
    for (int r = 0; r < ch; ++r)
        for (int c = 0; c < cw; ++c) {
            int sum = 0;
            for (int y = 0; y < d; ++y) {
                unsigned char const* row = f + static_cast<size_t>((r * d + y) * W + c * d);
                for (int x = 0; x < d; ++x) sum += row[x];
            }
            float avg = static_cast<float>(sum) * inv;
            if (into) into[r * cw + c] = avg;
            if (avg >= kFigure) ++dark;
        }
    invert = dark * 2 > total;
    return invert ? total - dark : dark;
}

// LOCAL: the finest grid whose 85th-percentile figure-cell count fits the objects (50 -> ~12x9,
// 1000 -> 64x48). Nothing fits = the coarsest grid that is still a picture.
void ObjectClipPlayer::ChooseResolution(int objects) {
    int W = m_clip->w, H = m_clip->h;
    int down = 1, coarsest = 1;
    bool found = false;
    size_t step = (std::max)(static_cast<size_t>(1), m_clip->count / 60);
    std::vector<int> counts;
    for (int d = 1; d <= 8; ++d) {
        int cw = W / d, ch = H / d;
        if (cw < 4 || ch < 3) break;
        coarsest = d;
        counts.clear();
        for (size_t fi = 0; fi < m_clip->count; fi += step) {
            bool inv = false;
            counts.push_back(Coarsen(m_clip->Frame(fi), d, cw, ch, nullptr, inv));
        }
        std::sort(counts.begin(), counts.end());
        int p85 = counts[(std::min)(counts.size() - 1, static_cast<size_t>(static_cast<float>(counts.size()) * 0.85f))];
        if (p85 <= objects) { down = d; found = true; break; }
    }
    ApplyGrid(found ? down : coarsest, objects);
}

void ObjectClipPlayer::ApplyGrid(int down, int objects) {
    m_down = down;
    m_cw = (std::max)(1, m_clip->w / m_down);
    m_ch = (std::max)(1, m_clip->h / m_down);
    size_t cells = static_cast<size_t>(m_cw) * static_cast<size_t>(m_ch);
    m_cells.assign(cells, 0.f);
    m_want.assign(cells, 0);
    m_cellObj.assign(cells, -1);
    m_objCell.assign(static_cast<size_t>((std::max)(1, objects)), -1);
    m_parked.assign(static_cast<size_t>((std::max)(1, objects)), 0);
}

// ---- VRCHAT: owned pickups, a diff served through a move budget.

// Statistics of the bake at one grid step, from every 4th art-frame pair: the figure-cell count (p85
// and max: how many objects the picture needs) and the mean paired move rate max(newly lit, newly
// dark) per second (what it costs on the wire when freed objects are re-used for the lit cells).
ObjectClipPlayer::GridStat const& ObjectClipPlayer::StatsFor(int d) {
    if (m_statsClip != m_clip.get()) { m_gridStats.clear(); m_statsClip = m_clip.get(); }
    if (auto it = m_gridStats.find(d); it != m_gridStats.end()) return it->second;
    int cw = (std::max)(1, m_clip->w / d), ch = (std::max)(1, m_clip->h / d), cells = cw * ch;
    if (static_cast<int>(m_scratchA.size()) < cells) { m_scratchA.resize(static_cast<size_t>(cells)); m_scratchB.resize(static_cast<size_t>(cells)); }
    int artCount = static_cast<int>(m_clip->count / kNetStep);
    std::vector<int> figures;
    figures.reserve(static_cast<size_t>(artCount / 2 + 2));
    long long movesSum = 0;
    int pairs = 0, maxFig = 0;
    for (int a = 0; a + 1 < artCount; a += 4) {
        bool inv0 = false, inv1 = false;
        int f0 = Coarsen(m_clip->Frame(static_cast<size_t>(a * kNetStep)), d, cw, ch, m_scratchA.data(), inv0);
        int f1 = Coarsen(m_clip->Frame(static_cast<size_t>((a + 1) * kNetStep)), d, cw, ch, m_scratchB.data(), inv1);
        figures.push_back(f0); figures.push_back(f1);
        maxFig = (std::max)(maxFig, (std::max)(f0, f1));
        int lit = 0, dark = 0;
        for (int i = 0; i < cells; ++i) {
            bool on0 = inv0 ? m_scratchA[i] < kFigure : m_scratchA[i] >= kFigure;
            bool on1 = inv1 ? m_scratchB[i] < kFigure : m_scratchB[i] >= kFigure;
            if (on1 && !on0) ++lit; else if (on0 && !on1) ++dark;
        }
        movesSum += (std::max)(lit, dark);
        ++pairs;
    }
    std::sort(figures.begin(), figures.end());
    GridStat st;
    st.max = maxFig;
    st.p85 = figures.empty() ? 0
           : figures[(std::min)(figures.size() - 1, static_cast<size_t>(static_cast<float>(figures.size()) * 0.85f))];
    st.movesPerSec = pairs > 0
        ? (static_cast<float>(movesSum) / static_cast<float>(pairs)) *
          (1000.f / static_cast<float>(kNetStep * (std::max)(1, m_clip->intervalMs)))
        : 0.f;
    return m_gridStats[d] = st;
}

// The finest grid whose mean move rate fits the budget and whose p85 figure fits the objects. The
// budget never pushes below 16x12 (d = 4): coarser than that is not a picture any more, so past
// d = 4 only the object count can force it.
int ObjectClipPlayer::ChooseNetDown(int available) {
    int coarsest = 1;
    for (int d = 1; d <= 8; ++d) {
        int cw = m_clip->w / d, ch = m_clip->h / d;
        if (cw < 4 || ch < 3) break;
        coarsest = d;
        GridStat const& st = StatsFor(d);
        bool budgetOk = d >= 4 || st.movesPerSec <= m_budget;
        if (budgetOk && st.p85 <= available) return d;
    }
    return coarsest;
}

bool ObjectClipPlayer::StartNet(float const mark[3], Settings const& s) {
    RestoreArt();
    // Networkable pickups nobody holds, nearest to the MARK: only those VRChat can broadcast.
    auto found = WorldObjects::Collect(mark, 100000.f, 5000, true);
    if (found.size() < 8) {
        ScreenUI::Toast("Object clip: need at least 8 networkable pickups in this world (found " +
                        std::to_string(found.size()) + ")");
        return false;
    }
    Art::FacingRight(m_right);
    m_budget = (std::min)((std::max)(s.netBudget, 40.f), 260.f);

    int d = ChooseNetDown(static_cast<int>(found.size()));
    GridStat const st = StatsFor(d);
    int take = (std::min)(static_cast<int>(found.size()), static_cast<int>(static_cast<float>(st.max) * 1.15f) + 10);
    m_art.reserve(static_cast<size_t>(take));
    for (int i = 0; i < take; ++i) Own(found[static_cast<size_t>(i)].transform);
    int n = static_cast<int>(m_art.size());
    if (n < 8) {
        RestoreArt();
        m_ownQ.Clear();
        ScreenUI::Toast("Object clip: could not take the objects (" + std::to_string(n) + " usable)");
        return false;
    }

    ApplyGrid(d, n);
    m_autoCell = Art::MedianSize(m_art) * 1.05f;
    // Geometry is fixed for the show: the diff only knows what it has already placed.
    float size = ArtSizeOf(s);
    m_cell = size > 0.f ? size / static_cast<float>(m_cw) : m_autoCell;
    m_cellH = m_clip->squareCells ? m_cell : m_cell * 2.f;
    float width = m_cell * static_cast<float>(m_cw);
    m_mark[0] = mark[0]; m_mark[1] = mark[1]; m_mark[2] = mark[2];
    m_origin[0] = mark[0] - m_right[0] * width * 0.5f;
    m_origin[1] = mark[1] + 0.3f + static_cast<float>(m_ch) * m_cellH;
    m_origin[2] = mark[2] - m_right[2] * width * 0.5f;
    // Parked 40 m under the picture, unless that is at the world's respawn height: an owned pickup
    // falling through RespawnHeightY is respawned by VRChat, and the pixel is gone.
    bool parkUp = mark[1] - 40.f < RespawnHeight() + 5.f;
    m_parkBase[0] = mark[0];
    m_parkBase[1] = mark[1] + (parkUp ? 40.f : -40.f);
    m_parkBase[2] = mark[2];

    m_curPos.assign(static_cast<size_t>(n), {});
    m_heldBy.assign(static_cast<size_t>(n), 0);
    m_dead.assign(static_cast<size_t>(n), 0);
    m_inBox.assign(static_cast<size_t>(n), 0);
    int inBox = 0, synced = 0;
    for (int o = 0; o < n; ++o) {
        ArtObject const& a = m_art[static_cast<size_t>(o)];
        m_curPos[static_cast<size_t>(o)] = { a.pos[0], a.pos[1], a.pos[2] };
        m_inBox[static_cast<size_t>(o)] = InPictureBox(a.pos) ? 1 : 0;
        if (m_inBox[static_cast<size_t>(o)]) ++inBox;
        if (ObjectSyncOf(a.go.Get())) ++synced;
    }
    m_wrong.clear(); m_empty.clear(); m_rotW = 0; m_rotE = 0;
    m_credit = 0.f; m_movesThisSec = 0; m_movesLastSec = 0;
    double now = Engine::Time();
    m_nextSecond = now + 1.0; m_nextLog = now + 5.0; m_nextReassert = now + 3.0; m_reassertCursor = -1;
    m_holdUntil = now + 6.0;
    m_net = true; m_restoring = false; m_restoreIdx = 0;
    m_playing = true; m_start = now; m_lastIdx = -1;

    char info[200];
    std::snprintf(info, sizeof info, "%dx%d | %d objects | budget %.0f moves/s | sent 0 moves/s | backlog 0",
                  m_cw, m_ch, n, static_cast<double>(m_budget));
    m_netInfo = info;
    Log::Writef("Info", OBF("[ObjectClips] '%s' (vrchat): %d/%zu pickups taken, grid %dx%d (down x%d: p85 %d, max %d, "
                "~%.0f moves/s), %.1f m, budget %.0f, %d object(s) inside the picture to park, parking %s; "
                "%d/%d carry an ObjectSync."), m_clipName.c_str(), n, found.size(), m_cw, m_ch, d, st.p85, st.max,
                static_cast<double>(st.movesPerSec), static_cast<double>(width), static_cast<double>(m_budget),
                inBox, parkUp ? "above" : "below", synced, n);
    // CAN ANYONE ELSE SEE THESE? A VRC_Pickup alone does not sync its position -- VRCObjectSync (or a
    // world script) does. Said here instead of left to be guessed.
    std::string msg = "Object clip '" + m_clipName + "' -- VRCHAT NETWORK: " + std::to_string(m_cw) + "x" +
                      std::to_string(m_ch) + ", " + std::to_string(n) + " objects";
    if (synced == 0) msg += " (none has ObjectSync: only you may see them move)";
    ScreenUI::Toast(msg);
    return true;
}

// Take an object: remember its state, freeze it, queue the ownership. It is NOT moved -- it stays
// home until a cell needs it, so the start costs nothing on the wire beyond the hand-overs.
void ObjectClipPlayer::Own(void* transform) {
    ArtObject a;
    if (!Art::Take(transform, Art::kFreeze | Art::kInterpolate | Art::kPickup, a)) return;
    void* go = a.go.Get();
    a.netSync.Set(ObjectSyncOf(go));
    m_art.push_back(std::move(a));
    m_ownQ.Push(go);
}

void ObjectClipPlayer::NetUpdate(Settings const& s) {
    int n = static_cast<int>(m_art.size());
    if (!m_clip || m_clip->count == 0 || n == 0) { Stop(true); return; }
    double now = Engine::Time();
    ReassertOwnership(now);

    // HAND-OVERS FIRST. A pixel moved before we own the object is snapped back by its current
    // owner's next update and then stays wrong (we believe it placed). So the clock is held at frame
    // 0 until the ownership queue is empty (20 per 100 ms), with a 6 s cap -- AND THE MUSIC WAITS
    // WITH IT: it starts on the first frame the picture actually draws.
    if (m_ownQ.Size() > 0 && now < m_holdUntil) { m_start = now; return; }
    if (m_lastIdx < 0 && MusicTime() < 0.f) StartShowAudio(s);

    int idx = static_cast<int>(ShowSeconds() * 1000.f /
                               static_cast<float>(kNetStep * (std::max)(1, m_clip->intervalMs)));
    if (idx < 0) idx = 0;
    if (static_cast<size_t>(idx) * kNetStep >= m_clip->count) {
        BeginPacedRestore();
        ScreenUI::Toast("Object clip '" + m_clipName + "' -- done, objects going home");
        return;
    }
    if (idx != m_lastIdx) { m_lastIdx = idx; ComputeWant(m_clip->Frame(static_cast<size_t>(idx) * kNetStep), Available()); }

    // SMOOTH, NOT BURSTY: a tenth of a second of credit and 12 moves a frame keep the send rate flat,
    // which is what the receivers' queues care about.
    m_credit = (std::min)(m_credit + m_budget * m_dt, m_budget * 0.1f);
    BuildDiff();
    ServeMoves();

    if (now >= m_nextSecond || now < m_nextSecond - 2.0) {
        m_nextSecond = now + 1.0;
        m_movesLastSec = m_movesThisSec;
        m_movesThisSec = 0;
        char info[200];
        std::snprintf(info, sizeof info, "%dx%d | %d objects | budget %.0f moves/s | sent %d moves/s | backlog %d",
                      m_cw, m_ch, n, static_cast<double>(m_budget), m_movesLastSec, Backlog());
        m_netInfo = info;
        if (now >= m_nextLog) { m_nextLog = now + 5.0; Log::Writef("Info", OBF("[ObjectClips] net: %s"), info); }
    }
}

int ObjectClipPlayer::Available() const {
    int avail = 0;
    for (size_t o = 0; o < m_art.size(); ++o) if (!m_heldBy[o] && !m_dead[o]) ++avail;
    return avail;
}

// Every 3 s, at most 20 objects per frame: is it alive, is somebody holding it, is it still ours.
void ObjectClipPlayer::ReassertOwnership(double now) {
    if (m_reassertCursor < 0) {
        if (now < m_nextReassert) return;
        m_nextReassert = now + 3.0;
        m_reassertCursor = 0;
    }
    int n = static_cast<int>(m_art.size()), end = (std::min)(n, m_reassertCursor + 20);
    for (int o = m_reassertCursor; o < end; ++o) CheckObject(o);
    m_reassertCursor = end >= n ? -1 : end;
}

void ObjectClipPlayer::CheckObject(int o) {
    size_t i = static_cast<size_t>(o);
    ArtObject const& a = m_art[i];
    if (!Art::Alive(a)) { if (!m_dead[i]) { m_dead[i] = 1; FreeCell(o); } return; }
    if (m_dead[i]) return;
    if (Art::Held(a)) {
        // in somebody's hands: not a pixel until they let go
        if (!m_heldBy[i]) { m_heldBy[i] = 1; FreeCell(o); }
        return;
    }
    if (m_heldBy[i]) {
        // back from somebody's hands: wherever they left it, and probably not kinematic any more
        m_heldBy[i] = 0;
        m_parked[i] = 0;
        float p[3];
        if (Unity::GetPosition(a.tr.Get(), p)) m_curPos[i] = { p[0], p[1], p[2] };
        Art::Refreeze(a);
        m_inBox[i] = InPictureBox(m_curPos[i].data()) ? 1 : 0;
    }
    Ownership::Take(a.go.Get());                          // a no-op when it is still ours
}

void ObjectClipPlayer::FreeCell(int o) {
    int cc = m_objCell[static_cast<size_t>(o)];
    if (cc >= 0 && cc < static_cast<int>(m_cellObj.size()) && m_cellObj[static_cast<size_t>(cc)] == o)
        m_cellObj[static_cast<size_t>(cc)] = -1;
    m_objCell[static_cast<size_t>(o)] = -1;
}

// WRONG = objects on a cell that is not wanted (or at home inside the picture); EMPTY = wanted cells
// with nobody on them. Rebuilt each frame from the maps: a few hundred cheap reads.
void ObjectClipPlayer::BuildDiff() {
    m_wrong.clear(); m_empty.clear();
    int n = static_cast<int>(m_art.size()), cells = static_cast<int>(m_want.size());
    for (int o = 0; o < n; ++o) if (IsWrong(o)) m_wrong.push_back(o);
    for (int i = 0; i < cells; ++i) if (m_want[i] && m_cellObj[i] < 0) m_empty.push_back(i);
}

bool ObjectClipPlayer::IsWrong(int o) const {
    size_t i = static_cast<size_t>(o);
    if (m_heldBy[i] || m_dead[i]) return false;
    int cc = m_objCell[i];
    if (cc >= 0) return cc >= static_cast<int>(m_want.size()) || !m_want[static_cast<size_t>(cc)];
    return !m_parked[i] && m_inBox[i];
}

int ObjectClipPlayer::Backlog() const {
    int b = 0;
    for (int o : m_wrong) if (IsWrong(o)) ++b;
    for (int ci : m_empty) if (m_cellObj[static_cast<size_t>(ci)] < 0) ++b;
    return b;
}

// Spend the credit. (1) a wrong object onto the nearest empty cell: one move fixes two cells; (2) an
// empty cell filled by the nearest free object (parked or still at home); (3) a wrong object parked.
// Whatever is left persists into the next frame's diff: the picture lags a little instead of flooding.
void ObjectClipPlayer::ServeMoves() {
    int wCount = static_cast<int>(m_wrong.size()), eCount = static_cast<int>(m_empty.size());
    if (wCount == 0 && eCount == 0) return;
    m_rotW += 7; m_rotE += 7;                // a different starting point every frame: no region is starved
    int wStart = wCount > 0 ? m_rotW % wCount : 0, eStart = eCount > 0 ? m_rotE % eCount : 0;
    int wi = 0, ei = 0;
    bool wrongLeft = wCount > 0, emptyLeft = eCount > 0;
    int served = 0;
    while (m_credit >= 1.f && served < kNetFrameCap && (wrongLeft || emptyLeft)) {
        if (wrongLeft && emptyLeft) {
            int o = NextWrong(wi, wCount, wStart);
            if (o < 0) { wrongLeft = false; continue; }
            float ox = 0.f, oy = 0.f;
            ObjCellSpace(o, ox, oy);
            int best = -1;
            float bestD = 3.4e38f;
            for (int k = 0; k < eCount; ++k) {
                int ci = m_empty[static_cast<size_t>(k)];
                if (m_cellObj[static_cast<size_t>(ci)] >= 0) continue;
                float dx = static_cast<float>(ci % m_cw) + 0.5f - ox, dy = static_cast<float>(ci / m_cw) + 0.5f - oy;
                float dd = dx * dx + dy * dy;
                if (dd < bestD) { bestD = dd; best = ci; }
            }
            if (best < 0) { emptyLeft = false; --wi; continue; }   // nothing empty left: this one is parked below
            if (Assign(o, best)) ++served;
        } else if (emptyLeft) {
            int ci = NextEmpty(ei, eCount, eStart);
            if (ci < 0) { emptyLeft = false; continue; }
            float target[3];
            CellPos(ci, target);
            int o = NearestFree(target);
            if (o < 0) { emptyLeft = false; continue; }             // no free object: the cell waits
            if (Assign(o, ci)) ++served;
        } else {
            int o = NextWrong(wi, wCount, wStart);
            if (o < 0) { wrongLeft = false; continue; }
            if (Park(o)) ++served;
        }
    }
}

int ObjectClipPlayer::NextWrong(int& wi, int wCount, int wStart) const {
    while (wi < wCount) {
        int o = m_wrong[static_cast<size_t>((wStart + wi) % wCount)];
        ++wi;
        if (IsWrong(o)) return o;
    }
    return -1;
}

int ObjectClipPlayer::NextEmpty(int& ei, int eCount, int eStart) const {
    while (ei < eCount) {
        int ci = m_empty[static_cast<size_t>((eStart + ei) % eCount)];
        ++ei;
        if (m_cellObj[static_cast<size_t>(ci)] < 0) return ci;
    }
    return -1;
}

// An object's position in cell units (column, row), for the nearest-empty-cell search.
void ObjectClipPlayer::ObjCellSpace(int o, float& cx, float& cy) const {
    int cc = m_objCell[static_cast<size_t>(o)];
    if (cc >= 0) { cx = static_cast<float>(cc % m_cw) + 0.5f; cy = static_cast<float>(cc / m_cw) + 0.5f; return; }
    auto const& p = m_curPos[static_cast<size_t>(o)];
    float rel[3] = { p[0] - m_origin[0], p[1] - m_origin[1], p[2] - m_origin[2] };
    cx = Dot(rel, m_right) / (std::max)(0.001f, m_cell);
    cy = -rel[1] / (std::max)(0.001f, m_cellH);
}

// Nearest object that is on no cell (parked or still at home), by where we know it to be.
int ObjectClipPlayer::NearestFree(float const target[3]) const {
    int n = static_cast<int>(m_art.size()), best = -1;
    float bestD = 3.4e38f;
    for (int o = 0; o < n; ++o) {
        size_t i = static_cast<size_t>(o);
        if (m_heldBy[i] || m_dead[i] || m_objCell[i] >= 0) continue;
        if (!m_parked[i] && m_inBox[i]) continue;          // that one is WRONG, not free
        float dd = Dist2(m_curPos[i].data(), target);
        if (dd < bestD) { bestD = dd; best = o; }
    }
    return best;
}

bool ObjectClipPlayer::Assign(int o, int ci) {
    FreeCell(o);
    if (!AliveObj(o)) return false;
    size_t i = static_cast<size_t>(o);
    m_cellObj[static_cast<size_t>(ci)] = o; m_objCell[i] = ci; m_parked[i] = 0;
    float p[3];
    CellPos(ci, p);
    m_curPos[i] = { p[0], p[1], p[2] };
    Art::Move(m_art[i], p);
    Art::Jump(m_art[i]);
    m_credit -= 1.f;
    ++m_movesThisSec;
    return true;
}

bool ObjectClipPlayer::Park(int o) {
    FreeCell(o);
    if (!AliveObj(o)) return false;
    size_t i = static_cast<size_t>(o);
    m_parked[i] = 1;
    float p[3];
    ParkPos(o, p);
    m_curPos[i] = { p[0], p[1], p[2] };
    Art::Move(m_art[i], p);
    Art::Jump(m_art[i]);
    m_credit -= 1.f;
    ++m_movesThisSec;
    return true;
}

bool ObjectClipPlayer::AliveObj(int o) {
    size_t i = static_cast<size_t>(o);
    bool ok = Art::Alive(m_art[i]);
    if (!ok) m_dead[i] = 1;
    return ok;
}

// Is a world position inside the picture's box (expanded by 0.5 m)? Such an object is a wrong pixel
// sitting at home.
bool ObjectClipPlayer::InPictureBox(float const p[3]) const {
    float rel[3] = { p[0] - m_mark[0], p[1] - m_mark[1], p[2] - m_mark[2] };
    float depth[3] = { m_right[2], 0.f, -m_right[0] };   // up x right: across the picture's plane
    float x = Dot(rel, m_right), y = rel[1], z = Dot(rel, depth);
    float halfW = m_cell * static_cast<float>(m_cw) * 0.5f + 0.5f, h = m_cellH * static_cast<float>(m_ch);
    return std::fabs(x) <= halfW && y >= 0.3f - 0.5f && y <= 0.3f + h + 0.5f && std::fabs(z) <= 0.5f;
}

void ObjectClipPlayer::CellPos(int ci, float out[3]) const {
    float cx = (static_cast<float>(ci % m_cw) + 0.5f) * m_cell;
    float cy = (static_cast<float>(ci / m_cw) + 0.5f) * m_cellH;
    out[0] = m_origin[0] + m_right[0] * cx;
    out[1] = m_origin[1] - cy;
    out[2] = m_origin[2] + m_right[2] * cx;
}

void ObjectClipPlayer::ParkPos(int o, float out[3]) const {
    float px = static_cast<float>(o % 20) * 0.3f, pz = static_cast<float>((o / 20) % 20) * 0.3f;
    out[0] = m_parkBase[0] + m_right[0] * px;
    out[1] = m_parkBase[1];
    out[2] = m_parkBase[2] + m_right[2] * px + pz;
}

// ---- paced restore (vrchat mode): home at the same budget, so the stop is not one burst either.

void ObjectClipPlayer::BeginPacedRestore() {
    MusicStop();
    m_playing = false;
    m_netInfo.clear();
    m_ownQ.Clear();
    if (m_art.empty()) { m_net = false; m_restoring = false; return; }
    m_restoring = true;
    m_restoreIdx = 0;
}

void ObjectClipPlayer::RestoreUpdate(Settings const&) {
    m_credit = (std::min)(m_credit + m_budget * m_dt, m_budget * 0.25f);
    int served = 0;
    while (m_restoreIdx < static_cast<int>(m_art.size()) && served < kNetFrameCap) {
        size_t o = static_cast<size_t>(m_restoreIdx);
        ArtObject& a = m_art[o];
        // An object that never left home costs nothing to restore: only its flags come back.
        bool moved = o < m_curPos.size() && Dist2(m_curPos[o].data(), a.pos) > 1e-4f;
        if (moved) {
            if (m_credit < 1.f) break;
            m_credit -= 1.f;
            ++served;
        }
        Art::Restore(a);
        Art::Jump(a);                          // home in one jump on every screen too
        ++m_restoreIdx;
    }
    if (m_restoreIdx >= static_cast<int>(m_art.size())) {
        m_art.clear();
        m_restoring = false;
        m_net = false;
        m_restoreIdx = 0;
        Log::Info(OBF("[ObjectClips] every object is back home."));
    }
}

// ============================================================================== MUSIC
//
// Through the mod's audio layer (audio.hpp): one persistent track, Audio::Music(), on an object that
// survives scene loads. "badapple" is the soundtrack embedded in this DLL (BADAPPLE_WAV); any other
// clip plays <clips>\<name>.wav from either clips folder. A clip with no audio runs silently on the
// wall clock. PCM WAV only: this build has no MP3 decoder.
namespace {

bool MusicPlay(std::string const& clip, float volume) {
    std::string name = clip.empty() ? std::string("badapple") : clip;
    if (Lower(name) == "badapple") return Audio::PlayMusic("badapple", volume);
    std::string path = Clips::WavPath(name);
    if (path.empty()) {
        static std::unordered_map<std::string, bool> said;
        if (!said[Lower(name)]) {
            said[Lower(name)] = true;
            Log::Writef("Warning", OBF("[ObjectClips] no soundtrack for '%s' (%s.wav is in neither clips folder) -- "
                        "the show runs silently."), name.c_str(), name.c_str());
        }
        return false;
    }
    void* track = Audio::ClipFromFile(path);
    bool ok = track && Audio::Music().Play(track, volume);
    if (ok) Log::Writef("Info", OBF("[ObjectClips] soundtrack '%s' playing (volume %.2f)."), path.c_str(),
                        static_cast<double>(volume));
    return ok;
}

void MusicStop() { Audio::Music().Stop(); }

float MusicTime() { return Audio::Music().Time(); }

void MusicSeek(float seconds) { Audio::Music().SetTime(seconds); }

}

}
