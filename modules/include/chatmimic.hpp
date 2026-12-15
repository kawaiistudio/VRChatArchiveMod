#pragma once
#include "module.hpp"

#include <string>

namespace VRCA {

    // CHAT MIMIC -- what a chosen player types goes out of your own chatbox.
    //
    // THROUGH PHOTON, LIKE THE VOICE MIMIC. A chatbox message is Photon event 43 carrying the full
    // text as a System.String (then 44 for the typing state), mapped live with the network sniffer.
    //   READ:  the Photon tap copies the target's inbound event-43 text raw on the network thread
    //          (Photon::ChatCaptureStart / ChatPop), nothing kept, no il2cpp there.
    //   SEND:  VRChat's OWN chatbox send on its chatbox behaviour (Assembly-CSharp, renamed): the
    //          instance method (String, Boolean, Boolean) the OSC handler and the keyboard end up
    //          in. It cuts the text to 144 characters, raises event 43 through VRChat's own static
    //          sender, clears the typing state (event 44) when the first flag is set, shows the
    //          message in your own bubble, and enforces VRChat's own rate limit unless the second
    //          flag is set -- which we leave off, so a burst is answered like a human typing it.
    // Found by SHAPE: a MonoBehaviour with OscCore.OscMessageValues handlers, a static getter that
    // returns its own instance, and exactly one instance void (String, Boolean, Boolean).
    //
    // The 3.9.372-377 builds read the target's ChatBubble text and handed the lines to the desktop
    // app for OSC -- which does nothing while OSC is disabled in VRChat (it was, in the test). The
    // OSC path is gone: chatMimicLines stays in the state as an empty array so the app sends nothing.
    //
    // WIRED TO THE CLIENT. Actions chatMimic / chatMimicStop (value = target userId); state keys
    // chatMimicTarget, chatMimicArmed.
    class ChatMimicModule : public Module {
    public:
        ChatMimicModule();
        void OnUpdate()  override;
        void OnDisable() override;

        void Start(std::string const& userId);
        void Stop();

        [[nodiscard]] std::string const& Target() const { return m_target; }
        [[nodiscard]] bool Armed() const { return m_armed; }

        // The app's own chatbox messages (Magical Chatbox, archive log, Say something, translator),
        // sent through VRChat's chatbox instead of OSC. Game thread.
        bool Say(std::string const& text, bool sound);
        void Typing(bool on);
        [[nodiscard]] long long SaidCount() const { return m_said; }

        int m_code = 43;                 // Photon event code a chatbox message rides

    private:
        bool  Send(std::string const& utf8);
        bool  SendWith(std::string const& utf8, bool sound);
        void* Chatbox();
        long long m_said = 0;
        bool  m_sayWarned = false;

        std::string m_target;            // target userId; empty = off
        int    m_targetActor = -1;
        bool   m_armed = false;          // the send path resolved and the tap is armed
        double m_nextResolve = 0.0;
        long long m_relayed = 0, m_failed = 0;
        bool   m_warned = false;
        void*  m_chatbox = nullptr;      // VRChat's chatbox behaviour (the scene object, re-found if destroyed)
    };
}
