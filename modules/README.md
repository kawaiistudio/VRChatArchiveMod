# The mod's feature modules

The source of 34 feature modules of the Kawaii Studio Mod, as they ship in version 3.9.669: what each
feature does, written out, so you can read it, check it and learn from it.

**These files do not build on their own.** They are compiled into the mod's native engine, and that
engine is closed: the includes you will see for `il2cpp.hpp`, `engine.hpp`, `hooks.hpp`, `photon.hpp`
and the like are not in this repository. To add a feature of your own to the mod, write a custom module
with the [module SDK](../cpp/native/sdk/GUIDE.md): it needs none of them.

Not here: the engine core, and the mod's paid features (they are delivered by the server to the
accounts that have them).

Each header opens with a comment that says what the module does and why it is built that way; start
there.

### Movement and yourself

| Module | What it does |
|---|---|
| [`features.cpp`](src/features.cpp) · [`features.hpp`](include/features.hpp) | Fly, Jetpack, custom speeds, Gravity, Ghost, Fast Sync, Self Hide |
| [`god.cpp`](src/god.cpp) · [`god.hpp`](include/god.hpp) | God: nothing the world or its scripts do to you applies |
| [`clicktp.cpp`](src/clicktp.cpp) · [`clicktp.hpp`](include/clicktp.hpp) | Click TP: teleport where you aim |
| [`rotator.cpp`](src/rotator.cpp) · [`rotator.hpp`](include/rotator.hpp) | Rotation Drone: turn and tilt yourself freely |
| [`orbit.cpp`](src/orbit.cpp) · [`orbit.hpp`](include/orbit.hpp) | Orbit a player |
| [`trueview.cpp`](src/trueview.cpp) · [`trueview.hpp`](include/trueview.hpp) | TrueView: see your own avatar as others do |
| [`identity.cpp`](src/identity.cpp) · [`identity.hpp`](include/identity.hpp) | Identity: how worlds on your client read you (master, owner, VR), off by default |

### World and objects

| Module | What it does |
|---|---|
| [`objects.cpp`](src/objects.cpp) · [`objects.hpp`](include/objects.hpp) | Object Orbit, Elevator, Float Objects |
| [`objectclips.cpp`](src/objectclips.cpp) · [`objectclips.hpp`](include/objectclips.hpp) | Recorded object shows, replayed |
| [`mark.cpp`](src/mark.cpp) · [`mark.hpp`](include/mark.hpp) | Mark: draw shapes with the world's objects |
| [`portals.cpp`](src/portals.cpp) · [`portals.hpp`](include/portals.hpp) | Infinite Portal: the portals you drop stay open |
| [`pickups.cpp`](src/pickups.cpp) · [`pickups.hpp`](include/pickups.hpp) | Force Pickup and Force Grab |
| [`boxdrop.cpp`](src/boxdrop.cpp) · [`boxdrop.hpp`](include/boxdrop.hpp) | Box Drop |
| [`worldobjects.cpp`](src/worldobjects.cpp) · [`worldobjects.hpp`](include/worldobjects.hpp) | Telling a world prop from an avatar |
| [`udon.cpp`](src/udon.cpp) · [`udon.hpp`](include/udon.hpp) | Udon tools: list, run and block a world's Udon |
| [`udondisasm.cpp`](src/udondisasm.cpp) · [`udondisasm.hpp`](include/udondisasm.hpp) | Udon program disassembly |

### What you see

| Module | What it does |
|---|---|
| [`esp.cpp`](src/esp.cpp) · [`esp.hpp`](include/esp.hpp) | ESP: players, capsules, world objects, name plates |
| [`radar.cpp`](src/radar.cpp) · [`radar.hpp`](include/radar.hpp) | Radar: the minimap of the instance |
| [`nametags.cpp`](src/nametags.cpp) · [`nametags.hpp`](include/nametags.hpp) | Name tags on plates (FewTags and Archive tags) |
| [`oldloading.cpp`](src/oldloading.cpp) · [`oldloading.hpp`](include/oldloading.hpp) | OG Loading Screen: the warp tunnel |
| [`loadingvideo.cpp`](src/loadingvideo.cpp) · [`loadingvideo.hpp`](include/loadingvideo.hpp) | A video as the loading screen |
| [`previewbg.cpp`](src/previewbg.cpp) · [`previewbg.hpp`](include/previewbg.hpp) | The backdrop behind the avatar preview |
| [`qmmascot.cpp`](src/qmmascot.cpp) · [`qmmascot.hpp`](include/qmmascot.hpp) | The mascot on the Quick Menu |

### Sound and fun

| Module | What it does |
|---|---|
| [`soundboard.cpp`](src/soundboard.cpp) · [`soundboard.hpp`](include/soundboard.hpp) | Soundboard between mod users |
| [`spawnsound.cpp`](src/spawnsound.cpp) · [`spawnsound.hpp`](include/spawnsound.hpp) | A sound when you spawn |
| [`badapple.cpp`](src/badapple.cpp) · [`badapple.hpp`](include/badapple.hpp) | Bad Apple!!, played in the chatbox |
| [`funnyfact.cpp`](src/funnyfact.cpp) · [`funnyfact.hpp`](include/funnyfact.hpp) | Funny facts on screen |
| [`hachimi.cpp`](src/hachimi.cpp) · [`hachimi.hpp`](include/hachimi.hpp) | Hachimi Orbit |

### With other players

| Module | What it does |
|---|---|
| [`mimic.cpp`](src/mimic.cpp) · [`mimic.hpp`](include/mimic.hpp) | Mimic Pose: wear somebody else's pose |
| [`voicemimic.cpp`](src/voicemimic.cpp) · [`voicemimic.hpp`](include/voicemimic.hpp) | Voice Mimic |
| [`chatmimic.cpp`](src/chatmimic.cpp) · [`chatmimic.hpp`](include/chatmimic.hpp) | Chat Mimic |
| [`playergrab.cpp`](src/playergrab.cpp) · [`playergrab.hpp`](include/playergrab.hpp) | Player Grab: mod users grab and throw each other, cooperatively |
| [`playerfreeze.cpp`](src/playerfreeze.cpp) · [`playerfreeze.hpp`](include/playerfreeze.hpp) | Player Freeze: stop a player on your screen only |

### Tools

| Module | What it does |
|---|---|
| [`oscmonitor.cpp`](src/oscmonitor.cpp) · [`oscmonitor.hpp`](include/oscmonitor.hpp) | OSC monitor: the OSC messages on the machine, live |

Also here: `flymath.hpp`, `grabmath.hpp` and `pickuprules.hpp`, the small pure helpers the movement and
pickup modules share.

## Other players

Most modules change only what you see. The ones under *With other players*, and Hachimi Orbit, Box Drop,
Infinite Portal, the object shows and the `VR Spoof` identity switch, can be seen or heard by the
instance when you switch them on. All of them are off until you do.

Licensed under the repository's [MIT License](../LICENSE). Unofficial; not affiliated with VRChat Inc.
