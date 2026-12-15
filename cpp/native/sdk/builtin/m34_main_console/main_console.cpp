// main_console.cpp -- Individual Kawaii Studio Feature Module: "Mod: Main Console Feeds" (Section: MAIN CONSOLE)
//
// Powered by the encrypted Kawaii Studio Core (VrcaHostApi v2).
//  - Disable this feature anytime with its ON/OFF switch in Kawaii Studio -> CUSTOM MODULE.
//  - Customize its section name, label, emoji, PNG/JPG icon ("icons/my_icon.png"), or add
//    your own C++ logic in on_update(), then press BUILD in Kawaii Studio to rebuild main_console.dll!

#include "vrca_module.h"

namespace {

constexpr const char* kSectionTitle = "MAIN CONSOLE";
constexpr const char* kSectionEmoji = "\xF0\x9F\x96\xA5";

const VrcaHostApi* g_host = nullptr;

void OnLoad(VrcaHost* h) {
    if (!g_host || g_host->version < 2) return;
    g_host->bind_card(h, "Capture Console", nullptr, "Capture Console", nullptr, nullptr);
    g_host->bind_action_card(h, "LaunchpadConsole", "consoleFeed", "cache",   "console:cache",   "CACHE LOGS",   nullptr, nullptr);
    g_host->bind_action_card(h, "LaunchpadConsole", "consoleFeed", "archive", "console:archive", "ARCHIVE LOGS", nullptr, nullptr);
    g_host->bind_action_card(h, "LaunchpadConsole", "consoleFeed", "mod",     "console:mod",     "MOD LOGS",     nullptr, nullptr);
}

const VrcaModuleInfo kInfo = {
    sizeof(VrcaModuleInfo),
    VRCA_API_VERSION,
    "Mod: Main Console Feeds",
    "1.0",
    "Kawaii Studio",
    "HUD Capture Console toggle & Launchpad log stream selector (Cache / Archive / Mod).",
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
