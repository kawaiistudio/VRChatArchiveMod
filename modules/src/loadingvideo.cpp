#include "loadingvideo.hpp"
#include "engine.hpp"
#include "gcref.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "obf.hpp"
#include "panelskin.hpp"
#include "persist.hpp"
#include "screenui.hpp"
#include "unity.hpp"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace VRCA {

namespace {
    constexpr int   kTexW = 1280, kTexH = 720;
    constexpr float kAhead = 15.f, kHeight = 10.5f, kUp = 1.2f;   // the VR screen: 15 m ahead, 10.5 m tall (16:9), a little up
    constexpr float kNear = 0.5f;                                   // the desktop screen: 0.5 m ahead, sized to the camera's view (3.9.640)
    constexpr double kFreshSeconds = 4.0 * 3600.0;                  // a direct stream older than this is resolved again
    constexpr int   kKeepFiles = 12;                                 // downloaded videos kept on disk (newest first)
    // the progressive stream VRChat's own yt-dlp can give (360p for most videos today: itag 18 is the last muxed format)
    constexpr char const* kStreamFormat = "best[ext=mp4][height<=720][vcodec^=avc1]/best[ext=mp4][height<=720]/22/18/best[ext=mp4]/best";
    // the file a real yt-dlp (+ ffmpeg) downloads and merges ahead of the load: 1080p H.264 + AAC, which this build's
    // VideoPlayer plays from disk (measured live 2026-10-22: a 1080p merged file plays, a DASH video-only stream does not)
    constexpr char const* kFileFormat = "bestvideo[ext=mp4][vcodec^=avc1][height<=1080]+bestaudio[ext=m4a]/best[ext=mp4]/best";

    // ---- il2cpp helpers (the Funny Fact's)
    void* SigOf(char const* cls, char const* name, std::initializer_list<char const*> params) {
        void* k = Il2::FindClass(cls);
        void* it = nullptr;
        while (k) {
            void* m = Il2::NextMethod(k, &it);
            if (!m) break;
            char const* mn = Il2::MethodName(m);
            if (!mn || std::strcmp(mn, name) != 0 || Il2::MethodParamCount(m) != static_cast<int>(params.size())) continue;
            int i = 0;
            bool ok = true;
            for (char const* want : params) {
                void* pk = Il2::MethodParamClass(m, i++);
                char const* pn = pk ? Il2::ClassName(pk) : nullptr;
                if (!pn || std::strcmp(pn, want) != 0) { ok = false; break; }
            }
            if (ok) return m;
        }
        return nullptr;
    }
    void* NewObject(void* klass) {
        static auto f = reinterpret_cast<void* (*)(void*)>(Il2::Export("il2cpp_object_new"));
        return (f && klass) ? f(klass) : nullptr;
    }
    void* OnChainOf(void* obj, char const* name, int argc) {
        for (void* k = obj ? Il2::ClassOfObject(obj) : nullptr; k; k = Il2::ClassParent(k))
            if (void* m = Il2::FindMethodIn(k, name, argc)) return m;
        return nullptr;
    }
    bool Set1(void* obj, char const* name, void* arg) {
        void* m = OnChainOf(obj, name, 1);
        if (!m) return false;
        void* a[1] = { arg };
        Il2::Invoke(m, obj, a);
        return Il2::LastException() == nullptr;
    }
    void* Call0(void* obj, char const* name) {
        void* m = OnChainOf(obj, name, 0);
        return m ? Il2::Invoke(m, obj, nullptr) : nullptr;
    }
    int  IntOf(void* boxed) { return boxed ? *reinterpret_cast<int*>(static_cast<char*>(boxed) + 0x10) : 0; }
    long long LongOf(void* boxed) { return boxed ? *reinterpret_cast<long long*>(static_cast<char*>(boxed) + 0x10) : 0; }
    float FloatOf(void* boxed) { return boxed ? *reinterpret_cast<float*>(static_cast<char*>(boxed) + 0x10) : 0.f; }

    // ---- text
    std::wstring Wide(std::string const& s) {
        if (s.empty()) return {};
        int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        std::wstring w(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
        return w;
    }
    std::string Utf8(std::wstring const& w) {
        if (w.empty()) return {};
        int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        std::string s(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
        return s;
    }
    std::string Trim(std::string s) {
        while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
        size_t i = 0;
        while (i < s.size() && (s[i] == ' ' || s[i] == '\r' || s[i] == '\n')) ++i;
        return s.substr(i);
    }
    std::string FirstLine(std::string const& s) {
        size_t k = s.find('\n');
        return Trim(k == std::string::npos ? s : s.substr(0, k));
    }
    std::string LastLine(std::string const& s) {
        std::string t = Trim(s);
        size_t k = t.find_last_of('\n');
        return Trim(k == std::string::npos ? t : t.substr(k + 1));
    }
    std::string Param(std::string const& url, char const* key) {
        std::string k = std::string(key) + "=";
        size_t p = url.find("?" + k);
        if (p == std::string::npos) p = url.find("&" + k);
        if (p == std::string::npos) return {};
        p += k.size() + 1;
        size_t e = url.find_first_of("&#", p);
        return url.substr(p, e == std::string::npos ? std::string::npos : e - p);
    }
    // The video id of a YouTube URL (watch?v=, youtu.be/, shorts/), or empty.
    std::string VideoIdOf(std::string const& url) {
        std::string v = Param(url, "v");
        if (!v.empty()) return v;
        for (char const* key : { "youtu.be/", "/shorts/", "/embed/" }) {
            size_t p = url.find(key);
            if (p == std::string::npos) continue;
            p += std::strlen(key);
            size_t e = url.find_first_of("?&#/", p);
            return url.substr(p, e == std::string::npos ? std::string::npos : e - p);
        }
        return {};
    }
    bool SafeId(std::string const& id) {         // what may become a file name
        if (id.empty() || id.size() > 64) return false;
        for (char c : id) if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')) return false;
        return true;
    }
    // file:///C:/dir/file.mp4 with anything outside the plain set percent-encoded (Unity takes the UTF-8 form)
    std::string FileUrl(std::string path) {
        for (char& c : path) if (c == '\\') c = '/';
        std::string out = "file:///";
        static char const* hex = "0123456789ABCDEF";
        for (unsigned char c : path) {
            if (std::isalnum(c) || c == '/' || c == ':' || c == '.' || c == '-' || c == '_' || c == '~') out += static_cast<char>(c);
            else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
        }
        return out;
    }

    // ---- files
    std::string KnownFolder(REFKNOWNFOLDERID id) {
        PWSTR w = nullptr;
        std::string out;
        if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &w)) && w) out = Utf8(w);
        if (w) CoTaskMemFree(w);
        return out;
    }
    bool FileExists(std::string const& p) {
        DWORD a = GetFileAttributesW(Wide(p).c_str());
        return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
    }
    std::string DirOf(std::string const& p) {
        size_t k = p.find_last_of("\\/");
        return k == std::string::npos ? std::string() : p.substr(0, k);
    }
    std::string VrchatYtDlp() {
        std::string local = KnownFolder(FOLDERID_LocalAppData);
        return local.empty() ? std::string() : local + "Low\\VRChat\\VRChat\\Tools\\yt-dlp.exe";
    }
    // A REAL yt-dlp (not VRChat's cut-down build): VRCVideoCacher's, pip's, Program Files', or one on PATH.
    std::string RealYtDlp() {
        std::vector<std::string> v;
        std::string roaming = KnownFolder(FOLDERID_RoamingAppData);
        if (!roaming.empty()) { v.push_back(roaming + "\\VRCVideoCacher\\Utils\\yt-dlp.exe"); v.push_back(roaming + "\\Python\\Python312\\Scripts\\yt-dlp.exe"); v.push_back(roaming + "\\Python\\Python313\\Scripts\\yt-dlp.exe"); }
        v.push_back("C:\\Program Files\\yt-dlp\\yt-dlp.exe");
        for (auto& p : v) if (FileExists(p)) return p;
        wchar_t found[MAX_PATH];
        wchar_t* part = nullptr;
        if (SearchPathW(nullptr, L"yt-dlp.exe", nullptr, MAX_PATH, found, &part) > 0) return Utf8(found);
        return {};
    }
    // Every yt-dlp that can give a direct stream: VRChat's own first (its worlds use it), then the real one.
    std::vector<std::string> StreamYtDlps() {
        std::vector<std::string> out;
        std::string vrc = VrchatYtDlp();
        if (!vrc.empty() && FileExists(vrc)) out.push_back(vrc);
        std::string real = RealYtDlp();
        if (!real.empty() && real != vrc) out.push_back(real);
        return out;
    }
    // <data>\loading_videos, made on first use; empty when the data folder is unknown.
    std::string CacheDir() {
        std::wstring w = PersistModule::Dir();
        if (w.empty()) return {};
        std::string dir = Utf8(w) + "\\loading_videos";
        CreateDirectoryW(Wide(dir).c_str(), nullptr);
        return dir;
    }
    // Keep the newest kKeepFiles downloads, delete the rest.
    void TrimCache(std::string const& dir) {
        struct F { std::wstring name; ULONGLONG when; };
        std::vector<F> files;
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW(Wide(dir + "\\*.mp4").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            ULARGE_INTEGER t; t.LowPart = fd.ftLastWriteTime.dwLowDateTime; t.HighPart = fd.ftLastWriteTime.dwHighDateTime;
            files.push_back({ fd.cFileName, t.QuadPart });
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        if (files.size() <= static_cast<size_t>(kKeepFiles)) return;
        std::sort(files.begin(), files.end(), [](F const& a, F const& b) { return a.when > b.when; });
        for (size_t i = static_cast<size_t>(kKeepFiles); i < files.size(); ++i) DeleteFileW((Wide(dir) + L"\\" + files[i].name).c_str());
    }

    // Run a console program, capture stdout+stderr, kill it past `timeoutMs`. Exit code; -1 = could not start, -2 = killed.
    int RunCapture(std::string const& exe, std::string const& args, int timeoutMs, std::string& out) {
        out.clear();
        SECURITY_ATTRIBUTES sa{ sizeof sa, nullptr, TRUE };
        HANDLE rd = nullptr, wr = nullptr;
        if (!CreatePipe(&rd, &wr, &sa, 1 << 16)) return -1;
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
        STARTUPINFOW si{};
        si.cb = sizeof si;
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = wr; si.hStdError = wr;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"\"" + Wide(exe) + L"\" " + Wide(args);
        std::wstring cwd = Wide(DirOf(exe));
        BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, cwd.empty() ? nullptr : cwd.c_str(), &si, &pi);
        CloseHandle(wr);
        if (!ok) { CloseHandle(rd); return -1; }
        std::atomic<bool> killed{ false };
        std::thread watchdog([&] {
            if (WaitForSingleObject(pi.hProcess, static_cast<DWORD>(timeoutMs)) == WAIT_TIMEOUT) { killed.store(true); TerminateProcess(pi.hProcess, 2); }
        });
        char buf[4096];
        DWORD n = 0;
        while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n > 0) out.append(buf, n);
        WaitForSingleObject(pi.hProcess, 5000);
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        watchdog.join();
        CloseHandle(rd); CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        if (killed.load()) { out = "took longer than " + std::to_string(timeoutMs / 1000) + " s and was stopped"; return -2; }
        return static_cast<int>(code);
    }

    // ---- the resolver (worker thread) and what it produced
    std::mutex g_mx;
    std::thread g_worker;
    std::atomic<bool> g_busy{ false };
    std::string g_direct, g_directTitle, g_forUrl, g_lastId, g_failWhy;
    double g_directAt = -1.0;                // Engine::Time() when the direct stream was produced
    bool   g_directIsFile = false;           // a downloaded file (never expires) rather than a stream
    bool   g_failed = false;
    double g_retryAt = 0.0;
    std::vector<std::string> g_playlist;     // ids of the playlist, listed once per session
    std::string g_playlistFor;
    bool g_playlistTried = false;
    bool g_said = false;

    // yt-dlp + ffmpeg -> <dir>\<id>.mp4 (1080p H.264 + AAC merged). False with `why` when it could not.
    bool DownloadMerged(std::string const& exe, std::string const& id, std::string const& outPath, std::string& why, int& seconds) {
        std::string ffDir = DirOf(exe);
        std::string ff = FileExists(ffDir + "\\ffmpeg.exe") ? " --ffmpeg-location \"" + ffDir + "\"" : std::string();
        std::string args = "--no-cache-dir --no-playlist --no-mtime" + ff + " -f \"" + kFileFormat + "\" --merge-output-format mp4 -o \"" + outPath + "\" \"https://www.youtube.com/watch?v=" + id + "\"";
        ULONGLONG t0 = GetTickCount64();
        std::string out;
        int rc = RunCapture(exe, args, 180000, out);
        seconds = static_cast<int>((GetTickCount64() - t0) / 1000);
        if (rc == 0 && FileExists(outPath)) return true;
        why = "download by " + exe.substr(exe.find_last_of("\\/") + 1) + " failed (" + std::to_string(rc) + "): " + LastLine(out.empty() ? "no output" : out);
        DeleteFileW(Wide(outPath).c_str());
        return false;
    }

    // A LOCAL FILE as the setting (owner, 2026-10-22: "download the video, upscale it to 4K and use that directly"):
    // "C:\...\video.mp4", "\\server\share\video.mp4" or "file:///C:/.../video.mp4" -- played as is, no yt-dlp at all.
    bool LocalPathOf(std::string const& u, std::string& path) {
        std::string s = Trim(u);
        if (s.size() > 2 && s[0] == '"' && s.back() == '"') s = s.substr(1, s.size() - 2);   // a pasted "quoted" path
        if (s.rfind("file:///", 0) == 0) { s = s.substr(8); for (char& c : s) if (c == '/') c = '\\'; }
        else if (s.rfind("file:", 0) == 0) return false;
        bool drive = s.size() > 2 && std::isalpha(static_cast<unsigned char>(s[0])) && s[1] == ':' && (s[2] == '\\' || s[2] == '/');
        bool unc = s.rfind("\\\\", 0) == 0;
        if (!drive && !unc) return false;
        path = s;
        return true;
    }

    void ResolveWorker(std::string url) {
        std::string why, direct, title, pickedId;
        bool isFile = false;
        std::string localPath;
        bool local = LocalPathOf(url, localPath);
        auto exes = local ? std::vector<std::string>() : StreamYtDlps();
        if (local) {
            if (FileExists(localPath)) { direct = FileUrl(localPath); title = localPath.substr(localPath.find_last_of("\\/") + 1) + " (local file)"; isFile = true; }
            else why = "no such file: " + localPath;
        } else if (exes.empty()) why = "no yt-dlp.exe on this PC (VRChat downloads its own the first time a world plays a video)";
        else {
            // 1. a playlist: list it once (a real yt-dlp only; VRChat's build has no --flat-playlist), pick an entry
            std::string list = Param(url, "list");
            std::string id = VideoIdOf(url);
            if (!list.empty()) {
                std::vector<std::string> ids;
                {
                    std::lock_guard<std::mutex> lk(g_mx);
                    if (g_playlistFor == list) ids = g_playlist;
                }
                if (ids.empty() && !g_playlistTried) {
                    g_playlistTried = true;
                    for (auto& exe : exes) {
                        std::string out;
                        int rc = RunCapture(exe, "--no-cache-dir --flat-playlist --print \"%(id)s\" \"https://www.youtube.com/playlist?list=" + list + "\"", 30000, out);
                        if (rc != 0) continue;
                        size_t p = 0;
                        while (p < out.size()) {
                            size_t e = out.find('\n', p);
                            std::string line = Trim(out.substr(p, e == std::string::npos ? std::string::npos : e - p));
                            if (SafeId(line) && line.size() >= 8 && line.size() <= 16) ids.push_back(line);
                            if (e == std::string::npos) break;
                            p = e + 1;
                        }
                        if (!ids.empty()) {
                            std::lock_guard<std::mutex> lk(g_mx);
                            g_playlist = ids; g_playlistFor = list;
                            break;
                        }
                    }
                }
                if (ids.size() > 1) {
                    std::mt19937 rng(static_cast<unsigned>(GetTickCount64()));
                    std::string last;
                    { std::lock_guard<std::mutex> lk(g_mx); last = g_lastId; }
                    for (int tries = 0; tries < 8; ++tries) {
                        pickedId = ids[rng() % ids.size()];
                        if (pickedId != last) break;
                    }
                } else if (!ids.empty()) pickedId = ids[0];
            }
            if (pickedId.empty()) pickedId = id;
            std::string target = pickedId.empty() ? url : "https://www.youtube.com/watch?v=" + pickedId;
            // 2. THE FILE (quality): already downloaded -> at once; a real yt-dlp here -> download + merge 1080p now
            if (SafeId(pickedId)) {
                std::string dir = CacheDir();
                if (!dir.empty()) {
                    std::string path = dir + "\\" + pickedId + ".mp4";
                    if (FileExists(path)) { direct = FileUrl(path); title = pickedId + " (file on disk)"; isFile = true; }
                    else {
                        std::string real = RealYtDlp();
                        if (!real.empty()) {
                            int secs = 0;
                            std::string dwhy;
                            if (DownloadMerged(real, pickedId, path, dwhy, secs)) {
                                direct = FileUrl(path); title = pickedId + " (1080p file, downloaded in " + std::to_string(secs) + " s)"; isFile = true;
                                TrimCache(dir);
                            } else Log::Writef("Warning", OBF("[LoadingVideo] %s -- the stream is used instead."), dwhy.c_str());
                        }
                    }
                }
            }
            // 3. THE STREAM (what VRChat's own yt-dlp gives: progressive, 360p for most videos)
            if (direct.empty()) {
                for (auto& exe : exes) {
                    std::string out;
                    int rc = RunCapture(exe, std::string("--no-cache-dir -f \"") + kStreamFormat + "\" -g \"" + target + "\"", 40000, out);
                    std::string line = FirstLine(out);
                    if (rc == 0 && line.rfind("http", 0) == 0) { direct = line; break; }
                    why = "yt-dlp (" + exe.substr(exe.find_last_of("\\/") + 1) + ") said: " + FirstLine(out.empty() ? "no output" : out);
                }
                if (!direct.empty()) title = (pickedId.empty() ? url : pickedId) + " (stream)";
            }
        }
        std::lock_guard<std::mutex> lk(g_mx);
        if (!direct.empty()) {
            g_direct = direct; g_directTitle = title; g_forUrl = url; g_lastId = pickedId; g_directAt = Engine::Time(); g_directIsFile = isFile;
            g_failed = false; g_failWhy.clear();
        } else {
            g_failed = true; g_failWhy = why; g_retryAt = Engine::Time() + 120.0;
        }
        g_busy.store(false);
    }

    void BeginResolve(std::string const& url) {
        if (g_busy.exchange(true)) return;
        if (g_worker.joinable()) g_worker.join();
        g_worker = std::thread(ResolveWorker, url);
    }

    // ---- the player and the two screens
    enum class St { Idle, Playing };
    St    g_state = St::Idle;
    GcRef g_playerGo, g_player, g_source, g_rt, g_screen, g_mat, g_flat, g_vrcBackground;
    bool  g_shown = false;
    float g_fade = -1.f;
    double g_startedAt = 0.0, g_nextBgFind = 0.0;
    long long g_lastFrame = -1;
    bool  g_saidFlat = false;

    void* MainCamera() {
        static void* mainCam = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_main"), 0);
        void* cam = mainCam ? Il2::Invoke(mainCam, nullptr, nullptr) : nullptr;
        return (cam && Unity::IsAlive(cam)) ? cam : nullptr;
    }

    bool EnsurePlayer() {
        if (void* p = g_player.Get(); p && Unity::IsAlive(p)) return true;
        g_player.Reset(); g_source.Reset(); g_playerGo.Reset();
        void* rtClass = Il2::FindClass(OBF("UnityEngine.RenderTexture"));
        static void* rtCtor = SigOf(OBF("UnityEngine.RenderTexture"), OBF(".ctor"), { "Int32", "Int32", "Int32" });
        if (!rtClass || !rtCtor) return false;
        void* rt = g_rt.Get();
        if (!rt || !Unity::IsAlive(rt)) {
            rt = NewObject(rtClass);
            if (!rt) return false;
            { int w = kTexW, h = kTexH, d = 0; void* a[3] = { &w, &h, &d }; Il2::Invoke(rtCtor, rt, a); }
            if (Il2::LastException()) return false;
            static void* hide = Il2::FindMethod(OBF("UnityEngine.Object"), OBF("set_hideFlags"), 1);
            if (hide) { int flags = 61; void* a[1] = { &flags }; Il2::Invoke(hide, rt, a); }
            g_rt.Set(rt);
        }
        void* go = Ui::NewRect("VRCA_LoadingVideo", nullptr);
        if (!go) return false;
        static void* keep = Il2::FindMethod(OBF("UnityEngine.Object"), OBF("DontDestroyOnLoad"), 1);
        if (keep) { void* a[1] = { go }; Il2::Invoke(keep, nullptr, a); }
        void* src = Unity::AddComponent(go, OBF("UnityEngine.AudioSource"));
        void* vp = Unity::AddComponent(go, OBF("UnityEngine.Video.VideoPlayer"));
        if (!vp) { Unity::Destroy(go); return false; }
        bool off = false, on = true;
        float zero = 0.f;
        if (src) {
            Set1(src, OBF("set_playOnAwake"), &off);
            Set1(src, OBF("set_spatialBlend"), &zero);
            Set1(src, OBF("set_ignoreListenerVolume"), &on);     // VRChat drops the listener to 0 for most of a load
            Set1(src, OBF("set_ignoreListenerPause"), &on);
        }
        int source = 1, render = 2, audio = src ? 1 : 2;           // VideoSource.Url, RenderTexture, AudioSource
        Set1(vp, OBF("set_playOnAwake"), &off);
        Set1(vp, OBF("set_source"), &source);
        Set1(vp, OBF("set_renderMode"), &render);
        Set1(vp, OBF("set_targetTexture"), rt);
        Set1(vp, OBF("set_isLooping"), &on);
        Set1(vp, OBF("set_skipOnDrop"), &on);
        Set1(vp, OBF("set_audioOutputMode"), &audio);
        unsigned short tracks = 1, track0 = 0;
        Set1(vp, OBF("set_controlledAudioTrackCount"), &tracks);
        if (void* en = SigOf(OBF("UnityEngine.Video.VideoPlayer"), OBF("EnableAudioTrack"), { "UInt16", "Boolean" })) { void* a[2] = { &track0, &on }; Il2::Invoke(en, vp, a); }
        if (src) if (void* to = SigOf(OBF("UnityEngine.Video.VideoPlayer"), OBF("SetTargetAudioSource"), { "UInt16", "AudioSource" })) { void* a[2] = { &track0, src }; Il2::Invoke(to, vp, a); }
        g_playerGo.Set(go); g_player.Set(vp); if (src) g_source.Set(src);
        return true;
    }

    // THE VR SCREEN: a quad 15 m ahead of the main camera (VRChat's world-space loading panel sits in front of it).
    bool EnsureScreen(void* cam) {
        if (void* s = g_screen.Get(); s && Unity::IsAlive(s)) return true;
        g_screen.Reset();
        static void* create   = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("CreatePrimitive"), 1);
        static void* setLocal = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localPosition"), 1);
        static void* setLocalRot = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localRotation"), 1);
        static void* setScale = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localScale"), 1);
        static void* setLayer = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("set_layer"), 1);
        static void* getMask  = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_cullingMask"), 0);
        static void* find     = SigOf(OBF("UnityEngine.Shader"), OBF("Find"), { "String" });
        static void* ctor     = SigOf(OBF("UnityEngine.Material"), OBF(".ctor"), { "Shader" });
        static void* setTex   = SigOf(OBF("UnityEngine.Material"), OBF("SetTexture"), { "String", "Texture" });
        void* rt = g_rt.Get();
        if (!create || !find || !ctor || !setTex || !rt) return false;
        void* mat = g_mat.Get();
        if (!mat || !Unity::IsAlive(mat)) {
            void* shader = nullptr;
            for (char const* name : { "Unlit/Texture", "VRChat/UI/Unlit/Transparent", "UI/Default" }) {
                void* fa[1] = { Il2::NewString(name) };
                shader = Il2::Invoke(find, nullptr, fa);
                if (shader && Unity::IsAlive(shader)) break;
                shader = nullptr;
            }
            if (!shader) return false;
            mat = NewObject(Il2::FindClass(OBF("UnityEngine.Material")));
            if (!mat) return false;
            { void* a[1] = { shader }; Il2::Invoke(ctor, mat, a); }
            if (Il2::LastException() || !Unity::IsAlive(mat)) return false;
            { void* a[2] = { Il2::NewString(OBF("_MainTex")), rt }; Il2::Invoke(setTex, mat, a); }
            g_mat.Set(mat);
        }
        int quad = 5;
        void* pa[1] = { &quad };
        void* go = Il2::Invoke(create, nullptr, pa);
        if (!go || Il2::LastException() || !Unity::IsAlive(go)) return false;
        Unity::SetName(go, "VRCA_LoadingVideoScreen");
        if (void* col = Unity::GetComponent(go, OBF("UnityEngine.Collider"))) Unity::Destroy(col);
        if (void* r = Unity::GetComponent(go, OBF("UnityEngine.Renderer"))) {
            int off = 0; bool no = false;
            Set1(r, OBF("set_shadowCastingMode"), &off);
            Set1(r, OBF("set_receiveShadows"), &no);
            Set1(r, OBF("set_allowOcclusionWhenDynamic"), &no);
            Set1(r, OBF("set_sharedMaterial"), mat);
        }
        void* tr = Unity::Transform(go);
        void* camTr = Unity::Transform(Unity::GameObjectOf(cam));
        if (!tr || !camTr) { Unity::Destroy(go); return false; }
        Unity::SetParent(tr, camTr, false);
        float wide = kHeight * 16.f / 9.f;
        if (setLocal) { float p[3] = { 0.f, kUp, kAhead }; void* a[1] = { p }; Il2::Invoke(setLocal, tr, a); }
        if (setLocalRot) { float q[4] = { 0.f, 0.f, 0.f, 1.f }; void* a[1] = { q }; Il2::Invoke(setLocalRot, tr, a); }
        if (setScale) { float s[3] = { wide, kHeight, 1.f }; void* a[1] = { s }; Il2::Invoke(setScale, tr, a); }
        int mask = -1;
        if (getMask) if (void* r = Il2::Invoke(getMask, cam, nullptr)) mask = IntOf(r);
        int layer = (mask & (1 << 10)) ? 10 : 0;
        if (setLayer) { void* a[1] = { &layer }; Il2::Invoke(setLayer, go, a); }
        Unity::SetActive(go, false);
        g_screen.Set(go);
        return true;
    }

    // THE DESKTOP SCREEN (the owner's "replace the loading video" technique, injected live first, 2026-10-22):
    // VRChat's flat loading screen is a SCREEN SPACE OVERLAY canvas ("FlatLoadingOverlay(Clone)" under
    // TrackingVolume/VRLoadingOverlay, kept for the session, its Container switched on per load) with an opaque
    // dark-blue "Background" Image under the world card -- it covers everything the camera draws, the VR quad
    // included. So on desktop the video is a RawImage INSIDE that canvas: first child of Background (over the blue,
    // under the card and the "Initializing World..." indicator), stretched over the whole screen, cropped to cover.
    void* VrcBackground() {
        if (void* go = g_vrcBackground.Get(); go && Unity::IsAlive(go)) return go;
        g_vrcBackground.Reset();
        double now = Engine::Time();
        if (now < g_nextBgFind) return nullptr;
        g_nextBgFind = now + 2.0;
        void* flat = Unity::Find("FlatLoadingOverlay(Clone)");
        if (!flat) return nullptr;                                 // VR, or not built yet
        void* tr = Unity::FindChild(Unity::Transform(flat), "Container/Canvas/Background");
        void* go = tr ? Unity::GameObjectOf(tr) : nullptr;
        if (!go || !Unity::IsAlive(go)) return nullptr;
        g_vrcBackground.Set(go);
        return go;
    }
    bool EnsureFlat() {
        if (void* f = g_flat.Get(); f && Unity::IsAlive(f)) return true;
        g_flat.Reset();
        void* bg = VrcBackground();
        void* rt = g_rt.Get();
        if (!bg || !rt) return false;
        void* go = Ui::NewRect("VRCA_LoadingVideoFlat", Unity::Transform(bg));
        if (!go) return false;
        void* raw = Unity::AddComponent(go, OBF("UnityEngine.UI.RawImage"));
        if (!raw) { Unity::Destroy(go); return false; }
        Ui::Stretch(Ui::RectOf(go), 0.f);
        Unity::SetSiblingIndex(Unity::Transform(go), 0);
        Set1(raw, OBF("set_texture"), rt);
        Ui::SetColor(raw, Ui::Rgba{ 1.f, 1.f, 1.f, 1.f });
        Ui::SetRaycast(raw, false);
        Unity::SetActive(go, false);
        g_flat.Set(go);
        if (!g_saidFlat) { g_saidFlat = true; Log::Info(OBF("[LoadingVideo] desktop screen placed inside VRChat's loading screen (under the world card).")); }
        return true;
    }
    // The 16:9 picture covers the whole screen: the overflow is cropped (a 21:9 screen loses a band top and bottom).
    void FitFlat() {
        void* f = g_flat.Get();
        void* raw = f ? Unity::GetComponent(f, OBF("UnityEngine.UI.RawImage")) : nullptr;
        if (!raw) return;
        float sw = 1920.f, sh = 1080.f;
        ScreenUI::ScreenSize(sw, sh);
        if (sw < 1.f || sh < 1.f) { sw = 1920.f; sh = 1080.f; }
        float sa = sw / sh, va = 16.f / 9.f;
        float r[4] = { 0.f, 0.f, 1.f, 1.f };
        if (sa >= va) { float h = va / sa; r[1] = (1.f - h) * 0.5f; r[3] = h; }
        else          { float w = sa / va; r[0] = (1.f - w) * 0.5f; r[2] = w; }
        Set1(raw, OBF("set_uvRect"), r);
    }

    // ---- KEEPING THE DESKTOP SCREEN ON SCREEN (3.9.639). VRChat's loading screen is not one still picture: at
    // the end of a load ("100% Processing...") the camera's loading skin (the teal room with the bubbles) showed
    // under the world card instead of the video (owner, 2026-10-22: "des ptits problem lors du remplacement de la
    // video"). Our RawImage lives INSIDE Background, so whatever VRChat does to Background it does to us. Every
    // tick while the video shows: a screen VRChat destroyed (loading screen remade) is rebuilt; a Background
    // switched off or faded out (CanvasGroup) has the screen lifted beside it on the Canvas, same draw order,
    // its own life, and put back inside for the next load; a renderer alpha VRChat crossfaded away is put back.
    // The overlay's children are said once per change (6 per load at most) so the journal shows what VRChat did.
    bool        g_promoted = false, g_saidRebuilt = false, g_saidFaded = false;
    std::string g_diagLast;
    int         g_diagCount = 0;
    double      g_nextDiag = 0.0, g_nextPopupFind = 0.0;
    GcRef       g_popup;
    bool        g_saidNear = false;

    // THE DESKTOP QUAD, NEAR (3.9.640). A "Traveling to" load (instance change) shows NO flat overlay at all: the
    // main camera renders VRChat's loading room (teal, bubbles) and the LoadingPopup card (UserInterface/MenuContent,
    // a world-space canvas) is drawn by the stacked "Cam_InternalUI" (layer 19 only, depth cleared) over everything
    // the main camera drew. The quad at 15 m sat behind the room's walls (owner's capture at 30%: no video at
    // all). On desktop the quad now sits kNear ahead of the camera, sized to its field of view (cover: 16:9 cropped
    // on a wider screen), drawn by the main camera, so UNDER the card and OVER the room. VR keeps the 15 m quad.
    void FitQuad(void* cam, bool desktop) {
        void* s = g_screen.Get();
        void* tr = (s && Unity::IsAlive(s)) ? Unity::Transform(s) : nullptr;
        if (!tr) return;
        static void* setLocal = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localPosition"), 1);
        static void* setScale = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localScale"), 1);
        float wide = kHeight * 16.f / 9.f, high = kHeight, ahead = kAhead, up = kUp;
        if (desktop) {
            float fov = FloatOf(Call0(cam, OBF("get_fieldOfView")));
            float aspect = FloatOf(Call0(cam, OBF("get_aspect")));
            if (fov < 1.f || fov > 179.f) fov = 60.f;
            if (aspect < 0.2f || aspect > 10.f) aspect = 16.f / 9.f;
            ahead = kNear; up = 0.f;
            float fitH = 2.f * ahead * std::tan(fov * 0.5f * 3.14159265f / 180.f) * 1.03f;
            float fitW = fitH * aspect;
            if (aspect >= 16.f / 9.f) { wide = fitW; high = wide * 9.f / 16.f; }
            else                      { high = fitH; wide = high * 16.f / 9.f; }
            if (!g_saidNear) { g_saidNear = true; Log::Writef("Info", OBF("[LoadingVideo] desktop: the camera quad sits %.2f m ahead, %.2f x %.2f m (fov %.0f, aspect %.3f), under VRChat's loading card."), ahead, wide, high, fov, aspect); }
        }
        if (setLocal) { float p[3] = { 0.f, up, ahead }; void* a[1] = { p }; Il2::Invoke(setLocal, tr, a); }
        if (setScale) { float sc[3] = { wide, high, 1.f }; void* a[1] = { sc }; Il2::Invoke(setScale, tr, a); }
    }
    void* LoadingPopup() {           // VRChat's "Traveling to" card (inactive between loads)
        if (void* p = g_popup.Get(); p && Unity::IsAlive(p)) return p;
        g_popup.Reset();
        double now = Engine::Time();
        if (now < g_nextPopupFind) return nullptr;
        g_nextPopupFind = now + 2.0;
        void* ui = Unity::Find("UserInterface");
        void* tr = ui ? Unity::FindChild(Unity::Transform(ui), "MenuContent/Popups/LoadingPopup") : nullptr;
        void* go = tr ? Unity::GameObjectOf(tr) : nullptr;
        if (go) g_popup.Set(go);
        return go;
    }
    int SiblingIndexOf(void* tr) {
        static void* m = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("GetSiblingIndex"), 0);
        return (m && tr) ? IntOf(Il2::Invoke(m, tr, nullptr)) : 0;
    }
    std::string ChildrenOf(void* tr) {
        std::string s;
        int n = tr ? Unity::ChildCount(tr) : 0;
        for (int i = 0; i < n && i < 14; ++i) {
            void* c = Unity::ChildAt(tr, i);
            void* o = c ? Unity::GameObjectOf(c) : nullptr;
            if (!o) continue;
            if (!s.empty()) s += ", ";
            s += Unity::Name(o) + (Unity::ActiveSelf(o) ? "(on)" : "(off)");
        }
        return s;
    }
    bool BackgroundHidden(void* bg) {
        if (!Unity::ActiveSelf(bg)) return true;
        if (void* cg = Unity::GetComponent(bg, OBF("UnityEngine.CanvasGroup")))
            if (FloatOf(Call0(cg, OBF("get_alpha"))) < 0.05f) return true;
        return false;
    }
    void SayOverlay(void* bg) {
        double now = Engine::Time();
        if (now < g_nextDiag || g_diagCount >= 6) return;
        g_nextDiag = now + 0.5;
        void* canvas = Unity::Parent(Unity::Transform(bg));
        void* container = canvas ? Unity::Parent(canvas) : nullptr;
        void* containerGo = container ? Unity::GameObjectOf(container) : nullptr;
        void* popup = LoadingPopup();
        std::string line = std::string("flat Container") + (containerGo && Unity::ActiveSelf(containerGo) ? "(on)" : "(off)")
                         + ", LoadingPopup" + (popup ? (Unity::ActiveSelf(popup) ? "(on)" : "(off)") : "(?)")
                         + " | " + (canvas ? ChildrenOf(canvas) : std::string("(no canvas)")) + " | inside Background: " + ChildrenOf(Unity::Transform(bg));
        if (line == g_diagLast) return;
        g_diagLast = line;
        ++g_diagCount;
        Log::Writef("Info", OBF("[LoadingVideo] overlay canvas: %s"), line.c_str());
    }
    void Promote(void* f, void* bg, char const* why) {
        void* canvas = Unity::Parent(Unity::Transform(bg));
        if (!canvas) return;
        Unity::SetParent(Unity::Transform(f), canvas, false);
        Unity::SetSiblingIndex(Unity::Transform(f), SiblingIndexOf(Unity::Transform(bg)) + 1);
        Ui::Stretch(Ui::RectOf(f), 0.f);
        Unity::SetActive(f, true);
        g_promoted = true;
        Log::Writef("Info", OBF("[LoadingVideo] %s -- desktop screen lifted beside it on the canvas: %s"), why, ChildrenOf(canvas).c_str());
    }
    void ParkHome() {                 // back inside Background, first child, the known-good place for the next load
        void* f = g_flat.Get(); void* bg = g_vrcBackground.Get();
        if (g_promoted && f && Unity::IsAlive(f) && bg && Unity::IsAlive(bg)) {
            Unity::SetParent(Unity::Transform(f), Unity::Transform(bg), false);
            Unity::SetSiblingIndex(Unity::Transform(f), 0);
            Ui::Stretch(Ui::RectOf(f), 0.f);
        }
        g_promoted = false;
    }
    void KeepOwnAlpha(void* f) {
        void* raw = Unity::GetComponent(f, OBF("UnityEngine.UI.RawImage"));
        void* cr = raw ? Call0(raw, OBF("get_canvasRenderer")) : nullptr;
        if (!cr || !Unity::IsAlive(cr)) return;
        float a = FloatOf(Call0(cr, OBF("GetAlpha")));
        if (a < 0.99f) {
            float one = 1.f;
            Set1(cr, OBF("SetAlpha"), &one);
            if (!g_saidFaded) { g_saidFaded = true; Log::Writef("Info", OBF("[LoadingVideo] VRChat faded the screen's renderer to %.2f -- put back to 1."), a); }
        }
    }
    void KeepFlatVisible() {
        void* f = g_flat.Get();
        if (!f || !Unity::IsAlive(f)) {
            g_flat.Reset(); g_promoted = false;
            if (!EnsureFlat()) return;                     // the Background lookup is throttled (2 s)
            FitFlat();
            Unity::SetActive(g_flat.Get(), true);
            if (!g_saidRebuilt) { g_saidRebuilt = true; Log::Info(OBF("[LoadingVideo] desktop screen rebuilt: VRChat remade its loading screen.")); }
            return;
        }
        void* bg = g_vrcBackground.Get();
        if (!bg || !Unity::IsAlive(bg)) return;
        SayOverlay(bg);
        KeepOwnAlpha(f);
        if (!g_promoted && BackgroundHidden(bg))
            Promote(f, bg, Unity::ActiveSelf(bg) ? "VRChat faded its Background out" : "VRChat switched its Background off");
    }

    void SetVolume(float v) {
        if (void* src = g_source.Get(); src && Unity::IsAlive(src)) { float f = v; Set1(src, OBF("set_volume"), &f); }
    }
    void ShowScreens(bool on) {
        if (void* s = g_screen.Get(); s && Unity::IsAlive(s)) Unity::SetActive(s, on);
        if (void* f = g_flat.Get(); f && Unity::IsAlive(f)) Unity::SetActive(f, on);
    }
}

namespace LoadingVideo {

    void Prepare(bool on, std::string const& url) {
        if (!on || url.empty() || g_state == St::Playing) return;
        double now = Engine::Time();
        bool have;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            have = !g_direct.empty() && g_forUrl == url && (g_directIsFile || now - g_directAt < kFreshSeconds);
            if (g_failed && now < g_retryAt) return;
            if (g_forUrl != url) { g_playlistTried = false; }
        }
        if (have || g_busy.load()) return;
        BeginResolve(url);
    }

    bool Start(float volume) {
        std::string direct, title;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            if (g_direct.empty() || (!g_directIsFile && Engine::Time() - g_directAt > kFreshSeconds)) {
                if (!g_said && !g_failWhy.empty()) { g_said = true; Log::Writef("Warning", OBF("[LoadingVideo] no video for this load: %s -- the loading song plays."), g_failWhy.c_str()); }
                return false;
            }
            direct = g_direct; title = g_directTitle;
        }
        void* cam = MainCamera();
        if (!cam) { Log::Warn(OBF("[LoadingVideo] no main camera -- the loading song plays.")); return false; }
        if (!EnsurePlayer() || !EnsureScreen(cam)) { Log::Warn(OBF("[LoadingVideo] the player or its screen could not be built -- the loading song plays.")); return false; }
        if (EnsureFlat()) FitFlat();                       // desktop only; VR has no flat overlay
        FitQuad(cam, Unity::Find("FlatLoadingOverlay(Clone)") != nullptr);   // desktop = VRChat built its flat overlay
        void* vp = g_player.Get();
        Set1(vp, OBF("set_url"), Il2::NewString(direct.c_str()));
        SetVolume(0.f);
        Call0(vp, OBF("Play"));
        if (void* e = Il2::LastException()) { Log::Writef("Warning", OBF("[LoadingVideo] Play threw: %s"), Il2::DescribeException(e).c_str()); return false; }
        g_state = St::Playing;
        g_startedAt = Engine::Time();
        g_lastFrame = -1;
        g_shown = false;
        g_fade = -1.f;
        g_promoted = false; g_saidRebuilt = false; g_saidFaded = false;
        g_diagLast.clear(); g_diagCount = 0; g_nextDiag = 0.0;
        Log::Writef("Info", OBF("[LoadingVideo] playing %s on the loading screen."), title.c_str());
        // the stream was used: the next load gets a fresh one (a different playlist entry when there is a list)
        { std::lock_guard<std::mutex> lk(g_mx); g_direct.clear(); }
        return true;
    }

    void Tick(float fade, float volume) {
        if (g_state != St::Playing) return;
        void* vp = g_player.Get(); void* screen = g_screen.Get();
        if (!vp || !Unity::IsAlive(vp) || !screen || !Unity::IsAlive(screen)) { Stop(); return; }
        long long f = LongOf(Call0(vp, OBF("get_frame")));
        if (f > g_lastFrame) g_lastFrame = f;
        if (!g_shown && f >= 1) { g_shown = true; ShowScreens(true); Log::Info(OBF("[LoadingVideo] first frame on the screen.")); }
        if (g_shown) KeepFlatVisible();
        if (!g_shown && Engine::Time() - g_startedAt > 12.0) {
            Log::Warn(OBF("[LoadingVideo] no picture after 12 s -- the video is dropped for this load."));
            Stop();
            return;
        }
        float v = std::clamp(volume, 0.f, 1.f) * std::clamp(fade, 0.f, 1.f);
        if (std::fabs(v - g_fade) > 0.01f) { g_fade = v; SetVolume(v); }
    }

    void Stop() {
        if (g_state != St::Playing) return;
        g_state = St::Idle;
        if (void* vp = g_player.Get(); vp && Unity::IsAlive(vp)) Call0(vp, OBF("Stop"));
        ShowScreens(false);
        ParkHome();
        g_shown = false;
        Log::Info(OBF("[LoadingVideo] stopped."));
    }

    void Drop() {
        Stop();
        if (void* s = g_screen.Get(); s && Unity::IsAlive(s)) Unity::Destroy(s);
        if (void* f = g_flat.Get(); f && Unity::IsAlive(f)) Unity::Destroy(f);
        if (void* go = g_playerGo.Get(); go && Unity::IsAlive(go)) Unity::Destroy(go);
        g_screen.Reset(); g_flat.Reset(); g_playerGo.Reset(); g_player.Reset(); g_source.Reset();
    }

    char const* State() {
        if (g_state == St::Playing) return "playing";
        if (g_busy.load()) return "resolving";
        std::lock_guard<std::mutex> lk(g_mx);
        if (!g_direct.empty()) return "ready";
        return g_failed ? "failed" : "idle";
    }
}

}
