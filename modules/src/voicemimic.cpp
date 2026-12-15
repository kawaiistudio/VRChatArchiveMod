#include "voicemimic.hpp"
#include "obf.hpp"
#include "bridge.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "hooks.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "photon.hpp"
#include "player.hpp"
#include "screenui.hpp"
#include "unity.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace VRCA {

namespace {
    // USpeaker.USpeakOnSerializeAudio(byte[] data, int len) -> bool: VRChat's own voice sender.
    using SerializeFn = unsigned char (*)(void* self, void* data, int32_t len, void* method);

    bool        g_tried = false;
    void*       g_serialize = nullptr;      // MethodInfo
    SerializeFn g_serializeOrig = nullptr;
    void*       g_byteClass = nullptr;

    std::atomic<bool>      g_relaying{ false };
    std::atomic<bool>      g_muteOwn{ true };
    std::atomic<long long> g_ownDropped{ 0 };
    thread_local bool      t_inRelay = false;

    // While relaying, our own microphone's packets are answered "sent" and not sent.
    unsigned char SerializeDetour(void* self, void* data, int32_t len, void* method) {
        if (!t_inRelay && g_relaying.load(std::memory_order_relaxed) && g_muteOwn.load(std::memory_order_relaxed)) {
            g_ownDropped.fetch_add(1, std::memory_order_relaxed);
            return 1;
        }
        return g_serializeOrig ? g_serializeOrig(self, data, len, method) : 0;
    }

    char const* CN(void* k) { char const* n = k ? Il2::ClassName(k) : nullptr; return n ? n : ""; }

    // Found by SHAPE on the recovered USpeaker class: the one instance method (Byte[], Int32) ->
    // Boolean. Its name is scrambled; the shape is unique on build 25686233 (checked live).
    bool InitSend() {
        if (g_tried) return g_serialize != nullptr;
        g_tried = true;
        void* us = Il2::FindClass(OBF("USpeaker"));
        if (!us) { Log::Warn(OBF("[VoiceMimic] USpeaker class not recovered -- the relay cannot send.")); return false; }
        int matches = 0;
        void* it = nullptr;
        while (void* m = Il2::NextMethod(us, &it)) {
            if (Il2::MethodIsStatic(m) || Il2::MethodParamCount(m) != 2) continue;
            if (std::strcmp(CN(Il2::MethodReturnClass(m)), "Boolean") != 0) continue;
            if (std::strcmp(CN(Il2::MethodParamClass(m, 0)), "Byte[]") != 0) continue;
            if (std::strcmp(CN(Il2::MethodParamClass(m, 1)), "Int32") != 0) continue;
            if (!matches++) g_serialize = m;
        }
        if (matches != 1) {
            Log::Writef("Warning", OBF("[VoiceMimic] %d USpeaker method(s) look like the voice sender (want exactly 1) -- relay off."), matches);
            g_serialize = nullptr;
            return false;
        }
        g_byteClass = Il2::FindClass(OBF("System.Byte"));
        void* code = Il2::MethodPointer(g_serialize);
        bool hooked = code && Hooks::Create(code, reinterpret_cast<void*>(&SerializeDetour), reinterpret_cast<void**>(&g_serializeOrig));
        Log::Writef("Info", OBF("[VoiceMimic] voice sender found on USpeaker (Byte[], Int32 -> Boolean)%s."),
                    hooked ? "; own-mic mute hook installed" : "; own-mic mute hook REFUSED -- mute yourself in VRChat");
        return true;
    }

    void* MakeByteArray(std::uint8_t const* data, int len) {
        static void* arrNew = Il2::Export("il2cpp_array_new");
        if (!arrNew || !g_byteClass || len <= 0) return nullptr;
        void* arr = reinterpret_cast<void* (*)(void*, unsigned long long)>(arrNew)(g_byteClass, static_cast<unsigned long long>(len));
        if (arr) std::memcpy(static_cast<char*>(arr) + 0x20, data, static_cast<size_t>(len));
        return arr;
    }

    std::string Head(std::vector<std::uint8_t> const& b) {
        std::string s;
        char x[4];
        for (size_t i = 0; i < b.size() && i < 12; ++i) { std::snprintf(x, sizeof x, "%02x ", b[i]); s += x; }
        if (!s.empty()) s.pop_back();
        return s;
    }
}

VoiceMimicModule::VoiceMimicModule()
    : Module("VoiceMimic", "relay another player's voice packets as your own outgoing voice")
{
    Config::Int ("VoiceMimic", "PhotonCode", "event code that carries player voice (1 on this build)", &m_code, 0, 255);
    Config::Bool("VoiceMimic", "MuteSelf",   "keep your own microphone off the air while relaying", &m_muteSelf);

    Actions::Register("voiceMimic",     [](std::string const& v, void* u) { static_cast<VoiceMimicModule*>(u)->Start(v); }, this);
    Actions::Register("voiceMimicStop", [](std::string const&,  void* u) { static_cast<VoiceMimicModule*>(u)->Stop(); }, this);

    Actions::RegisterState([](std::string& out, void* u) {
        auto* m = static_cast<VoiceMimicModule*>(u);
        out += ",\"voiceMimicTarget\":" + Json::Str(m->Enabled() ? m->Target() : std::string());
    }, this);
}

void VoiceMimicModule::Start(std::string const& userId) {
    if (userId.empty()) { ScreenUI::Toast("Voice mimic: no player selected"); return; }
    if (Enabled() && m_target == userId) { Stop(); return; }

    if (!Photon::VoiceTapReady()) {
        ScreenUI::Toast("Voice mimic: Photon layer not ready yet");
        Log::Warn(OBF("[VoiceMimic] the Photon voice tap is not ready (OnEvent not hooked or payload layout refused)."));
        return;
    }
    if (!InitSend()) { ScreenUI::Toast("Voice mimic: VRChat's voice sender not found on this build"); return; }

    m_target = userId;
    m_targetActor = -1;
    for (auto const& p : Player::All())
        if (!p.isLocal && p.userId == userId) { m_targetActor = p.id; break; }
    if (m_targetActor <= 0) { ScreenUI::Toast("Voice mimic: that player is not here"); m_target.clear(); return; }

    m_speaker = nullptr;
    m_relayed = m_unsent = 0;
    m_firstLogged = m_warned = false;
    m_nextResolve = 0.0;
    m_nextReport = Engine::Time() + 10.0;
    g_ownDropped.store(0);
    g_muteOwn.store(m_muteSelf);
    g_relaying.store(true);
    Photon::VoiceCaptureStart(m_code, m_targetActor);
    SetEnabled(true);
    ScreenUI::Toast(m_muteSelf ? "Voice mimic ON -- your mic is held off the air" : "Voice mimic ON -- MUTE YOURSELF in VRChat");
    Log::Writef("Info", OBF("[VoiceMimic] relay ON: target '%s' (actor %d), event code %d, own mic %s."),
                userId.c_str(), m_targetActor, m_code, m_muteSelf ? "held off the air" : "left on");
}

void VoiceMimicModule::Stop() { SetEnabled(false); }

void VoiceMimicModule::OnDisable() {
    g_relaying.store(false);
    Photon::VoiceCaptureStop();
    long long cap = 0, rej = 0;
    void* rk = nullptr;
    Photon::VoiceTapStats(cap, rej, rk);
    Log::Writef("Info", OBF("[VoiceMimic] relay OFF: captured %lld, relayed %lld, not sent %lld, refused payloads %lld, own mic packets held %lld."),
                cap, m_relayed, m_unsent, rej, g_ownDropped.load());
    m_target.clear();
    m_targetActor = -1;
    m_speaker = nullptr;
    ScreenUI::Toast("Voice mimic stopped");
}

void* VoiceMimicModule::LocalSpeaker() {
    if (Unity::IsAlive(m_speaker)) return m_speaker;
    m_speaker = nullptr;
    void* go = Player::GameObjectOf(Player::LocalApi());
    if (!Unity::IsAlive(go)) return nullptr;
    void* s = Unity::GetComponentInChildren(go, OBF("USpeaker"), true);
    if (Unity::IsAlive(s)) m_speaker = s;
    return m_speaker;
}

bool VoiceMimicModule::Relay(std::vector<std::uint8_t> const& bytes) {
    void* sp = LocalSpeaker();
    if (!sp) {
        if (!m_warned) { m_warned = true; Log::Warn(OBF("[VoiceMimic] your own USpeaker was not found -- nothing sent.")); }
        return false;
    }
    void* arr = MakeByteArray(bytes.data(), static_cast<int>(bytes.size()));
    if (!arr) return false;
    int len = static_cast<int>(bytes.size());
    void* a[2] = { arr, &len };
    t_inRelay = true;
    void* r = Il2::Invoke(g_serialize, sp, a);
    t_inRelay = false;
    if (void* exc = Il2::LastException()) {
        if (!m_warned) { m_warned = true; Log::Writef("Warning", OBF("[VoiceMimic] the voice sender threw: %s"), Il2::DescribeException(exc).c_str()); }
        return false;
    }
    bool sent = r && *(static_cast<unsigned char*>(r) + 0x10) != 0;
    if (!m_firstLogged) {
        m_firstLogged = true;
        Log::Writef("Info", OBF("[VoiceMimic] first packet handed to VRChat's voice sender: %zu bytes, head %s, %s."),
                    bytes.size(), Head(bytes).c_str(), sent ? "sent" : "NOT sent (no receivers in range?)");
    }
    return sent;
}

void VoiceMimicModule::Report(double now) {
    if (now < m_nextReport) return;
    m_nextReport = now + 10.0;
    long long seen[256];
    Photon::VoiceSeenCodes(seen);
    long long cap = 0, rej = 0;
    void* rk = nullptr;
    Photon::VoiceTapStats(cap, rej, rk);
    char const* rkName = rk ? Il2::ClassName(rk) : nullptr;
    Log::Writef("Info", OBF("[VoiceMimic] actor %d sent %lld voice event(s); captured %lld, relayed %lld, not sent %lld, "
                        "refused %lld%s%s, own mic packets held %lld."),
                m_targetActor, seen[m_code & 0xFF], cap, m_relayed, m_unsent, rej,
                rkName ? " (last refused payload class " : "", rkName ? (std::string(rkName) + ")").c_str() : "",
                g_ownDropped.load());
}

void VoiceMimicModule::OnUpdate() {
    if (m_target.empty()) { SetEnabled(false); return; }
    double now = Engine::Time();

    if (now >= m_nextResolve) {
        m_nextResolve = now + 2.0;
        bool present = false;
        int actor = m_targetActor;
        for (auto const& p : Player::All())
            if (!p.isLocal && p.userId == m_target) { present = true; if (p.id > 0) actor = p.id; break; }
        if (!present) { ScreenUI::Toast("Voice mimic: they left"); Stop(); return; }
        if (actor != m_targetActor) { m_targetActor = actor; Photon::VoiceCaptureStart(m_code, actor); }
        g_muteOwn.store(m_muteSelf);
    }
    Report(now);

    std::vector<std::uint8_t> pkt;
    for (int n = 0; n < 8 && Photon::VoicePop(pkt); ++n) {
        if (Relay(pkt)) ++m_relayed;
        else ++m_unsent;
    }
}

}
