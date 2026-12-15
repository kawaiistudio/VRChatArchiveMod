/*  vrca_module.h -- the VRChat Archive mod's CUSTOM MODULE API (version 1).
 *
 *  A custom module is a plain Windows DLL (x64) that exports ONE function:
 *
 *      VRCA_MODULE_EXPORT const VrcaModuleInfo* VrcaGetModule(const VrcaHostApi* host);
 *
 *  Drop the DLL in the CustomModules folder (Kawaii Studio -> MOD FEATURES -> CUSTOM MODULE -> OPEN FOLDER,
 *  or <KawaiiStudio>\VRChatArchive\data\CustomModules). The mod loads it when VRChat starts, gives it a
 *  section of the QuickMenu's Archive tab, saves its settings with the mod's own, and shows it in Kawaii
 *  Studio. The mod's own DLL is never changed: everything a module can do goes through the `host` table.
 *
 *  Read GUIDE.md next to this header. The short version:
 *   - everything runs on the GAME THREAD: never block, never sleep, keep on_update cheap;
 *   - keep the `host` pointer you were given, it lives as long as the game;
 *   - declare settings, cards and sliders in on_load (the menu is built once, after it);
 *   - a module that faults is switched off and its error is shown in Kawaii Studio -- the game goes on;
 *   - to update a module, replace the DLL and restart VRChat (a loaded DLL is never unloaded).
 *
 *  C and C++ both work: the header is plain C. Build it with the BUILD button in the Kawaii Studio app.
 */
#ifndef VRCA_MODULE_H
#define VRCA_MODULE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VRCA_API_VERSION 2u

#ifdef _WIN32
#  define VRCA_MODULE_EXPORT __declspec(dllexport)
#else
#  define VRCA_MODULE_EXPORT
#endif

/* Opaque: your module as the host knows it. Passed to every callback and taken by every host call. */
typedef struct VrcaHost VrcaHost;

/* A one-shot action (a TAP card, or an action id the app can fire). `value` is what the caller sent ("" for a card). */
typedef void (*VrcaActionFn)(VrcaHost* host, const char* value, void* user);

/* Journal levels for host->log. */
enum { VRCA_LOG_INFO = 0, VRCA_LOG_WARN = 1, VRCA_LOG_ERROR = 2 };

/* One player of the instance, as the mod's roster knows them (all strings UTF-8, NUL-terminated). */
typedef struct VrcaPlayer {
    int32_t id;              /* VRChat's player id in this instance */
    int32_t isLocal;         /* 1 = you */
    int32_t isFriend;        /* 1 = in your friend list */
    int32_t inVR;
    int32_t hasPos;          /* 1 when pos[] is valid */
    float   pos[3];          /* world position */
    char    name[64];        /* display name */
    char    userId[48];      /* usr_... */
    char    platform[16];    /* "standalonewindows", "android", ... */
    char    trust[32];       /* VRChat's rank name ("Known User", ...) */
} VrcaPlayer;

/* WHAT A MODULE TELLS THE HOST. Returned by VrcaGetModule; must stay valid for the life of the game
 * (make it a static). Every callback may be NULL. */
typedef struct VrcaModuleInfo {
    uint32_t    size;            /* sizeof(VrcaModuleInfo): the ABI guard */
    uint32_t    apiVersion;      /* VRCA_API_VERSION this module was built against */
    const char* name;            /* unique, 1..40 chars: the module's name in the menu, the app and the journal */
    const char* version;         /* "1.0" */
    const char* author;
    const char* description;     /* one line, shown in Kawaii Studio */
    const char* sectionTitle;    /* the QuickMenu section it owns (UPPER CASE like the others); NULL = "CUSTOM MODULES" */
    const char* sectionEmoji;    /* the section's emoji (UTF-8); NULL = a default one */
    int32_t     startEnabled;    /* 1 = on when first installed (the user's choice is saved after that) */

    /* Lifecycle, all on the game thread. */
    void (*on_load)(VrcaHost* host);                   /* once, before the menu is built: declare settings and cards here */
    void (*on_enable)(VrcaHost* host);                 /* the module was switched on (also at start when enabled) */
    void (*on_disable)(VrcaHost* host);                /* switched off: undo what you changed */
    void (*on_update)(VrcaHost* host, float dt);       /* every frame while enabled (before Unity animates) */
    void (*on_late_update)(VrcaHost* host, float dt);  /* every frame while enabled, after Unity animated (poses, cameras) */
} VrcaModuleInfo;

/* WHAT THE HOST OFFERS. A table of functions, valid for the life of the game. Check `version` >= what you
 * need; a newer host only ADDS functions at the end. NULL-tolerant: every call checks its arguments and
 * answers 0 / NULL rather than crashing. */
typedef struct VrcaHostApi {
    uint32_t size;
    uint32_t version;                                                     /* VRCA_API_VERSION of the host */

    /* --- journal, screen, time ------------------------------------------------------------------ */
    void        (*log)(VrcaHost* h, int level, const char* msg);          /* "[Module <name>] msg" in the mod's journal and MOD LOGS */
    void        (*toast)(VrcaHost* h, const char* msg);                   /* the mod's on-screen toast */
    double      (*time)(VrcaHost* h);                                     /* seconds since the mod started */
    const char* (*mod_version)(VrcaHost* h);                              /* "3.9.615" */
    const char* (*modules_dir)(VrcaHost* h);                              /* the CustomModules folder (UTF-8), for your own files */

    /* --- settings: saved with the mod's config, shown in Kawaii Studio under the module's name ----
     * Returned pointers are yours to read (and write) any time; they live as long as the game. Declare in
     * on_load. `key` is the setting's name (no '/'), `desc` what the app shows under it. */
    uint8_t*    (*setting_bool) (VrcaHost* h, const char* key, const char* desc, int def);
    float*      (*setting_float)(VrcaHost* h, const char* key, const char* desc, float def, float lo, float hi);
    int32_t*    (*setting_int)  (VrcaHost* h, const char* key, const char* desc, int def, int lo, int hi);

    /* --- QuickMenu cards, in the module's section (declare in on_load) --------------------------- */
    void        (*card_module)(VrcaHost* h, const char* label, const char* emoji);              /* the module's own ON/OFF card */
    void        (*card_toggle)(VrcaHost* h, const char* key, const char* label, const char* emoji); /* ON/OFF of a setting_bool */
    void        (*card_action)(VrcaHost* h, const char* label, const char* emoji, VrcaActionFn fn, void* user); /* a TAP card */
    void        (*slider)     (VrcaHost* h, const char* key, const char* label);                /* a slider for a setting_float */

    /* --- the mod itself --------------------------------------------------------------------------- */
    int32_t     (*dispatch)(VrcaHost* h, const char* actionId, const char* value);   /* fire one of the mod's actions ("fly", "markPut"...); 1 = known */
    int32_t     (*set_setting)(VrcaHost* h, const char* sectionKey, const char* value); /* "Fly/Speed" = "12"; 1 = applied */
    int32_t     (*register_action)(VrcaHost* h, const char* id, VrcaActionFn fn, void* user); /* exposed as "<module>.<id>" */

    /* --- players and the world -------------------------------------------------------------------- */
    int32_t     (*players)(VrcaHost* h, VrcaPlayer* out, int cap);        /* fills up to cap, returns the count in the instance */
    int32_t     (*local_player)(VrcaHost* h, VrcaPlayer* out);            /* 1 when found */
    int32_t     (*teleport)(VrcaHost* h, const float pos[3]);             /* your own player */
    int32_t     (*world)(VrcaHost* h, char* idBuf, int idCap, char* nameBuf, int nameCap); /* 1 when in a world */

    /* --- Unity objects (GameObject* / Transform* / Component*, as il2cpp pointers) ----------------
     * Pointers may die with the scene: re-find rather than keep, and check is_alive on anything kept. */
    void*       (*find)(VrcaHost* h, const char* scenePath);              /* GameObject.Find("A/B/C") (active objects only) */
    void*       (*find_deep)(VrcaHost* h, void* rootTransform, const char* name); /* first descendant called name, inactive included */
    void*       (*transform)(VrcaHost* h, void* gameObject);
    void*       (*game_object)(VrcaHost* h, void* component);
    int32_t     (*child_count)(VrcaHost* h, void* transform);
    void*       (*child_at)(VrcaHost* h, void* transform, int i);
    void*       (*parent)(VrcaHost* h, void* transform);
    int32_t     (*name)(VrcaHost* h, void* unityObject, char* buf, int cap); /* UTF-8 name; returns its length */
    int32_t     (*is_alive)(VrcaHost* h, void* unityObject);
    int32_t     (*active)(VrcaHost* h, void* gameObject);
    void        (*set_active)(VrcaHost* h, void* gameObject, int on);
    int32_t     (*get_position)(VrcaHost* h, void* transform, float out3[3]);
    int32_t     (*set_position)(VrcaHost* h, void* transform, const float in3[3]);
    void*       (*get_component)(VrcaHost* h, void* gameObject, const char* classFullName); /* "UnityEngine.Light" */

    /* --- il2cpp: the engine the mod runs on, for what the helpers above do not cover ---------------
     * find_method(klass, name, argc) with argc -1 = any. invoke takes an array of POINTERS to each
     * argument (a value type points at the value, a reference type at the object pointer) and returns
     * the boxed / reference result: a boxed value's bytes start 16 bytes into the returned object.
     * invoke never throws: ask last_exception afterwards. */
    void*       (*find_class)(VrcaHost* h, const char* fullName);
    void*       (*find_method)(VrcaHost* h, void* klass, const char* name, int argc);
    void*       (*invoke)(VrcaHost* h, void* method, void* obj, void** args);
    int32_t     (*last_exception)(VrcaHost* h, char* buf, int cap);      /* 0 = none; else "Type: message" */
    void*       (*new_string)(VrcaHost* h, const char* utf8);
    int32_t     (*read_string)(VrcaHost* h, void* il2cppString, char* buf, int cap);
    int32_t     (*field_offset)(VrcaHost* h, void* klass, const char* field); /* -1 if absent */
    void*       (*class_of)(VrcaHost* h, void* obj);
    const char* (*class_name)(VrcaHost* h, void* klass);

    /* --- API v2 (3.9.667+): bind QuickMenu cards & sliders to the sealed core's built-in features ---
     * Lets every QuickMenu section (MOVEMENT, ESP & RADAR, PROTECTIONS, WORLD & OBJECTS, UDON,
     * SOUNDBOARD, FUNNY, SHOWCASE, MENU & HUD, MAIN CONSOLE, IDENTITY) run as an editable, verifiable
     * CustomModule DLL while the core engine stays encrypted & obfuscated.
     *  - emoji: UTF-8 emoji override, or NULL / "" to use the mod's default emoji for that card.
     *  - picture: built-in RCDATA icon ("GOD_ICON", "SB_ICON_MAMBO"...) or PNG/JPG path inside
     *    Theme/icons/ (e.g. "icons/my_card.png"), or NULL / "".
     *  - stateQuery: NULL / "" for a one-shot TAP card, or a live state id ("udonQueue", "badApple",
     *    "showcase", "console:cache", "console:archive", "console:mod"). */
    void        (*bind_card)(VrcaHost* h, const char* coreModule, const char* settingId,
                             const char* label, const char* emoji, const char* picture);
    void        (*bind_action_card)(VrcaHost* h, const char* coreModule, const char* actionId,
                                    const char* actionValue, const char* stateQuery,
                                    const char* label, const char* emoji, const char* picture);
    void        (*bind_slider)(VrcaHost* h, const char* settingId, const char* label, const char* armSetting);
} VrcaHostApi;

/* The export, exactly this name and shape:
 *   VRCA_MODULE_EXPORT const VrcaModuleInfo* VrcaGetModule(const VrcaHostApi* host);
 * Return NULL to refuse loading (say why with host->log first). */
typedef const VrcaModuleInfo* (*VrcaGetModuleFn)(const VrcaHostApi* host);

#ifdef __cplusplus
}
#endif
#endif /* VRCA_MODULE_H */
