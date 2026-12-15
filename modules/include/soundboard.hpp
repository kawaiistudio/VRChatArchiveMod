#pragma once
#include "module.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

namespace VRCA {

    // SOUNDBOARD -- a member presses a button, every mod user hears it. The C# mod's SoundboardModule.
    //
    // WHAT CROSSES THE NETWORK IS A KEY ("rezero_scary"), never audio and never a URL. The clips are
    // embedded in this DLL, so a trigger can only ever play something the listener already has, and
    // the server refuses any key outside the same four. Broadcasting a URL instead would let anyone
    // make every mod user's client fetch an arbitrary file at once -- and hand out their IP doing it.
    //
    // THE ROUTE: a press is POSTed to vrchatarchive.org/api/mod-sound and every running mod polls
    // GET /api/mod-sound/feed?since=<last id>. Both go through the desktop client's /va-post relay
    // (LocalBridge, 127.0.0.1:8791) -- the game process talks to nobody but the app -- on a worker
    // thread of this module; playback is queued back to the game thread.
    //
    // THE LISTENER KEEPS THE LAST WORD, because this plays audio in somebody else's headset:
    //   * "Enabled" is whether you HEAR it, off-able at any time; off means silent THIS frame, and the
    //     next switch-on starts from "now" instead of replaying what was missed;
    //   * the volume is THEIRS, not the sender's;
    //   * the first poll only syncs the cursor, and anything older than 12 s is dropped, so a client
    //     that was paused or just started never dumps a backlog of horns at once.
    //
    // The client's FUN page reads the "soundboard" state block this publishes: the clip list (with
    // each button's picture, base64, carried in a few syncs only), who played what, and a status line.
    class SoundboardModule : public Module {
    public:
        SoundboardModule();
        ~SoundboardModule() override;
        void OnUpdate()  override;
        void OnDisable() override;

        // sbPlay: broadcast a clip key; every mod, this one included, plays it when its next poll sees
        // it. Game thread (the bridge applies client actions there).
        void Send(std::string const& key);
        // sbPreview: the same clip for you alone; nothing is announced.
        void Preview(std::string const& key);

        bool  m_hear = true;          // Soundboard/Enabled -- hear clips triggered by members
        float m_volume = 0.5f;        // Soundboard/Volume
        float m_pollSeconds = 3.f;    // Soundboard/PollSeconds

    private:
        struct Heard  { std::string key, by; };
        struct Played { std::string when, who, what; };

        void Worker();
        void DoSend(std::string const& key, std::string const& who);
        void DoPoll();
        void EmitState(std::string& out);
        bool PlayKey(std::string const& key, std::string const& by);   // game thread
        void SetStatus(std::string const& s);

        std::thread       m_worker;
        std::atomic<bool> m_started{false}, m_stopping{false}, m_posting{false};
        std::atomic<bool> m_listening{false};   // m_hear while enabled, mirrored by the game thread
        std::string       m_host;               // the client bridge, copied on the first tick

        std::mutex              m_lock;         // everything below is shared with the worker
        std::condition_variable m_wake;
        std::string             m_sendKey, m_sendWho;
        bool                    m_sendPending = false;
        std::deque<Heard>       m_heard;        // arrived from the feed, played on the game thread
        std::deque<Played>      m_history;      // newest first, capped
        std::string             m_status;
        long long               m_since = -1;   // the feed cursor; -1: the next poll only syncs it

        // Worker only: what the relay said last, so each kind of failure is logged once.
        bool m_unreachable = false, m_relayOld = false;

        // Game thread: the window in which the state carries the button pictures.
        double m_iconsUntil = -1.0, m_nextIcons = 0.0;
    };
}
