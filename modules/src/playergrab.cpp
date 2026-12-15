#include "playergrab.hpp"
#include "obf.hpp"
#include "bridge.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "http.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "minijson.hpp"
#include "player.hpp"
#include "screenui.hpp"
#include "unity.hpp"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <iterator>
#include <mutex>
#include <thread>

namespace VRCA {

// ============================================================================== THE RELAY
//
// Everything that leaves the machine, on worker threads that never touch il2cpp. Shared through a
// shared_ptr so a worker blocked in WinHTTP can outlive anything on the game side.
struct PlayerGrabModule::Relay {
    struct Event { std::string from, kind, hand; };

    std::mutex lock;
    std::deque<std::pair<std::string, std::string>> outbox;   // (description for the log, wrapper JSON)
    std::deque<Event> inbox;
    std::deque<std::string> notes;                            // status lines for the game thread
    std::string host = "http://127.0.0.1:8791";
    std::string me;
    bool sending = false;
    std::atomic<unsigned> pollGen{0};
};

namespace {
    // UnityEngine.HumanBodyBones
    enum Bone : int {
        Hips = 0, LeftUpperLeg = 1, RightUpperLeg = 2, LeftLowerLeg = 3, RightLowerLeg = 4,
        Spine = 7, Chest = 8, Neck = 9, Head = 10,
        LeftUpperArm = 13, RightUpperArm = 14, LeftLowerArm = 15, RightLowerArm = 16,
        LeftHand = 17, RightHand = 18,
    };
    constexpr int kReachBones[] = { Head, Neck, Chest, Spine, Hips, LeftUpperArm, RightUpperArm, LeftLowerArm,
                                    RightLowerArm, LeftHand, RightHand, LeftUpperLeg, RightUpperLeg,
                                    LeftLowerLeg, RightLowerLeg };
    #define kApi OBF("VRC.SDKBase.VRCPlayerApi")

    int BoneFor(std::string const& hand) { return hand == "L" ? LeftHand : hand == "R" ? RightHand : Head; }

    float Len(float const v[3]) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }
    float Dist2(float const a[3], float const b[3]) {
        float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
        return x * x + y * y + z * z;
    }
    void ClampLen(float v[3], float max) {
        float l = Len(v);
        if (l > max && l > 0.f) { float k = max / l; v[0] *= k; v[1] *= k; v[2] *= k; }
    }

    std::string JsonEsc(std::string const& s) { return Json::Str(s); }

    // ---------------------------------------------------------------- VRCPlayerApi

    bool BonePos(void* api, int bone, float out[3]) {
        static void* m = Il2::FindMethod(kApi, OBF("GetBonePosition"), 1);
        if (!m || !api) return false;
        int b = bone;
        void* a[1] = { &b };
        void* r = Il2::Invoke(m, api, a);
        if (!r) return false;
        auto const* f = reinterpret_cast<float const*>(static_cast<char*>(r) + 0x10);
        if (f[0] == 0.f && f[1] == 0.f && f[2] == 0.f) return false;     // no such bone on this avatar
        out[0] = f[0]; out[1] = f[1]; out[2] = f[2];
        return true;
    }

    bool PlayerPos(void* api, float out[3]) {
        if (!api) return false;
        Player::Vec3 p = Player::Position(api);
        out[0] = p.x; out[1] = p.y; out[2] = p.z;
        return true;
    }

    void SetVelocity(void* api, float const v[3]) {
        static void* m = Il2::FindMethod(kApi, OBF("SetVelocity"), 1);
        if (!m || !api) return;
        float vv[3] = { v[0], v[1], v[2] };
        void* a[1] = { vv };
        Il2::Invoke(m, api, a);
    }

    bool GetVelocity(void* api, float out[3]) {
        static void* m = Il2::FindMethod(kApi, OBF("GetVelocity"), 0);
        if (!m || !api) return false;
        void* r = Il2::Invoke(m, api, nullptr);
        if (!r) return false;
        auto const* f = reinterpret_cast<float const*>(static_cast<char*>(r) + 0x10);
        out[0] = f[0]; out[1] = f[1]; out[2] = f[2];
        return true;
    }

    bool InVr(void* api) {
        static void* m = Il2::FindMethod(kApi, OBF("IsUserInVR"), 0);
        if (!m || !api) return false;
        void* r = Il2::Invoke(m, api, nullptr);
        return r && *reinterpret_cast<unsigned char*>(static_cast<char*>(r) + 0x10) != 0;
    }

    // A short buzz in the hand: VRC_Pickup.PickupHand Left = 1, Right = 2.
    void Haptic(void* api, bool left, float amplitude) {
        static void* m = Il2::FindMethod(kApi, OBF("PlayHapticEventInHand"), 4);
        if (!m || !api) return;
        int hand = left ? 1 : 2;
        float dur = 0.3f, amp = amplitude, freq = 40.f;
        void* a[4] = { &hand, &dur, &amp, &freq };
        Il2::Invoke(m, api, a);
    }

    // ---------------------------------------------------------------- the camera

    bool CameraRay(float origin[3], float dir[3]) {
        static void* mainCam = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_main"), 0);
        static void* getTr   = Il2::FindMethod(OBF("UnityEngine.Component"), OBF("get_transform"), 0);
        static void* getFwd  = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("get_forward"), 0);
        if (!mainCam || !getTr || !getFwd) return false;
        void* cam = Il2::Invoke(mainCam, nullptr, nullptr);
        if (!Unity::IsAlive(cam)) return false;
        void* tr = Il2::Invoke(getTr, cam, nullptr);
        if (!tr || !Unity::GetPosition(tr, origin)) return false;
        void* f = Il2::Invoke(getFwd, tr, nullptr);
        if (!f) return false;
        auto const* ff = reinterpret_cast<float const*>(static_cast<char*>(f) + 0x10);
        dir[0] = ff[0]; dir[1] = ff[1]; dir[2] = ff[2];
        return true;
    }

    // ---------------------------------------------------------------- Animator

    bool IsHuman(void* animator) {
        static void* m = Il2::FindMethod(OBF("UnityEngine.Animator"), OBF("get_isHuman"), 0);
        if (!animator || !m) return false;
        void* r = Il2::Invoke(m, animator, nullptr);
        return r && *reinterpret_cast<unsigned char*>(static_cast<char*>(r) + 0x10) != 0;
    }

    // Animator.GetInteger(string), chosen by its PARAMETER TYPE: FindMethod by name and arity would
    // take whichever of GetInteger(string) / GetInteger(int) comes first.
    void* GetIntegerByName() {
        static void* found = nullptr;
        static bool looked = false;
        if (looked) return found;
        looked = true;
        void* k = Il2::FindClass(OBF("UnityEngine.Animator"));
        void* it = nullptr;
        for (void* m = k ? Il2::NextMethod(k, &it) : nullptr; m; m = Il2::NextMethod(k, &it)) {
            char const* n = Il2::MethodName(m);
            if (!n || std::strcmp(n, OBF("GetInteger")) != 0 || Il2::MethodParamCount(m) != 1) continue;
            void* pc = Il2::MethodParamClass(m, 0);
            char const* pn = pc ? Il2::ClassName(pc) : nullptr;
            if (pn && std::strcmp(pn, "String") == 0) { found = m; break; }
        }
        if (!found) Log::Warn(OBF("[PlayerGrab] Animator.GetInteger(string) not found -- gestures cannot be read."));
        return found;
    }

    // The managed names of the two gesture parameters, made once and kept alive.
    void* GestureName(bool left) {
        static GcRef l, r;
        GcRef& ref = left ? l : r;
        if (!ref) ref.Set(Il2::NewString(left ? "GestureLeft" : "GestureRight"));
        return ref.Get();
    }

    // The game window has the keyboard: WASD typed into another window must not break a hold.
    bool GameFocused() {
        HWND w = GetForegroundWindow();
        DWORD pid = 0;
        if (w) GetWindowThreadProcessId(w, &pid);
        return pid == GetCurrentProcessId();
    }
    bool Key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

    // ---------------------------------------------------------------- relay transport (worker threads)

    std::string Wrap(char const* path, std::string const& payload) {
        return std::string("{\"action\":\"post\",\"path\":\"") + path + "\",\"payload\":" + payload + "}";
    }

    void Note(std::shared_ptr<PlayerGrabModule::Relay> const& r, std::string const& s) {
        std::lock_guard g(r->lock);
        r->notes.push_back(s);
    }

    // ONE SENDER, IN ORDER. Every event used to leave on its own task in C#, and a grab and its
    // release produced a frame apart could arrive swapped -- the held client then stayed stuck to a
    // hand that had let go. A single consumer makes the order on the wire the order they were made.
    void SenderLoop(std::shared_ptr<PlayerGrabModule::Relay> r) {
        for (;;) {
            std::pair<std::string, std::string> item;
            std::string host;
            {
                std::lock_guard g(r->lock);
                if (r->outbox.empty()) { r->sending = false; return; }
                item = std::move(r->outbox.front());
                r->outbox.pop_front();
                host = r->host;
            }
            auto res = Http::PostJson(host + "/va-post", item.second, 8000);
            bool ok = res.status >= 200 && res.status < 300;
            Log::Writef(ok ? "Info" : "Warning", OBF("[PlayerGrab] send %s : %s"), item.first.c_str(),
                        ok ? "ok" : (std::to_string(res.status) + " " + res.body.substr(0, 120) + res.error).c_str());
            if (!ok)
                Note(r, res.status == 401 ? "Player grab: login required -- connect your VRChat Archive account in the client"
                                          : "Player grab: relay error " + std::to_string(res.status));
        }
    }

    // THE LONG POLL. Events for us, held by the server up to `wait` seconds. Backs off on failure
    // (5 -> 10 -> 20 -> 30 s; a minute on 401, five on 426) and says the first failure once.
    void PollLoop(std::shared_ptr<PlayerGrabModule::Relay> r, unsigned gen) {
        int backoff = 0;
        bool saidFail = false;
        auto sleepFor = [&](int seconds) {
            for (int i = 0; i < seconds * 10 && r->pollGen.load() == gen; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
        };
        while (r->pollGen.load() == gen) {
            std::string host, me;
            { std::lock_guard g(r->lock); host = r->host; me = r->me; }
            if (me.empty()) { sleepFor(2); continue; }
            auto res = Http::PostJson(host + "/va-post",
                                      Wrap("/api/grab/poll", "{\"me\":" + JsonEsc(me) + ",\"wait\":4}"), 15000);
            bool stale = r->pollGen.load() != gen;        // switched off/on meanwhile: its events still count
            if (res.status == 409) {
                // The server has this VRChat id bound to ANOTHER Archive account polling it right now.
                if (!saidFail) {
                    saidFail = true;
                    Log::Writef("Warning", OBF("[PlayerGrab] poll refused: %s"), res.body.substr(0, 160).c_str());
                    Note(r, "Player grab: another VRChat Archive account is using your VRChat id -- retrying in a minute");
                }
                if (stale) break;
                sleepFor(60);
                continue;
            }
            if (res.status < 200 || res.status >= 300) {
                if (stale) break;
                if (!saidFail) {
                    saidFail = true;
                    Log::Writef("Warning", OBF("[PlayerGrab] poll FAIL %d: %s%s"), res.status, res.body.substr(0, 160).c_str(),
                                res.error.c_str());
                    if (res.status == 401)
                        Note(r, "Player grab: login required -- connect your VRChat Archive account in the client");
                }
                backoff = (std::min)(30, backoff == 0 ? 5 : backoff * 2);
                sleepFor(res.status == 426 ? 300 : (res.status == 401 ? 60 : backoff));
                continue;
            }
            if (saidFail) { Log::Info(OBF("[PlayerGrab] poll connection restored.")); saidFail = false; }
            backoff = 0;
            MiniJson::Value doc;
            if (MiniJson::Parse(res.body, doc)) {
                if (MiniJson::Value const* evs = doc.Get("events"); evs && evs->IsArr()) {
                    std::lock_guard g(r->lock);
                    for (auto const& ev : evs->items) {
                        std::string from = ev.Str("from"), kind = ev.Str("kind"), hand = ev.Str("hand");
                        if (from.empty() || kind.empty()) continue;
                        r->inbox.push_back({ from, kind, hand });
                    }
                }
                // The server's long-poll ceiling is full: it answered at once, so wait before asking again.
                if (MiniJson::Value const* busy = doc.Get("busy"); busy && busy->IsBool() && busy->b && !stale) sleepFor(3);
            }
            if (stale) break;
        }
    }
}

// ============================================================================== MODULE

PlayerGrabModule::PlayerGrabModule()
    : Module("Player Grab", "mod users grab and throw each other (both need it ON)"),
      m_relay(std::make_shared<Relay>())
{
    Config::Float("PlayerGrab", "Follow", "how hard the held player is pulled to the grabbing hand", &m_follow, 0.2f, 3.f);
    Config::Float("PlayerGrab", "ThrowForce", "throw velocity multiplier when the hand lets go", &m_throwForce, 0.f, 8.f);
    Config::Float("PlayerGrab", "Inertia", "seconds the throw's horizontal momentum is kept", &m_inertia, 0.f, 4.f);
    Config::Float("PlayerGrab", "Reach", "VR: how close your hand must be to a body to grab it (m)", &m_reach, 0.1f, 1.5f);
    Config::Float("PlayerGrab", "AimRange", "desktop: how far GRAB PLAYER YOU AIM AT reaches (m)", &m_aimRange, 2.f, 40.f);
    Config::Bool ("PlayerGrab", "AllowEscape", "moving (WASD / stick) breaks free of a hold", &m_allowEscape);
    Config::Bool ("PlayerGrab", "AnyoneCanGrab",
                  "any player's fist near you grabs you, mod or not (off: only VRChat Archive mod users, through the relay)",
                  &m_anyoneCanGrab);
    m_enabled = true;               // ON by default (3.9.513); the relay starts once your user id is readable

    Actions::Register("playerGrab", [](std::string const&, void* u) {
        auto* m = static_cast<PlayerGrabModule*>(u);
        m->SetEnabled(!m->Enabled());
    }, this);
    Actions::Register("playerGrabAim", [](std::string const&, void* u) {
        static_cast<PlayerGrabModule*>(u)->GrabOrReleaseAimed();
    }, this);

    Actions::RegisterState([](std::string& out, void* u) {
        auto* m = static_cast<PlayerGrabModule*>(u);
        out += ",\"playerGrab\":"      + Json::Bool(m->Enabled());
        out += ",\"playerGrabState\":" + Json::Str(m->m_stateText);
    }, this);
}

PlayerGrabModule::~PlayerGrabModule() { m_relay->pollGen.fetch_add(1); }

void PlayerGrabModule::Say(std::string const& status) {
    Log::Write("Info", "[PlayerGrab] " + status);
    ScreenUI::Toast(status);
}

void PlayerGrabModule::OnEnable() {
    m_started = false;
    m_announce = true;                           // switched on by hand: say so once it runs
    TryStart();
    if (!m_started) Say("Player grab ON -- it starts as soon as you are in a world");
}

// THE RELAY STARTS when the local user id is readable: at once when switched on in a world, or on the
// first tick in a world when the module starts ON (the default) -- a module enabled from its
// constructor never gets OnEnable.
void PlayerGrabModule::TryStart() {
    if (m_started) return;
    RefreshRoster(Engine::Time(), true);
    if (m_me.empty()) return;
    // The relay rides the desktop client's session through its /va-post, at the bridge's address.
    std::string host;
    for (Module* mod : Engine::Modules())
        if (auto* b = dynamic_cast<BridgeModule*>(mod)) { host = b->m_host; break; }
    {
        std::lock_guard g(m_relay->lock);
        if (!host.empty()) m_relay->host = host;
        m_relay->me = m_me;
        m_relay->inbox.clear();
    }
    unsigned gen = m_relay->pollGen.fetch_add(1) + 1;
    std::thread(PollLoop, m_relay, gen).detach();
    m_started = true;
    m_stateText.clear();
    m_lastTick = Engine::Time();
    if (m_announce) Say("Player grab ON -- grip near a mod user to lift them (desktop: GRAB PLAYER YOU AIM AT)");
    else Log::Info(OBF("[PlayerGrab] relay started (Player Grab is on by default)."));
    m_announce = false;
}

void PlayerGrabModule::OnDisable() { TurnOff(m_started ? "Player grab off" : ""); }

void PlayerGrabModule::TurnOff(char const* why) {
    if (!m_holdingUid.empty()) Send(m_holdingUid, "release", m_holdingHand);
    if (!m_heldByUid.empty()) { Send(m_heldByUid, "escaped", ""); ReleaseSelf(false); }
    m_holdingUid.clear(); m_holdingName.clear(); m_pendingUid.clear(); m_pendingName.clear();
    m_inertiaUntil = 0.0;
    m_stateText.clear();
    m_relay->pollGen.fetch_add(1);           // the poller ends after its request in flight
    m_started = false;
    if (why && *why) Say(why);
}

// ---------------------------------------------------------------- roster

void PlayerGrabModule::RefreshRoster(double now, bool force) {
    m_liveApis = Player::AllApis();
    if (!force && now - m_rosterAt < 2.0 && now >= m_rosterAt) return;
    m_rosterAt = now;
    m_roster.clear();
    std::string me;
    for (auto const& p : Player::All()) {
        if (!p.api || p.userId.empty()) continue;
        m_roster.push_back({ p.api, p.userId, p.name, p.isLocal });
        if (p.isLocal) me = p.userId;
    }
    if (!me.empty() && me != m_me) {
        m_me = me;
        std::lock_guard g(m_relay->lock);
        m_relay->me = me;
    }
    // Animators of players who left are dropped.
    for (auto it = m_anims.begin(); it != m_anims.end(); ) {
        if (std::find(m_liveApis.begin(), m_liveApis.end(), it->first) == m_liveApis.end()) it = m_anims.erase(it);
        else ++it;
    }
}

PlayerGrabModule::Person const* PlayerGrabModule::FindEntry(std::string const& uid) const {
    if (uid.empty()) return nullptr;
    for (auto const& p : m_roster) if (_stricmp(p.userId.c_str(), uid.c_str()) == 0) return &p;
    return nullptr;
}

bool PlayerGrabModule::ApiLive(void* api) const {
    return api && std::find(m_liveApis.begin(), m_liveApis.end(), api) != m_liveApis.end();
}

// ---------------------------------------------------------------- relay

void PlayerGrabModule::Send(std::string const& to, char const* kind, std::string const& hand) {
    if (m_me.empty() || to.empty()) return;
    std::string payload = "{\"to\":" + JsonEsc(to) + ",\"from\":" + JsonEsc(m_me) + ",\"kind\":" + JsonEsc(kind) +
                          ",\"hand\":" + JsonEsc(hand) + "}";
    bool start = false;
    {
        std::lock_guard g(m_relay->lock);
        m_relay->outbox.emplace_back(std::string(kind) + " -> " + to, Wrap("/api/grab/send", payload));
        if (!m_relay->sending) { m_relay->sending = true; start = true; }
    }
    if (start) std::thread(SenderLoop, m_relay).detach();
}

void PlayerGrabModule::PumpInbox() {
    std::deque<Relay::Event> evs;
    std::deque<std::string> notes;
    {
        std::lock_guard g(m_relay->lock);
        evs.swap(m_relay->inbox);
        notes.swap(m_relay->notes);
    }
    for (auto const& n : notes) ScreenUI::Toast(n);
    for (auto const& e : evs) {
        Log::Writef("Info", OBF("[PlayerGrab] event %s from %s hand=%s"), e.kind.c_str(), e.from.c_str(), e.hand.c_str());
        HandleEvent(e.from, e.kind, e.hand);
    }
}

void PlayerGrabModule::HandleEvent(std::string const& from, std::string const& kind, std::string const& hand) {
    double now = Engine::Time();
    if (kind == "grab") {
        OnGrabRequest(from, hand);
    } else if (kind == "hold") {
        if (from == m_heldByUid) m_lastHoldAt = now;
    } else if (kind == "release") {
        if (from == m_heldByUid) OnReleased();
    } else if (kind == "ack") {
        if (from != m_pendingUid && from != m_holdingUid) {
            // An answer to a grab we already gave up on (no answer in time, grip opened): they started
            // following our hand, so they are told to stop -- nobody hangs from a hand that let go.
            Log::Writef("Info", OBF("[PlayerGrab] late ack from %s -- cancelled."), from.c_str());
            Send(from, "release", "");
        } else if (from == m_pendingUid) {
            m_holdingUid = m_pendingUid; m_holdingName = m_pendingName;
            m_pendingUid.clear(); m_pendingName.clear();
            m_nextHold = now + 1.0;
            m_stateText = "holding " + m_holdingName;
            Say("Holding " + m_holdingName + " -- open your hand to throw");
            Haptic(m_localApi, m_holdingHand == "L", 1.f);
        }
    } else if (kind == "nack") {
        if (from == m_pendingUid) {
            Say(m_pendingName + " can't be grabbed (their player grab is off)");
            m_pendingUid.clear(); m_pendingName.clear();
        }
    } else if (kind == "escaped") {
        if (from == m_holdingUid) {
            Say(m_holdingName + " broke free");
            m_holdingUid.clear(); m_holdingName.clear();
            m_stateText.clear();
        }
    }
}

// ---------------------------------------------------------------- update

void PlayerGrabModule::OnUpdate() {
    double now = Engine::Time();
    double dt = now - m_lastTick;
    m_dt = static_cast<float>(dt < 0.001 ? 0.001 : (dt > 0.1 ? 0.1 : dt));
    m_lastTick = now;

    // A NEW WORLD: nobody is holding anybody any more (the local player object is rebuilt).
    void* local = Player::LocalApi();
    if (local != m_localApi) {
        if (m_localApi) {
            m_holdingUid.clear(); m_holdingName.clear(); m_pendingUid.clear(); m_pendingName.clear();
            ReleaseSelf(false);
            m_inertiaUntil = 0.0;
            m_stateText.clear();
            m_anims.clear();
        }
        m_localApi = local;
        m_rosterAt = -10.0;
    }
    if (!m_localApi) return;

    RefreshRoster(now);
    PumpInbox();

    // ---- grabber: VR grips, the pending answer, the heartbeat while holding
    PollVrGrips();
    // Two trips through the relay (you -> server -> them, them -> server -> you): 1.6 s gave up while
    // the answer was still on its way, and the other player hung from a hand that had stopped holding.
    if (!m_pendingUid.empty() && now - m_pendingAt > 5.0) {
        Say("No answer from " + m_pendingName + " -- no mod, or their player grab is off");
        Send(m_pendingUid, "release", "");           // in case they answer after all
        m_pendingUid.clear(); m_pendingName.clear();
    }
    if (!m_started) TryStart();                  // ON by default: the relay starts in the first world
    if (!m_holdingUid.empty() && (now >= m_nextHold || now < m_nextHold - 5.0)) {
        m_nextHold = now + 1.0;
        if (!FindEntry(m_holdingUid)) {
            m_holdingUid.clear(); m_holdingName.clear(); m_stateText.clear();
            Say("Player grab: they left");
        } else {
            Send(m_holdingUid, "hold", m_holdingHand);
        }
    }

    // ---- held side
    if (!m_heldByUid.empty()) HeldUpdate(now);
    else {
        if (m_anyoneCanGrab) LocalDetect(now);
        if (m_heldByUid.empty() && now < m_inertiaUntil) InertiaUpdate(now);
    }
}

// VR: a closed grip with the hand inside another mod user's body = grab; opening it = release. The
// grip is read as YOUR OWN fist gesture (what VRChat maps the grip to), on your own avatar's animator.
void PlayerGrabModule::PollVrGrips() {
    if (!InVr(m_localApi)) { m_gripL = m_gripR = false; return; }
    bool l = GestureOf(m_localApi, "L") == 1;
    bool r = GestureOf(m_localApi, "R") == 1;
    if (r && !m_gripR) OnGripPressed("R");
    if (l && !m_gripL) OnGripPressed("L");
    if (!r && m_gripR && m_holdingHand == "R" && !m_holdingUid.empty()) ReleaseHeld();
    if (!l && m_gripL && m_holdingHand == "L" && !m_holdingUid.empty()) ReleaseHeld();
    // The grip opened before they answered: the grab is called off (their ack, if it comes, is cancelled).
    bool openedR = !r && m_gripR && m_holdingHand == "R", openedL = !l && m_gripL && m_holdingHand == "L";
    if ((openedR || openedL) && !m_pendingUid.empty()) {
        Send(m_pendingUid, "release", "");
        Log::Writef("Info", OBF("[PlayerGrab] grip opened before %s answered -- grab called off."), m_pendingName.c_str());
        m_pendingUid.clear(); m_pendingName.clear();
    }
    m_gripL = l; m_gripR = r;
}

void PlayerGrabModule::OnGripPressed(char const* hand) {
    if (!m_holdingUid.empty() || !m_pendingUid.empty()) return;
    float hp[3];
    if (!BonePos(m_localApi, BoneFor(hand), hp)) return;
    if (Person const* target = NearestByBones(hp, m_reach)) BeginGrab(*target, hand);
}

void PlayerGrabModule::GrabOrReleaseAimed() {
    if (!Enabled()) { Say("Turn player grab on first"); return; }
    if (!m_holdingUid.empty()) { ReleaseHeld(); return; }
    RefreshRoster(Engine::Time(), true);
    Person const* target = NearestToCrosshair(m_aimRange);
    if (!target) {
        Say("No player under your crosshair (within " + std::to_string(static_cast<int>(m_aimRange)) + " m)");
        return;
    }
    BeginGrab(*target, "aim");
}

void PlayerGrabModule::BeginGrab(Person const& target, char const* hand) {
    m_pendingUid = target.userId;
    m_pendingName = target.name;
    m_pendingAt = Engine::Time();
    m_holdingHand = hand;
    Log::Writef("Info", OBF("[PlayerGrab] asking %s (%s) hand=%s"), target.name.c_str(), target.userId.c_str(), hand);
    ScreenUI::Toast("Asking " + target.name + "...");
    Send(target.userId, "grab", hand);
}

void PlayerGrabModule::ReleaseHeld() {
    if (m_holdingUid.empty()) return;
    Send(m_holdingUid, "release", m_holdingHand);
    Say("Released " + m_holdingName);
    m_holdingUid.clear(); m_holdingName.clear();
    m_stateText.clear();
}

// VR: the other player whose ANY body bone is within reach of my hand.
PlayerGrabModule::Person const* PlayerGrabModule::NearestByBones(float const handPos[3], float reach) const {
    Person const* best = nullptr;
    float bestD = reach;
    for (auto const& p : m_roster) {
        if (p.local || !ApiLive(p.api)) continue;
        float pos[3];
        if (PlayerPos(p.api, pos) && Dist2(pos, handPos) > 3.5f * 3.5f) continue;     // cheap gate
        for (int b : kReachBones) {
            float bp[3];
            if (!BonePos(p.api, b, bp)) continue;
            float d = std::sqrt(Dist2(bp, handPos));
            if (d < bestD) { bestD = d; best = &p; }
        }
    }
    return best;
}

// Desktop: the other player nearest to the crosshair (smallest angle, under 8 degrees), within range.
PlayerGrabModule::Person const* PlayerGrabModule::NearestToCrosshair(float range) const {
    float o[3], f[3];
    if (!CameraRay(o, f)) return nullptr;
    float fl = Len(f);
    if (fl < 1e-4f) return nullptr;
    Person const* best = nullptr;
    float bestAng = 8.f;
    for (auto const& p : m_roster) {
        if (p.local || !ApiLive(p.api)) continue;
        float head[3];
        if (!BonePos(p.api, Head, head)) {
            if (!PlayerPos(p.api, head)) continue;
            head[1] += 1.4f;
        }
        float to[3] = { head[0] - o[0], head[1] - o[1], head[2] - o[2] };
        float d = Len(to);
        if (d > range || d < 0.3f) continue;
        float c = (to[0] * f[0] + to[1] * f[1] + to[2] * f[2]) / (d * fl);
        c = (std::max)(-1.f, (std::min)(1.f, c));
        float ang = std::acos(c) * 57.2957795f;
        if (ang < bestAng) { bestAng = ang; best = &p; }
    }
    return best;
}

// ---------------------------------------------------------------- local detection
//
// NO RELAY. The grabber sends nothing: your client watches the hands and gestures VRChat already
// syncs to you, and moves you -- the only client allowed to move you anyway.
void PlayerGrabModule::LocalDetect(double now) {
    if (now < m_nextDetect && now >= m_nextDetect - 1.0) return;
    m_nextDetect = now + 0.1;                          // 10 Hz

    // Reach scales with your own size: a grab distance right for a human avatar is nothing on a
    // giant and grabs from across the room on a small one.
    float reach = 0.28f;
    float head[3], foot[3];
    if (BonePos(m_localApi, Head, head) && PlayerPos(m_localApi, foot)) {
        float h = head[1] - foot[1];
        if (h > 0.2f && h < 20.f) reach = (std::min)((std::max)(0.28f * (h / 1.6f), 0.12f), 1.2f);
    }

    float mine[std::size(kReachBones)][3];
    bool have[std::size(kReachBones)] = {};
    bool any = false;
    for (size_t b = 0; b < std::size(kReachBones); ++b) { have[b] = BonePos(m_localApi, kReachBones[b], mine[b]); any |= have[b]; }
    if (!any) return;
    float me[3];
    bool haveMe = PlayerPos(m_localApi, me);

    for (auto const& p : m_roster) {
        if (p.local || !ApiLive(p.api)) continue;
        float pos[3];
        if (haveMe && PlayerPos(p.api, pos) && Dist2(pos, me) > 6.f * 6.f) continue;    // cheap gate
        for (int k = 0; k < 2; ++k) {
            std::string hand = k == 0 ? "R" : "L";
            float hp[3];
            if (!BonePos(p.api, BoneFor(hand), hp)) continue;
            bool inReach = false;
            for (size_t b = 0; b < std::size(kReachBones) && !inReach; ++b)
                if (have[b] && Dist2(mine[b], hp) <= reach * reach) inReach = true;
            if (!inReach) continue;

            // ...and holding a fist. Proximity alone would mean anyone brushing past you takes you
            // with them; the gesture is what makes it deliberate.
            int g = GestureOf(p.api, hand);
            if (g < 0) {
                if (!m_saidNoGesture) {
                    m_saidNoGesture = true;
                    Log::Info(OBF("[PlayerGrab] cannot read remote hand gestures on this build -- local grab needs the "
                              "fist, so it stays off. Proximity alone is not used on purpose."));
                }
                continue;
            }
            if (g != 1) continue;                      // 1 = fist, VRChat's own gesture numbering
            BeginHeld(p, hand, "local");
            return;
        }
    }
}

// A player's hand gesture, off their avatar's humanoid animator: VRChat syncs GestureLeft /
// GestureRight to everyone. -1 when it cannot be read at all.
int PlayerGrabModule::GestureOf(void* api, std::string const& hand) {
    void* getInt = GetIntegerByName();
    if (!getInt || !api) return -1;
    double now = Engine::Time();
    Anim& a = m_anims[api];
    void* anim = a.animator.Get();
    if (!Unity::IsAlive(anim) || now - a.at > 2.0 || now < a.at) {
        a.at = now;
        anim = nullptr;
        void* go = Player::GameObjectOf(api);
        // Active animators only: TrueView keeps a sleeping copy of the avatar under the same player.
        if (Unity::IsAlive(go))
            for (void* c : Unity::ComponentsInChildren(go, OBF("UnityEngine.Animator"), false))
                if (Unity::IsAlive(c) && IsHuman(c)) { anim = c; break; }
        if (anim) a.animator.Set(anim); else a.animator.Reset();
    }
    if (!anim) return -1;
    void* name = GestureName(hand == "L");
    if (!name) return -1;
    void* args[1] = { name };
    void* r = Il2::Invoke(getInt, anim, args);
    if (!r || Il2::LastException()) return -1;
    return *reinterpret_cast<int*>(static_cast<char*>(r) + 0x10);
}

// ---------------------------------------------------------------- held side

void PlayerGrabModule::OnGrabRequest(std::string const& from, std::string const& hand) {
    if (!Enabled()) { Send(from, "nack", ""); return; }
    // Already in someone else's hand: no tug of war, the first one keeps you.
    if (!m_heldByUid.empty() && m_heldByUid != from) { Send(from, "nack", ""); return; }
    RefreshRoster(Engine::Time(), true);
    Person const* who = FindEntry(from);
    Log::Writef("Info", OBF("[PlayerGrab] grab request from %s: %s"), from.c_str(),
                who ? who->name.c_str() : "NOT in this instance");
    if (!who || who->local || !ApiLive(who->api)) { Send(from, "nack", ""); return; }
    BeginHeld(*who, hand, "relay");
    if (m_heldByUid == from) Send(from, "ack", hand);
    else Send(from, "nack", "");
}

// The one place the held state is armed, so the relay path and the local one cannot drift.
void PlayerGrabModule::BeginHeld(Person const& who, std::string const& hand, char const* how) {
    float h[3];
    if (!BonePos(who.api, BoneFor(hand), h) && !PlayerPos(who.api, h)) return;
    double now = Engine::Time();
    m_heldLocal = std::strcmp(how, "local") == 0;
    m_holderApi = who.api;
    m_heldByUid = who.userId;
    m_heldByName = who.name;
    m_heldHand = hand;
    m_startHand[0] = h[0]; m_startHand[1] = h[1]; m_startHand[2] = h[2];
    if (!PlayerPos(m_localApi, m_startMe)) { m_startMe[0] = m_startMe[1] = m_startMe[2] = 0.f; }
    for (int i = 0; i < 3; ++i) { m_p1[i] = m_p2[i] = m_startMe[i]; }
    m_dt1 = m_dt;
    m_lastHoldAt = now;
    m_handMissingSince = 0.0;
    m_inertiaUntil = 0.0;
    m_stateText = "held by " + who.name;
    Say(who.name + " grabbed you" + (m_allowEscape ? std::string(" -- move (WASD / stick) to break free") : std::string()));
    Haptic(m_localApi, false, 0.8f);
    Log::Writef("Info", OBF("[PlayerGrab] held by %s (%s, %s hand)."), who.name.c_str(), how, hand.c_str());
}

void PlayerGrabModule::HeldUpdate(double now) {
    if (!m_localApi || !ApiLive(m_holderApi)) { Say("Dropped -- " + m_heldByName + " left"); ReleaseSelf(true); return; }

    // A LOCAL hold has no relay heartbeat: the fist IS the heartbeat. While it stays closed the hold
    // is renewed; opening it lets go -- and throws you, with your last two frames of velocity.
    if (m_heldLocal) {
        int g = GestureOf(m_holderApi, m_heldHand);
        if (g == 1) m_lastHoldAt = now;
        else if (g >= 0) { OnReleased(); return; }
    }

    if (now - m_lastHoldAt > 4.5) { Say("Dropped -- lost contact with " + m_heldByName); ReleaseSelf(true); return; }
    if (m_allowEscape && WantsToEscape()) {
        if (!m_heldLocal) Send(m_heldByUid, "escaped", "");
        Say("You broke free");
        ReleaseSelf(false);
        return;
    }

    float hand[3];
    if (!BonePos(m_holderApi, BoneFor(m_heldHand), hand)) {
        if (m_handMissingSince == 0.0) m_handMissingSince = now;
        if (now - m_handMissingSince > 1.0) { Say("Dropped -- " + m_heldByName + " vanished"); ReleaseSelf(true); }
        return;
    }
    m_handMissingSince = 0.0;

    // Velocity-follow toward startPos + (handNow - handStart): VRChat's own SetVelocity, so the move
    // is yours and everyone sees it the way they see you walk.
    float dt = m_dt;
    float target[3] = { m_startMe[0] + (hand[0] - m_startHand[0]),
                        m_startMe[1] + (hand[1] - m_startHand[1]),
                        m_startMe[2] + (hand[2] - m_startHand[2]) };
    float pos[3];
    if (!PlayerPos(m_localApi, pos)) return;
    float v[3] = { (target[0] - pos[0]) / dt * m_follow, (target[1] - pos[1]) / dt * m_follow,
                   (target[2] - pos[2]) / dt * m_follow };
    ClampLen(v, 60.f);
    SetVelocity(m_localApi, v);
    for (int i = 0; i < 3; ++i) { m_p2[i] = m_p1[i]; m_p1[i] = target[i]; }
    m_dt1 = dt;
}

// Let go: thrown with the hand's last motion x ThrowForce.
void PlayerGrabModule::OnReleased() {
    float tv[3] = { (m_p1[0] - m_p2[0]) / (std::max)(0.001f, m_dt1) * m_throwForce,
                    (m_p1[1] - m_p2[1]) / (std::max)(0.001f, m_dt1) * m_throwForce,
                    (m_p1[2] - m_p2[2]) / (std::max)(0.001f, m_dt1) * m_throwForce };
    ClampLen(tv, 45.f);
    if (Len(tv) < 0.5f) tv[0] = tv[1] = tv[2] = 0.f;
    std::string who = m_heldByName;
    ReleaseSelf(false);
    if (!m_localApi) return;
    SetVelocity(m_localApi, tv);
    if (Len(tv) > 0.f && m_inertia > 0.f) {
        for (int i = 0; i < 3; ++i) m_inertiaVel[i] = tv[i];
        m_inertiaTotal = m_inertia;
        m_inertiaUntil = Engine::Time() + m_inertia;
    }
    char speed[32];
    std::snprintf(speed, sizeof speed, "%.1f", static_cast<double>(Len(tv)));
    Say(who + (Len(tv) > 0.f ? " threw you (" + std::string(speed) + " m/s)" : std::string(" let go")));
}

// Keep the horizontal momentum alive for a moment after the throw -- gravity still pulls down, and
// VRChat's ground friction would otherwise kill the flight the instant you touch it.
void PlayerGrabModule::InertiaUpdate(double now) {
    float k = static_cast<float>((m_inertiaUntil - now) / (std::max)(0.01f, m_inertiaTotal));
    k = (std::max)(0.f, (std::min)(1.f, k));
    float v[3];
    if (!GetVelocity(m_localApi, v)) return;
    v[0] = m_inertiaVel[0] * k;
    v[2] = m_inertiaVel[2] * k;
    SetVelocity(m_localApi, v);
}

void PlayerGrabModule::ReleaseSelf(bool zeroVelocity) {
    m_heldByUid.clear(); m_heldByName.clear(); m_heldHand.clear();
    m_holderApi = nullptr;
    m_heldLocal = false;
    if (m_stateText.rfind("held by", 0) == 0) m_stateText.clear();
    if (zeroVelocity && m_localApi) { float z[3] = { 0.f, 0.f, 0.f }; SetVelocity(m_localApi, z); }
}

bool PlayerGrabModule::WantsToEscape() {
    if (GameFocused() && (Key('W') || Key('A') || Key('S') || Key('D'))) return true;
    // VR: the left stick, straight from the controller (the legacy axes below are not fed by every
    // headset runtime). Zero on desktop.
    {
        float l[2];
        if (Player::VrStick(Player::Hand::Left, l) && (std::fabs(l[0]) > 0.3f || std::fabs(l[1]) > 0.3f)) return true;
    }
    // The stick, through the legacy input axes. Asked until the first time it throws (an input
    // system without these axes), then never again.
    static void* axis = Il2::FindMethod(OBF("UnityEngine.Input"), OBF("GetAxisRaw"), 1);
    static bool broken = false;
    if (!axis || broken) return false;
    static GcRef hName, vName;
    if (!hName) hName.Set(Il2::NewString("Horizontal"));
    if (!vName) vName.Set(Il2::NewString("Vertical"));
    for (GcRef* n : { &hName, &vName }) {
        void* s = n->Get();
        if (!s) return false;
        void* a[1] = { s };
        void* r = Il2::Invoke(axis, nullptr, a);
        if (Il2::LastException() || !r) { broken = true; return false; }
        if (std::fabs(*reinterpret_cast<float*>(static_cast<char*>(r) + 0x10)) > 0.7f) return true;
    }
    return false;
}

}
