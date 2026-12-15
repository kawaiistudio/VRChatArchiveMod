#include "soundboard.hpp"
#include "obf.hpp"
#include "audio.hpp"
#include "bridge.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "http.hpp"
#include "log.hpp"
#include "minijson.hpp"
#include "panelskin.hpp"
#include "player.hpp"
#include "screenui.hpp"

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

namespace VRCA {

namespace {
    // THE CLIPS -- exactly the keys the server's whitelist accepts (MOD_SOUND_KEYS), as the C# mod
    // shipped them. Key = what goes over the wire, label = what the button says, resource = the WAV
    // in signatures.rc, icon = the PNG the client draws on the button (the shared heart when a clip
    // has no face of its own).
    struct Clip { char const* key; char const* label; char const* resource; char const* icon; };

    Clip const kClips[] = {
        { "rezero_scary",   "Re:Zero \xE2\x80\x94 Scary",   "SB_SCARY",   "SB_ICON_HEART" },
        { "rezero_respawn", "Re:Zero \xE2\x80\x94 Respawn", "SB_RESPAWN", "SB_ICON_HEART" },
        { "gay_echo",       "Gay Echo",                     "SB_GAY",     "SB_ICON_HEART" },
        { "mambo",          "MAMBO",                        "SB_MAMBO",   "SB_ICON_MAMBO" },
    };

    constexpr double kMaxAgeSeconds = 12.0;   // older than the clip itself: play nothing
    constexpr size_t kHistoryMax = 40;

    Clip const* FindClip(std::string const& key) {
        for (auto const& c : kClips)
            if (_stricmp(c.key, key.c_str()) == 0) return &c;
        return nullptr;
    }

    std::string Base64(unsigned char const* d, size_t n) {
        static char const* const kAlpha = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        out.reserve((n + 2) / 3 * 4);
        for (size_t i = 0; i < n; i += 3) {
            unsigned v = static_cast<unsigned>(d[i]) << 16;
            if (i + 1 < n) v |= static_cast<unsigned>(d[i + 1]) << 8;
            if (i + 2 < n) v |= static_cast<unsigned>(d[i + 2]);
            out += kAlpha[(v >> 18) & 63];
            out += kAlpha[(v >> 12) & 63];
            out += i + 1 < n ? kAlpha[(v >> 6) & 63] : '=';
            out += i + 2 < n ? kAlpha[v & 63] : '=';
        }
        return out;
    }

    // A button picture as the client wants it: the embedded PNG, base64, encoded once.
    std::string const& IconB64(char const* resource) {
        static std::map<std::string, std::string> cache;
        auto it = cache.find(resource);
        if (it != cache.end()) return it->second;
        Ui::Bytes b = Ui::Resource(resource);
        std::string enc = (b.data && b.size && b.size < 512u * 1024u) ? Base64(b.data, b.size) : std::string();
        return cache.emplace(resource, std::move(enc)).first->second;
    }

    std::string WallClock() {
        SYSTEMTIME t{};
        GetLocalTime(&t);
        char b[16];
        std::snprintf(b, sizeof b, "%02u:%02u:%02u", t.wHour, t.wMinute, t.wSecond);
        return b;
    }

    // Cut at a UTF-8 character boundary, never in the middle of one.
    std::string Cut(std::string s, size_t maxBytes) {
        if (s.size() <= maxBytes) return s;
        size_t n = maxBytes;
        while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
        s.resize(n);
        return s;
    }
}

SoundboardModule::SoundboardModule()
    : Module("Soundboard", "a shared soundboard: a clip one member plays, every mod user hears")
{
    // The C# mod's section and keys: the client's SOUND page lists "Soundboard".
    Config::Bool ("Soundboard", "Enabled",
                  "HEAR the soundboard. Switch this off and other members can no longer make sound come out "
                  "of your headset -- you can still trigger clips yourself.", &m_hear);
    Config::Float("Soundboard", "Volume",
                  "How loud incoming clips are. YOURS, not the sender's: nobody else can turn this up.",
                  &m_volume, 0.f, 1.f);
    Config::Float("Soundboard", "PollSeconds",
                  "How often the mod asks the server what was triggered. Lower is snappier and chattier.",
                  &m_pollSeconds, 1.f, 15.f);

    Actions::Register("sbPlay", [](std::string const& v, void* u) {
        static_cast<SoundboardModule*>(u)->Send(v);
    }, this);
    Actions::Register("sbPreview", [](std::string const& v, void* u) {
        static_cast<SoundboardModule*>(u)->Preview(v);
    }, this);
    Actions::RegisterState([](std::string& out, void* u) {
        static_cast<SoundboardModule*>(u)->EmitState(out);
    }, this);

    m_enabled = true;      // a poll every few seconds, off the game thread
}

SoundboardModule::~SoundboardModule() {
    m_stopping.store(true);
    m_wake.notify_all();
    if (m_worker.joinable()) m_worker.join();
}

void SoundboardModule::SetStatus(std::string const& s) {
    std::lock_guard lock(m_lock);
    m_status = s;
}

void SoundboardModule::OnUpdate() {
    // The worker starts here, not in the ctor: the bridge's host is read off the module list, which
    // is still being filled while modules are constructed.
    if (!m_started.exchange(true)) {
        for (Module* m : Engine::Modules())
            if (auto* b = dynamic_cast<BridgeModule*>(m)) { m_host = b->m_host; break; }
        if (m_host.empty()) m_host = "http://127.0.0.1:8791";
        m_worker = std::thread([this] { Worker(); });
    }
    if (Engine::Time() >= 2.0) Audio::SelfTest();

    m_listening.store(m_hear);

    std::deque<Heard> got;
    { std::lock_guard lock(m_lock); got.swap(m_heard); }
    // OFF MEANS SILENT, THIS FRAME: a poll already in flight when hearing went off is dropped here
    // instead of playing a clip the switch said no to.
    if (!m_hear) return;
    for (auto const& h : got) PlayKey(h.key, h.by);
}

void SoundboardModule::OnDisable() {
    m_listening.store(false);
    std::lock_guard lock(m_lock);
    m_heard.clear();
}

bool SoundboardModule::PlayKey(std::string const& key, std::string const& by) {
    Clip const* c = FindClip(key);
    if (!c) return false;                      // a key this build does not ship
    void* clip = Audio::ClipFromResource(c->resource, std::string("sb_") + c->key);
    if (!clip) return false;
    bool ok = Audio::PlayOneShot(clip, m_volume);
    Log::Writef(ok ? "Info" : "Warning", OBF("[Soundboard] %s played %s%s."), by.c_str(), c->key,
                ok ? "" : " -- playback refused");
    return ok;
}

void SoundboardModule::Send(std::string const& key) {
    Clip const* c = FindClip(key);
    if (!c) { ScreenUI::Toast("Soundboard: unknown sound '" + key + "'"); return; }
    if (!Enabled()) { ScreenUI::Toast("Soundboard is switched off"); return; }
    if (m_posting.exchange(true)) { SetStatus("still sending the last one"); return; }

    // WHO, not just WHAT: without a name the server shows "guest" and a busy soundboard is an
    // anonymous pile of noise. The VRChat display name is a LABEL, never a credential -- the server
    // names a signed-in account by the session the client relays, and rate-limits by account or IP.
    std::string who;
    if (void* local = Player::LocalApi()) who = Cut(Player::DisplayName(local), 120);
    {
        std::lock_guard lock(m_lock);
        m_sendKey = c->key;
        m_sendWho = who;
        m_sendPending = true;
        m_status = std::string("sending ") + c->label + "...";
    }
    m_wake.notify_one();
}

// PREVIEW WITHOUT BROADCASTING, so you hear what a button does before firing it at everybody. It is
// your own press, so it plays whatever the "hear" switch says.
void SoundboardModule::Preview(std::string const& key) {
    Clip const* c = FindClip(key);
    if (!c) { ScreenUI::Toast("Soundboard: unknown sound '" + key + "'"); return; }
    if (!Enabled()) { ScreenUI::Toast("Soundboard is switched off"); return; }
    if (PlayKey(c->key, "you (preview)")) SetStatus("preview only -- nobody else heard that");
    else ScreenUI::Toast(std::string("Soundboard: '") + c->label + "' could not be played");
}

// ------------------------------------------------------------------------------------- worker

void SoundboardModule::Worker() {
    using Clock = std::chrono::steady_clock;
    auto nextPoll = Clock::now();
    while (!m_stopping.load()) {
        std::string key, who;
        {
            std::unique_lock lock(m_lock);
            m_wake.wait_for(lock, std::chrono::milliseconds(250),
                            [this] { return m_sendPending || m_stopping.load(); });
            if (m_stopping.load()) break;
            if (m_sendPending) { key.swap(m_sendKey); who.swap(m_sendWho); m_sendPending = false; }
            // Not listening: forget the cursor, so switching back on starts from "now".
            if (!m_listening.load()) m_since = -1;
        }
        if (!key.empty()) DoSend(key, who);       // a press goes out before the next poll

        if (!m_listening.load()) continue;
        auto now = Clock::now();
        if (now < nextPoll) continue;
        float ps = m_pollSeconds;
        if (!(ps >= 1.f)) ps = 1.f;               // NaN-proof
        if (ps > 15.f) ps = 15.f;
        nextPoll = now + std::chrono::milliseconds(static_cast<int>(ps * 1000.f));
        DoPoll();
    }
}

void SoundboardModule::DoSend(std::string const& key, std::string const& who) {
    Clip const* c = FindClip(key);
    std::string label = c ? c->label : key;
    std::string body = "{\"path\":\"/api/mod-sound\",\"payload\":{\"sound\":" + Json::Str(key)
                     + (who.empty() ? std::string() : ",\"name\":" + Json::Str(who)) + "}}";
    auto r = Http::PostJson(m_host + "/va-post", body, 10000);
    if (r.status == 200) {
        SetStatus("played " + label + " for everyone");
        Log::Writef("Info", OBF("[Soundboard] '%s' sent to everyone running the mod."), key.c_str());
    } else {
        std::string err;
        MiniJson::Value v;
        if (MiniJson::Parse(r.body, v) && v.IsObj()) err = v.Str("error");
        if (r.status == 0) err = "the VRChat Archive app is not running";
        else if (r.status == 403 && err == "path not allowed") err = "update the VRChat Archive app: it does not relay the soundboard yet";
        if (err.empty()) err = "soundboard refused (" + std::to_string(r.status) + ")";
        SetStatus(err);
        ScreenUI::Toast("Soundboard: " + err);
        Log::Writef("Warning", OBF("[Soundboard] '%s' not sent: %s (HTTP %d)."), key.c_str(), err.c_str(), r.status);
    }
    m_posting.store(false);
}

void SoundboardModule::DoPoll() {
    long long since;
    { std::lock_guard lock(m_lock); since = m_since; }
    std::string path = "/api/mod-sound/feed";
    if (since >= 0) path += "?since=" + std::to_string(since);

    // A GET through the relay: the client forwards it with its own session and hands the server's
    // answer back unchanged.
    auto r = Http::PostJson(m_host + "/va-post", "{\"path\":" + Json::Str(path) + ",\"method\":\"GET\"}", 8000);

    // Each kind of failure is said ONCE, never per poll: a poll every three seconds would bury the log.
    if (r.status == 0) {
        if (!m_unreachable) {
            m_unreachable = true;
            Log::Writef("Warning", OBF("[Soundboard] the VRChat Archive app is not reachable (%s) -- nothing heard until it is."),
                        r.error.c_str());
            SetStatus("the VRChat Archive app is not running");
        }
        return;
    }
    if (r.status == 403 && r.body.find("path not allowed") != std::string::npos) {
        if (!m_relayOld) {
            m_relayOld = true;
            Log::Warn(OBF("[Soundboard] the VRChat Archive app does not relay the soundboard feed -- update the app."));
            SetStatus("update the VRChat Archive app: it does not relay the soundboard yet");
        }
        return;
    }
    if (r.status != 200) return;                  // transient: the next poll tries again
    if (m_unreachable || m_relayOld) {
        m_unreachable = m_relayOld = false;
        Log::Info(OBF("[Soundboard] feed reachable through the app -- listening."));
        SetStatus("");
    }

    MiniJson::Value root;
    if (!MiniJson::Parse(r.body, root) || !root.IsObj()) return;
    long long head = root.Int("now", -1);
    if (head < 0) return;

    std::lock_guard lock(m_lock);
    // THE FIRST POLL ONLY SYNCS THE CURSOR: a mod that starts mid-session must not play everything
    // still inside the server's window. A head BELOW the cursor is a restarted server (its ids start
    // over), synced the same way rather than waited out.
    if (m_since < 0 || head < m_since) { m_since = head; return; }

    MiniJson::Value const* evs = root.Get("events");
    if (!evs || !evs->IsArr()) return;
    for (auto const& ev : evs->items) {
        if (!ev.IsObj()) continue;
        long long id = ev.Int("id", 0);
        if (id > m_since) m_since = id;

        std::string key = ev.Str("sound");
        std::string by  = ev.Str("by", "?");
        if (key.empty()) continue;
        // Older than the clip itself is stale: play nothing rather than fire a horn seconds after
        // the person who sent it has moved on.
        if (ev.Num("age", 0.0) > kMaxAgeSeconds) continue;
        if (!m_listening.load()) continue;

        if (by.empty()) by = "?";
        m_heard.push_back({ key, by });

        // WHO PLAYED WHAT, AND WHEN -- newest first, capped: a running log, not a record to keep.
        Clip const* c = FindClip(key);
        m_history.push_front({ WallClock(), by, c ? std::string(c->label) : key });
        while (m_history.size() > kHistoryMax) m_history.pop_back();
    }
}

// ------------------------------------------------------------------------------------- state

// THE SOUNDBOARD, as the client's FUN page draws it: {"clips":[{key,label,icon?}],"recent":[{t,who,
// what}],"status"}. Game thread, inside the bridge's sync build.
//
// THE PICTURES travel inline as base64 -- the client cannot read a Texture2D out of the game -- but
// not in every sync (these ride every one, five a second while a page is open). The client keeps an
// icon once it has one, so they go out for the first 20 s and then for 5 s every 30 s: enough for a
// client started or restarted later to pick them up without a handshake.
void SoundboardModule::EmitState(std::string& out) {
    double now = Engine::Time();
    if (m_iconsUntil < 0.0)    { m_iconsUntil = now + 20.0; m_nextIcons = now + 30.0; }
    else if (now >= m_nextIcons) { m_iconsUntil = now + 5.0;  m_nextIcons = now + 30.0; }
    bool icons = now < m_iconsUntil;

    out += ",\"soundboard\":{\"clips\":[";
    bool first = true;
    for (auto const& c : kClips) {
        if (!first) out += ',';
        first = false;
        out += "{\"key\":" + Json::Str(c.key) + ",\"label\":" + Json::Str(c.label);
        if (icons) {
            std::string const& b64 = IconB64(c.icon);
            if (!b64.empty()) { out += ",\"icon\":\""; out += b64; out += '"'; }
        }
        out += '}';
    }
    out += "],\"recent\":[";

    std::lock_guard lock(m_lock);
    first = true;
    for (auto const& h : m_history) {
        if (!first) out += ',';
        first = false;
        out += "{\"t\":" + Json::Str(h.when) + ",\"who\":" + Json::Str(h.who) + ",\"what\":" + Json::Str(h.what) + "}";
    }
    out += "],\"status\":" + Json::Str(m_status) + "}";
}

}
