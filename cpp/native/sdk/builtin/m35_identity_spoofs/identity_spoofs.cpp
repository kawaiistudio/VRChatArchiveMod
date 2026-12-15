// identity_spoofs.cpp -- Individual Kawaii Studio Feature Module: "Mod: Identity Spoofs" (Section: IDENTITY)
//
// Powered by the encrypted Kawaii Studio Core (VrcaHostApi v2).
//  - Disable this feature anytime with its ON/OFF switch in Kawaii Studio -> CUSTOM MODULE.
//  - Customize its section name, label, emoji, PNG/JPG icon ("icons/my_icon.png"), or add
//    your own C++ logic in on_update(), then press BUILD in Kawaii Studio to rebuild identity_spoofs.dll!

#include "vrca_module.h"

namespace {

constexpr const char* kSectionTitle = "IDENTITY";
constexpr const char* kSectionEmoji = "\xF0\x9F\x8E\xAD";

const VrcaHostApi* g_host = nullptr;

void OnLoad(VrcaHost* h) {
    if (!g_host || g_host->version < 2) return;
    g_host->bind_card(h, "Identity",   "Identity/Master",        "Master Spoof",         nullptr, nullptr);
    g_host->bind_card(h, "Identity",   "Identity/Moderator",     "Moderator Spoof",      nullptr, nullptr);
    g_host->bind_card(h, "Identity",   "Identity/InstanceOwner", "Instance Owner Spoof", nullptr, nullptr);
    g_host->bind_card(h, "Identity",   "Identity/Super",         "Super Spoof",          nullptr, nullptr);
    g_host->bind_card(h, "Identity",   "Identity/VrLocal",       "VR Spoof (Local)",     nullptr, nullptr);
    g_host->bind_card(h, "Identity",   "Identity/VrNetwork",     "VR Spoof",             nullptr, nullptr);
}

const VrcaModuleInfo kInfo = {
    sizeof(VrcaModuleInfo),
    VRCA_API_VERSION,
    "Mod: Identity Spoofs",
    "1.0",
    "Kawaii Studio",
    "Local/world role spoofs (Master, Moderator, Owner, Super), and the VR icon spoof.",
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
