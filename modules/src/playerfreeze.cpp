#include "playerfreeze.hpp"
#include "obf.hpp"
#include "config.hpp"
#include "engine.hpp"
#include "gcref.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "photon.hpp"
#include "player.hpp"
#include "screenui.hpp"
#include "unity.hpp"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace VRCA {

namespace {
    struct Frozen {
        std::string uid, name;
        int    actor = -1;
        GcRef  api, root, animator;
        float  speed = 1.f;            // the Animator's own speed, given back on release
        float  pos[3]{};
        float  rot[4]{ 0.f, 0.f, 0.f, 1.f };
    };
    std::vector<Frozen> g_frozen;
    std::vector<std::string> g_muted;          // Force Mic Off, by user id (the actor is looked up again)
    PlayerFreezeModule* g_self = nullptr;
    double g_nextCheck = 0.0;

    bool GetRot(void* tr, float q[4]) {
        static void* get = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("get_rotation"), 0);
        void* boxed = (tr && get) ? Il2::Invoke(get, tr, nullptr) : nullptr;
        if (!boxed) return false;
        std::memcpy(q, static_cast<char*>(boxed) + 0x10, 16);
        return true;
    }
    void SetRot(void* tr, float const q[4]) {
        static void* set = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_rotation"), 1);
        if (!tr || !set) return;
        float v[4] = { q[0], q[1], q[2], q[3] };
        void* a[1] = { v };
        Il2::Invoke(set, tr, a);
    }
    float GetSpeed(void* animator) {
        static void* get = Il2::FindMethod(OBF("UnityEngine.Animator"), OBF("get_speed"), 0);
        void* boxed = (animator && get) ? Il2::Invoke(get, animator, nullptr) : nullptr;
        return boxed ? *reinterpret_cast<float*>(static_cast<char*>(boxed) + 0x10) : 1.f;
    }
    void SetSpeed(void* animator, float v) {
        static void* set = Il2::FindMethod(OBF("UnityEngine.Animator"), OBF("set_speed"), 1);
        if (!animator || !set) return;
        void* a[1] = { &v };
        Il2::Invoke(set, animator, a);
    }

    // The avatar's Animator (ForwardDirection/Avatar), or the first one under the player.
    void* AnimatorOf(void* rootTr) {
        if (!rootTr) return nullptr;
        if (void* av = Unity::FindChild(rootTr, "ForwardDirection/Avatar"))
            if (void* a = Unity::GetComponent(Unity::GameObjectOf(av), OBF("UnityEngine.Animator"))) return a;
        return Unity::GetComponentInChildren(Unity::GameObjectOf(rootTr), OBF("UnityEngine.Animator"));
    }

    void* ApiOf(std::string const& uid) {
        for (void* api : Player::AllApis())
            if (api && !Player::IsLocal(api) && Player::UserId(api) == uid) return api;
        return nullptr;
    }

    // The Photon detour's list: the actors whose events are dropped.
    void PublishActors() {
        std::vector<int> actors;
        if (g_self && g_self->m_dropNetwork)
            for (auto const& f : g_frozen) if (f.actor > 0) actors.push_back(f.actor);
        Photon::SetFrozenActors(actors.data(), static_cast<int>(actors.size()));
    }

    // The muted players' current actor numbers (a rejoin gives a new one) to the Photon detour.
    void PublishMuted() {
        std::vector<int> actors;
        for (auto const& uid : g_muted)
            if (void* api = ApiOf(uid)) { int a = Player::Id(api); if (a > 0) actors.push_back(a); }
        Photon::SetVoiceMutedActors(actors.data(), static_cast<int>(actors.size()));
    }

    void Release(Frozen& f, char const* why) {
        if (void* anim = f.animator.Get(); Unity::IsAlive(anim)) SetSpeed(anim, f.speed > 0.f ? f.speed : 1.f);
        Log::Writef("Info", OBF("[PlayerFreeze] %s released (%s)."), f.name.c_str(), why);
    }
}

PlayerFreezeModule::PlayerFreezeModule()
    : Module("Player Freeze", "freeze a player on your screen only: their movement, voice and animation stop for you")
{
    g_self = this;
    Config::Bool("PlayerFreeze", "DropNetwork",
                 "drop everything a frozen player sends you (movement, voice, avatar parameters)", &m_dropNetwork);
    Config::Bool("PlayerFreeze", "PauseAnimator", "pause a frozen player's avatar animation", &m_pauseAnimator);
    m_enabled = true;      // nothing runs until someone is frozen
}

bool PlayerFreezeModule::IsFrozen(std::string const& userId) {
    if (userId.empty()) return false;
    for (auto const& f : g_frozen) if (f.uid == userId) return true;
    return false;
}

void PlayerFreezeModule::Toggle(std::string const& userId) {
    if (userId.empty()) return;
    for (size_t i = 0; i < g_frozen.size(); ++i)
        if (g_frozen[i].uid == userId) {
            std::string name = g_frozen[i].name;
            Release(g_frozen[i], "card");
            g_frozen.erase(g_frozen.begin() + static_cast<long long>(i));
            PublishActors();
            ScreenUI::Toast("Unfrozen: " + name);
            return;
        }
    if (g_self && !g_self->Enabled()) g_self->SetEnabled(true);
    void* api = ApiOf(userId);
    if (!api) { ScreenUI::Toast("Freeze: that player is not in this instance"); return; }
    void* go = Player::GameObjectOf(api);
    void* tr = go ? Unity::Transform(go) : nullptr;
    if (!tr) { ScreenUI::Toast("Freeze: player not found"); return; }

    Frozen f;
    f.uid = userId;
    f.name = Player::DisplayName(api);
    f.actor = Player::Id(api);
    f.api.Set(api);
    f.root.Set(tr);
    Unity::GetPosition(tr, f.pos);
    GetRot(tr, f.rot);
    if (void* anim = AnimatorOf(tr)) {
        f.animator.Set(anim);
        f.speed = GetSpeed(anim);
        if (g_self && g_self->m_pauseAnimator) SetSpeed(anim, 0.f);
    }
    g_frozen.push_back(std::move(f));
    PublishActors();
    Frozen const& b = g_frozen.back();
    Log::Writef("Info", OBF("[PlayerFreeze] %s frozen (actor %d) at %.2f %.2f %.2f."), b.name.c_str(), b.actor,
                static_cast<double>(b.pos[0]), static_cast<double>(b.pos[1]), static_cast<double>(b.pos[2]));
    ScreenUI::Toast("Frozen: " + b.name + " (only on your screen)");
}

bool PlayerFreezeModule::IsVoiceMuted(std::string const& userId) {
    return !userId.empty() && std::find(g_muted.begin(), g_muted.end(), userId) != g_muted.end();
}

void PlayerFreezeModule::ToggleVoiceMute(std::string const& userId) {
    if (userId.empty()) return;
    void* api = ApiOf(userId);
    std::string name = api ? Player::DisplayName(api) : std::string("Player");
    auto it = std::find(g_muted.begin(), g_muted.end(), userId);
    if (it != g_muted.end()) {
        g_muted.erase(it);
        PublishMuted();
        ScreenUI::Toast(name + "'s voice is back");
        Log::Writef("Info", OBF("[PlayerFreeze] %s unmuted on this client."), name.c_str());
        return;
    }
    if (!api) { ScreenUI::Toast("Mic off: that player is not in this instance"); return; }
    if (g_self && !g_self->Enabled()) g_self->SetEnabled(true);
    g_muted.push_back(userId);
    PublishMuted();
    ScreenUI::Toast(name + " muted on your side");
    Log::Writef("Info", OBF("[PlayerFreeze] %s muted on this client (actor %d)."), name.c_str(), Player::Id(api));
}

void PlayerFreezeModule::OnUpdate() {
    if (g_frozen.empty() && g_muted.empty()) return;
    double now = Engine::Time();
    if (now < g_nextCheck && now >= g_nextCheck - 2.0) return;
    g_nextCheck = now + 0.5;
    if (!g_muted.empty()) PublishMuted();       // a muted player who rejoins keeps being muted
    if (g_frozen.empty()) return;
    // A player who left (or a world change) is released; a new avatar gets its Animator paused too.
    bool changed = false;
    for (size_t i = g_frozen.size(); i-- > 0;) {
        Frozen& f = g_frozen[i];
        void* api = f.api.Get();
        void* tr = f.root.Get();
        if (!Unity::IsAlive(tr) || !api || ApiOf(f.uid) != api) {
            Release(f, "left");
            g_frozen.erase(g_frozen.begin() + static_cast<long long>(i));
            changed = true;
            continue;
        }
        if (m_pauseAnimator) {
            void* anim = AnimatorOf(tr);
            if (anim && anim != f.animator.Get()) { f.animator.Set(anim); f.speed = GetSpeed(anim); }
        }
    }
    if (changed) PublishActors();
    static bool dropWas = true;
    if (dropWas != m_dropNetwork) { dropWas = m_dropNetwork; PublishActors(); }
}

// After VRChat has moved and animated them: back where they stood, the animation held.
void PlayerFreezeModule::OnLateUpdate() {
    for (auto& f : g_frozen) {
        void* tr = f.root.Get();
        if (!Unity::IsAlive(tr)) continue;
        Unity::SetPosition(tr, f.pos);
        SetRot(tr, f.rot);
        if (m_pauseAnimator)
            if (void* anim = f.animator.Get(); Unity::IsAlive(anim) && GetSpeed(anim) != 0.f) SetSpeed(anim, 0.f);
    }
}

void PlayerFreezeModule::OnDisable() {
    for (auto& f : g_frozen) Release(f, "module off");
    g_frozen.clear();
    Photon::SetFrozenActors(nullptr, 0);
    g_muted.clear();
    Photon::SetVoiceMutedActors(nullptr, 0);
}

}
