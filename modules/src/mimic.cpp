#include "mimic.hpp"
#include "obf.hpp"
#include "bridge.hpp"
#include "engine.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "player.hpp"
#include "screenui.hpp"
#include "unity.hpp"

#include <cstring>
#include <string>
#include <unordered_map>

namespace VRCA {

namespace {
    // UnityEngine.HumanBodyBones, 0..54. The order is part of Unity's API and does not move, so
    // the index IS the shared vocabulary that lets a pose cross between two different avatars.
    constexpr int kBoneCount = 55;

    // Left/right partner of each humanoid bone. Everything on the centre line maps to itself.
    //
    // THE FINGERS ARE NOT INTERLEAVED. Unity alternates left/right only up to the jaw (23); from
    // 24 the whole LEFT hand comes first (24..38) and the whole RIGHT hand after it (39..53), so
    // a partner there is fifteen apart, not one. The previous table kept pairing neighbours all
    // the way up, which mirrored LeftThumbProximal onto LeftThumbIntermediate -- the mirrored pose
    // had the body right and both hands wrong.
    constexpr int kMirror[kBoneCount] = {
         0,  2,  1,  4,  3,  6,  5,  7,  8,  9, 10, 12, 11, 14, 13, 16, 15, 18, 17, 20,
        19, 22, 21, 23,
        39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53,      // left hand  -> right
        24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38,      // right hand -> left
        54
    };

    void* BoneOf(void* animator, int bone) {
        static void* getBone = Il2::FindMethod(OBF("UnityEngine.Animator"), OBF("GetBoneTransform"), 1);
        if (!animator || !getBone) return nullptr;
        int b = bone;
        void* a[1] = { &b };
        void* t = Il2::Invoke(getBone, animator, a);
        return Unity::IsAlive(t) ? t : nullptr;
    }

    bool IsHuman(void* animator) {
        static void* m = Il2::FindMethod(OBF("UnityEngine.Animator"), OBF("get_isHuman"), 0);
        if (!animator || !m) return false;
        void* r = Il2::Invoke(m, animator, nullptr);
        return r && *reinterpret_cast<unsigned char*>(static_cast<char*>(r) + 0x10) != 0;
    }

    bool GetLocalRot(void* tr, float out4[4]) {
        static void* m = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("get_localRotation"), 0);
        if (!tr || !m) return false;
        void* b = Il2::Invoke(m, tr, nullptr);
        if (!b) return false;
        auto const* f = reinterpret_cast<float const*>(static_cast<char*>(b) + 0x10);
        out4[0] = f[0]; out4[1] = f[1]; out4[2] = f[2]; out4[3] = f[3];
        return true;
    }
    void SetLocalRot(void* tr, float const in4[4]) {
        static void* m = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localRotation"), 1);
        if (!tr || !m) return;
        float v[4] = { in4[0], in4[1], in4[2], in4[3] };
        void* a[1] = { v };
        Il2::Invoke(m, tr, a);
    }

    // THE HUMANOID ANIMATOR UNDER A PLAYER. VRChat instantiates the avatar under the player
    // (ForwardDirection/Avatar) and STRIPS VRCAvatarDescriptor at runtime -- that component exists
    // only in the editor. Finding the avatar by it returned null for everyone, which is why Mimic
    // reported "humanoid rig missing" for both sides. The rig is found by its own humanoid Animator
    // instead: the one component that is actually there and is exactly what the pose copy needs.
    void* HumanAnimatorUnder(void* playerGo) {
        if (!Unity::IsAlive(playerGo)) return nullptr;
        for (void* a : Unity::ComponentsInChildren(playerGo, OBF("UnityEngine.Animator"), true))
            if (Unity::IsAlive(a) && IsHuman(a)) return a;
        return nullptr;
    }

    // The GameObject that carries that Animator -- the avatar root, where the IK components also sit.
    void* AvatarRootUnder(void* playerGo) {
        void* a = HumanAnimatorUnder(playerGo);
        return a ? Unity::GameObjectOf(a) : nullptr;
    }

    void* AnimatorOf(void* api) {
        return HumanAnimatorUnder(Player::GameObjectOf(api));
    }
}

MimicModule::MimicModule()
    : Module("Mimic", "wear another player's pose, bone by bone")
{
    Actions::Register("mimic", [](std::string const& v, void* u) {
        static_cast<MimicModule*>(u)->Start(v, static_cast<MimicModule*>(u)->m_mirror);
    }, this);
    // MIRROR IS INDEPENDENT (3.9.611, owner: "jpeux pas activer les deux toggle en meme temps car rn c pas
    // le cas"): the client's two cards drive one Mimic module, so flipping one card off used to kill the
    // other. The mirror toggle now layers on top of the pose: it keeps the pose running, flipping the bones
    // left-to-right (or not). Target same as the mimic action's: with the pose off, mirror on just arms it
    // for the next pose. The app's "mimicMirror" state follows the switch, not the target.
    Actions::Register("mimicMirror", [](std::string const& v, void* u) {
        auto* m = static_cast<MimicModule*>(u);
        if (v == "on" || v == "true" || v == "1")       m->m_mirror = true;
        else if (v == "off" || v == "false" || v == "0") m->m_mirror = false;
        else if (v.empty() || v == "toggle")             m->m_mirror = !m->m_mirror;
        else { m->Start(v, m->m_mirror); return; }       // kept for callers that pass a user id
        Log::Writef("Info", OBF("[Mimic] mirror %s."), m->m_mirror ? "ON" : "OFF");
    }, this);
    Actions::Register("mimicStop", [](std::string const&, void* u) {
        static_cast<MimicModule*>(u)->SetEnabled(false);
    }, this);

    // WHAT THE CLIENT SHOWS: the PLAYERS page marks the row whose user id equals mimicTarget, so
    // the id goes out, and only while the copy is actually running.
    Actions::RegisterState([](std::string& out, void* u) {
        auto* m = static_cast<MimicModule*>(u);
        bool on = m->Enabled() && !m->m_target.empty();
        out += ",\"mimicTarget\":" + Json::Str(on ? m->m_target : std::string());
        out += ",\"mimicMirror\":" + Json::Bool(m->m_mirror);
    }, this);
}

void MimicModule::Start(std::string const& userId, bool mirror) {
    if (userId.empty()) { ScreenUI::Toast("Mimic: no player selected"); return; }

    // The same target again is a stop, which is how the client's button behaves. Mirror is read as a mode
    // of the pose, not a second target: starting the same target with the mirror toggle flipped is NOT a
    // stop any more (3.9.611), so the two switches can be on at once.
    if (Enabled() && m_target == userId) { SetEnabled(false); return; }

    m_target = userId;
    m_mirror = mirror;
    m_localAnim = m_targetAnim = nullptr;
    m_nextResolve = 0.0;
    m_reported = false;
    SetEnabled(true);
    Log::Writef("Info", OBF("[Mimic] posing from '%s'%s."), userId.c_str(), mirror ? " (mirror)" : "");
    ScreenUI::Toast(mirror ? "Mirror mimic" : "Mimic");
}

void MimicModule::Stop() { SetEnabled(false); }

// Every copy of each humanoid bone under the local player: same name AND same parent name as the
// real bone, and not the real bone itself. That is exactly what VRChat's mirror clone and shadow
// clone are -- duplicates of the armature -- and the parent check keeps an accessory that happens
// to be called "Head" out of it.
void MimicModule::FindCopies(void* localAnim) {
    m_copies.clear();
    m_copies.resize(kBoneCount);
    m_copiesFor = localAnim;
    void* playerGo = Player::GameObjectOf(Player::LocalApi());
    if (!localAnim || !Unity::IsAlive(playerGo)) return;

    std::unordered_map<std::string, std::vector<void*>> byName;
    for (void* t : Unity::ComponentsInChildren(playerGo, OBF("UnityEngine.Transform"), true))
        if (Unity::IsAlive(t)) byName[Unity::Name(t)].push_back(t);

    int bones = 0, copies = 0;
    std::string where;
    for (int b = 1; b < kBoneCount; ++b) {
        void* real = BoneOf(localAnim, b);
        if (!real) continue;
        std::string n = Unity::Name(real);
        auto it = byName.find(n);
        if (it == byName.end() || it->second.size() < 2) continue;
        std::string parent = Unity::Name(Unity::Parent(real));
        for (void* c : it->second) {
            if (c == real || Unity::Name(Unity::Parent(c)) != parent) continue;
            m_copies[b].emplace_back(c);
            ++copies;
            if (where.empty()) {
                // The clone's own root, for the journal: the highest ancestor below the player.
                void* top = c;
                for (int g = 0; g < 64; ++g) {
                    void* up = Unity::Parent(top);
                    if (!up || Unity::GameObjectOf(up) == playerGo) break;
                    top = up;
                }
                where = Unity::Name(top);
            }
        }
        if (!m_copies[b].empty()) ++bones;
    }
    Log::Writef("Info", OBF("[Mimic] mirror/shadow copies: %d bone(s), %d copy transform(s)%s%s."), bones, copies,
                where.empty() ? "" : " under '", where.empty() ? "" : (where + "'").c_str());
}

void* MimicModule::LocalAnimator() {
    if (Unity::IsAlive(m_localAnim)) return m_localAnim;
    m_localAnim = AnimatorOf(Player::LocalApi());
    return m_localAnim;
}

void* MimicModule::TargetAnimator() {
    if (Unity::IsAlive(m_targetAnim)) return m_targetAnim;
    for (auto const& p : Player::All())
        if (!p.isLocal && p.userId == m_target) { m_targetAnim = AnimatorOf(p.api); break; }
    return m_targetAnim;
}

// VRChat serialises the local pose from its own IK output, so an IK that keeps solving overwrites
// the copy before the send and nobody else sees it. Everything switched off is remembered, and
// put back exactly -- an avatar left with its IK disabled is a broken avatar for the session.
void MimicModule::SetIk(bool on) {
    if (on) {
        for (void* c : m_ikOff)
            if (Unity::IsAlive(c)) Unity::SetBehaviourEnabled(c, true);
        m_ikOff.clear();
        return;
    }
    void* root = AvatarRootUnder(Player::GameObjectOf(Player::LocalApi()));
    if (!Unity::IsAlive(root)) return;
    for (char const* type : { OBF("RootMotion.FinalIK.VRIK"), OBF("RootMotion.FinalIK.IKSolver"),
                              OBF("RootMotion.FinalIK.FullBodyBipedIK") }) {
        for (void* c : Unity::ComponentsInChildren(root, type, true)) {
            if (!Unity::IsAlive(c) || !Unity::BehaviourEnabled(c)) continue;
            Unity::SetBehaviourEnabled(c, false);
            m_ikOff.push_back(c);
        }
    }
    if (!m_ikOff.empty())
        Log::Writef("Info", OBF("[Mimic] %zu IK component(s) switched off so others see the pose."),
                    m_ikOff.size());
}

void MimicModule::OnDisable() {
    SetIk(true);
    m_copies.clear();
    m_copiesFor = nullptr;
    m_nextCopyScan = 0.0;
    m_target.clear();
    m_localAnim = m_targetAnim = nullptr;
    m_copied = 0;
    Log::Info(OBF("[Mimic] stopped."));
}

void MimicModule::OnLateUpdate() {
    if (m_target.empty()) { SetEnabled(false); return; }

    // Re-resolved on a slow tick: an avatar change rebuilds both rigs, and a stale Animator is a
    // pointer into freed memory rather than a missing pose.
    double now = Engine::Time();
    if (now >= m_nextResolve) {
        m_nextResolve = now + 1.0;
        if (!Unity::IsAlive(m_localAnim))  m_localAnim  = nullptr;
        if (!Unity::IsAlive(m_targetAnim)) m_targetAnim = nullptr;
        if (m_ikOff.empty()) SetIk(false);     // a fresh avatar brings its IK back enabled
    }
    // The clones are rebuilt with the avatar; looked for again on a slow tick while none is known
    // (VRChat makes the mirror clone a little after the avatar itself).
    if (void* mine = LocalAnimator()) {
        bool none = true;
        for (auto const& v : m_copies) if (!v.empty()) { none = false; break; }
        if (mine != m_copiesFor || (none && now >= m_nextCopyScan)) {
            m_nextCopyScan = now + 5.0;
            FindCopies(mine);
        }
    }

    // KEEP THEM PAUSED. VRChat switches its own IK back on by itself -- calibration, sitting in a
    // station, an avatar reset -- and one component flipped back on silently undoes the copy for
    // everyone else while our own view still looks right. Cheap: a handful of booleans a frame.
    for (void* c : m_ikOff) {
        if (!Unity::IsAlive(c) || !Unity::BehaviourEnabled(c)) continue;
        Unity::SetBehaviourEnabled(c, false);
        if (!m_ikRelogged) {
            m_ikRelogged = true;
            Log::Info(OBF("[Mimic] VRChat re-enabled an IK component; paused it again."));
        }
    }

    void* mine  = LocalAnimator();
    void* their = TargetAnimator();
    if (!mine || !their) {
        if (!m_reported) {
            m_reported = true;
            Log::Writef("Warning", OBF("[Mimic] humanoid rig missing (you=%s, target=%s) -- waiting."),
                        mine ? "ok" : "missing", their ? "ok" : "missing");
        }
        return;
    }
    if (m_reported) { m_reported = false; Log::Info(OBF("[Mimic] both rigs are here, copying.")); }

    int copied = 0;
    // 0 is Hips: skipped, it carries the root pose and copying it would move us to them. The
    // upper bound is the full count -- the old `- 1` dropped UpperChest (54), the one bone that
    // carries most of a leaning torso.
    for (int b = 1; b < kBoneCount; ++b) {
        void* src = BoneOf(their, m_mirror ? kMirror[b] : b);
        void* dst = BoneOf(mine, b);
        if (!src || !dst) continue;
        float q[4];
        if (!GetLocalRot(src, q)) continue;
        if (m_mirror) { q[1] = -q[1]; q[2] = -q[2]; }   // flip about the sagittal plane
        SetLocalRot(dst, q);
        if (b < static_cast<int>(m_copies.size()))
            for (auto& c : m_copies[b])
                if (void* t = c.Get(); Unity::IsAlive(t)) SetLocalRot(t, q);   // what your mirror shows
        ++copied;
    }
    if (copied != m_copied) {
        m_copied = copied;
        Log::Writef("Info", OBF("[Mimic] %d bone(s) copied."), copied);
    }
}

}
