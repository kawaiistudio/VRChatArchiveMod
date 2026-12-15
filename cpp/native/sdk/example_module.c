/* example_module.c -- a complete VRChat Archive custom module, to copy from.
 *
 * What it does: an EXAMPLE section in the QuickMenu's Archive tab with the module's ON/OFF card, a Greet
 * toggle, a Say Hi button and an Interval slider. While on and Greet is set, it writes a line to the
 * mod's journal every Interval seconds with the world and the number of players, and toasts whoever
 * arrives. Build: press BUILD in Kawaii Studio (CUSTOM MODULES or the IDE). */
#define _CRT_SECURE_NO_WARNINGS
#include "vrca_module.h"

#include <stdio.h>
#include <string.h>

static const VrcaHostApi* H;            /* the mod's functions: valid for the whole game */

static uint8_t* greet;                  /* settings live in the mod; we keep the pointers */
static float*   interval;
static double   next_report;
static int      last_count = -1;
static char     last_ids[64][48];       /* who was here last frame (userIds), to notice arrivals */
static int      last_n;

static void say_hi(VrcaHost* host, const char* value, void* user) {
    (void)value; (void)user;
    VrcaPlayer me;
    char line[160];
    if (H->local_player(host, &me)) snprintf(line, sizeof line, "Hi from %s!", me.name);
    else snprintf(line, sizeof line, "Hi!");
    H->toast(host, line);
    H->log(host, VRCA_LOG_INFO, line);
}

static void on_load(VrcaHost* host) {
    greet    = H->setting_bool (host, "Greet",    "toast players who arrive, and report the instance every Interval", 1);
    interval = H->setting_float(host, "Interval", "seconds between two reports in the journal", 10.0f, 1.0f, 120.0f);

    H->card_module(host, "Example", "\xF0\x9F\xA7\xAA");             /* the module's own ON/OFF card  (test tube) */
    H->card_toggle(host, "Greet",   "Greet",   "\xF0\x9F\x91\x8B"); /* flips the Greet setting      (waving hand) */
    H->card_action(host, "Say Hi",  "\xF0\x9F\x92\xAC", say_hi, NULL); /* a TAP card                (speech balloon) */
    H->slider     (host, "Interval", "Interval");

    H->log(host, VRCA_LOG_INFO, "example module loaded (host API version ok)");
}

static void on_enable(VrcaHost* host) {
    next_report = 0.0;
    last_count = -1;
    last_n = 0;
    H->log(host, VRCA_LOG_INFO, "switched on");
}

static void on_disable(VrcaHost* host) {
    H->log(host, VRCA_LOG_INFO, "switched off");
}

static void on_update(VrcaHost* host, float dt) {
    VrcaPlayer players[64];
    int n, i, j;
    double now;
    (void)dt;

    if (!greet || !*greet) return;
    now = H->time(host);
    if (now < next_report) return;
    next_report = now + (interval ? *interval : 10.0f);

    n = H->players(host, players, 64);
    if (n > 64) n = 64;

    /* The instance, once per interval. */
    {
        char wid[64], wname[128], line[256];
        H->world(host, wid, sizeof wid, wname, sizeof wname);
        if (n != last_count) {
            snprintf(line, sizeof line, "%d player(s) in '%s' (%s)", n, wname, wid);
            H->log(host, VRCA_LOG_INFO, line);
            last_count = n;
        }
    }

    /* Whoever was not here last time gets a hello. */
    for (i = 0; i < n; ++i) {
        int seen = 0;
        if (players[i].isLocal) continue;
        for (j = 0; j < last_n; ++j) if (strcmp(last_ids[j], players[i].userId) == 0) { seen = 1; break; }
        if (!seen && last_count >= 0) {
            char line[160];
            snprintf(line, sizeof line, "Hello %s!", players[i].name);
            H->toast(host, line);
        }
    }
    last_n = 0;
    for (i = 0; i < n && last_n < 64; ++i) {
        strncpy(last_ids[last_n], players[i].userId, sizeof last_ids[0] - 1);
        last_ids[last_n][sizeof last_ids[0] - 1] = '\0';
        ++last_n;
    }
}

VRCA_MODULE_EXPORT const VrcaModuleInfo* VrcaGetModule(const VrcaHostApi* host) {
    static VrcaModuleInfo info;
    if (!host || host->version < VRCA_API_VERSION) return NULL;   /* an older mod: refuse rather than guess */
    H = host;
    memset(&info, 0, sizeof info);
    info.size         = sizeof info;
    info.apiVersion   = VRCA_API_VERSION;
    info.name         = "Example";
    info.version      = "1.0";
    info.author       = "VRChat Archive";
    info.description  = "the SDK's example: greets arrivals and reports the instance in the journal";
    info.sectionTitle = "EXAMPLE";
    info.sectionEmoji = "\xF0\x9F\xA7\xAA";                         /* test tube */
    info.startEnabled = 0;
    info.on_load      = on_load;
    info.on_enable    = on_enable;
    info.on_disable   = on_disable;
    info.on_update    = on_update;
    return &info;
}
