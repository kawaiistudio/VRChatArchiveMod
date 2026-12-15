<p align="center">
  <img src="docs/img/kawaii-studio-logo.webp" alt="Kawaii Studio" width="180">
</p>

<h1 align="center">Kawaii Studio Mod: open modules and SDK</h1>

<p align="center"><em>by <a href="https://kawaiistudio.org">Kawaii Studio</a></em></p>

<p align="center">
  The open side of the <strong>Kawaii Studio Mod for VRChat</strong>: the source of its feature modules,
  and the SDK to write your own.
</p>

<p align="center">
  <img alt="License: MIT" src="https://img.shields.io/badge/license-MIT-ff5aa0">
  <img alt="34 feature modules" src="https://img.shields.io/badge/feature%20modules-34-8143e6">
  <img alt="Custom modules: C SDK" src="https://img.shields.io/badge/custom%20modules-C%20SDK-2ea44f">
</p>

> **Unofficial.** Not affiliated with VRChat Inc. Loading third-party code into VRChat may violate its Terms of Service — see [Disclaimer](#disclaimer).

<p align="center">
  <a href="https://kawaiistudio.org/#kawaii-studio-mod"><img src="docs/img/kawaii-studio-mod.webp" alt="The Kawaii Studio Mod in VRChat: its Quick Menu, the players and avatars panels, the events feed, the instance log and the radar" width="100%"></a>
</p>

---

## What this repository is

The Kawaii Studio Mod is an in-game overlay for VRChat. It comes with the
[Kawaii Studio app](https://kawaiistudio.org), for $5 a month, and it runs on a native engine that is
closed.

This repository is what is open about it:

| Path | What it is |
|---|---|
| [`modules/`](modules/README.md) | **The feature modules** — the source of 34 features of the mod as they ship: fly, speeds, ESP, radar, soundboard and the rest. To read, check and learn from. |
| [`cpp/native/sdk/`](cpp/native/sdk/GUIDE.md) | **The custom-module SDK** — the guide, the API header, a complete example, and the sources of the 35 built-in menu modules. To write your own features. |

Nothing here builds the mod. The modules are compiled into the closed engine, and the SDK builds modules
that the shipped mod loads.

---

## The feature modules

Each module's header opens with a comment that says what it does and why it is built that way. The full
list, one line each, is in [`modules/README.md`](modules/README.md):

- **Movement and yourself** — Fly, Jetpack, speeds, Gravity, Ghost, God, Click TP, Rotation Drone, Orbit, TrueView
- **World and objects** — Object Orbit, Elevator, Float Objects, object shows, Mark, Infinite Portal, Force Pickup and Force Grab, Udon tools
- **What you see** — ESP, Radar, name tags, loading screens
- **Sound and fun** — Soundboard, Bad Apple!!, Funny Fact, Hachimi Orbit
- **With other players** — Mimic Pose, Voice Mimic, Chat Mimic, Player Grab, Player Freeze
- **Tools** — the OSC monitor

---

## Write your own module

A custom module is a small DLL that talks to the mod through one C header. It gets its own section in the
Archive tab of the QuickMenu, its settings are saved with the mod's, and a module that crashes is
switched off while the game keeps running. The Kawaii Studio app builds it for you (CUSTOM MODULES >
NEW MODULE, then BUILD).

- The guide: [`cpp/native/sdk/GUIDE.md`](cpp/native/sdk/GUIDE.md)
- The API: [`cpp/native/sdk/SDK/vrca_module.h`](cpp/native/sdk/SDK/vrca_module.h)
- A complete module to copy: [`cpp/native/sdk/example_module.c`](cpp/native/sdk/example_module.c)
- 35 real ones, the mod's own menu sections: [`cpp/native/sdk/builtin/`](cpp/native/sdk/builtin)

A module is native code with the same rights as the game: only load one you have read or built yourself.
The SDK needs the shipped mod (API version 2, mod 3.9.667 or newer).

---

## What is deliberately NOT in this repository

- **The native engine**: what talks to the game, the menu and the HUD, the link with the desktop app, the
  loader, and the tooling that ports it to each VRChat build. It is closed.
- **The mod's paid features.** The server delivers them to the accounts that have them.
- **The media**: wallpapers, artwork, sounds and video the mod embeds.
- **The pack**: the modded VRChat folder the desktop app downloads. It contains the game.

---

## Disclaimer

- **Unofficial.** This project is not affiliated with, endorsed by, or supported by VRChat Inc. "VRChat" and related marks belong to their owners.
- **Modding may violate the VRChat Terms of Service.** Loading third-party code into the VRChat client can breach VRChat's ToS and could put your account at risk. Use it with that understanding; you are responsible for how you run it.
- **Mostly local, not only local.** Most modules change only what you see. Some can be seen or heard by the other players in your instance when you switch them on: Hachimi Orbit, Chat Mimic and Voice Mimic, the object shows and Mark, the Soundboard, Player Grab, Box Drop, Infinite Portal and the `VR Spoof` identity switch. All of them are off until you turn them on.
- **No warranty.** Provided as-is.

---

## Contributing and security

[`CONTRIBUTING.md`](CONTRIBUTING.md) says what a pull request can and cannot change here.
Security reports: [`SECURITY.md`](SECURITY.md).

## License

Released under the [MIT License](LICENSE). © 2026 KaichiSama / Kawaii Studio.

Third-party components and media remain under their own licences — see [`NOTICE`](NOTICE).
