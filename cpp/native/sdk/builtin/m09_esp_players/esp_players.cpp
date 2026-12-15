// esp_players.cpp -- Individual Kawaii Studio Feature Module: "Mod: ESP Players" (Section: ESP & RADAR)
//
// Powered by the encrypted Kawaii Studio Core (VrcaHostApi v2).
//  - Disable this feature anytime with its ON/OFF switch in Kawaii Studio -> CUSTOM MODULE.
//  - Customize its section name, label, emoji, PNG/JPG icon ("icons/my_icon.png"), or add
//    your own C++ logic in on_update(), then press BUILD in Kawaii Studio to rebuild esp_players.dll!

#include "vrca_module.h"

namespace {

constexpr const char* kSectionTitle = "ESP & RADAR";
constexpr const char* kSectionEmoji = "\xF0\x9F\x91\x80";

const VrcaHostApi* g_host = nullptr;

void OnLoad(VrcaHost* h) {
    if (!g_host || g_host->version < 2) return;
    g_host->bind_card(h, "ESP", "ESP/Highlight", "ESP Glow",     nullptr, nullptr);
    g_host->bind_card(h, "ESP", "ESP/Enabled",   "ESP Box",      nullptr, nullptr);
    g_host->bind_card(h, "ESP", "ESP/Skeleton",  "ESP Skeleton", nullptr, nullptr);
    g_host->bind_card(h, "ESP", "ESP/Names",     "ESP Names",    nullptr, nullptr);
    g_host->bind_card(h, "ESP", "ESP/Distances", "ESP Distance", nullptr, nullptr);
    g_host->bind_card(h, "ESP", "ESP/World3D",   "ESP 3D",       nullptr, nullptr);
}

const VrcaModuleInfo kInfo = {
    sizeof(VrcaModuleInfo),
    VRCA_API_VERSION,
    "Mod: ESP Players",
    "1.0",
    "Kawaii Studio",
    "Player highlight glow, 2D/3D boxes, skeletons, names, and distances.",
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
