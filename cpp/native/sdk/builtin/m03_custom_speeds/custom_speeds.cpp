// custom_speeds.cpp -- Individual Kawaii Studio Feature Module: "Mod: Custom Speeds" (Section: MOVEMENT)
//
// Powered by the encrypted Kawaii Studio Core (VrcaHostApi v2).
//  - Disable this feature anytime with its ON/OFF switch in Kawaii Studio -> CUSTOM MODULE.
//  - Customize its section name, label, emoji, PNG/JPG icon ("icons/my_icon.png"), or add
//    your own C++ logic in on_update(), then press BUILD in Kawaii Studio to rebuild custom_speeds.dll!

#include "vrca_module.h"

namespace {

constexpr const char* kSectionTitle = "MOVEMENT";
constexpr const char* kSectionEmoji = "\xF0\x9F\x91\x9F";

const VrcaHostApi* g_host = nullptr;

void OnLoad(VrcaHost* h) {
    if (!g_host || g_host->version < 2) return;
    g_host->bind_card(h, "Movement", "Movement/Walk", "Custom Walk", nullptr, nullptr);
    g_host->bind_card(h, "Movement", "Movement/Run",  "Custom Run",  nullptr, nullptr);
    g_host->bind_card(h, "Movement", "Movement/Jump", "Custom Jump", nullptr, nullptr);
    g_host->bind_slider(h, "Movement/WalkSpeed",   "Walk Speed",   "Movement/Walk");
    g_host->bind_slider(h, "Movement/StrafeSpeed", "Strafe Speed", "Movement/Walk");
    g_host->bind_slider(h, "Movement/RunSpeed",    "Run Speed",    "Movement/Run");
    g_host->bind_slider(h, "Movement/JumpImpulse", "Jump Height",  "Movement/Jump");
}

const VrcaModuleInfo kInfo = {
    sizeof(VrcaModuleInfo),
    VRCA_API_VERSION,
    "Mod: Custom Speeds",
    "1.0",
    "Kawaii Studio",
    "Custom Walk, Strafe, Run, and Jump speed switches & sliders.",
    kSectionTitle,
    kSectionEmoji,
    1,          // startEnabled
    &OnLoad,
    nullptr,    // on_enable
    nullptr,    // on_disable
    nullptr,    // on_update
    nullptr     // on_late_update
};

} // namespace

extern "C" VRCA_MODULE_EXPORT const VrcaModuleInfo* VrcaGetModule(const VrcaHostApi* host) {
    if (!host || host->version < 1) return nullptr;
    g_host = host;
    return &kInfo;
}
