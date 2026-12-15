#include "badapple.hpp"
#include "obf.hpp"
#include "bridge.hpp"
#include "config.hpp"
#include "log.hpp"
#include "panelskin.hpp"
#include "screenui.hpp"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstdio>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

namespace VRCA {

namespace {
    // OSC strings are null-terminated and padded to a multiple of four.
    void OscString(std::vector<char>& out, std::string const& s) {
        out.insert(out.end(), s.begin(), s.end());
        out.push_back('\0');
        while (out.size() % 4) out.push_back('\0');
    }

    // ONE SOCKET FOR THE WHOLE RUN. Opening and closing a UDP socket per frame is how a sender
    // ends up exhausting ephemeral ports on a long clip.
    class OscSender {
    public:
        bool Open() {
            WSADATA wsa{};
            if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
            m_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (m_sock == INVALID_SOCKET) return false;
            m_addr.sin_family = AF_INET;
            m_addr.sin_port = htons(9000);
            inet_pton(AF_INET, "127.0.0.1", &m_addr.sin_addr);
            return true;
        }
        void Close() {
            if (m_sock != INVALID_SOCKET) closesocket(m_sock);
            m_sock = INVALID_SOCKET;
            WSACleanup();
        }
        // /chatbox/input ,sTF <text>: T = send it now instead of opening the keyboard, F = no
        // notification sound, which would otherwise fire on every single frame.
        void Chatbox(std::string const& text) {
            if (m_sock == INVALID_SOCKET) return;
            std::vector<char> pkt;
            OscString(pkt, "/chatbox/input");
            OscString(pkt, ",sTF");
            OscString(pkt, text);
            sendto(m_sock, pkt.data(), static_cast<int>(pkt.size()), 0,
                   reinterpret_cast<sockaddr*>(&m_addr), sizeof m_addr);
        }
    private:
        SOCKET      m_sock = INVALID_SOCKET;
        sockaddr_in m_addr{};
    };

    std::string FramesPath() {
        char buf[MAX_PATH]{};
        GetModuleFileNameA(nullptr, buf, MAX_PATH);
        std::string exe = buf;
        size_t cut = exe.find_last_of("\\/");
        std::string pack = cut == std::string::npos ? "." : exe.substr(0, cut);
        return pack + "\\BepInEx\\VRChatArchive\\badapple.frames";
    }

    constexpr int kLevels = 32;     // base-36 digits 0..v, 0 = lightest

    // The glyph ramp, one UTF-8 character per entry, lightest first. Trailing line breaks only are
    // trimmed: the ramp may START with a blank-looking glyph that is a level of its own.
    std::vector<std::string> LoadRamp() {
        std::vector<std::string> out;
        Ui::Bytes b = Ui::Resource("BADAPPLE_CHARSET");
        std::string s = b.data ? std::string(reinterpret_cast<char const*>(b.data), b.size) : std::string();
        while (!s.empty() && (s.back() == '\r' || s.back() == '\n')) s.pop_back();
        for (size_t i = 0; i < s.size();) {
            unsigned char c = static_cast<unsigned char>(s[i]);
            size_t n = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1;
            if (i + n > s.size()) break;
            out.push_back(s.substr(i, n));
            i += n;
        }
        if (out.size() < 2) {        // no ramp embedded: a plain ASCII one still draws the picture
            out.clear();
            for (char c : std::string(" .:-=+*#%@")) out.emplace_back(1, c);
        }
        return out;
    }
}

BadAppleModule::BadAppleModule()
    : Module("Bad Apple", "play Bad Apple in your chatbox (OSC must be enabled in-game)")
{
    Config::Int("Bad Apple", "Fps",
                "chatbox messages per second (2 = the 500 ms cadence proven in game; faster may get the "
                "bubble muted for viewers)", &m_fps, 1, 10);

    Actions::Register("badApple", [](std::string const&, void* u) {
        static_cast<BadAppleModule*>(u)->Toggle();
    }, this);

    Actions::RegisterState([](std::string& out, void* u) {
        out += ",\"badApple\":" + Json::Bool(static_cast<BadAppleModule*>(u)->m_playing);
    }, this);
    m_enabled = true;      // nothing runs until it is started
}

BadAppleModule::~BadAppleModule() { m_playing = false; }

void BadAppleModule::OnUpdate() {}

void BadAppleModule::OnDisable() { m_playing = false; }

bool BadAppleModule::Load() {
    if (m_loaded) return !m_frames.empty();
    m_loaded = true;

    // A bake on disk wins (a re-bake can be dropped in); otherwise the one embedded in the DLL.
    std::string text, where;
    std::string path = FramesPath();
    if (std::ifstream f{ path, std::ios::binary }) {
        text.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        where = path;
    } else {
        Ui::Bytes b = Ui::Resource("BADAPPLE_FRAMES");
        if (!b.data || !b.size) {
            Log::Writef("Warning", OBF("[BadApple] no bake: %s is missing and none is embedded in the DLL."), path.c_str());
            return false;
        }
        text.assign(reinterpret_cast<char const*>(b.data), b.size);
        where = "embedded";
    }
    std::istringstream in(text);

    // Header: "<w> <h> <intervalMs> <flags>".
    std::string header;
    if (!std::getline(in, header)) return false;
    int flags = 1;
    int got = std::sscanf(header.c_str(), "%d %d %d %d", &m_w, &m_h, &m_bakedIntervalMs, &flags);
    if (got < 3) {
        Log::Writef("Warning", OBF("[BadApple] unreadable header: '%s'"), header.c_str());
        return false;
    }
    if (m_w <= 0 || m_h <= 0 || m_bakedIntervalMs <= 0) return false;
    m_newlines = got < 4 || flags != 0;

    // Only whole frames: a short line would index past its end while rendering.
    size_t cells = static_cast<size_t>(m_w) * static_cast<size_t>(m_h);
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.size() == cells) m_frames.push_back(line);
    }
    m_glyphs = LoadRamp();
    Log::Writef("Info", OBF("[BadApple] bake loaded (%s): %zu frame(s), %dx%d, %d ms, %zu-glyph ramp."),
                where.c_str(), m_frames.size(), m_w, m_h, m_bakedIntervalMs, m_glyphs.size());
    return !m_frames.empty();
}

// One frame as chatbox text: each cell's level rescaled onto the ramp (rounded), so a ramp of any
// size works -- exactly the C# mod's RenderFrame.
std::string BadAppleModule::Render(std::string const& digits) const {
    std::string out;
    if (m_glyphs.empty()) return out;
    out.reserve(digits.size() * 3 + static_cast<size_t>(m_h));
    int n = static_cast<int>(m_glyphs.size());
    for (int r = 0; r < m_h; ++r) {
        if (r > 0 && m_newlines) out.push_back('\n');
        for (int c = 0; c < m_w; ++c) {
            char d = digits[static_cast<size_t>(r) * static_cast<size_t>(m_w) + static_cast<size_t>(c)];
            int level = d <= '9' ? d - '0' : d - 'a' + 10;
            if (level < 0) level = 0;
            if (level > kLevels - 1) level = kLevels - 1;
            out += m_glyphs[static_cast<size_t>((level * (n - 1) + (kLevels - 1) / 2) / (kLevels - 1))];
        }
    }
    return out;
}

void BadAppleModule::Toggle() {
    if (m_playing) {
        m_playing = false;
        Log::Info(OBF("[BadApple] stopped."));
        ScreenUI::Toast("Bad Apple stopped");
        return;
    }
    if (!Load()) {
        ScreenUI::Toast("Bad Apple: no frames (neither on disk nor embedded)");
        return;
    }
    m_playing = true;
    ScreenUI::Toast("Bad Apple -- OSC must be enabled in-game");
    std::thread(&BadAppleModule::Worker, this).detach();
}

void BadAppleModule::Worker() {
    OscSender osc;
    if (!osc.Open()) {
        Log::Warn(OBF("[BadApple] UDP socket failed -- nothing sent."));
        m_playing = false;
        return;
    }

    int fps = m_fps < 1 ? 1 : (m_fps > 10 ? 10 : m_fps);
    int stepMs = 1000 / fps;
    if (stepMs < 450)
        Log::Writef("Warning", OBF("[BadApple] cadence %d ms is below the ~500 ms the chatbox spam filter "
                    "tolerates -- viewers' bubbles may stop updating."), stepMs);

    // The bake is DENSER than playback, so each send picks the frame whose baked time is nearest
    // to the elapsed time rather than walking the list: that keeps the run the right LENGTH
    // instead of stretching it by however many frames were skipped.
    DWORD start = GetTickCount();
    size_t sent = 0;
    while (m_playing) {
        DWORD elapsed = GetTickCount() - start;
        size_t idx = (static_cast<size_t>(elapsed) + static_cast<size_t>(m_bakedIntervalMs) / 2)
                   / static_cast<size_t>(m_bakedIntervalMs);
        if (idx >= m_frames.size()) break;

        // Levels drawn as hanzi from the ramp; rows split by '\n' only when the bake asks for it,
        // otherwise the bubble's own wrap at the bake's width lays them out.
        osc.Chatbox(Render(m_frames[idx]));
        ++sent;
        Sleep(static_cast<DWORD>(stepMs));
    }

    osc.Chatbox("");            // leave the chatbox clean rather than frozen on a frame
    osc.Close();
    m_playing = false;
    Log::Writef("Info", OBF("[BadApple] done: %zu frame(s) sent."), sent);
}

}
