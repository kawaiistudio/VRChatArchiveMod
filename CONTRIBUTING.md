# Contributing

Thank you for reading this before opening a pull request. It is short.

## What this repository holds

- [`modules/`](modules/README.md): the source of the mod's feature modules, **published from a private
  tree**. They are compiled into a closed engine and do not build here.
- [`cpp/native/sdk/`](cpp/native/sdk/GUIDE.md): the custom-module SDK and its examples.

## What you can send

- **A fix or an improvement to a module.** Open a pull request against `modules/`. It cannot be built or
  tested in this repository, so say what you observed in game, on which VRChat build, and why your change
  fixes it. A maintainer ports it to the private tree by hand; the next publication of the modules carries
  it, with credit.
- **A custom module of your own**, as an example others can learn from: add it under
  `cpp/native/sdk/`, built against the published `vrca_module.h`.
- **A bug you found in a module, without a fix**: open an issue with the module's name, what you did and
  what happened.

## What will be closed

- Anything that adds the engine, a loader, the paid features or their server calls.
- Binaries, archives and media: this repository publishes source only.
- Real VRChat ids, personal paths, tokens or keys in any file. The hygiene workflow checks for them.

## Style

Follow the file you are editing: the comments say **why**, in plain sentences, and a module's header
explains what it does before any code.

## Security

Do not open a public issue for a security problem: see [`SECURITY.md`](SECURITY.md).
