// soundboard.cpp -- Individual Kawaii Studio Feature Module: "Mod: Soundboard" (Section: SOUNDBOARD)
//
// Powered by the encrypted Kawaii Studio Core (VrcaHostApi v2).
//  - Disable this feature anytime with its ON/OFF switch in Kawaii Studio -> CUSTOM MODULE.
//  - Customize its section name, label, emoji, PNG/JPG icon ("icons/my_icon.png"), or add
//    your own C++ logic in on_update(), then press BUILD in Kawaii Studio to rebuild soundboard.dll!

#include "vrca_module.h"

namespace {

constexpr const char* kSectionTitle = "SOUNDBOARD";
constexpr const char* kSectionEmoji = "\xF0\x9F\x8E\xB5";

const VrcaHostApi* g_host = nullptr;

void OnLoad(VrcaHost* h) {
    if (!g_host || g_host->version < 2) return;
    g_host->bind_action_card(h, "Soundboard", "sbPlay", "rezero_scary",   nullptr, "Re:Zero Scary",   nullptr, "SB_ICON_HEART");
    g_host->bind_action_card(h, "Soundboard", "sbPlay", "rezero_respawn", nullptr, "Re:Zero Respawn", nullptr, "SB_ICON_HEART");
    g_host->bind_action_card(h, "Soundboard", "sbPlay", "gay_echo",       nullptr, "Gay Echo",        nullptr, "SB_ICON_HEART");
    g_host->bind_action_card(h, "Soundboard", "sbPlay", "mambo",          nullptr, "MAMBO",           nullptr, "SB_ICON_MAMBO");
    g_host->bind_card(h, "Soundboard", "Soundboard/Enabled", "Hear Soundboard", nullptr, nullptr);
}

const VrcaModuleInfo kInfo = {
    sizeof(VrcaModuleInfo),
    VRCA_API_VERSION,
    "Mod: Soundboard",
    "1.0",
    "Kawaii Studio",
    "Shared VRChat Archive member soundboard clips & audio toggle.",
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
