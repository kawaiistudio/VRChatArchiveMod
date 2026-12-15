#include "hachimi.hpp"
#include "obf.hpp"
#include "audio.hpp"
#include "bridge.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "gcref.hpp"
#include "hooks.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "objects.hpp"
#include "orbit.hpp"
#include "panelskin.hpp"
#include "player.hpp"
#include "screenui.hpp"
#include "unity.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace VRCA {

namespace {
    // ---- THE SONG, decoded once (game thread) and never freed: the capture thread reads it. ----
    std::vector<float>  g_song;
    int                 g_songRate = 0;
    std::atomic<bool>   g_songReady{ false };

    // ---- What the game thread tells the capture thread. ----
    std::atomic<bool>      g_active{ false };
    std::atomic<void*>     g_localSpeaker{ nullptr };
    std::atomic<float>     g_voiceVol{ 0.55f };
    std::atomic<bool>      g_keepVoice{ true };
    std::atomic<double>    g_trackTime{ -1.0 };        // the local track's clock, and when it was read (QPC)
    std::atomic<long long> g_trackStamp{ 0 };
    std::atomic<bool>      g_resync{ false };

    // ---- What the capture thread measured (read back for the journal). ----
    std::atomic<int>       g_rate{ 0 };                // the mic's sample rate, measured and snapped
    std::atomic<bool>      g_rateLocked{ false };
    std::atomic<int>       g_frameLen{ 0 };
    std::atomic<int>       g_owner{ -1 };              // which of the two entry points carries the mic
    std::atomic<long long> g_calls[2]{};
    std::atomic<long long> g_lastCall[2]{};
    std::atomic<long long> g_flagOn{ 0 }, g_flagOff{ 0 }, g_injected{ 0 }, g_foreign{ 0 };

    // Capture thread only.
    double    g_cursor = 0.0;                          // in song samples
    long long g_mT0 = 0, g_mPrev = 0, g_mCount = 0;

    long long g_qpcFreq = 0;
    long long Qpc() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart; }

    Audio::Track& Track() { static Audio::Track t("VRCA_Hachimi"); return t; }

    // 16-bit PCM WAV (RCDATA HACHIMI_SONG) -> mono floats. Any channel count is folded to mono.
    bool LoadSong() {
        if (g_songReady.load(std::memory_order_acquire)) return true;
        static bool tried = false;
        if (tried) return false;
        tried = true;
        Ui::Bytes b = Ui::Resource("HACHIMI_SONG");
        auto const* p = b.data;
        if (!p || b.size < 44 || std::memcmp(p, "RIFF", 4) != 0 || std::memcmp(p + 8, "WAVE", 4) != 0) {
            Log::Warn(OBF("[Hachimi] the embedded song is missing or not a WAV -- nothing to play."));
            return false;
        }
        auto rd16 = [&](size_t o) { std::uint16_t v; std::memcpy(&v, p + o, 2); return v; };
        auto rd32 = [&](size_t o) { std::uint32_t v; std::memcpy(&v, p + o, 4); return v; };
        int fmt = 0, ch = 0, bits = 0, rate = 0;
        unsigned char const* pcm = nullptr;
        size_t pcmLen = 0, o = 12;
        while (o + 8 <= b.size) {
            std::uint32_t sz = rd32(o + 4);
            if (std::memcmp(p + o, "fmt ", 4) == 0 && sz >= 16 && o + 24 <= b.size) {
                fmt = rd16(o + 8); ch = rd16(o + 10); rate = static_cast<int>(rd32(o + 12)); bits = rd16(o + 22);
            } else if (std::memcmp(p + o, "data", 4) == 0) {
                pcm = p + o + 8;
                pcmLen = (std::min)(static_cast<size_t>(sz), b.size - (o + 8));
                break;
            }
            o += 8 + static_cast<size_t>(sz) + (sz & 1u);
        }
        if (fmt != 1 || bits != 16 || ch < 1 || rate <= 0 || !pcm) {
            Log::Writef("Warning", OBF("[Hachimi] the embedded song is not 16-bit PCM (fmt %d, %d bit, %d ch) -- nothing to play."),
                        fmt, bits, ch);
            return false;
        }
        size_t frames = pcmLen / (2u * static_cast<size_t>(ch));
        g_song.resize(frames);
        for (size_t i = 0; i < frames; ++i) {
            int sum = 0;
            for (int c = 0; c < ch; ++c) { std::int16_t s; std::memcpy(&s, pcm + (i * ch + c) * 2, 2); sum += s; }
            g_song[i] = static_cast<float>(sum) / (32768.f * static_cast<float>(ch));
        }
        g_songRate = rate;
        g_songReady.store(frames > 1, std::memory_order_release);
        Log::Writef("Info", OBF("[Hachimi] song decoded: %zu samples at %d Hz (%.1f s)."), frames, rate,
                    static_cast<double>(frames) / rate);
        return frames > 1;
    }

    // The nearest usual capture rate: the measurement only has to tell 16 k from 24 k from 48 k.
    int Snap(double r) {
        static int const kRates[] = { 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000 };
        int best = 48000;
        double bestErr = 1e9;
        for (int s : kRates) {
            double e = std::fabs(std::log(r / s));
            if (e < bestErr) { bestErr = e; best = s; }
        }
        return best;
    }

    // Samples delivered per second of QPC, over an unbroken run of frames (a pause of half a second
    // -- the mic muted -- starts the run again). Kept once three seconds agree.
    void Measure(int n, long long now) {
        if (g_rateLocked.load(std::memory_order_relaxed)) return;
        if (g_mT0 == 0 || now - g_mPrev > g_qpcFreq / 2) { g_mT0 = now; g_mPrev = now; g_mCount = 0; return; }
        g_mPrev = now;
        g_mCount += n;
        double el = static_cast<double>(now - g_mT0) / static_cast<double>(g_qpcFreq);
        if (el < 0.25) return;
        g_rate.store(Snap(static_cast<double>(g_mCount) / el), std::memory_order_relaxed);
        if (el >= 3.0) g_rateLocked.store(true, std::memory_order_relaxed);
    }

    // The song into one mic frame, resampled to the mic's rate, following the local track's clock.
    void Inject(float* d, int n, long long now) {
        int rate = g_rate.load(std::memory_order_relaxed);
        if (rate <= 0 || g_song.size() < 2 || g_songRate <= 0) return;
        double const len = static_cast<double>(g_song.size());
        double const step = static_cast<double>(g_songRate) / rate;

        double t = g_trackTime.load(std::memory_order_relaxed);
        long long st = g_trackStamp.load(std::memory_order_relaxed);
        bool resync = g_resync.exchange(false, std::memory_order_relaxed);
        if (t >= 0.0 && st > 0) {
            double expected = std::fmod((t + static_cast<double>(now - st) / static_cast<double>(g_qpcFreq)) * g_songRate, len);
            if (expected < 0.0) expected += len;
            double diff = g_cursor - expected;
            if (diff > len / 2) diff -= len; else if (diff < -len / 2) diff += len;
            if (resync || std::fabs(diff) > 0.3 * g_songRate) g_cursor = expected;
        } else if (resync) {
            g_cursor = 0.0;
        }

        float const vol = g_voiceVol.load(std::memory_order_relaxed);
        bool const keep = g_keepVoice.load(std::memory_order_relaxed);
        float const* song = g_song.data();
        size_t const last = g_song.size();
        double pos = g_cursor;
        for (int i = 0; i < n; ++i) {
            size_t i0 = static_cast<size_t>(pos);
            if (i0 >= last) { pos = 0.0; i0 = 0; }
            size_t i1 = i0 + 1 < last ? i0 + 1 : 0;
            float fr = static_cast<float>(pos - static_cast<double>(i0));
            float s = song[i0] + (song[i1] - song[i0]) * fr;
            float v = (keep ? d[i] : 0.f) + s * vol;
            d[i] = v > 1.f ? 1.f : (v < -1.f ? -1.f : v);
            pos += step;
            if (pos >= len) pos -= len;
        }
        g_cursor = pos;
    }

    // ON THE CAPTURE THREAD: no il2cpp, no allocation, no lock -- only the frame's floats.
    void OnFrame(int hook, void* self, void* arr, bool flag) {
        if (!self || !arr) return;
        // The original only queues the frame when this is 0 (the same test, same field).
        if (*reinterpret_cast<std::int32_t const*>(static_cast<char const*>(self) + 0x20) != 0) return;
        void* local = g_localSpeaker.load(std::memory_order_relaxed);
        if (!local || self != local) { g_foreign.fetch_add(1, std::memory_order_relaxed); return; }
        int n = *reinterpret_cast<std::int32_t const*>(static_cast<char const*>(arr) + 0x18);
        if (n <= 0 || n > 48000) return;
        long long now = Qpc();
        g_calls[hook].fetch_add(1, std::memory_order_relaxed);
        g_lastCall[hook].store(now, std::memory_order_relaxed);
        // One entry point carries the mic; the other is left alone (both would advance the song twice).
        // When the one we follow goes quiet for a second while the other sends, the other is the mic now.
        int owner = g_owner.load(std::memory_order_relaxed);
        if (owner < 0) { int none = -1; g_owner.compare_exchange_strong(none, hook); owner = g_owner.load(); }
        if (owner != hook) {
            if (now - g_lastCall[owner].load(std::memory_order_relaxed) <= g_qpcFreq) return;
            g_owner.store(hook);
            g_mT0 = 0;
        }
        (flag ? g_flagOn : g_flagOff).fetch_add(1, std::memory_order_relaxed);
        g_frameLen.store(n, std::memory_order_relaxed);
        Measure(n, now);
        if (!g_active.load(std::memory_order_acquire) || !g_songReady.load(std::memory_order_acquire)) return;
        Inject(reinterpret_cast<float*>(static_cast<char*>(arr) + 0x20), n, now);
        g_injected.fetch_add(1, std::memory_order_relaxed);
    }

    // USpeaker's two (float[] samples, ushort, bool) -> void entry points to the encoder channel.
    using FrameFn = void (*)(void* self, void* samples, std::uint16_t seq, bool flag, void* method);
    FrameFn g_orig[2]{};

    template <int I>
    void FrameDetour(void* self, void* samples, std::uint16_t seq, bool flag, void* method) {
        OnFrame(I, self, samples, flag);
        if (g_orig[I]) g_orig[I](self, samples, seq, flag, method);
    }

    char const* CN(void* k) { char const* n = k ? Il2::ClassName(k) : nullptr; return n ? n : ""; }

    // Found by SHAPE on the recovered USpeaker class, like VoiceMimic's sender: the instance methods
    // (Single[], UInt16, Boolean) -> Void. Exactly two on build 25686233 (checked live, 2026-10-10).
    bool InstallHooks() {
        static bool tried = false, ok = false;
        if (tried) return ok;
        tried = true;
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        g_qpcFreq = f.QuadPart > 0 ? f.QuadPart : 10000000;
        void* us = Il2::FindClass(OBF("USpeaker"));
        if (!us) { Log::Warn(OBF("[Hachimi] USpeaker class not recovered -- the song cannot go through your mic.")); return false; }
        void* found[2]{};
        int matches = 0;
        void* it = nullptr;
        while (void* m = Il2::NextMethod(us, &it)) {
            if (Il2::MethodIsStatic(m) || Il2::MethodParamCount(m) != 3) continue;
            if (std::strcmp(CN(Il2::MethodReturnClass(m)), "Void") != 0) continue;
            if (std::strcmp(CN(Il2::MethodParamClass(m, 0)), "Single[]") != 0) continue;
            if (std::strcmp(CN(Il2::MethodParamClass(m, 1)), "UInt16") != 0) continue;
            if (std::strcmp(CN(Il2::MethodParamClass(m, 2)), "Boolean") != 0) continue;
            if (matches < 2) found[matches] = m;
            ++matches;
        }
        if (matches != 2) {
            Log::Writef("Warning", OBF("[Hachimi] %d USpeaker method(s) look like the mic frame entry (want 2) -- the song stays local."), matches);
            return false;
        }
        void* code0 = Il2::MethodPointer(found[0]);
        void* code1 = Il2::MethodPointer(found[1]);
        bool h0 = code0 && Hooks::Create(code0, reinterpret_cast<void*>(&FrameDetour<0>), reinterpret_cast<void**>(&g_orig[0]));
        bool h1 = code1 && code1 != code0 &&
                  Hooks::Create(code1, reinterpret_cast<void*>(&FrameDetour<1>), reinterpret_cast<void**>(&g_orig[1]));
        ok = h0 || h1;
        Log::Writef(ok ? "Info" : "Warning", OBF("[Hachimi] mic frame entry hooks: %s / %s."),
                    h0 ? "installed" : "REFUSED", code1 == code0 ? "same code" : (h1 ? "installed" : "REFUSED"));
        return ok;
    }

    template <class T> T* Find() {
        for (Module* m : Engine::Modules())
            if (auto* t = dynamic_cast<T*>(m)) return t;
        return nullptr;
    }

    void* ApiOf(std::string const& uid) {
        for (void* api : Player::AllApis())
            if (api && !Player::IsLocal(api) && Player::UserId(api) == uid) return api;
        return nullptr;
    }

    GcRef g_speakerRef;
    void RefreshLocalSpeaker() {
        void* s = g_speakerRef.Get();
        if (!Unity::IsAlive(s)) {
            s = nullptr;
            void* go = Player::GameObjectOf(Player::LocalApi());
            if (Unity::IsAlive(go)) s = Unity::GetComponentInChildren(go, OBF("USpeaker"), true);
            if (!Unity::IsAlive(s)) s = nullptr;
            g_speakerRef.Set(s);
        }
        g_localSpeaker.store(s, std::memory_order_relaxed);
    }

    void PublishClock() {
        g_trackTime.store(static_cast<double>(Track().Time()), std::memory_order_relaxed);
        g_trackStamp.store(Qpc(), std::memory_order_relaxed);
    }

    void* OnChain0(void* obj, char const* name) {
        for (void* k = obj ? Il2::ClassOfObject(obj) : nullptr; k; k = Il2::ClassParent(k))
            if (void* m = Il2::FindMethodIn(k, name, 0)) return m;
        return nullptr;
    }

    // VRChat's OWN MIC SWITCH: the QuickMenu's MicButton (Window/MicButton, measured live 2026-10-09), fired
    // through its click event -- which, unlike Button.Press, also works with the menu closed. A Toggle there
    // is flipped instead. Whatever VRChat does on that click (mute state, HUD icon, the others' view) follows.
    bool PressMicButton(char const* why) {
        void* qm = Unity::Find("Canvas_QuickMenu(Clone)");
        if (!qm)
            if (void* ui = Unity::Find("UserInterface"))
                if (void* t = Unity::ChildByName(Unity::Transform(ui), "Canvas_QuickMenu(Clone)")) qm = Unity::GameObjectOf(t);
        void* mic = qm ? Unity::FindChild(Unity::Transform(qm), "CanvasGroup/Container/Window/MicButton") : nullptr;
        if (!mic) { Log::Writef("Warning", OBF("[Hachimi] mic button not found (%s) -- open the QuickMenu once."), why); return false; }
        void* go = Unity::GameObjectOf(mic);
        if (void* btn = Unity::GetComponentInChildren(go, OBF("UnityEngine.UI.Button"), true)) {
            void* get = OnChain0(btn, OBF("get_onClick"));
            void* ev = get ? Il2::Invoke(get, btn, nullptr) : nullptr;
            void* inv = ev ? OnChain0(ev, OBF("Invoke")) : nullptr;
            if (inv) {
                Il2::Invoke(inv, ev, nullptr);
                bool ok = !Il2::LastException();
                Log::Writef(ok ? "Info" : "Warning", OBF("[Hachimi] VRChat's mic button pressed (%s)%s."), why, ok ? "" : " -- it threw");
                return ok;
            }
        }
        if (void* tg = Unity::GetComponentInChildren(go, OBF("UnityEngine.UI.Toggle"), true)) {
            void* get = OnChain0(tg, OBF("get_isOn"));
            void* set = nullptr;
            for (void* k = Il2::ClassOfObject(tg); k && !set; k = Il2::ClassParent(k)) set = Il2::FindMethodIn(k, OBF("set_isOn"), 1);
            void* cur = get ? Il2::Invoke(get, tg, nullptr) : nullptr;
            if (cur && set) {
                bool flip = *(static_cast<unsigned char*>(cur) + 0x10) == 0;
                void* a[1] = { &flip };
                Il2::Invoke(set, tg, a);
                Log::Writef("Info", OBF("[Hachimi] VRChat's mic toggle flipped (%s)."), why);
                return true;
            }
        }
        Log::Writef("Warning", OBF("[Hachimi] the mic button has no click to fire (%s)."), why);
        return false;
    }
}

HachimiModule::HachimiModule()
    : Module("Hachimi Orbit", "orbit a player with their objects while Mambo & Hachimi plays for you and through your mic")
{
    Config::Float("Hachimi", "VoiceVolume", "the song's volume in your mic (0..1)", &m_voiceVolume, 0.f, 1.f);
    Config::Float("Hachimi", "LocalVolume", "the song's volume for you (0..1)", &m_localVolume, 0.f, 1.f);
    Config::Bool("Hachimi", "KeepMyVoice", "keep your own voice under the song in your mic", &m_keepVoice);
    Config::Bool("Hachimi", "Orbit", "orbit the player too", &m_orbit);
    Config::Bool("Hachimi", "Objects", "spin the world's objects around the player too", &m_objects);
    Config::Bool("Hachimi", "AutoUnmute", "unmute your mic when Hachimi starts (so the song goes out) and mute it "
                 "back when it stops", &m_autoUnmute);

    // The client's PLAYERS toggle and the QuickMenu card: the user id; the same id again (or none) stops.
    Actions::Register("hachimiOrbit", [](std::string const& v, void* u) {
        auto* m = static_cast<HachimiModule*>(u);
        if (v.empty()) m->Stop("stopped"); else m->Toggle(v);
    }, this);
    Actions::Register("hachimiOrbitStop", [](std::string const&, void* u) {
        static_cast<HachimiModule*>(u)->Stop("stopped");
    }, this);
    Actions::RegisterState([](std::string& out, void* u) {
        out += ",\"hachimiTarget\":" + Json::Str(static_cast<HachimiModule*>(u)->Target());
    }, this);
}

void HachimiModule::Toggle(std::string const& userId) {
    if (On(userId)) { Stop("stopped"); return; }
    if (!m_target.empty()) Stop("switched");
    Start(userId);
}

void HachimiModule::Start(std::string const& userId) {
    void* api = ApiOf(userId);
    if (!api) { ScreenUI::Toast("Hachimi Orbit: that player is not in this instance"); return; }
    m_name = Player::DisplayName(api);
    m_target = userId;
    m_startedAt = Engine::Time();
    m_nextCheck = 0.0;
    m_toldMic = false;
    m_reported = false;
    m_unmute = 0;
    SetEnabled(true);

    bool song = LoadSong();
    bool mic = song && InstallHooks();
    if (song) {
        if (void* clip = Audio::ClipFromResource("HACHIMI_SONG", "hachimi")) {
            Track().SetLoop(true);
            Track().Play(clip, m_localVolume);
        }
        RefreshLocalSpeaker();
        g_voiceVol.store(m_voiceVolume);
        g_keepVoice.store(m_keepVoice);
        PublishClock();
        g_injected.store(0);
        g_resync.store(true);
        g_active.store(mic, std::memory_order_release);
    }

    if (m_orbit)
        if (auto* o = Find<OrbitModule>(); !(o && o->CurrentMode() == OrbitModule::Mode::Orbit && o->Target() == userId))
            Actions::Dispatch("orbit", userId);
    // THE ELEVATOR WINS THE OBJECTS. Both can run together (owner 2026-10-11: "activer elevator et
    // hachimi en meme temps ... la priorité des objets revient a elevator"), so if the elevator is
    // already holding them we leave them to it and keep the rest of Hachimi -- the song through your
    // mic, and you orbiting them.
    m_objectsToElevator = ElevatorHasObjects();
    if (m_objects && !m_objectsToElevator)
        if (auto* r = Find<ObjectOrbitModule>(); !(r && r->Enabled() && r->Target() == userId))
            Actions::Dispatch("objectOrbit", userId);

    Log::Writef("Info", OBF("[Hachimi] on '%s' (%s): song %s, mic %s, orbit %s, objects %s."), m_name.c_str(), userId.c_str(),
                song ? "playing" : "MISSING", mic ? "hooked" : "local only", m_orbit ? "on" : "off", m_objects ? "on" : "off");
    ScreenUI::Toast("Hachimi Orbit: " + m_name + (mic ? "" : " (song for you only)"));
}

// The elevator is gathering the world's objects, so they are not ours to spin.
bool HachimiModule::ElevatorHasObjects() const {
    auto* e = Find<ElevatorModule>();
    return e && e->Enabled();
}

void HachimiModule::Stop(char const* why) {
    g_active.store(false, std::memory_order_release);
    if (m_target.empty()) { SetEnabled(false); return; }
    std::string target = m_target;
    m_target.clear();
    Track().Stop();
    // muted back if we were the ones who unmuted you
    if (m_unmute == 2 || m_unmute == 1) PressMicButton("Hachimi stopped: muted again");
    m_unmute = 0;
    if (auto* o = Find<OrbitModule>(); o && o->CurrentMode() == OrbitModule::Mode::Orbit && o->Target() == target)
        Actions::Dispatch("orbitStop", "");
    if (auto* r = Find<ObjectOrbitModule>(); r && r->Enabled() && r->Target() == target)
        Actions::Dispatch("objectOrbitStop", "");
    Log::Writef("Info", OBF("[Hachimi] off '%s' (%s); %lld mic frame(s) carried the song."), m_name.c_str(), why,
                g_injected.load());
    ScreenUI::Toast("Hachimi Orbit stopped");
    SetEnabled(false);
}

void HachimiModule::OnDisable() {
    if (!m_target.empty()) Stop("module off");
    g_active.store(false, std::memory_order_release);
}

void HachimiModule::OnUpdate() {
    if (m_target.empty()) { SetEnabled(false); return; }
    // The capture thread follows this clock every frame; the rest twice a second.
    PublishClock();
    double now = Engine::Time();
    if (now < m_nextCheck && now >= m_nextCheck - 2.0) return;
    m_nextCheck = now + 0.5;

    if (!ApiOf(m_target)) { Stop("they left"); return; }

    // Hand the objects over, either way, while we are running: switch the elevator on and they leave
    // our orbit for its platform; switch it off and they come back to us. The song and your own orbit
    // never stop for this.
    if (m_objects) {
        bool elevator = ElevatorHasObjects();
        auto* r = Find<ObjectOrbitModule>();
        bool ours = r && r->Enabled() && r->Target() == m_target;
        if (elevator && ours) {
            Actions::Dispatch("objectOrbitStop", "");
            Log::Info(OBF("[Hachimi] the elevator has the objects now -- the song and the orbit carry on."));
        } else if (!elevator && !ours) {
            Actions::Dispatch("objectOrbit", m_target);
            if (m_objectsToElevator) Log::Info(OBF("[Hachimi] the elevator let the objects go -- they orbit again."));
        }
        m_objectsToElevator = elevator;
    }

    RefreshLocalSpeaker();
    g_voiceVol.store(m_voiceVolume);
    g_keepVoice.store(m_keepVoice);
    Track().SetVolume(m_localVolume);
    if (!Track().IsPlaying())                    // a world change or anything else that stopped it
        if (void* clip = Audio::ClipFromResource("HACHIMI_SONG", "hachimi")) {
            Track().SetLoop(true);
            Track().Play(clip, m_localVolume);
            g_resync.store(true);
        }

    double on = now - m_startedAt;
    if (!g_active.load()) return;
    // AUTO-UNMUTE: nothing sent 1.5 s in -> VRChat's mic button; frames 2 s later -> it was the mute (you stay
    // unmuted until the stop); still nothing -> put back as it was (push-to-talk, another cause).
    if (m_autoUnmute && g_localSpeaker.load()) {
        if (m_unmute == 0 && on > 1.5 && g_injected.load() == 0) {
            if (PressMicButton("Hachimi: unmuting so the song goes out")) { m_unmute = 1; m_unmuteAt = now; }
            else m_unmute = 3;
        } else if (m_unmute == 1 && now - m_unmuteAt > 2.0) {
            if (g_injected.load() > 0) {
                m_unmute = 2;
                ScreenUI::Toast("Hachimi Orbit: mic unmuted so they hear the song (muted again when it stops)");
                Log::Info(OBF("[Hachimi] the mic was muted -- unmuted for the song; muted again at the stop."));
            } else {
                PressMicButton("Hachimi: no frames after unmuting -- put back");
                m_unmute = 3;
                Log::Info(OBF("[Hachimi] still no mic frame after pressing the mic button -- not a mute (push-to-talk?); put back."));
            }
        }
    }
    if (!m_toldMic && on > 4.0 && g_injected.load() == 0 && m_unmute != 1) {
        m_toldMic = true;
        ScreenUI::Toast("Hachimi Orbit: your mic is not sending -- unmute it so they hear the song");
        Log::Writef("Info", OBF("[Hachimi] no mic frame carried the song after 4 s (speaker %s, frames seen %lld/%lld, other speakers %lld)."),
                    g_localSpeaker.load() ? "found" : "NOT FOUND", g_calls[0].load(), g_calls[1].load(), g_foreign.load());
    }
    if (!m_reported && on > 6.0 && g_injected.load() > 0) {
        m_reported = true;
        Log::Writef("Info", OBF("[Hachimi] mic: %d Hz%s, %d-sample frames, flag on/off %lld/%lld, entry calls %lld/%lld (following %d), %lld frame(s) sent with the song."),
                    g_rate.load(), g_rateLocked.load() ? " (measured)" : " (measuring)", g_frameLen.load(),
                    g_flagOn.load(), g_flagOff.load(), g_calls[0].load(), g_calls[1].load(), g_owner.load(),
                    g_injected.load());
    }
}

}
