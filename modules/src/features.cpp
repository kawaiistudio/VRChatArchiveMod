#include "features.hpp"
#include "flymath.hpp"
#include "obf.hpp"
#include "config.hpp"
#include "bridge.hpp"
#include "engine.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "screenui.hpp"
#include "unity.hpp"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <string>
#include <utility>
#include <unordered_map>

namespace VRCA {

// ================================================================================ MOVEMENT
namespace { MovementModule* g_movement = nullptr; }

void MovementModule::ReleaseAll() {
    if (!g_movement) return;
    g_movement->m_walkOn = g_movement->m_runOn = g_movement->m_jumpOn = false;
}

MovementModule::MovementModule()
    : Module("Movement", "walk, run, strafe and jump -- per channel, the world keeps the rest")
{
    g_movement = this;
    Config::Bool ("Movement", "Walk",        "hold the walk and strafe speed", &m_walkOn);
    // Ranges up to 100 (owner's ask): the sliders go that far, and a value the settings registry clamps
    // lower would silently not be what the slider says.
    Config::Float("Movement", "WalkSpeed",   "walk speed",  &m_walk,   0.f, 100.f);
    Config::Float("Movement", "StrafeSpeed", "strafe speed",  &m_strafe, 0.f, 100.f);
    Config::Bool ("Movement", "Run",         "hold the run speed",              &m_runOn);
    Config::Float("Movement", "RunSpeed",    "run speed",  &m_run,    0.f, 100.f);
    Config::Bool ("Movement", "Jump",        "hold the jump impulse",               &m_jumpOn);
    Config::Float("Movement", "JumpImpulse", "jump impulse -- 0 hands control back to the world",
                  &m_jump, 0.f, 100.f);

    // THE CLIENT'S FORCE JUMP SWITCH. It sends no value, and this used to read an empty value as
    // "on, at 8" -- so the switch could turn force jump on but never off again. Now: "" / "toggle"
    // flips it, "on" / "off" set it, and a number above 1 (what older clients sent) is the impulse.
    Actions::Register("forceJump", [](std::string const& v, void* u) {
        auto* m = static_cast<MovementModule*>(u);
        bool on = m->Enabled() && m->m_jumpOn;
        bool want;
        if (v.empty() || v == "toggle")                  want = !on;
        else if (v == "on" || v == "true" || v == "1")   want = true;
        else if (v == "off" || v == "false" || v == "0") want = false;
        else {
            float f = static_cast<float>(atof(v.c_str()));
            if (f > 0.f) m->m_jump = (std::min)(f, 100.f);
            want = true;
        }
        if (want) {
            if (m->m_jump <= 0.f) m->m_jump = 5.f;
            m->m_jumpOn = true;
            m->SetEnabled(true);
        } else {
            m->m_jumpOn = false;      // the next pass hands the world's own impulse back
        }
        Log::Writef("Info", OBF("[Movement] force jump %s (impulse %.1f)"),
                    want ? "ON" : "OFF", static_cast<double>(m->m_jump));
    }, this);

    // THE IMPULSE ITSELF, from the client's slider or typed value. The number only: on or off stays
    // as it is, so the height can be chosen before force jump is switched on. 0 hands jumping back
    // to the world, as the settings entry always said.
    Actions::Register("forceJumpValue", [](std::string const& v, void* u) {
        auto* m = static_cast<MovementModule*>(u);
        float f = static_cast<float>(atof(v.c_str()));
        if (!(f >= 0.f)) return;                       // NaN or garbage: ignored
        m->m_jump = (std::min)(f, 100.f);
        Log::Writef("Info", OBF("[Movement] force jump: impulse %.1f%s"), static_cast<double>(m->m_jump),
                    (m->Enabled() && m->m_jumpOn) ? " (applied)" : " (kept until force jump is on)");
    }, this);

    // CUSTOM MOVEMENT -- the client's master switch (it replaced "Force Jump"): your jump height, walk
    // and run speed, together. "" / "toggle" flips it, "on" / "off" set it. A channel whose value is 0
    // keeps the world's own, so one switch never freezes you in place. Flight speed is Fly's and
    // applies whenever you fly.
    Actions::Register("customMovement", [](std::string const& v, void* u) {
        auto* m = static_cast<MovementModule*>(u);
        bool on = m->Enabled() && (m->m_jumpOn || m->m_walkOn || m->m_runOn);
        bool want = (v.empty() || v == "toggle") ? !on : (v == "on" || v == "true" || v == "1");
        m->m_jumpOn = m->m_walkOn = m->m_runOn = want;
        if (want) m->SetEnabled(true);
        Log::Writef("Info", OBF("[Movement] custom movement %s (jump %.1f, walk %.1f, run %.1f)"),
                    want ? "ON" : "OFF", static_cast<double>(m->m_jump),
                    static_cast<double>(m->m_walk), static_cast<double>(m->m_run));
    }, this);

    Actions::RegisterState([](std::string& out, void* u) {
        auto* m = static_cast<MovementModule*>(u);
        bool on = m->Enabled() && m->m_jumpOn;
        out += ",\"customMovement\":" + Json::Bool(m->Enabled() && (m->m_jumpOn || m->m_walkOn || m->m_runOn));
        out += ",\"forceJump\":" + Json::Bool(on);
        out += ",\"forceJumpValue\":" + Json::Num(m->m_jump);
        // What the WORLD gives: read live while force jump is off, the captured value while it is on
        // (the live one is then our own).
        float world = m->m_origJump;
        if (!on) if (void* api = Player::LocalApi()) world = Player::GetJumpImpulse(api);
        out += ",\"worldJump\":" + Json::Num(world);
    }, this);
}

void MovementModule::Capture(void* api) {
    m_origWalk   = Player::GetWalkSpeed(api);
    m_origStrafe = Player::GetStrafeSpeed(api);
    m_origRun    = Player::GetRunSpeed(api);
    m_origJump   = Player::GetJumpImpulse(api);
    m_captured   = true;
}

void MovementModule::OnUpdate() {
    double now = Engine::Time();
    // Ten times a second -- unless the world writes a channel back between passes, then every frame.
    bool fighting = m_fightWalk || m_fightRun || m_fightJump;
    if (!fighting && now < m_nextApply) return;
    m_nextApply = now + 0.1;

    // Fly parks locomotion at zero on purpose, so that it does not play strafe walks mid-air.
    for (Module* m : Engine::Modules())
        if (m->Name() == "Fly" && m->Enabled()) return;

    // Nothing on and nothing left to undo: not one il2cpp call.
    if (m_captured && !m_walkOn && !m_runOn && !m_jumpOn && !m_wasWalk && !m_wasRun && !m_wasJump)
        return;

    void* api = Player::LocalApi();
    if (!api) return;             // transient around a respawn -- NOT a reason to re-capture

    // A NEW PLAYER OBJECT -- a world change or a rejoin (owner, 2026-10-21: "quand tu desactive custom
    // jump on peux plus jump"). The world's values used to be captured ONCE per session, in the scene the
    // game started in, where VRChat's stock jump is 0: switching Custom Jump off in the next world wrote
    // that 0 back and took jumping away. The new object carries the new world's own values -- learned
    // again, and nothing of ours is on it to undo.
    if (api != m_api) {
        m_api = api;
        m_captured = false;
        m_wasWalk = m_wasRun = m_wasJump = false;
        m_wroteWalk = m_wroteRun = m_wroteJump = -1.f;
        m_fightWalk = m_fightRun = m_fightJump = false;
    }
    if (!m_captured) Capture(api);

    // A channel at 0 is "the world's own": the master switch must never leave you unable to walk.
    bool walk = m_walkOn && m_walk > 0.01f;
    bool run  = m_runOn  && m_run  > 0.01f;
    bool jump = m_jumpOn && m_jump > 0.f;

    // THE MOMENT A CHANNEL IS TAKEN OVER, what is live is the world's own -- the value switching it off
    // gives back. Read here, not at session start: the world may have set it any time since.
    if (walk && !m_wasWalk) { m_origWalk = Player::GetWalkSpeed(api); m_origStrafe = Player::GetStrafeSpeed(api); }
    if (run  && !m_wasRun)  m_origRun  = Player::GetRunSpeed(api);
    if (jump && !m_wasJump) m_origJump = Player::GetJumpImpulse(api);

    // READ BACK WHAT WE WROTE LAST PASS (owner, 2026-10-06: run speed did nothing in game). If it is
    // not there any more, something -- the world's Udon, VRChat's locomotion -- put its own value back
    // in between: that channel is held every frame from now on, and the journal says so once.
    //
    // EVERY write-back is also the world's newest own value, so it is what switching off hands back. This
    // used to stop reading after the first one: on a world change VRChat's stock reset (jump 0) came first
    // and the world's own settings script (jump 3) a moment later -- only the 0 was ever seen.
    auto check = [&](bool active, bool was, float wrote, float (*get)(void*), bool& fight, float& orig,
                     char const* what) -> bool {
        if (!active || !was || wrote < 0.f) return false;
        float got = get(api);
        if (std::fabs(got - wrote) <= 0.01f) return false;
        if (std::fabs(got - orig) > 0.01f) {
            orig = got;
            Log::Writef("Info", OBF("[Movement] %s: the world's own value is now %.1f (given back when the switch goes off)."),
                        what, static_cast<double>(got));
        }
        if (!fight) {
            fight = true;
            Log::Writef("Info", OBF("[Movement] %s: the world writes it back (%.1f instead of %.1f) -- held every frame now."),
                        what, static_cast<double>(got), static_cast<double>(wrote));
        }
        return true;
    };
    if (check(walk, m_wasWalk, m_wroteWalk, &Player::GetWalkSpeed, m_fightWalk, m_origWalk, "walk speed"))
        m_origStrafe = Player::GetStrafeSpeed(api);       // the world sets both together
    check(run,  m_wasRun,  m_wroteRun,  &Player::GetRunSpeed,    m_fightRun,  m_origRun,  "run speed");
    check(jump, m_wasJump, m_wroteJump, &Player::GetJumpImpulse, m_fightJump, m_origJump, "jump impulse");

    // One line per new value, with what VRChat reads back right after the write -- evidence that the
    // setter took, for the channel that is reported as doing nothing.
    if (run && std::fabs(m_run - m_wroteRun) > 0.01f) {
        Player::SetRunSpeed(api, m_run);
        Log::Writef("Info", OBF("[Movement] run speed %.1f applied (VRChat reads %.1f; on desktop it is the speed while Shift is held)."),
                    static_cast<double>(m_run), static_cast<double>(Player::GetRunSpeed(api)));
    }

    if (walk) {
        Player::SetWalkSpeed(api, m_walk);
        Player::SetStrafeSpeed(api, m_strafe > 0.01f ? m_strafe : m_walk);
    } else if (m_wasWalk) {       // the one frame the switch went off: undo our override, then stop
        Player::SetWalkSpeed(api, m_origWalk);
        Player::SetStrafeSpeed(api, m_origStrafe);
    }

    if (run)            Player::SetRunSpeed(api, m_run);
    else if (m_wasRun)  Player::SetRunSpeed(api, m_origRun);

    if (jump)            Player::SetJumpImpulse(api, m_jump);
    else if (m_wasJump)  Player::SetJumpImpulse(api, m_origJump);

    m_wasWalk = walk;
    m_wasRun  = run;
    m_wasJump = jump;
    m_wroteWalk = walk ? m_walk : -1.f;
    m_wroteRun  = run  ? m_run  : -1.f;
    m_wroteJump = jump ? m_jump : -1.f;
    if (!walk) m_fightWalk = false;           // a channel let go stops being held every frame
    if (!run)  m_fightRun  = false;
    if (!jump) m_fightJump = false;
}

void MovementModule::OnDisable() {
    // Back to the WORLD's values, not to VRChat's stock numbers: writing 2/4/3 here would overwrite
    // a low-gravity world's own locomotion and leave it broken for the rest of the session.
    if (!m_captured) return;
    if (void* api = Player::LocalApi()) {
        if (m_wasWalk) { Player::SetWalkSpeed(api, m_origWalk); Player::SetStrafeSpeed(api, m_origStrafe); }
        if (m_wasRun)  Player::SetRunSpeed(api, m_origRun);
        if (m_wasJump) Player::SetJumpImpulse(api, m_origJump);
    }
    m_wasWalk = m_wasRun = m_wasJump = false;
}

// ================================================================================ FLY
namespace {
    // The camera's forward/right, so flying goes where the player is looking rather than along
    // world axes. Falls back to world axes when the camera cannot be read.
    bool CameraAxes(Player::Vec3& fwd, Player::Vec3& right) {
        static void* mainCam = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_main"), 0);
        static void* getTr   = Il2::FindMethod(OBF("UnityEngine.Component"), OBF("get_transform"), 0);
        static void* getFwd  = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("get_forward"), 0);
        static void* getRt   = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("get_right"), 0);
        if (!mainCam || !getTr || !getFwd || !getRt) return false;
        void* cam = Il2::Invoke(mainCam, nullptr, nullptr);
        if (!cam) return false;
        void* tr = Il2::Invoke(getTr, cam, nullptr);
        if (!tr) return false;
        void* f = Il2::Invoke(getFwd, tr, nullptr);
        void* r = Il2::Invoke(getRt, tr, nullptr);
        if (!f || !r) return false;
        auto const* ff = reinterpret_cast<float const*>(static_cast<char*>(f) + 0x10);
        auto const* rr = reinterpret_cast<float const*>(static_cast<char*>(r) + 0x10);
        fwd   = { ff[0], ff[1], ff[2] };
        right = { rr[0], rr[1], rr[2] };
        return true;
    }

    bool Key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
}

FlyModule::FlyModule()
    : Module("Fly", "free flight: WASD camera, E up, Q down, Shift for fast, Ctrl+F -- "
                    "VR: left stick flies where you look, right stick up/down climbs, sideways turns, trigger for fast")
{
    Config::Float("Fly", "Speed",      "flight speed",            &m_speed,      0.5f, 100.f);
    Config::Float("Fly", "BoostSpeed", "speed with Shift (VR: with the trigger)", &m_boostSpeed, 0.5f, 300.f);
    Config::Bool ("Fly", "Noclip",     "pass through geometry while flying", &m_noclip);
    Config::Bool ("Fly", "VrLevel",    "VR: level flight like a drone -- the left stick moves flat, only the right stick "
                                       "climbs (off, the default: the left stick flies where your head points)", &m_vrLevel);

    // NOT "ghost": that is the network serializer (see GhostModule), and wiring it here left the
    // real feature unreachable. Fly has no client action of its own yet -- it is the QuickMenu
    // card and Ctrl+F.
}

void FlyModule::OnEnable() {
    // Anchor on the spot we are standing on, so switching fly on floats instead of dropping.
    if (void* root = Player::LocalRoot()) {
        Unity::GetPosition(root, m_hold);
        m_hasHold = true;
    }
    // Park the locomotion speeds. VRChat's animator reads them, and left alone it plays strafe
    // walk/run while we fly, which twists the spine and pushes the collar into the camera.
    if (void* api = Player::LocalApi()) {
        m_savedWalk   = Player::GetWalkSpeed(api);
        m_savedStrafe = Player::GetStrafeSpeed(api);
        m_savedRun    = Player::GetRunSpeed(api);
        Player::SetWalkSpeed(api, 0.f);
        Player::SetStrafeSpeed(api, 0.f);
        Player::SetRunSpeed(api, 0.f);
        m_speedsSuppressed = true;
    }
    if (m_noclip) SetNoclip(true);
    m_vrCheckArm = true;            // a flight in a headset says once what VRChat itself does to the position
    m_vrHasLast = false;
    m_vrCheckUntil = 0.0;
    m_lastTick = 0.0;
    Log::Info(OBF("[Fly] ON"));
}

void FlyModule::OnDisable() {
    m_hasHold = false;
    if (m_speedsSuppressed) {
        m_speedsSuppressed = false;
        if (void* api = Player::LocalApi()) {
            // A zero here would leave the player unable to walk, so fall back to VRChat's defaults
            // if what we captured was already zero (fly switched on twice in a row).
            Player::SetWalkSpeed(api,   m_savedWalk   > 0.1f ? m_savedWalk   : 2.f);
            Player::SetStrafeSpeed(api, m_savedStrafe > 0.1f ? m_savedStrafe : 2.f);
            Player::SetRunSpeed(api,    m_savedRun    > 0.1f ? m_savedRun    : 4.f);
        }
    }
    if (m_gravityHeld) {            // VR: the player's own gravity, as it was
        m_gravityHeld = false;
        if (void* api = Player::LocalApi()) Player::SetGravityStrength(api, m_savedGravity);
    }
    SetNoclip(false);   // leaving fly must bring collision back
    Log::Info(OBF("[Fly] OFF"));
}

void FlyModule::OnUpdate() {
    void* api  = Player::LocalApi();
    void* root = Player::LocalRoot();
    if (!api || !root) return;

    const bool vr = Player::LocalInVR();
    Player::ZeroVelocity(api);          // gravity integrates velocity: keep it at zero

    // VR: THE PLAYER'S OWN GRAVITY IS HELD AT 0 (3.9.653). On desktop the spot is re-asserted every frame and
    // that is all the float needs. In a headset the floor position cannot be re-asserted (see below), so nothing
    // may pull down in the first place. Put back when Fly goes off, or when the headset comes off.
    if (vr) {
        if (!m_gravityHeld) {
            m_savedGravity = Player::GetGravityStrength(api);
            if (m_savedGravity <= 0.001f) m_savedGravity = 1.f;   // a zero would be "restored" as zero
            m_gravityHeld = true;
        }
        if (Player::GetGravityStrength(api) > 0.001f) Player::SetGravityStrength(api, 0.f);   // a world or an avatar load writes it back
    } else if (m_gravityHeld) {
        m_gravityHeld = false;
        Player::SetGravityStrength(api, m_savedGravity);
    }

    float cur[3]{};
    const bool haveCur = Unity::GetPosition(root, cur);
    double now = Engine::Time();

    // A TELEPORT WHILE FLYING IS KEPT (owner, 2026-10-09: "le click tp devra marcher en fly"). Click TP,
    // a respawn or a world teleporter moves the root; the hold below put it straight back where Fly
    // last left it, so a teleport while flying did nothing. A jump of more than half a metre from the
    // held spot that Fly did not make is someone else's move: the hold follows it. (VR holds only the
    // altitude, so only a change of height counts there. Said at most every 2 s: a world that respawns
    // you in a loop wrote the line 70 times in 8 s, journal of 2026-11-08.)
    if (m_hasHold && haveCur) {
        float jx = vr ? 0.f : cur[0] - m_hold[0], jy = cur[1] - m_hold[1], jz = vr ? 0.f : cur[2] - m_hold[2];
        if (jx * jx + jy * jy + jz * jz > 0.25f) {
            m_hold[0] = cur[0]; m_hold[1] = cur[1]; m_hold[2] = cur[2];
            if (now - m_lastTeleportSaid > 2.0) {
                m_lastTeleportSaid = now;
                Log::Info(OBF("[Fly] teleported while flying -- holding the new spot."));
            }
        }
    }

    // Hold the animator's locomotion at zero -- a world or an avatar load writes the speeds back.
    if (m_speedsSuppressed &&
        (Player::GetWalkSpeed(api) > 0.01f || Player::GetStrafeSpeed(api) > 0.01f ||
         Player::GetRunSpeed(api)  > 0.01f)) {
        Player::SetWalkSpeed(api, 0.f);
        Player::SetStrafeSpeed(api, 0.f);
        Player::SetRunSpeed(api, 0.f);
    }

    Player::Vec3 fwd{ 0, 0, 1 }, right{ 1, 0, 0 };
    CameraAxes(fwd, right);

    float dx = 0, dy = 0, dz = 0;
    auto add = [&](Player::Vec3 const& v, float sc) { dx += v.x * sc; dy += v.y * sc; dz += v.z * sc; };
    if (Key('W')) add(fwd,    1.f);
    if (Key('S')) add(fwd,   -1.f);
    if (Key('D')) add(right,  1.f);
    if (Key('A')) add(right, -1.f);
    if (Key('E')) dy += 1.f;
    if (Key('Q')) dy -= 1.f;

    // VR: THE HEAD LEADS, THE TWO STICKS DO THE REST (3.9.653, owner: "ca devrait etre link a la tete comme les
    // gogoloco ... utilise les deux joysticks pour le haut, bas, gauche, droite, rotation").
    // The sticks are read the way VRChat reads them: its own SteamVR actions (Move = the walking stick,
    // Rotate = the turning stick), which follow any controller and any rebinding -- Unity's XR devices
    // stay as a second reading (the larger deflection wins), for a runtime where the actions are idle.
    //   left stick   forward / back along where the HEAD points -- look up and push, you climb; look down, you
    //                dive (VrLevel on: the heading flattened, a drone); left / right slides you sideways, always
    //                level, so a tilted head never slides you up or down;
    //   right stick  up / down is altitude, straight up and down whatever you look at -- only when the stick is
    //                pushed MORE up/down than sideways: sideways is VRChat's own turn, a turn is never perfectly
    //                horizontal (the journal: a full turn read -0.98 / 0.20), and that 0.20 used to climb;
    //   trigger      fast (either hand).
    // Each stick has a round dead zone and the rest of its travel is the whole range: no step at the edge.
    // Walking is parked while flying (speeds at 0), so the same stick never walks and flies at once.
    // On desktop nothing answers: all of this reads zero and the keys above stay in charge.
    bool vrBoost = false;
    if (vr) {
        constexpr float kDead = 0.15f;                   // a resting stick never reads exactly 0
        constexpr float kClimbDead = 0.25f;
        auto bigger = [](float const a[2], float const b[2], float out[2]) {
            bool firstWins = a[0] * a[0] + a[1] * a[1] >= b[0] * b[0] + b[1] * b[1];
            out[0] = firstWins ? a[0] : b[0];
            out[1] = firstWins ? a[1] : b[1];
        };
        float sm[2]{}, sr[2]{}, st[2]{}, xm[2]{}, xr[2]{}, move[2], turn[2];
        Player::VrActionAxis(Player::VrAction::Move, sm);
        Player::VrActionAxis(Player::VrAction::Rotate, sr);
        Player::VrActionAxis(Player::VrAction::Trigger, st);
        Player::VrStick(Player::Hand::Left, xm);
        Player::VrStick(Player::Hand::Right, xr);
        bigger(sm, xm, move);
        bigger(sr, xr, turn);

        // the arithmetic is FlyMath's (include/flymath.hpp), where it is run against the journal's own readings
        float mv[2], d[3];
        FlyMath::Stick(move, kDead, mv);
        float climb = FlyMath::Climb(turn, kClimbDead);
        float const hf[3] = { fwd.x, fwd.y, fwd.z }, hr[3] = { right.x, right.y, right.z };
        FlyMath::Direction(mv, climb, hf, hr, m_vrLevel, d);
        dx += d[0]; dy += d[1]; dz += d[2];
        const bool stickMoves = mv[0] != 0.f || mv[1] != 0.f;
        vrBoost = st[0] > 0.5f ||
                  Player::VrAxis(Player::Hand::Left, "Trigger") > 0.5f ||
                  Player::VrAxis(Player::Hand::Right, "Trigger") > 0.5f;

        static bool said = false;
        if (!said && (stickMoves || climb != 0.f)) {
            said = true;
            Log::Writef("Info", OBF("[Fly] VR sticks answer: move %.2f/%.2f (SteamVR %.2f/%.2f, XR %.2f/%.2f), climb %.2f -- %s."),
                        static_cast<double>(move[0]), static_cast<double>(move[1]), static_cast<double>(sm[0]),
                        static_cast<double>(sm[1]), static_cast<double>(xm[0]), static_cast<double>(xm[1]),
                        static_cast<double>(climb), m_vrLevel ? "level flight" : "flying where the head points");
        }
    }

    float dt = (m_lastTick > 0.0) ? static_cast<float>(now - m_lastTick) : 0.016f;
    if (dt > 0.1f) dt = 0.1f;           // a hitch must not fling us across the map
    m_lastTick = now;

    float len = std::sqrt(dx * dx + dy * dy + dz * dz);
    float step = 0.f;
    if (len > 0.001f) {
        // analog in VR: half a stick is half the speed (len is already the stick magnitude there)
        float mag = len > 1.f ? 1.f : len;
        step = ((Key(VK_SHIFT) || vrBoost) ? m_boostSpeed : m_speed) * dt * mag / len;
    }

    if (vr) {
        // VR: ONLY THE ALTITUDE IS HELD (3.9.653). VRChat keeps the player under the head -- every step you take in
        // your room, every turn about the head moves the root -- and re-asserting the spot each frame, as the
        // desktop branch does, undid that every frame: in a headset that is the fight the owner called horrible.
        // So the floor position is read as VRChat left it and the sticks add to it; the height is ours.
        if (!haveCur) return;
        if (!m_hasHold) { m_hold[0] = cur[0]; m_hold[1] = cur[1]; m_hold[2] = cur[2]; m_hasHold = true; }

        // the first 5 s of a flight: what VRChat itself did between two frames, said once in the journal
        if (m_vrCheckArm) { m_vrCheckArm = false; m_vrCheckUntil = now + 5.0; m_vrMaxSide = m_vrMaxDrop = 0.f; }
        if (m_vrCheckUntil > 0.0) {
            if (m_vrHasLast) {
                float ex = cur[0] - m_vrLast[0], ey = cur[1] - m_vrLast[1], ez = cur[2] - m_vrLast[2];
                float side = std::sqrt(ex * ex + ez * ez);
                if (side > m_vrMaxSide) m_vrMaxSide = side;
                if (std::fabs(ey) > m_vrMaxDrop) m_vrMaxDrop = std::fabs(ey);
            }
            if (now >= m_vrCheckUntil) {
                m_vrCheckUntil = 0.0;
                Log::Writef("Info", OBF("[Fly] VR, first 5 s: between two frames VRChat itself moved you up to %.1f cm sideways (your steps "
                                        "and turns: followed, never undone) and %.1f mm in height (your gravity held at 0: %s)."),
                            static_cast<double>(m_vrMaxSide * 100.f), static_cast<double>(m_vrMaxDrop * 1000.f),
                            Player::GetGravityStrength(api) <= 0.001f ? "yes" : "NO");
            }
        }

        float const dir[3] = { dx, dy, dz };
        float p[3];
        // nothing to add and nothing sank: the transform is not touched at all
        if (FlyMath::VrStep(cur, m_hold[1], dir, step, len > 0.001f, p)) Unity::SetPosition(root, p);
        m_hold[0] = p[0]; m_hold[1] = p[1]; m_hold[2] = p[2];
        m_vrLast[0] = p[0]; m_vrLast[1] = p[1]; m_vrLast[2] = p[2];
        m_vrHasLast = true;
    } else if (len > 0.001f) {
        float p[3];
        if (Unity::GetPosition(root, p)) {
            p[0] += dx * step; p[1] += dy * step; p[2] += dz * step;
            Unity::SetPosition(root, p);
            m_hold[0] = p[0]; m_hold[1] = p[1]; m_hold[2] = p[2];
            m_hasHold = true;
        }
    } else if (m_hasHold) {
        // Nothing held: put us back where we were, so no external force can drift us down.
        Unity::SetPosition(root, m_hold);
    } else {
        Unity::GetPosition(root, m_hold);
        m_hasHold = true;
    }

    if (m_noclipOn) ReassertNoclip();
}

// NOCLIP -- the local player's solid colliders, switched off and REMEMBERED.
//
// CharacterController derives from Collider, so one scan covers the capsule and the controller.
// Triggers are left alone: they are world interaction zones, not collision.
void FlyModule::SetNoclip(bool on) {
    if (on == m_noclipOn) return;

    if (!on) {
        int restored = 0;
        for (auto const& h : m_disabled) {
            if (!Unity::IsAlive(h.collider)) continue;
            Unity::SetBehaviourEnabled(h.collider, h.wasEnabled);
            ++restored;
        }
        m_disabled.clear();
        m_noclipOn = false;
        if (restored) Log::Writef("Info", OBF("[Fly] noclip OFF -- %d collider(s) restored."), restored);
        return;
    }

    void* root = Player::LocalRoot();
    if (!root) return;
    m_disabled.clear();
    for (void* c : Unity::ComponentsInChildren(Unity::GameObjectOf(root), OBF("UnityEngine.Collider"), true)) {
        if (!Unity::IsAlive(c) || Unity::ColliderIsTrigger(c)) continue;
        m_disabled.push_back({ c, Unity::BehaviourEnabled(c) });
        Unity::SetBehaviourEnabled(c, false);
    }
    m_noclipOn = true;
    Log::Writef(m_disabled.empty() ? "Warning" : "Info",
                m_disabled.empty() ? "[Fly] noclip ON -- NO collider found, it will do nothing."
                                   : "[Fly] noclip ON -- %d collider(s) disabled.",
                static_cast<int>(m_disabled.size()));
}

// VRChat re-enables the player's colliders on avatar load and on locomotion resets, so the state
// has to be re-asserted. A dead entry means the rig was rebuilt: rescan, but put the survivors
// back FIRST -- the ledger is the only record of what we switched off, and dropping it while they
// are still disabled would leave the player walking through walls with noclip supposedly off.
void FlyModule::ReassertNoclip() {
    bool stale = m_disabled.empty();
    for (auto const& h : m_disabled) {
        if (!Unity::IsAlive(h.collider)) { stale = true; break; }
        if (Unity::BehaviourEnabled(h.collider)) Unity::SetBehaviourEnabled(h.collider, false);
    }
    if (!stale) return;

    for (auto const& h : m_disabled)
        if (Unity::IsAlive(h.collider)) Unity::SetBehaviourEnabled(h.collider, h.wasEnabled);
    m_disabled.clear();
    m_noclipOn = false;
    SetNoclip(true);
}

// =============================================================================== GRAVITY

GravityModule::GravityModule()
    : Module("Gravity", "cut your gravity (and, optionally, the world objects')")
{
    Config::Bool("Gravity", "Player", "cut YOUR gravity -- only you float", &m_playerOff);
    Config::Bool("Gravity", "World",
                 "cut the world objects' gravity ON YOUR SIDE -- may break elevators and puzzles",
                 &m_worldOff);
}

void GravityModule::OnDisable() {
    if (m_playerApplied) {
        if (void* api = Player::LocalApi()) {
            Player::SetGravityStrength(api, m_originalPlayer);
            m_playerApplied = false;
        }
        // If the api was not there, the flag STAYS set: OnUpdate retries until the restore lands.
    }
    if (m_worldApplied) {
        static void* setG = Il2::FindMethod(OBF("UnityEngine.Physics"), OBF("set_gravity"), 1);
        if (setG) {
            float v[3] = { m_originalWorld[0], m_originalWorld[1], m_originalWorld[2] };
            void* a[1] = { v };
            Il2::Invoke(setG, nullptr, a);
        }
        m_worldApplied = false;
    }
}

void GravityModule::OnUpdate() {
    void* api = Player::LocalApi();

    if (m_playerOff) {
        if (api && !m_playerApplied) {
            m_originalPlayer = Player::GetGravityStrength(api);
            // A world already at zero would otherwise be "restored" to zero later.
            if (m_originalPlayer <= 0.001f) m_originalPlayer = 1.f;
            Player::SetGravityStrength(api, 0.f);
            m_playerApplied = true;
            Log::Info(OBF("[Gravity] your gravity is cut -- nobody else sees you float."));
        }
    } else if (m_playerApplied && api) {
        Player::SetGravityStrength(api, m_originalPlayer);
        m_playerApplied = false;
        Log::Info(OBF("[Gravity] your gravity is restored."));
    }

    static void* getG = Il2::FindMethod(OBF("UnityEngine.Physics"), OBF("get_gravity"), 0);
    static void* setG = Il2::FindMethod(OBF("UnityEngine.Physics"), OBF("set_gravity"), 1);
    if (!getG || !setG) return;

    if (m_worldOff && !m_worldApplied) {
        void* boxed = Il2::Invoke(getG, nullptr, nullptr);
        if (boxed) {
            auto const* f = reinterpret_cast<float const*>(static_cast<char*>(boxed) + 0x10);
            m_originalWorld[0] = f[0]; m_originalWorld[1] = f[1]; m_originalWorld[2] = f[2];
        }
        float z[3] = { 0, 0, 0 };
        void* a[1] = { z };
        Il2::Invoke(setG, nullptr, a);
        m_worldApplied = true;
        Log::Warn(OBF("[Gravity] WORLD gravity cut on your side -- elevators and puzzles may break."));
    } else if (!m_worldOff && m_worldApplied) {
        float v[3] = { m_originalWorld[0], m_originalWorld[1], m_originalWorld[2] };
        void* a[1] = { v };
        Il2::Invoke(setG, nullptr, a);
        m_worldApplied = false;
        Log::Info(OBF("[Gravity] world gravity restored."));
    }
}

// ================================================================================ SELF HIDE
SelfHideModule::SelfHideModule()
    : Module("Self Hide", "your avatar is no longer drawn, heard or simulated on YOUR screen; others still see it") {}

namespace {
    void SetForceOff(void* renderer, bool on) {
        static void* m = Il2::FindMethod(OBF("UnityEngine.Renderer"), OBF("set_forceRenderingOff"), 1);
        if (!m) return;
        bool v = on; void* a[1] = { &v };
        Il2::Invoke(m, renderer, a);
    }

    // get_enabled / set_enabled resolved once per class (the held set is walked every frame).
    struct EnabledPair { void* get = nullptr; void* set = nullptr; };
    EnabledPair const& EnabledOf(void* comp) {
        static std::unordered_map<void*, EnabledPair> cache;
        void* k = Il2::ClassOfObject(comp);
        auto it = cache.find(k);
        if (it != cache.end()) return it->second;
        EnabledPair p;
        for (void* c = k; c && (!p.get || !p.set); c = Il2::ClassParent(c)) {
            if (!p.get) p.get = Il2::FindMethodIn(c, OBF("get_enabled"), 0);
            if (!p.set) p.set = Il2::FindMethodIn(c, OBF("set_enabled"), 1);
        }
        return cache.emplace(k, p).first->second;
    }
    bool IsOn(void* comp) {
        auto const& p = EnabledOf(comp);
        void* r = p.get ? Il2::Invoke(p.get, comp, nullptr) : nullptr;
        return r && *reinterpret_cast<unsigned char*>(static_cast<char*>(r) + 0x10) != 0;
    }
    void SetOn(void* comp, bool on) {
        auto const& p = EnabledOf(comp);
        if (!p.set) return;
        bool v = on; void* a[1] = { &v };
        Il2::Invoke(p.set, comp, a);
    }

    bool ParticlePlaying(void* ps) {
        static void* m = Il2::FindMethod(OBF("UnityEngine.ParticleSystem"), OBF("get_isPlaying"), 0);
        void* r = m ? Il2::Invoke(m, ps, nullptr) : nullptr;
        return r && *reinterpret_cast<unsigned char*>(static_cast<char*>(r) + 0x10) != 0;
    }
    void ParticleStop(void* ps) {
        static void* stop  = Il2::FindMethod(OBF("UnityEngine.ParticleSystem"), OBF("Stop"), 1);
        static void* clear = Il2::FindMethod(OBF("UnityEngine.ParticleSystem"), OBF("Clear"), 1);
        bool children = false; void* a[1] = { &children };
        if (stop) Il2::Invoke(stop, ps, a);
        if (clear) Il2::Invoke(clear, ps, a);
    }
    void ParticlePlay(void* ps) {
        static void* play = Il2::FindMethod(OBF("UnityEngine.ParticleSystem"), OBF("Play"), 1);
        bool children = false; void* a[1] = { &children };
        if (play) Il2::Invoke(play, ps, a);
    }

    // THE AVATAR ROOT -- the object carrying VRCAvatarDescriptor. Falling back to the player
    // subtree would hide VRChat's own objects along with the avatar.
    void* AvatarRootUnder(void* playerGo) {
        if (!playerGo) return nullptr;
        void* d = Unity::GetComponentInChildren(
            playerGo, OBF("VRC.SDK3.Avatars.Components.VRCAvatarDescriptor"), true);
        return d ? Unity::GameObjectOf(d) : nullptr;
    }

    // What is switched off besides the renderers: what makes the avatar SEEN or HEARD on your side
    // (owner, 2026-10-08: "le networked de l'avatar doit pas changer, c'est juste moi, je dois rien
    // voir, rien entendre"). Its audio, lights, cameras, projectors and cloth are local through and
    // through. NOT its Animator, Contacts, constraints or PhysBones: they compute your pose and the
    // parameters the others get, and the avatar they see must stay exactly the same.
    // (the component types to switch off are listed inline at the loop below, each OBF-wrapped)
}

void SelfHideModule::RestoreAll() {
    for (auto const& h : m_held) {
        if (!Unity::IsAlive(h.renderer)) continue;
        switch (h.kind) {
            case 0: SetForceOff(h.renderer, false); SetOn(h.renderer, h.wasEnabled); break;
            case 1: SetOn(h.renderer, h.wasEnabled); break;
            case 2: if (h.wasEnabled) ParticlePlay(h.renderer); break;
        }
    }
    m_held.clear();
    m_known.clear();
    m_root = nullptr;
    m_saidLate = false;
    m_kids.clear();
    m_kidsKnown = false;                   // switched on again: Watch takes everything the next frame
    m_count[0] = m_count[1] = m_count[2] = 0;
}

void SelfHideModule::OnDisable() {
    if (!m_held.empty())
        Log::Writef("Info", OBF("[SelfHide] off -- %zu piece(s) of your avatar back (drawn, heard, simulated)."), m_held.size());
    RestoreAll();
}

int SelfHideModule::Take(void* rootGameObject) {
    int added = 0;
    for (void* r : Unity::ComponentsInChildren(rootGameObject, OBF("UnityEngine.Renderer"), true)) {
        if (!Unity::IsAlive(r) || !m_known.insert(r).second) continue;
        m_held.push_back({ r, IsOn(r), 0 });
        SetOn(r, false);
        SetForceOff(r, true);
        ++m_count[0]; ++added;
    }
    for (char const* type : { OBF("UnityEngine.AudioSource"), OBF("UnityEngine.Light"), OBF("UnityEngine.Camera"),
                              OBF("UnityEngine.Projector"), OBF("UnityEngine.Cloth") }) {
        for (void* c : Unity::ComponentsInChildren(rootGameObject, type, true)) {
            if (!Unity::IsAlive(c) || !m_known.insert(c).second) continue;
            m_held.push_back({ c, IsOn(c), 1 });
            SetOn(c, false);
            ++m_count[1]; ++added;
        }
    }
    for (void* ps : Unity::ComponentsInChildren(rootGameObject, OBF("UnityEngine.ParticleSystem"), true)) {
        if (!Unity::IsAlive(ps) || !m_known.insert(ps).second) continue;
        m_held.push_back({ ps, ParticlePlaying(ps), 2 });
        ParticleStop(ps);
        ++m_count[2]; ++added;
    }
    return added;
}

int SelfHideModule::HoldFrame() {
    int back = 0;
    for (size_t i = m_held.size(); i-- > 0; ) {
        Held const& h = m_held[i];
        void* r = h.renderer;
        if (!Unity::IsAlive(r)) {          // destroyed with the avatar: forget it, ledger and set
            m_known.erase(r);
            m_held.erase(m_held.begin() + static_cast<long long>(i));
            continue;
        }
        if (h.kind == 2) continue;         // particles: stopped again once a second below
        if (IsOn(r)) { SetOn(r, false); ++back; }
        if (h.kind == 0) SetForceOff(r, true);
    }
    return back;
}

void SelfHideModule::NewAvatar(void* root) {
    m_root = root;
    m_saidLate = false;
    m_count[0] = m_count[1] = m_count[2] = 0;
}

// EVERY FRAME, BOTH PASSES (3.9.642): ForwardDirection's children compared by pointer -- a handful of
// calls when nothing changed. A child that is new and is an avatar (its descriptor, or VRChat's name
// "Avatar") or one of its copies (MirrorClone, ShadowClone) is taken right away: switched off before
// the frame draws and before its sounds reach the mixer.
void SelfHideModule::Watch() {
    if (!m_fwd || !Unity::IsAlive(m_fwd)) {
        m_fwd = nullptr;
        m_kidsKnown = false;
        double t = Engine::Time();
        if (t < m_nextFwd) return;
        m_nextFwd = t + 0.2;
        void* playerGo = Player::GameObjectOf(Player::LocalApi());
        if (!Unity::IsAlive(playerGo)) return;
        m_fwd = Unity::ChildByName(Unity::Transform(playerGo), "ForwardDirection");
        if (!m_fwd) return;
    }
    int n = Unity::ChildCount(m_fwd);
    if (n < 0) n = 0;
    bool same = m_kidsKnown && static_cast<size_t>(n) == m_kids.size();
    std::vector<void*> kids(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        kids[static_cast<size_t>(i)] = Unity::ChildAt(m_fwd, i);
        if (same && kids[static_cast<size_t>(i)] != m_kids[static_cast<size_t>(i)]) same = false;
    }
    if (same) return;
    int added = 0;
    for (void* tr : kids) {
        void* go = tr ? Unity::GameObjectOf(tr) : nullptr;
        if (!go || !Unity::IsAlive(go)) continue;
        std::string nm = Unity::Name(go);
        bool copy = nm.find("MirrorClone") != std::string::npos || nm.find("ShadowClone") != std::string::npos;
        bool avatar = !copy && (nm == "Avatar" ||
                      Unity::GetComponent(go, OBF("VRC.SDK3.Avatars.Components.VRCAvatarDescriptor")) != nullptr);
        if (!avatar && !copy) continue;
        if (avatar && go != m_root) NewAvatar(go);
        added += Take(go);
    }
    m_kids.swap(kids);
    m_kidsKnown = true;
    if (added > 0)
        Log::Writef("Info", OBF("[SelfHide] avatar change caught the frame it happened: %d renderer(s), %d audio/light/camera/physics part(s), %d particle system(s) (+%d)."),
                    m_count[0], m_count[1], m_count[2], added);
}

// THE LAST WORD BEFORE THE FRAME DRAWS (3.9.641): the Animator has evaluated by now, so what its
// animations switched back on this frame is switched off again before the cameras look and the
// speakers play. A new avatar is looked for here too (3.9.642).
void SelfHideModule::OnLateUpdate() {
    Watch();
    if (m_held.empty()) return;
    int back = HoldFrame();
    if (back > 0 && !m_saidLate) {
        m_saidLate = true;
        Log::Writef("Info", OBF("[SelfHide] %d piece(s) of your avatar switched back on by its animations this frame -- held off again after the Animator, before the frame draws."), back);
    }
}

void SelfHideModule::OnUpdate() {
    // FIRST PASS: whatever VRChat did since the last frame. The second one runs after the Animator.
    Watch();
    HoldFrame();

    double t = Engine::Time();
    if (t < m_next) return;
    m_next = t + 1.0;

    // NOTHING IS PUT BACK WHILE SELF HIDE IS ON (3.9.642). No player (a world change) or no avatar
    // (one is loading) used to restore the whole ledger -- the outgoing avatar showed again for the
    // frames it still lived. Held pieces stay held until VRChat destroys them (HoldFrame forgets the
    // dead ones); switching Self Hide off restores whatever is still alive, so nothing is stranded.
    void* playerGo = Player::GameObjectOf(Player::LocalApi());
    if (!Unity::IsAlive(playerGo)) return;

    void* root = AvatarRootUnder(playerGo);
    if (!Unity::IsAlive(root)) return;

    // A DIFFERENT AVATAR MEANS A DIFFERENT LEDGER OWNER (Watch normally saw it first, the frame it came).
    if (root != m_root) NewAvatar(root);

    int added = Take(root);

    // A toggle the animator turned on starts its particles again: stopped again here.
    for (auto const& h : m_held)
        if (h.kind == 2 && Unity::IsAlive(h.renderer) && ParticlePlaying(h.renderer)) ParticleStop(h.renderer);

    // VRChat's copies of the local avatar live beside it under the player root, each its own set of
    // renderers: the mirror copy (without it you stay visible in every mirror) and the first-person
    // shadow copy (without it your shadow is still drawn on the floor).
    for (void* tr : Unity::ComponentsInChildren(playerGo, OBF("UnityEngine.Transform"), true)) {
        if (!Unity::IsAlive(tr)) continue;
        std::string n = Unity::Name(Unity::GameObjectOf(tr));
        if (n.find("MirrorClone") == std::string::npos && n.find("ShadowClone") == std::string::npos) continue;
        added += Take(Unity::GameObjectOf(tr));
    }

    if (added > 0)
        Log::Writef("Info", OBF("[SelfHide] your avatar held off on your side: %d renderer(s), %d audio/light/camera/physics part(s), %d particle system(s) (+%d)."),
                    m_count[0], m_count[1], m_count[2], added);
}

// ================================================================================ JETPACK

namespace {
    // Desktop jump: Space, only in gameplay -- the game window in front and the cursor locked (a free
    // cursor means a menu or a text field, where Space types a space).
    bool DesktopJumpHeld() {
        HWND fg = GetForegroundWindow();
        DWORD pid = 0;
        if (fg) GetWindowThreadProcessId(fg, &pid);
        if (pid != GetCurrentProcessId() || !Key(VK_SPACE)) return false;
        static void* lockState = Il2::FindMethod(OBF("UnityEngine.Cursor"), OBF("get_lockState"), 0);
        void* r = lockState ? Il2::Invoke(lockState, nullptr, nullptr) : nullptr;
        return !r || *reinterpret_cast<int*>(static_cast<char*>(r) + 0x10) == 1;     // CursorLockMode.Locked
    }
}

JetpackModule::JetpackModule()
    : Module("Jetpack", "hold jump to fly up: Space on desktop, your jump button or the right stick pushed up in VR -- "
                        "let go and you fall back down")
{
    Config::Float("Jetpack", "Thrust", "how fast you rise while jump is held (m/s)", &m_thrust, 1.f, 30.f);
}

void JetpackModule::OnUpdate() {
    if (!m_fly)
        for (Module* m : Engine::Modules()) if (std::string(m->Name()) == "Fly") { m_fly = m; break; }
    if (m_fly && m_fly->Enabled()) return;                 // Fly holds the position itself
    bool held = false;
    if (Player::LocalInVR()) {
        // VR (3.9.653): VRChat's own Jump action, read the way the other buttons are -- and the RIGHT STICK PUSHED
        // UP, a direction VRChat gives nothing to do (more up than sideways: a turn must not launch you).
        char const* how = "";
        held = Player::VrJumpHeld(&how);
        if (!held) {
            float sr[2]{}, xr[2]{};
            Player::VrActionAxis(Player::VrAction::Rotate, sr);
            Player::VrStick(Player::Hand::Right, xr);
            float const* t = sr[0] * sr[0] + sr[1] * sr[1] >= xr[0] * xr[0] + xr[1] * xr[1] ? sr : xr;
            if (t[1] > 0.5f && t[1] > std::fabs(t[0])) { held = true; how = "the right stick pushed up"; }
        }
        static bool said = false;
        if (held && !said) {
            said = true;
            Log::Writef("Info", OBF("[Jetpack] VR thrust answers: %s."), how);
        }
    } else {
        held = DesktopJumpHeld();
    }
    if (!held) return;
    void* api = Player::LocalApi();
    if (!api) return;
    static void* getVel = Il2::FindMethod(OBF("VRC.SDKBase.VRCPlayerApi"), OBF("GetVelocity"), 0);
    static void* setVel = Il2::FindMethod(OBF("VRC.SDKBase.VRCPlayerApi"), OBF("SetVelocity"), 1);
    if (!getVel || !setVel) return;
    void* r = Il2::Invoke(getVel, api, nullptr);
    if (!r) return;
    auto const* cur = reinterpret_cast<float const*>(static_cast<char*>(r) + 0x10);
    float v[3] = { cur[0], m_thrust, cur[2] };                // up at the thrust, sideways untouched
    void* a[1] = { v };
    Il2::Invoke(setVel, api, a);
}

}
