// hud_panels.cpp -- Individual Kawaii Studio Feature Module: "Mod: HUD & Wings Panels" (Section: MENU & HUD)
//
// Powered by the encrypted Kawaii Studio Core (VrcaHostApi v2).
//  - Disable this feature anytime with its ON/OFF switch in Kawaii Studio -> CUSTOM MODULE.
//  - Customize its section name, label, emoji, PNG/JPG icon ("icons/my_icon.png"), or add
//    your own C++ logic in on_update(), then press BUILD in Kawaii Studio to rebuild hud_panels.dll!

#include "vrca_module.h"

namespace {

constexpr const char* kSectionTitle = "MENU & HUD";
constexpr const char* kSectionEmoji = "\xF0\x9F\x8E\x80";

const VrcaHostApi* g_host = nullptr;

void OnLoad(VrcaHost* h) {
    if (!g_host || g_host->version < 2) return;
    g_host->bind_card(h, "Wings",            nullptr,        "Wings",            nullptr, nullptr);
    g_host->bind_card(h, "WingLog",          nullptr,        "WingLog",          nullptr, nullptr);
    g_host->bind_card(h, "HUD Players",      nullptr,        "HUD Players",      nullptr, nullptr);
    g_host->bind_card(h, "HUD Instance Log", nullptr,        "HUD Instance Log", nullptr, nullptr);
    g_host->bind_card(h, "Event Console",    nullptr,        "Event Console",    nullptr, nullptr);
    g_host->bind_card(h, "VR HUD",           nullptr,        "VR HUD",           nullptr, nullptr);
    g_host->bind_card(h, "VR HUD",           "VrHud/Inside", "VR HUD Inside",    nullptr, nullptr);
}

const VrcaModuleInfo kInfo = {
    sizeof(VrcaModuleInfo),
    VRCA_API_VERSION,
    "Mod: HUD & Wings Panels",
    "1.0",
    "Kawaii Studio",
    "QuickMenu wing logs, desktop HUD Players/Instance/Event panels & VR HUD layout.",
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
