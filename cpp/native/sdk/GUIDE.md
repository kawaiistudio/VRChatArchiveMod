# VRChat Archive mod -- CUSTOM MODULES

Write your own feature for the VRChat Archive mod, as a small DLL. The mod loads it when VRChat starts,
gives it its own section in the QuickMenu's Archive tab (with the cards and sliders you declare), saves
its settings with the mod's own, and lists it in Kawaii Studio under MOD FEATURES > CUSTOM MODULE.

The mod's own DLL is never modified. A custom module only talks to the mod through the functions the mod
hands it (`vrca_module.h`), and a module that crashes is switched off on its own: the game keeps running.

## The folder

```
CustomModules\
  GUIDE.md                 this file
  SDK\vrca_module.h        the API header (rewritten by the mod at every start: always the running version)
  example\example_module.c a complete module to copy from
  MyModule.dll             your modules: any *.dll here, or in a folder of its own (MyModule\MyModule.dll)
```

Kawaii Studio > MOD FEATURES > CUSTOM MODULE > OPEN FOLDER opens it. By default it is
`<Kawaii Studio>\VRChatArchive\data\CustomModules`.

## A module in five minutes

1. Install Visual Studio 2019/2022 with the C++ tools once (the free Community edition is enough).
2. In Kawaii Studio > CUSTOM MODULES press **NEW MODULE**, then **BUILD** on its row (or BUILD in the IDE).
   The app finds Visual Studio by itself and compiles the DLL beside the source: no script to run.
3. Start VRChat through Kawaii Studio. The Archive tab now has an **EXAMPLE** section: an ON/OFF card for
   the module, a **Greet** toggle, a **Say Hi** button and an **Interval** slider. The mod's journal
   (MOD LOGS in the Launch Pad console, or Kawaii Studio's console) shows `[Module Example] ...` lines.
4. Copy `example_module.c` to your own file, change the name and the callbacks, build, drop the DLL in
   `CustomModules\`, restart VRChat.

## What a module is

One exported function:

```c
#include "vrca_module.h"

static const VrcaHostApi* H;                      /* the mod's functions, valid for the whole game */

static void on_load(VrcaHost* host)   { /* declare settings, cards, sliders */ }
static void on_enable(VrcaHost* host) { /* switched on */ }
static void on_disable(VrcaHost* host){ /* switched off: undo what you changed */ }
static void on_update(VrcaHost* host, float dt) { /* every frame while on */ }

VRCA_MODULE_EXPORT const VrcaModuleInfo* VrcaGetModule(const VrcaHostApi* host) {
    static VrcaModuleInfo info;
    H = host;
    info.size         = sizeof info;
    info.apiVersion   = VRCA_API_VERSION;
    info.name         = "My Module";              /* unique, shown everywhere */
    info.version      = "1.0";
    info.author       = "you";
    info.description  = "what it does, in one line";
    info.sectionTitle = "MY MODULE";              /* its QuickMenu section */
    info.sectionEmoji = "\xF0\x9F\xA7\xA9";       /* UTF-8 emoji */
    info.startEnabled = 0;
    info.on_load = on_load; info.on_enable = on_enable; info.on_disable = on_disable; info.on_update = on_update;
    return &info;
}
```

`VrcaModuleInfo` and `VrcaHostApi` are documented field by field in `SDK\vrca_module.h`.

## Lifecycle

| callback         | when                                                                                  |
|------------------|---------------------------------------------------------------------------------------|
| `VrcaGetModule`  | at VRChat start, from the mod's loader. Return your static info (or NULL to refuse).  |
| `on_load`        | once, on the game thread, before the menu is built. Declare settings and cards here.  |
| `on_enable`      | when the module is switched on (at start too, if it is on).                           |
| `on_disable`     | when it is switched off. Put back everything you changed.                             |
| `on_update`      | every frame while on, before Unity animates.                                          |
| `on_late_update` | every frame while on, after Unity animated: poses, cameras, anything Unity overwrites. |

The on/off state is the user's: the ON/OFF card, Kawaii Studio and the saved config drive it.
`startEnabled` only sets the very first value.

## Settings and cards

Declare them in `on_load`; the menu is built once, right after.

```c
static uint8_t* greet;   static float* interval;

static void say_hi(VrcaHost* host, const char* value, void* user) { H->toast(host, "Hi!"); }

static void on_load(VrcaHost* host) {
    greet    = H->setting_bool (host, "Greet",    "say hello to players who arrive", 1);
    interval = H->setting_float(host, "Interval", "seconds between two hellos", 5.0f, 1.0f, 60.0f);
    H->card_module(host, "Example",  "\xF0\x9F\xA7\xAA");      /* the module's own ON/OFF card */
    H->card_toggle(host, "Greet",    "Greet",   "\xF0\x9F\x91\x8B");
    H->card_action(host, "Say Hi",   "\xF0\x9F\x92\xAC", say_hi, NULL);
    H->slider     (host, "Interval", "Interval");
}
```

* Settings are saved with the mod's config and appear in Kawaii Studio's Mod Settings under your
  module's name. Read the returned pointer whenever you like: `if (*greet) ...`.
* A toggle card flips a `setting_bool`; a slider drives a `setting_float`; an action card calls your
  function (a TAP card). `register_action` exposes a function the app can fire as `"<module>.<id>"`.

## What the host offers

* **Journal and screen**: `log`, `toast`, `time`, `mod_version`, `modules_dir`.
* **The mod**: `dispatch` fires any of the mod's actions (`"fly"`, `"markPut"`, ...), `set_setting` writes
  any mod setting (`"Fly/Speed"`).
* **Players and the world**: `players`, `local_player`, `teleport`, `world`.
* **Unity objects**: `find`, `find_deep`, `transform`, `game_object`, `child_count`, `child_at`, `parent`,
  `name`, `is_alive`, `active`, `set_active`, `get_position`, `set_position`, `get_component`.
* **il2cpp** for everything else: `find_class`, `find_method`, `invoke`, `last_exception`, `new_string`,
  `read_string`, `field_offset`, `class_of`, `class_name`. This is the engine the mod itself runs on.

## The rules

1. **Game thread only.** Every callback runs on VRChat's main thread. Never block, sleep, or wait for
   the network there; keep `on_update` to a few microseconds. Do slow work on your own thread and hand
   the result back through a flag your `on_update` reads.
2. **Never keep Unity pointers across scenes.** A world change destroys them. Re-find, or check
   `is_alive` before touching anything you kept.
3. **Undo in `on_disable`.** What you changed (speeds, positions, active states) must come back.
4. **A fault switches you off.** An access violation inside your callback is caught: the mod logs where
   (`[CustomModules] 'Name' faulted in on_update: ...`), shows a toast, and your module stays off until
   VRChat restarts. Kawaii Studio shows the error on your module's card.
5. **Updating a module means restarting VRChat.** A loaded DLL is never unloaded; replace the file and
   start again. The SDK files are rewritten at every start; your DLLs are never touched.
6. **Names are unique.** A module whose name is already taken (a built-in feature or another module) is
   refused and says so in the journal and in Kawaii Studio.
7. **Be careful what you ship.** A module runs with the mod's own rights inside the game. Only install
   modules from people you trust, and only ship modules you would run yourself.

## Building

The **BUILD** button runs one line of MSVC (here for the example):

```
cl /nologo /O2 /W3 /LD /I"%~dp0..\SDK" "%~dp0example_module.c" /Fe:"%~dp0example_module.dll"
```

Any x64 compiler works (clang-cl, MinGW-w64) as long as the DLL exports `VrcaGetModule` with the C
calling convention. C++ is fine: wrap the export in `extern "C"` (the header does it for you).

## Troubleshooting

* **Nothing in the menu** -- look for `[CustomModules]` in the mod's journal: it names every DLL found,
  loaded, skipped (no export) or rejected (and why).
* **"not an x64 DLL, or a dependency is missing"** -- build for x64, and put any DLL yours needs in the
  same folder (the loader searches beside your module first).
* **"built for API version N"** -- rebuild against the `SDK\vrca_module.h` of the mod that runs.
* **Cards missing** -- they must be declared in `on_load`, not later.
