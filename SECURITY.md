# Security Policy

This repository holds the source of the Kawaii Studio Mod's feature modules and its custom-module SDK.
The mod itself is delivered by the Kawaii Studio app and runs on a closed engine.

## In scope

Harm that lands on the person running the mod, caused by code published here: a module that can be made
to crash or corrupt the game by another player or by a world, a module that sends something it does not
say it sends, a flaw in the SDK's API that lets one module damage another.

## Out of scope

Problems in VRChat itself, in the closed engine, in the desktop app or in the project's server: report
those through the same private channel, and they will be passed on, but they are not fixed here.

## Reporting a vulnerability

**Use GitHub's private vulnerability reporting.** On this repository: the **Security** tab →
**Report a vulnerability**. That opens a GitHub Security Advisory visible only to you and the
maintainer, it lets us discuss a fix before anything is public, and it is the only private channel
this project offers.

**This project publishes no email address, and there is no Discord or other contact channel for
security reports.** If somebody gives you one claiming to speak for this project, it is not from here.

If private reporting is unavailable to you for any reason, open an issue containing **only** "I have a
security report to make privately" and nothing else: no reproduction, no payload, no affected file.
The maintainer will open an advisory to continue in. Do not put the details in a public issue, a
pull request, a commit message or a comment.

Please do not publish working exploit code aimed at other people's clients anywhere, including after a
fix ships. A crasher that works on this mod's users almost certainly works on VRChat users who do not
run it.


## What the mod does that you should know

- **Other players.** Most modules change only your own view. The ones that the instance can see or hear
  are listed in the README's Disclaimer; all are off until you turn them on.
- **The network.** The mod talks to the desktop app on loopback and, through it, to the project's server
  (the soundboard and Player Grab relays, tags). It also fetches the FewTags database from GitHub, and
  the video loading screen runs the `yt-dlp` found on the machine.
- **A loopback port.** A developer inspector listens on `127.0.0.1:28770`, on by default. It is
  reachable only from programs on the same machine.
- **Admin notices.** Through the project's server, a VRChat Archive admin can show a notice to mod users,
  invite them into an instance, or change their avatar, after a countdown. Three settings switch this
  off; they are on by default.
- **Custom modules are code.** A native module is a DLL loaded into the game with the game's rights. The
  mod guards its calls into a module and switches off one that faults, but that is stability, not a
  sandbox: load only modules you have read or built.
