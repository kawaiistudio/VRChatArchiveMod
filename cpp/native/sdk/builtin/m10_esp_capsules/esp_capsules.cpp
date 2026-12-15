// esp_capsules.cpp -- Individual Kawaii Studio Feature Module: "Mod: ESP Capsules" (Section: ESP & RADAR)
//
// Powered by the encrypted Kawaii Studio Core (VrcaHostApi v2).
//  - Disable this feature anytime with its ON/OFF switch in Kawaii Studio -> CUSTOM MODULE.
//  - Customize its section name, label, emoji, PNG/JPG icon ("icons/my_icon.png"), or add
//    your own C++ logic in on_update(), then press BUILD in Kawaii Studio to rebuild esp_capsules.dll!

#include "vrca_module.h"

namespace {

constexpr const char* kSectionTitle = "ESP & RADAR";
constexpr const char* kSectionEmoji = "\xF0\x9F\x91\x80";

const VrcaHostApi* g_host = nullptr;

void OnLoad(VrcaHost* h) {
    if (!g_host || g_host->version < 2) return;
    g_host->bind_card(h, "ESP", "ESP/Capsule",     "ESP Capsule",      nullptr, nullptr);
    g_host->bind_card(h, "ESP", "ESP/CapsuleEdge", "ESP Capsule Edge", nullptr, nullptr);
}

const VrcaModuleInfo kInfo = {
    sizeof(VrcaModuleInfo),
    VRCA_API_VERSION,
    "Mod: ESP Capsules",
    "1.0",
    "Kawaii Studio",
    "3D translucent player shell capsules and glowing edges.",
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
