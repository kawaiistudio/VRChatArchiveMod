// archive_notices.cpp -- Individual Kawaii Studio Feature Module: "Mod: Archive Notices" (Section: WORLD & OBJECTS)
//
// Powered by the encrypted Kawaii Studio Core (VrcaHostApi v2).
//  - Disable this feature anytime with its ON/OFF switch in Kawaii Studio -> CUSTOM MODULE.
//  - Customize its section name, label, emoji, PNG/JPG icon ("icons/my_icon.png"), or add
//    your own C++ logic in on_update(), then press BUILD in Kawaii Studio to rebuild archive_notices.dll!

#include "vrca_module.h"

namespace {

constexpr const char* kSectionTitle = "WORLD & OBJECTS";
constexpr const char* kSectionEmoji = "\xF0\x9F\x8C\x8D";

const VrcaHostApi* g_host = nullptr;

void OnLoad(VrcaHost* h) {
    if (!g_host || g_host->version < 2) return;
    g_host->bind_card(h, "Archive Notices", "Archive Notices/Show",      "Archive Notices", nullptr, nullptr);
    g_host->bind_card(h, "Archive Notices", "Archive Notices/EventJoin", "Event Join",      nullptr, nullptr);
}

const VrcaModuleInfo kInfo = {
    sizeof(VrcaModuleInfo),
    VRCA_API_VERSION,
    "Mod: Archive Notices",
    "1.0",
    "Kawaii Studio",
    "In-game VRChat Archive announcements and community Event Join switches.",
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
