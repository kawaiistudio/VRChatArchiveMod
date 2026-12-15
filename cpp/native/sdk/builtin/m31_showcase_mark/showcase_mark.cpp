// showcase_mark.cpp -- Individual Kawaii Studio Feature Module: "Mod: Mark & Shapes" (Section: SHOWCASE)
//
// Powered by the encrypted Kawaii Studio Core (VrcaHostApi v2).
//  - Disable this feature anytime with its ON/OFF switch in Kawaii Studio -> CUSTOM MODULE.
//  - Customize its section name, label, emoji, PNG/JPG icon ("icons/my_icon.png"), or add
//    your own C++ logic in on_update(), then press BUILD in Kawaii Studio to rebuild showcase_mark.dll!

#include "vrca_module.h"

namespace {

constexpr const char* kSectionTitle = "SHOWCASE";
constexpr const char* kSectionEmoji = "\xF0\x9F\x8E\xAA";

const VrcaHostApi* g_host = nullptr;

void OnLoad(VrcaHost* h) {
    if (!g_host || g_host->version < 2) return;
    g_host->bind_action_card(h, "Mark", "markPut",      nullptr,  nullptr,    "Place Mark",         nullptr, nullptr);
    g_host->bind_card(h,        "Mark", "Mark/Networked",                     "Networked",          nullptr, nullptr);
    g_host->bind_action_card(h, "Mark", "markShape",    "line",   nullptr,    "Line",               nullptr, nullptr);
    g_host->bind_action_card(h, "Mark", "markShape",    "wall",   nullptr,    "Wall",               nullptr, nullptr);
    g_host->bind_action_card(h, "Mark", "markShape",    "cube",   nullptr,    "Cube",               nullptr, nullptr);
    g_host->bind_action_card(h, "Mark", "markShape",    "heart",  nullptr,    "Heart",              nullptr, nullptr);
    g_host->bind_action_card(h, "Mark", "markShape",    "spiral", nullptr,    "Spiral",             nullptr, nullptr);
    g_host->bind_action_card(h, "Mark", "markShape",    "star",   nullptr,    "Star",               nullptr, nullptr);
    g_host->bind_action_card(h, "Mark", "markShape",    "911",    nullptr,    "911",                nullptr, nullptr);
    g_host->bind_action_card(h, "Mark", "markShape",    "ring",   nullptr,    "Ring",               nullptr, nullptr);
    g_host->bind_action_card(h, "Mark", "markTp",       nullptr,  nullptr,    "Objects to Mark",    nullptr, nullptr);
    g_host->bind_action_card(h, "Mark", "markOrbit",    nullptr,  nullptr,    "Orbit the Mark",     nullptr, nullptr);
    g_host->bind_action_card(h, "Mark", "markBadApple", "",       "showcase", "Bad Apple Showcase", nullptr, nullptr);
    g_host->bind_action_card(h, "Mark", "markClear",    nullptr,  nullptr,    "Clear Mark",         nullptr, nullptr);
}

const VrcaModuleInfo kInfo = {
    sizeof(VrcaModuleInfo),
    VRCA_API_VERSION,
    "Mod: Mark & Shapes",
    "1.0",
    "Kawaii Studio",
    "Place a 3D Mark anchor and arrange world pickups into networked geometric formations.",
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
