#pragma once
#include "gcref.hpp"

#include <array>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// OBJECT CLIPS -- the world's loose objects as the PIXELS of a clip, around the Mark (the C#
// MarkModule's object Bad Apple, ported).
//
// TWO WAYS TO SHOW IT:
//   local  -- only you see it. Every loose object (pickups and rigidbodies), the bake's full frame
//             rate, objects frozen kinematic and parked under the picture between uses. Their
//             ObjectSync is switched off for the show, so nothing we move leaves this client even
//             when we happen to own the object (the instance master owns every world object).
//   vrchat -- EVERYONE sees it, mod or not: networkable pickups are owned (Networking.SetOwner, via
//             the shared Ownership helper and its networked-only guard) and moved for real, and
//             VRChat's ObjectSync carries them. Rendered as a BUDGETED DIFF: an owned object at rest
//             sends nothing, one that moves streams ~10 events/s while it moves and for a settle
//             window after, so the cost is MOVES PER SECOND. The finest grid whose mean move rate
//             fits the budget is chosen, each frame only the cells that changed are fixed (a wrong
//             cell's object goes to the nearest empty one: one move, two cells), and the moves are
//             paced by a credit -- a tenth of a second of budget, 12 moves a frame at most -- because
//             bursts are what the wire punishes. Stopping is paced the same way.
//
// CLIPS. "badapple" is the built-in HD bake (64x48 at 33 ms); any other name is a pair of local
// files the desktop client's ClipBaker writes: <name>.frames.gz (gzip text, header
// "<w> <h> <intervalMs> <sep>", then one line per frame of w*h base-32 digits, 0 = lightest,
// v = darkest) and <name>.wav (16-bit PCM soundtrack). Both clip folders are read:
// <game>\BepInEx\VRChatArchive\clips (this mod's) and <game>\BepInEx\VRChatArchiveMod\clips (where
// the client bakes them, the C# mod's folder).
//
// THE SONG IS THE CLOCK when there is one: the frame index is derived from the music's position,
// so the picture cannot drift from what you hear; without music it runs on the wall clock.
//
// Everything here is game-thread only, except Clips::Load / List, which touch no il2cpp.
namespace VRCA {

    // ONE OBJECT THE MARK ARRANGED, with everything it takes to put it back exactly as it was.
    // Shared by the Mark's shapes / teleport and the clip player. Held through GC handles: the
    // ledger lives across frames and il2cpp does not scan this DLL's heap.
    struct ArtObject {
        GcRef go, tr, body, pickup, sync;
        GcRef netSync;                  // vrchat mode: its VRCObjectSync, told each move is a jump
        float pos[3]{};
        float rot[4]{ 0.f, 0.f, 0.f, 1.f };
        bool  hadBody = false;
        bool  wasKinematic = false, wasGravity = true;
        int   wasInterp = 0;
        bool  interpSet = false;        // vrchat mode: Interpolate, so MovePosition carries a velocity
        bool  syncWas = true;           // local mode: the ObjectSync we switched off, and its state
        bool  frozen = false;           // kinematic while arranged
        float size = 0.3f;              // world size, for the automatic pixel pitch
        float target[3]{};              // where it must sit (re-sent once ownership lands)
        bool  hasTarget = false;
        bool  pin = false;              // a standing arrangement (shape): the keep-alive holds it there
        signed char networked = -1;     // Ownership::IsNetworked, learned once (-1 = not asked yet)
    };

    namespace Art {
        enum Flags : unsigned {
            kFreeze      = 1u,          // kinematic while arranged
            kInterpolate = 2u,          // Rigidbody interpolation = Interpolate (networked moves)
            kMuteSync    = 4u,          // switch the object's ObjectSync off (local: nothing leaves)
            kPickup      = 8u,          // remember its VRC_Pickup (to notice someone holding it)
        };
        // Records the object and applies `flags`. False when the transform is dead.
        bool Take(void* transform, unsigned flags, ArtObject& out);
        // Puts back pose, ObjectSync and body flags. A destroyed object is skipped.
        void Restore(ArtObject& a);
        // Through the body (MovePosition) when it is kinematic, else the transform.
        void Move(ArtObject const& a, float const p[3]);
        // A networked move is a JUMP for everyone: VRCObjectSync.FlagDiscontinuity, so the other
        // clients snap the object to its new cell instead of sliding it through the picture.
        void Jump(ArtObject const& a);
        [[nodiscard]] bool Alive(ArtObject const& a);
        // In somebody's hands right now.
        [[nodiscard]] bool Held(ArtObject const& a);
        // Physics got hold of it: kinematic again, velocity zeroed. True when it had to.
        bool Refreeze(ArtObject const& a);
        [[nodiscard]] float MeasureSize(void* transform);
        // Median world size of a ledger (0.3 m when nothing measurable), clamped 0.02..10 m.
        [[nodiscard]] float MedianSize(std::vector<ArtObject> const& art);
        // The camera's right, kept level, so a picture faces the person who placed it.
        void FacingRight(float right[3]);
    }

    // OWNERSHIP HAND-OVERS, a few per tick: 20 every 100 ms, so taking a whole show's worth of
    // objects is not itself one burst on the wire.
    class OwnQueue {
    public:
        void Push(void* gameObject);
        void Clear() { m_q.clear(); }
        [[nodiscard]] size_t Size() const { return m_q.size(); }
        // True when this call sent the last hand-over of a batch (the queue just became empty).
        bool Drain(double now);
    private:
        std::deque<GcRef> m_q;
        double m_next = 0.0;
    };

    namespace Clips {
        struct Clip {
            int    w = 0, h = 0, intervalMs = 33;
            size_t count = 0;               // frames
            bool   squareCells = true;      // false for the chatbox bake: its cells are twice as tall
            std::vector<unsigned char> levels;   // count * w * h grey levels, 0 (light) .. 31 (dark)
            [[nodiscard]] unsigned char const* Frame(size_t i) const {
                return levels.data() + i * static_cast<size_t>(w) * static_cast<size_t>(h);
            }
        };

        // Cached per name once decoded (a miss is looked for again on the next press, so a clip the
        // client bakes while the game runs plays without a relaunch). `why` says what was missing.
        std::shared_ptr<Clip const> Load(std::string const& name, std::string& why);
        // "badapple" first, then every clip found in either clips folder (names, no extension).
        [[nodiscard]] std::vector<std::string> List();
        // <game>\BepInEx\VRChatArchive\clips and <game>\BepInEx\VRChatArchiveMod\clips.
        [[nodiscard]] std::vector<std::string> Dirs();
        // The clip's own soundtrack (<dir>\<name>.wav), or "" when neither folder has one.
        [[nodiscard]] std::string WavPath(std::string const& name);
    }

    // THE PLAYER. Owned by the Mark, which hands it the anchor and the settings each tick.
    class ObjectClipPlayer {
    public:
        struct Settings {
            float artSize = 0.f;        // picture width in metres, 0 = auto (objects edge to edge)
            bool  music = true;         // play the clip's soundtrack, in sync
            float musicVolume = 0.7f;
            float netBudget = 120.f;    // vrchat mode: moves per second
        };

        // Starts a show. False (and a toast saying why) when it cannot.
        bool Start(bool networked, std::string const& clip, float const mark[3], Settings const& s);
        // Immediate stop; `restore` puts every object home at once.
        void Stop(bool restore);
        // vrchat mode: objects go home at the network's pace.
        void BeginPacedRestore();
        void Update(float const mark[3], Settings const& s);
        // World change: the objects belong to a scene that is gone -- drop the ledger untouched.
        void Forget();

        [[nodiscard]] bool Playing()   const { return m_playing; }
        [[nodiscard]] bool Restoring() const { return m_restoring; }
        [[nodiscard]] bool NetMode()   const { return m_net; }
        [[nodiscard]] std::string const& ClipName() const { return m_clipName; }
        // vrchat mode telemetry, refreshed once a second; "" when the network renderer is not running.
        [[nodiscard]] std::string const& NetInfo() const { return m_netInfo; }

    private:
        struct GridStat { int p85 = 0, max = 0; float movesPerSec = 0.f; };

        bool  StartLocal(float const mark[3], Settings const& s);
        bool  StartNet(float const mark[3], Settings const& s);
        void  LocalUpdate(float const mark[3], Settings const& s);
        void  NetUpdate(Settings const& s);
        void  RestoreUpdate(Settings const& s);
        void  RestoreArt();
        void  MusicEdge(Settings const& s);
        void  StartShowAudio(Settings const& s);
        float ShowSeconds();

        void  ChooseResolution(int objects);
        void  ApplyGrid(int down, int objects);
        int   Coarsen(unsigned char const* f, int d, int cw, int ch, float* into, bool& invert) const;
        void  ComputeWant(unsigned char const* f, int n);
        GridStat const& StatsFor(int d);
        int   ChooseNetDown(int available);

        void  Own(void* transform);
        void  ReassertOwnership(double now);
        void  CheckObject(int o);
        void  FreeCell(int o);
        void  BuildDiff();
        bool  IsWrong(int o) const;
        int   Backlog() const;
        void  ServeMoves();
        int   NextWrong(int& wi, int wCount, int wStart) const;
        int   NextEmpty(int& ei, int eCount, int eStart) const;
        void  ObjCellSpace(int o, float& cx, float& cy) const;
        int   NearestFree(float const target[3]) const;
        bool  Assign(int o, int ci);
        bool  Park(int o);
        bool  AliveObj(int o);
        int   Available() const;
        bool  InPictureBox(float const p[3]) const;
        void  CellPos(int ci, float out[3]) const;
        void  ParkPos(int o, float out[3]) const;

        // the show
        std::vector<ArtObject> m_art;
        std::shared_ptr<Clips::Clip const> m_clip;
        std::string m_clipName = "badapple";
        bool   m_playing = false, m_restoring = false, m_net = false;
        double m_start = 0.0, m_lastTick = 0.0;
        float  m_dt = 0.016f;
        int    m_lastIdx = -1;
        bool   m_musicWas = true;
        float  m_mark[3]{};
        float  m_right[3]{ 1.f, 0.f, 0.f };

        // the grid and the assignment maps
        int m_down = 1, m_cw = 0, m_ch = 0;
        std::vector<float> m_cells;
        std::vector<char>  m_want, m_parked;
        std::vector<int>   m_cellObj, m_objCell, m_free, m_newCells;
        float m_autoCell = 0.3f;

        // vrchat mode: the budgeted diff renderer
        float  m_budget = 120.f, m_credit = 0.f;
        double m_nextSecond = 0.0, m_nextLog = 0.0, m_nextReassert = 0.0, m_holdUntil = 0.0;
        int    m_reassertCursor = -1;
        int    m_movesThisSec = 0, m_movesLastSec = 0;
        std::vector<std::array<float, 3>> m_curPos;
        std::vector<char> m_heldBy, m_dead, m_inBox;
        float  m_cell = 0.3f, m_cellH = 0.3f;
        float  m_origin[3]{}, m_parkBase[3]{};
        std::vector<int> m_wrong, m_empty;
        int    m_rotW = 0, m_rotE = 0;
        int    m_restoreIdx = 0;
        std::string m_netInfo;
        OwnQueue m_ownQ;

        std::unordered_map<int, GridStat> m_gridStats;
        Clips::Clip const* m_statsClip = nullptr;
        std::vector<float> m_scratchA, m_scratchB;
    };
}
