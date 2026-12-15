// funny_fact.cpp -- Individual Kawaii Studio Feature Module: "Mod: Funny Fact" (Section: FUNNY)
//
// Powered by the encrypted Kawaii Studio Core (VrcaHostApi v2).
//  - Disable this feature anytime with its ON/OFF switch in Kawaii Studio -> CUSTOM MODULE.
//  - Customize its section name, label, emoji, PNG/JPG icon ("icons/my_icon.png"), or add
//    your own C++ logic in on_update(), then press BUILD in Kawaii Studio to rebuild funny_fact.dll!

#include "vrca_module.h"

namespace {

constexpr const char* kSectionTitle = "FUNNY";
constexpr const char* kSectionEmoji = "\xF0\x9F\x98\x82";

const VrcaHostApi* g_host = nullptr;

void OnLoad(VrcaHost* h) {
    if (!g_host || g_host->version < 2) return;
    g_host->bind_action_card(h, "Funny Fact", "funnyFact", nullptr, nullptr, "FUNNY FACT", nullptr, "FUNNY_FACT_ICON");
}

const VrcaModuleInfo kInfo = {
    sizeof(VrcaModuleInfo),
    VRCA_API_VERSION,
    "Mod: Funny Fact",
    "1.0",
    "Kawaii Studio",
    "Play a Funny Fact video overlay on desktop or VR floating screen.",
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
