#include "funnyfact.hpp"
#include "obf.hpp"
#include "bridge.hpp"
#include "engine.hpp"
#include "il2cpp.hpp"
#include "log.hpp"
#include "panelskin.hpp"
#include "player.hpp"
#include "screenui.hpp"
#include "unity.hpp"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>

namespace VRCA {

namespace {
    constexpr int   kClipW = 720, kClipH = 1280;     // the embedded clip (FUNNY_FACT_VIDEO), portrait
    constexpr float kViewShare = 0.78f;             // of the canvas height the picture takes

    // A method by class, name and EXACT parameter class names (RenderTexture has four 3-int constructors).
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

    // This DLL's own folder (BepInEx\VRChatArchive): the clip is written there once.
    std::string OwnDir() {
        HMODULE h = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&OwnDir), &h);
        char buf[MAX_PATH];
        DWORD n = h ? GetModuleFileNameA(h, buf, MAX_PATH) : 0;
        if (n == 0 || n >= MAX_PATH) return {};
        std::string p(buf, n);
        size_t k = p.find_last_of("\\/");
        return k == std::string::npos ? std::string() : p.substr(0, k);
    }

    // An RCDATA resource -> <own dir>\<file>, written only when absent or of another size.
    std::string ExtractResource(char const* resource, char const* file) {
        Ui::Bytes r = Ui::Resource(resource);
        if (!r.data || !r.size) return {};
        std::string dir = OwnDir();
        if (dir.empty()) return {};
        std::string path = dir + "\\" + file;
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fa) && fa.nFileSizeHigh == 0 && fa.nFileSizeLow == r.size) {
            if (r.size > (1u << 20)) return path;            // the clip: same size = same file
            // a small file (the shader bundle) is compared whole: a rebuild can keep its size
            std::ifstream in(path, std::ios::binary);
            std::string have((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (have.size() == r.size && std::memcmp(have.data(), r.data, r.size) == 0) return path;
        }
        std::string tmp = path + ".part";
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            if (!f) return {};
            f.write(reinterpret_cast<char const*>(r.data), static_cast<std::streamsize>(r.size));
            if (!f) return {};
        }
        if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return {};
        return path;
    }

    // Where the canvas picture shows: the mod's own overlay on desktop; VRChat's HUD canvas in VR (camera
    // space). IN VR THE HUD COMES FIRST: the overlay is a screen canvas a headset never shows -- taking it
    // because it existed is how the clip played sound-only in VR before 3.9.559.
    void* Host(bool& onHud, bool vr) {
        onHud = false;
        if (!vr) if (void* own = ScreenUI::OverlayHost()) return own;
        void* ui = Unity::Find("UserInterface");
        void* hud = ui ? Unity::FindChild(Unity::Transform(ui), "UnscaledUI/HudContent") : nullptr;
        if (!hud) return vr ? ScreenUI::OverlayHost() : nullptr;
        onHud = true;
        void* canvasTr = Unity::ChildByName(hud, "Canvas");
        return canvasTr ? canvasTr : hud;
    }

    // Everything built under VRChat's HUD must sit on the HUD's layer, or its camera does not draw it.
    void LayerLike(void* go, void* hostTr) {
        static void* getLayer = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("get_layer"), 0);
        static void* setLayer = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("set_layer"), 1);
        if (!getLayer || !setLayer || !go || !hostTr) return;
        void* r = Il2::Invoke(getLayer, Unity::GameObjectOf(hostTr), nullptr);
        if (!r) return;
        int layer = *reinterpret_cast<int*>(static_cast<char*>(r) + 0x10);
        for (void* t : Unity::ComponentsInChildren(go, OBF("UnityEngine.Transform"), true)) {
            void* a[1] = { &layer };
            Il2::Invoke(setLayer, Unity::GameObjectOf(t), a);
        }
    }

    // THE OWNER'S VR SCREEN (owner, 2026-10-11: "le FUN FACT doit etre le shader VR en HUD ... un material
    // video qui est EXACTEMENT a la bonne distance en VR", then "on a deja la video, ta juste a la jouer, pas
    // besoin que ce soit un bundle"). His KSScreenShader material ("Video Screen Overlay", KS Unity Tools)
    // puts the picture in VIEW space: _FloatDistance x _PerceivedDistance ahead (15 x 1.25 = 18.75 m),
    // _VRYOffset 1.5 m down, 25 m wide for its 1000 x 720 video (so 18 m tall), over everything. The same
    // screen here, without his shader or any bundle (VRChat's build keeps no AssetBundle.LoadFrom* at all,
    // measured 2026-10-11): a quad PARENTED TO THE MAIN CAMERA at that spot and size, drawn by VRChat's own
    // UI/Default shader with ZTest Always (unity_GUIZTestMode 8) in the overlay queue -- the nameplate Xray's
    // trick. The clip keeps the tuned 18 m HEIGHT (portrait 720 x 1280 -> 10.1 m wide). On PlayerLocal (10)
    // when the camera draws it: the main view sees it, mirrors do not.
    constexpr float kVrDistance = 15.f * 1.25f, kVrDown = -1.5f, kVrHeight = 25.f * 720.f / 1000.f;

    void* VrScreen(void* rt, GcRef& matOut) {
        static void* mainCam  = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_main"), 0);
        static void* getMask  = Il2::FindMethod(OBF("UnityEngine.Camera"), OBF("get_cullingMask"), 0);
        static void* create   = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("CreatePrimitive"), 1);
        static void* setLocal = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localPosition"), 1);
        static void* setScale = Il2::FindMethod(OBF("UnityEngine.Transform"), OBF("set_localScale"), 1);
        static void* setLayer = Il2::FindMethod(OBF("UnityEngine.GameObject"), OBF("set_layer"), 1);
        static void* setQueue = Il2::FindMethod(OBF("UnityEngine.Material"), OBF("set_renderQueue"), 1);
        static void* find     = SigOf(OBF("UnityEngine.Shader"), OBF("Find"), { "String" });
        static void* ctor     = SigOf(OBF("UnityEngine.Material"), OBF(".ctor"), { "Shader" });
        static void* setFloat = SigOf(OBF("UnityEngine.Material"), OBF("SetFloat"), { "String", "Single" });
        static void* setTex   = SigOf(OBF("UnityEngine.Material"), OBF("SetTexture"), { "String", "Texture" });
        void* cam = mainCam ? Il2::Invoke(mainCam, nullptr, nullptr) : nullptr;
        if (!cam || !Unity::IsAlive(cam) || !create || !find || !ctor || !setFloat || !setTex) {
            Log::Warn(OBF("[FunnyFact] VR screen: no main camera or a missing Unity call -- the HUD picture is used."));
            return nullptr;
        }
        void* fa[1] = { Il2::NewString(OBF("UI/Default")) };
        void* shader = Il2::Invoke(find, nullptr, fa);
        if (!shader || !Unity::IsAlive(shader)) {
            Log::Warn(OBF("[FunnyFact] VR screen: UI/Default is not in this build -- the HUD picture is used."));
            return nullptr;
        }
        void* mat = NewObject(Il2::FindClass(OBF("UnityEngine.Material")));
        if (!mat) return nullptr;
        { void* a[1] = { shader }; Il2::Invoke(ctor, mat, a); }
        if (Il2::LastException() || !Unity::IsAlive(mat)) return nullptr;
        matOut.Set(mat);
        { void* a[2] = { Il2::NewString(OBF("_MainTex")), rt }; Il2::Invoke(setTex, mat, a); }
        { float always = 8.f; void* a[2] = { Il2::NewString(OBF("unity_GUIZTestMode")), &always }; Il2::Invoke(setFloat, mat, a); }
        if (setQueue) { int q = 4500; void* a[1] = { &q }; Il2::Invoke(setQueue, mat, a); }   // Overlay+500, as tuned

        int quadType = 5;                                 // PrimitiveType.Quad
        void* pa[1] = { &quadType };
        void* go = Il2::Invoke(create, nullptr, pa);
        if (!go || !Unity::IsAlive(go)) return nullptr;
        Unity::SetName(go, "VRCA_FunnyFactScreen");
        if (void* col = Unity::GetComponent(go, OBF("UnityEngine.Collider"))) Unity::Destroy(col);
        if (void* r = Unity::GetComponent(go, OBF("UnityEngine.Renderer"))) {
            int off = 0;
            Set1(r, OBF("set_shadowCastingMode"), &off);
            bool no = false;                              // never hidden by the world's baked occlusion
            Set1(r, OBF("set_allowOcclusionWhenDynamic"), &no);
            Set1(r, OBF("set_sharedMaterial"), mat);
        }
        void* tr = Unity::Transform(go);
        void* camTr = Unity::Transform(Unity::GameObjectOf(cam));
        if (!tr || !camTr) { Unity::Destroy(go); return nullptr; }
        Unity::SetParent(tr, camTr, false);
        float wide = kVrHeight * static_cast<float>(kClipW) / static_cast<float>(kClipH);
        if (setLocal) { float p[3] = { 0.f, kVrDown, kVrDistance }; void* a[1] = { p }; Il2::Invoke(setLocal, tr, a); }
        if (setScale) { float s[3] = { wide, kVrHeight, 1.f }; void* a[1] = { s }; Il2::Invoke(setScale, tr, a); }
        int mask = -1;
        if (getMask) if (void* r = Il2::Invoke(getMask, cam, nullptr)) mask = *reinterpret_cast<int*>(static_cast<char*>(r) + 0x10);
        int layer = (mask & (1 << 10)) ? 10 : 0;
        if (setLayer) { void* a[1] = { &layer }; Il2::Invoke(setLayer, go, a); }
        Log::Writef("Info", OBF("[FunnyFact] VR screen on the main camera '%s' (layer %d): %.1f x %.1f m, %.2f m ahead, %.1f m down."),
                    Unity::Name(Unity::GameObjectOf(cam)).c_str(), layer, static_cast<double>(wide),
                    static_cast<double>(kVrHeight), static_cast<double>(kVrDistance), static_cast<double>(-kVrDown));
        return go;
    }

    long long FrameOf(void* player) {
        void* r = Call0(player, OBF("get_frame"));
        return r ? *reinterpret_cast<long long*>(static_cast<char*>(r) + 0x10) : -1;
    }
    unsigned long long FrameCountOf(void* player) {
        void* r = Call0(player, OBF("get_frameCount"));
        return r ? *reinterpret_cast<unsigned long long*>(static_cast<char*>(r) + 0x10) : 0;
    }
    bool IsPlayingOf(void* player) {
        void* r = Call0(player, OBF("get_isPlaying"));
        return r && *(static_cast<unsigned char*>(r) + 0x10) != 0;
    }
}

FunnyFactModule::FunnyFactModule()
    : Module("Funny Fact", "plays a funny fact in the middle of your view (the FUNNY FACT card)")
{
    m_enabled = true;          // nothing runs until the card is tapped
    m_locked = true;           // no on/off of its own: the QuickMenu's FUNNY FACT card is its button
    Actions::Register("funnyFact", [](std::string const&, void* u) {
        static_cast<FunnyFactModule*>(u)->Toggle();
    }, this);
}

void FunnyFactModule::Toggle() {
    if (m_playing) Stop("tapped again");
    else if (!Start()) Stop(nullptr);
}

// The picture in the middle of the view on a canvas (the mod's overlay, or VRChat's HUD), a neon rim
// round it. w/h = its size in canvas units.
bool FunnyFactModule::BuildPanel(void* host, bool onHud, void* rt, float& w, float& h) {
    void* panel = Ui::NewRect("VRCA_FunnyFact", host);
    if (!panel) return false;
    m_panel.Set(panel);
    void* pr = Ui::RectOf(panel);
    float cw = 1920.f, ch = 1080.f;
    // get_rect is a RectTransform icall: never handed a plain Transform (the radar's rule).
    static void* rtTypeClass = Il2::FindClass(OBF("UnityEngine.RectTransform"));
    if (rtTypeClass && Il2::ClassOfObject(host) == rtTypeClass) Ui::RectSize(host, cw, ch);
    if (ch < 200.f) ch = 1080.f;
    h = ch * kViewShare;
    w = h * static_cast<float>(kClipW) / static_cast<float>(kClipH);
    Ui::SetAnchors(pr, 0.5f, 0.5f, 0.5f, 0.5f);
    Ui::SetPivot(pr, 0.5f, 0.5f);
    Ui::SetSize(pr, w, h);
    Ui::SetPos(pr, 0.f, 0.f);
    if (void* rimGo = Ui::NewRect("VA_FunnyRim", Unity::Transform(panel))) {
        Ui::Stretch(Ui::RectOf(rimGo), 10.f);
        if (void* rim = Ui::Image(rimGo, Ui::NeonRimSprite(), { 0.710f, 0.482f, 1.000f, 1.f })) {
            Ui::SetSliced(rim);
            Ui::SetRaycast(rim, false);
        }
    }
    if (void* picGo = Ui::NewRect("VA_FunnyPicture", Unity::Transform(panel))) {
        Ui::Stretch(Ui::RectOf(picGo), 0.f);
        void* raw = Unity::AddComponent(picGo, OBF("UnityEngine.UI.RawImage"));
        if (!raw || !Set1(raw, OBF("set_texture"), rt)) { Log::Warn(OBF("[FunnyFact] the picture could not show the clip.")); return false; }
        Ui::SetRaycast(raw, false);
    }
    if (onHud) LayerLike(panel, host);
    return true;
}

bool FunnyFactModule::Start() {
    if (m_path.empty()) {
        m_path = ExtractResource("FUNNY_FACT_VIDEO", "funny_fact.mp4");
        if (m_path.empty()) {
            ScreenUI::Toast("Funny Fact: the clip could not be written next to the mod");
            Log::Warn(OBF("[FunnyFact] no FUNNY_FACT_VIDEO resource, or it could not be written next to the engine."));
            return false;
        }
    }
    bool vr = Player::LocalInVR();
    bool onHud = false;
    void* host = Host(onHud, vr);
    if (!host && !vr) { ScreenUI::Toast("Funny Fact: join a world first"); return false; }
    void* vpClass = Il2::FindClass(OBF("UnityEngine.Video.VideoPlayer"));
    void* rtClass = Il2::FindClass(OBF("UnityEngine.RenderTexture"));
    static void* rtCtor = SigOf(OBF("UnityEngine.RenderTexture"), OBF(".ctor"), { "Int32", "Int32", "Int32" });
    if (!vpClass || !rtClass || !rtCtor) { ScreenUI::Toast("Funny Fact: no video player on this build"); return false; }

    // THE TEXTURE the clip is decoded into.
    void* rt = NewObject(rtClass);
    if (!rt) return false;
    { int w = kClipW, h = kClipH, d = 0; void* a[3] = { &w, &h, &d }; Il2::Invoke(rtCtor, rt, a); }
    if (Il2::LastException()) { Log::Warn(OBF("[FunnyFact] RenderTexture constructor threw.")); return false; }
    static void* hide = Il2::FindMethod(OBF("UnityEngine.Object"), OBF("set_hideFlags"), 1);
    if (hide) { int flags = 61; void* a[1] = { &flags }; Il2::Invoke(hide, rt, a); }   // HideAndDontSave
    m_rt.Set(rt);

    // THE PICTURE, hidden until the first frame: the owner's KSScreenShader screen, on desktop AND in VR
    // (owner, 2026-10-11: his material switches PC / VR by itself and works that way on his DR MUNDO
    // avatar); only when that screen cannot be built, the canvas picture with a neon rim round it.
    char const* where = "overlay";
    float w = 0.f, h = 0.f;
    m_vrScreen = false;
    m_visChecked = false;
    m_fallbackHost.Reset();
    // (desktop keeps the overlay picture: the owner, 2026-10-11, "en desktop marche parfait")
    if (void* screen = vr ? VrScreen(rt, m_screenMat) : nullptr) {
        m_panel.Set(screen);
        m_vrScreen = true;
        if (host) { m_fallbackHost.Set(host); m_fallbackOnHud = onHud; }
        where = vr ? "KS screen, VR" : "KS screen, desktop";
        w = static_cast<float>(kClipW); h = static_cast<float>(kClipH);
    } else if (!host) {
        ScreenUI::Toast("Funny Fact: join a world first");
        return false;
    } else if (!BuildPanel(host, onHud, rt, w, h)) {
        return false;
    } else if (onHud) {
        where = "VR HUD";
    }
    void* panel = m_panel.Get();
    Unity::SetActive(panel, false);
    m_shown = false;

    // THE PLAYER, on an object of its own (kept across scene loads) so the picture can wait hidden.
    void* go = Ui::NewRect("VRCA_FunnyFactPlayer", nullptr);
    if (!go) return false;
    m_playerGo.Set(go);
    static void* keep = Il2::FindMethod(OBF("UnityEngine.Object"), OBF("DontDestroyOnLoad"), 1);
    if (keep) { void* a[1] = { go }; Il2::Invoke(keep, nullptr, a); }
    void* src = Unity::AddComponent(go, OBF("UnityEngine.AudioSource"));
    void* vp = Unity::AddComponent(go, OBF("UnityEngine.Video.VideoPlayer"));
    if (!vp) { Log::Warn(OBF("[FunnyFact] no VideoPlayer component.")); return false; }
    m_player.Set(vp);
    bool off = false, on = true;
    float zero = 0.f, one = 1.f;
    if (src) {
        Set1(src, OBF("set_playOnAwake"), &off);
        Set1(src, OBF("set_spatialBlend"), &zero);       // 2D: heard the same wherever you look
        Set1(src, OBF("set_volume"), &one);
    }
    int source = 1, render = 2, audio = src ? 1 : 2;   // VideoSource.Url, RenderTexture, AudioSource (Direct without one)
    Set1(vp, OBF("set_playOnAwake"), &off);
    if (!Set1(vp, OBF("set_source"), &source) || !Set1(vp, OBF("set_url"), Il2::NewString(m_path.c_str())) ||
        !Set1(vp, OBF("set_renderMode"), &render) || !Set1(vp, OBF("set_targetTexture"), rt)) {
        Log::Warn(OBF("[FunnyFact] the VideoPlayer refused its settings."));
        return false;
    }
    Set1(vp, OBF("set_isLooping"), &off);
    Set1(vp, OBF("set_skipOnDrop"), &on);
    Set1(vp, OBF("set_audioOutputMode"), &audio);
    unsigned short tracks = 1, track0 = 0;
    Set1(vp, OBF("set_controlledAudioTrackCount"), &tracks);
    if (void* en = SigOf(OBF("UnityEngine.Video.VideoPlayer"), "EnableAudioTrack", { "UInt16", "Boolean" })) {
        void* a[2] = { &track0, &on };
        Il2::Invoke(en, vp, a);
    }
    if (src)
        if (void* to = SigOf(OBF("UnityEngine.Video.VideoPlayer"), OBF("SetTargetAudioSource"), { "UInt16", "AudioSource" })) {
            void* a[2] = { &track0, src };
            Il2::Invoke(to, vp, a);
        }
    Call0(vp, "Play");
    if (void* e = Il2::LastException()) {
        Log::Writef("Warning", OBF("[FunnyFact] Play threw: %s"), Il2::DescribeException(e).c_str());
        return false;
    }

    double now = Engine::Time();
    m_playing = true;
    m_startedAt = m_lastFrameAt = now;
    m_lastFrame = -1;
    m_kicks = 0;
    m_next = 0.0;
    Log::Writef("Info", OBF("[FunnyFact] playing (%s, %.0fx%.0f in the middle of the view)."), where,
                static_cast<double>(w), static_cast<double>(h));
    return true;
}

void FunnyFactModule::OnUpdate() {
    double now = Engine::Time();
    if (!m_playing) return;
    if (now < m_next && now >= m_next - 1.0) return;
    m_next = now + 0.1;
    void* vp = m_player.Get();
    void* panel = m_panel.Get();
    if (!vp || !Unity::IsAlive(vp) || !panel || !Unity::IsAlive(panel)) { Stop("its screen went away"); return; }

    long long f = FrameOf(vp);
    if (f > m_lastFrame) { m_lastFrame = f; m_lastFrameAt = now; }
    if (!m_shown && f >= 1) { m_shown = true; m_shownAt = now; Unity::SetActive(panel, true); }   // a decoded picture, never a black box

    // THE VR SCREEN MUST REALLY BE DRAWN: a second after it appears, Renderer.isVisible says whether any
    // camera drew it this frame. Not drawn (culled, a camera that skips its layer...) -> the clip moves to
    // VRChat's HUD picture, which the headset shows, rather than playing as sound only.
    if (m_vrScreen && m_shown && !m_visChecked && now - m_shownAt > 1.0) {
        m_visChecked = true;
        void* r = Unity::GetComponent(panel, OBF("UnityEngine.Renderer"));
        void* v = r ? Call0(r, OBF("get_isVisible")) : nullptr;
        bool visible = v && *(static_cast<unsigned char*>(v) + 0x10) != 0;
        Log::Writef(visible ? "Info" : "Warning", OBF("[FunnyFact] KS screen %s."),
                    visible ? "drawn by the camera" : "NOT drawn by any camera -- moving the clip to the HUD picture");
        void* host = m_fallbackHost.Get();
        if (!visible && host && Unity::IsAlive(host)) {
            Unity::Destroy(panel);
            m_panel.Reset();
            float w = 0.f, h = 0.f;
            void* rt = m_rt.Get();
            if (rt && BuildPanel(host, m_fallbackOnHud, rt, w, h)) {
                m_vrScreen = false;
                if (void* p = m_panel.Get()) Unity::SetActive(p, true);
                Log::Writef("Info", OBF("[FunnyFact] now on the %s (%.0fx%.0f)."), m_fallbackOnHud ? "VR HUD" : "overlay",
                            static_cast<double>(w), static_cast<double>(h));
            } else {
                Stop("no screen the headset shows");
                return;
            }
        }
    }

    unsigned long long count = FrameCountOf(vp);
    bool atEnd = count > 2 && f >= static_cast<long long>(count) - 2;
    bool stopped = m_shown && !IsPlayingOf(vp) && now - m_lastFrameAt > 0.5;
    if (atEnd || stopped) { Stop("the end"); return; }
    // A STALL (frame 0 forever, or a decode that freezes): Stop()+Play() is what revives this build's
    // VideoPlayer (vrca-il2cpp-lessons) -- twice, then the clip is given up.
    if (now - m_lastFrameAt > 3.0) {
        if (++m_kicks > 2) { ScreenUI::Toast("Funny Fact: the clip would not play"); Stop("stalled"); return; }
        Call0(vp, "Stop");
        Call0(vp, "Play");
        m_lastFrameAt = now;
        Log::Writef("Warning", OBF("[FunnyFact] the clip stalled at frame %lld -- restarted (%d)."), m_lastFrame, m_kicks);
    }
    if (now - m_startedAt > 90.0) Stop("too long");
}

void FunnyFactModule::Stop(char const* why) {
    if (void* vp = m_player.Get(); vp && Unity::IsAlive(vp)) Call0(vp, "Stop");
    if (void* p = m_panel.Get(); p && Unity::IsAlive(p)) Unity::Destroy(p);
    if (void* go = m_playerGo.Get(); go && Unity::IsAlive(go)) Unity::Destroy(go);
    if (void* rt = m_rt.Get(); rt && Unity::IsAlive(rt)) { Call0(rt, "Release"); Unity::Destroy(rt); }
    if (void* m = m_screenMat.Get(); m && Unity::IsAlive(m)) Unity::Destroy(m);
    m_panel.Reset(); m_playerGo.Reset(); m_player.Reset(); m_rt.Reset(); m_screenMat.Reset(); m_fallbackHost.Reset();
    m_vrScreen = false;
    if (m_playing && why) Log::Writef("Info", OBF("[FunnyFact] stopped (%s)."), why);
    m_playing = false;
    m_shown = false;
}

void FunnyFactModule::OnDisable() { Stop("switched off"); }

}
