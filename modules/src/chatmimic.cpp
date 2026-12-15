#include "chatmimic.hpp"
#include "obf.hpp"
#include "bridge.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "photon.hpp"
#include "player.hpp"
#include "screenui.hpp"
#include "unity.hpp"

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <cstdint>
#include <cstring>
#include <string>

namespace VRCA {

namespace {
    bool  g_tried = false;
    void* g_send = nullptr;       // instance void (String, Boolean, Boolean): VRChat's chatbox send
    void* g_instance = nullptr;   // static () -> the chatbox behaviour itself
    void* g_typing = nullptr;     // instance void (Boolean): the typing indicator

    char const* CN(void* k) { char const* n = k ? Il2::ClassName(k) : nullptr; return n ? n : ""; }

    bool IsMonoBehaviour(void* k) {
        for (void* p = k ? Il2::ClassParent(k) : nullptr; p; p = Il2::ClassParent(p))
            if (std::strcmp(CN(p), "MonoBehaviour") == 0) return true;
        return false;
    }

    // VRChat's chatbox behaviour, by SHAPE (Assembly-CSharp, the class and method names are
    // scrambled): it handles OSC messages, exposes its own instance through a static getter, and has
    // exactly one instance void (String, Boolean, Boolean) -- the send. Ambiguity refuses.
    bool InitSend() {
        if (g_tried) return g_send != nullptr;
        g_tried = true;
        int classes = 0;
        void* cls = nullptr;
        for (void* k : Il2::AssemblyClasses("Assembly-CSharp")) {
            bool osc = false;
            void* send = nullptr; int sends = 0;
            void* inst = nullptr;
            void* it = nullptr;
            while (void* m = Il2::NextMethod(k, &it)) {
                int pc = Il2::MethodParamCount(m);
                if (pc == 1 && std::strcmp(CN(Il2::MethodParamClass(m, 0)), "OscMessageValues") == 0) osc = true;
                else if (pc == 0 && Il2::MethodIsStatic(m) && Il2::MethodReturnClass(m) == k) { if (!inst) inst = m; }
                else if (pc == 3 && !Il2::MethodIsStatic(m) &&
                         std::strcmp(CN(Il2::MethodReturnClass(m)), "Void") == 0 &&
                         std::strcmp(CN(Il2::MethodParamClass(m, 0)), "String") == 0 &&
                         std::strcmp(CN(Il2::MethodParamClass(m, 1)), "Boolean") == 0 &&
                         std::strcmp(CN(Il2::MethodParamClass(m, 2)), "Boolean") == 0) { send = m; ++sends; }
            }
            if (!osc || !inst || sends != 1 || !IsMonoBehaviour(k)) continue;
            if (++classes == 1) { g_send = send; g_instance = inst; cls = k; }
        }
        if (classes != 1) {
            Log::Writef("Warning", OBF("[ChatMimic] %d class(es) look like VRChat's chatbox (want exactly 1) -- chat mimic cannot send."), classes);
            g_send = g_instance = nullptr;
            return false;
        }
        // THE TYPING INDICATOR: of the class's instance void (Boolean) methods, the one the send
        // itself calls (it switches typing off after a message). Found by scanning the send's
        // compiled body for a near call (E8 rel32) landing on a candidate -- the names are scrambled
        // and two methods share that shape. The scan ends where the class's next compiled method
        // begins, so a neighbour's calls can never be mistaken for the send's own.
        if (auto const* code = static_cast<unsigned char const*>(Il2::MethodPointer(g_send))) {
            auto start = reinterpret_cast<uintptr_t>(code);
            uintptr_t end = start + 0x800;
            void* it = nullptr;
            while (void* m = Il2::NextMethod(cls, &it)) {
                auto p = reinterpret_cast<uintptr_t>(Il2::MethodPointer(m));
                if (p > start && p < end) end = p;
            }
            size_t span = static_cast<size_t>(end - start);
            it = nullptr;
            while (void* m = Il2::NextMethod(cls, &it)) {
                if (Il2::MethodIsStatic(m) || Il2::MethodParamCount(m) != 1) continue;
                if (std::strcmp(CN(Il2::MethodParamClass(m, 0)), "Boolean") != 0) continue;
                if (std::strcmp(CN(Il2::MethodReturnClass(m)), "Void") != 0) continue;
                auto target = reinterpret_cast<uintptr_t>(Il2::MethodPointer(m));
                for (size_t i = 0; i + 5 <= span && target; ++i) {
                    if (code[i] != 0xE8) continue;
                    int32_t rel;
                    std::memcpy(&rel, code + i + 1, 4);
                    if (reinterpret_cast<uintptr_t>(code) + i + 5 + static_cast<intptr_t>(rel) == target) { g_typing = m; break; }
                }
                if (g_typing) break;
            }
        }
        Log::Writef("Info", OBF("[ChatMimic] VRChat's chatbox send found (OSC-handling behaviour, instance (String, Boolean, Boolean)); typing indicator %s."),
                    g_typing ? "found" : "NOT found");
        return true;
    }

    std::string Utf8(std::u16string const& s) {
        if (s.empty()) return {};
        auto const* w = reinterpret_cast<wchar_t const*>(s.data());
        int n = WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
        if (n <= 0) return {};
        std::string out(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
        return out;
    }

    std::string Short(std::string const& s) { return s.size() > 60 ? s.substr(0, 60) + "..." : s; }
}

ChatMimicModule::ChatMimicModule()
    : Module("ChatMimic", "send what a chosen player types out of your own chatbox")
{
    Config::Int("ChatMimic", "PhotonCode", "event code that carries a chatbox message (43 on this build)", &m_code, 0, 255);

    Actions::Register("chatMimic",     [](std::string const& v, void* u) { static_cast<ChatMimicModule*>(u)->Start(v); }, this);
    Actions::Register("chatMimicStop", [](std::string const&,  void* u) { static_cast<ChatMimicModule*>(u)->Stop(); }, this);

    // THE APP'S CHATBOX, THROUGH THE GAME. Magical Chatbox, the archive/cache log, "Say something"
    // and the translator used to go out over OSC -- dead while OSC is off in VRChat, and silently so
    // (UDP never reports a failure). With these the app hands the text to the mod, which calls the
    // very function VRChat's OSC input ends up in.
    //   chatboxSay    value = "<1|0>|<text>"  (1 = play the chatbox sound for others)
    //   chatboxTyping value = "1" / "0"
    Actions::Register("chatboxSay", [](std::string const& v, void* u) {
        size_t bar = v.find('|');
        bool sound = bar != std::string::npos && v.compare(0, bar, "1") == 0;
        std::string text = bar == std::string::npos ? v : v.substr(bar + 1);
        static_cast<ChatMimicModule*>(u)->Say(text, sound);
    }, this);
    Actions::Register("chatboxTyping", [](std::string const& v, void* u) {
        static_cast<ChatMimicModule*>(u)->Typing(v == "1" || v == "true");
    }, this);

    Actions::RegisterState([](std::string& out, void* u) {
        auto* m = static_cast<ChatMimicModule*>(u);
        out += ",\"chatMimicTarget\":" + Json::Str(m->Enabled() ? m->Target() : std::string());
        out += ",\"chatMimicArmed\":"  + Json::Bool(m->Enabled() && m->Armed());
        out += ",\"chatMimicLines\":[]";   // the app's OSC path: always empty, the mod sends itself
        out += ",\"chatboxViaMod\":true";  // this build takes chatboxSay / chatboxTyping
        out += ",\"chatboxSent\":" + std::to_string(m->SaidCount());
    }, this);
}

bool ChatMimicModule::Say(std::string const& text, bool sound) {
    if (!InitSend()) return false;
    if (text.empty()) return true;       // VRChat's own send ignores an empty message too
    bool ok = SendWith(text, sound);
    if (ok) ++m_said;
    else if (!m_sayWarned) { m_sayWarned = true; Log::Warn(OBF("[Chatbox] the app's message could not be sent through VRChat's chatbox.")); }
    return ok;
}

void ChatMimicModule::Typing(bool on) {
    if (!InitSend() || !g_typing) return;
    void* cb = Chatbox();
    if (!cb) return;
    bool v = on;
    void* a[1] = { &v };
    Il2::Invoke(g_typing, cb, a);
}

void ChatMimicModule::Start(std::string const& userId) {
    if (userId.empty()) { ScreenUI::Toast("Chat mimic: no player selected"); return; }
    if (Enabled() && m_target == userId) { Stop(); return; }

    if (!Photon::ChatTapReady()) {
        ScreenUI::Toast("Chat mimic: Photon layer not ready yet");
        Log::Warn(OBF("[ChatMimic] the Photon chat tap is not ready (OnEvent not hooked or payload layout refused)."));
        return;
    }
    if (!InitSend()) { ScreenUI::Toast("Chat mimic: VRChat's chatbox not found on this build"); return; }

    int actor = -1;
    for (auto const& p : Player::All())
        if (!p.isLocal && p.userId == userId) { actor = p.id; break; }
    if (actor <= 0) { ScreenUI::Toast("Chat mimic: that player is not here"); return; }

    m_target = userId;
    m_targetActor = actor;
    m_relayed = m_failed = 0;
    m_warned = false;
    m_chatbox = nullptr;
    m_nextResolve = Engine::Time() + 2.0;
    m_armed = true;
    Photon::ChatCaptureStart(m_code, actor);
    SetEnabled(true);
    ScreenUI::Toast("Chat mimic ON");
    Log::Writef("Info", OBF("[ChatMimic] ON: target '%s' (actor %d), event code %d -- their messages go out of your chatbox."),
                userId.c_str(), actor, m_code);
}

void ChatMimicModule::Stop() { SetEnabled(false); }

void ChatMimicModule::OnDisable() {
    Photon::ChatCaptureStop();
    if (!m_target.empty())
        Log::Writef("Info", OBF("[ChatMimic] OFF: %lld message(s) sent, %lld failed."), m_relayed, m_failed);
    m_target.clear();
    m_targetActor = -1;
    m_armed = false;
    m_chatbox = nullptr;
}

void* ChatMimicModule::Chatbox() {
    if (Unity::IsAlive(m_chatbox)) return m_chatbox;
    m_chatbox = nullptr;
    void* cb = g_instance ? Il2::Invoke(g_instance, nullptr, nullptr) : nullptr;
    if (Il2::LastException()) return nullptr;
    if (Unity::IsAlive(cb)) m_chatbox = cb;
    return m_chatbox;
}

bool ChatMimicModule::Send(std::string const& utf8) { return SendWith(utf8, true); }

// VRChat's send(text, sound, skipRateLimit). Mapped from its OSC input, which calls it as
// (text, the /chatbox/input "notify" flag, false): `sound` plays the chatbox sound for others (and
// ends the typing state), and VRChat's own rate limit always applies, as for anyone typing.
bool ChatMimicModule::SendWith(std::string const& utf8, bool sound) {
    void* cb = Chatbox();
    if (!cb) {
        if (!m_warned) { m_warned = true; Log::Warn(OBF("[ChatMimic] VRChat's chatbox instance is not up -- nothing sent.")); }
        return false;
    }
    void* str = Il2::NewString(utf8.c_str());
    if (!str) return false;
    bool notify = sound;
    bool skipRateLimit = false;
    void* a[3] = { str, &notify, &skipRateLimit };
    Il2::Invoke(g_send, cb, a);
    if (void* exc = Il2::LastException()) {
        if (!m_warned) { m_warned = true; Log::Writef("Warning", OBF("[ChatMimic] the chatbox send threw: %s"), Il2::DescribeException(exc).c_str()); }
        return false;
    }
    return true;
}

void ChatMimicModule::OnUpdate() {
    if (m_target.empty()) { SetEnabled(false); return; }
    double now = Engine::Time();

    if (now >= m_nextResolve) {
        m_nextResolve = now + 2.0;
        bool present = false;
        int actor = m_targetActor;
        for (auto const& p : Player::All())
            if (!p.isLocal && p.userId == m_target) { present = true; if (p.id > 0) actor = p.id; break; }
        if (!present) { ScreenUI::Toast("Chat mimic: they left"); Stop(); return; }
        if (actor != m_targetActor) { m_targetActor = actor; Photon::ChatCaptureStart(m_code, actor); }
    }

    std::u16string text;
    for (int n = 0; n < 4 && Photon::ChatPop(text); ++n) {
        std::string line = Utf8(text);
        if (line.empty()) continue;
        if (Send(line)) {
            ++m_relayed;
            Log::Writef("Info", OBF("[ChatMimic] sent: %s"), Short(line).c_str());
        } else ++m_failed;
    }
}

}
