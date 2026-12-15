// udon_tools.cpp -- Individual Kawaii Studio Feature Module: "Mod: Udon Tools" (Section: UDON)
//
// Powered by the encrypted Kawaii Studio Core (VrcaHostApi v2).
//  - Disable this feature anytime with its ON/OFF switch in Kawaii Studio -> CUSTOM MODULE.
//  - Customize its section name, label, emoji, PNG/JPG icon ("icons/my_icon.png"), or add
//    your own C++ logic in on_update(), then press BUILD in Kawaii Studio to rebuild udon_tools.dll!

#include "vrca_module.h"

namespace {

constexpr const char* kSectionTitle = "UDON";
constexpr const char* kSectionEmoji = "\xF0\x9F\x8D\x9C";

const VrcaHostApi* g_host = nullptr;

void OnLoad(VrcaHost* h) {
    if (!g_host || g_host->version < 2) return;
    g_host->bind_action_card(h, "Udon", "udonRunAllGlobal", nullptr, nullptr,     "Run Global Events", nullptr, nullptr);
    g_host->bind_action_card(h, "Udon", "udonRunAllLocal",  nullptr, nullptr,     "Run Local Events",  nullptr, nullptr);
    g_host->bind_action_card(h, "Udon", "udonOwnAll",       nullptr, nullptr,     "Take Ownership",    nullptr, nullptr);
    g_host->bind_action_card(h, "Udon", "udonStopQueue",    nullptr, "udonQueue", "Udon Queue",        nullptr, nullptr);
    g_host->bind_card(h, "VRC+ Spoof", "Spoof/UdonNameOn", "Custom Username", nullptr, nullptr);
}

const VrcaModuleInfo kInfo = {
    sizeof(VrcaModuleInfo),
    VRCA_API_VERSION,
    "Mod: Udon Tools",
    "1.0",
    "Kawaii Studio",
    "Trigger Global/Local Udon events, take world ownership, manage queue & custom username.",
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
