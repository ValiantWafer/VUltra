# V Ultra

A mod for [Vagante](https://store.steampowered.com/app/323220/Vagante/). Lets you
edit which spells show up in spellbooks, turn cut spells back on, run an endless
looping mode with adjustable difficulty and enemy density, change how fairies and
the mage work, randomize loadouts, let people join a game mid-run, and a few other
things.

It works as a proxy `openal32.dll`. The proxy passes every OpenAL call through to a
copy of the real dll, and on load it patches a handful of functions inside
`vagante.exe`. Addresses are read from the live module, so it survives ASLR, and
every patch checks the bytes it's about to overwrite first.

You change the settings in the game: a small button in the top left of the main menu
and the lobby folds down the mod's menu. They are kept in `vultramod.ini`, which you
can also edit by hand.

This repo only contains my own code. No game files, art, or symbols are in here.
You need your own copy of Vagante.

<img width="364" height="860" alt="image" src="https://github.com/user-attachments/assets/b9a581e0-3f43-4e26-8ae2-810f6f162e47" />

## Layout

- `dll/` - the mod. `dllmain.cpp` is the whole thing. `proxy.def`, `exports.h`, and
  `openal_exports.json` set up the OpenAL forwarders.
- `manager/` - a small WinForms app (.NET 9) that installs the mod and has the few
  settings that need a restart.
- `re/` - the Python scripts I used to find addresses in the game. They read
  `vagante.exe` and `vagante.pdb`, which aren't included. Install their packages with
  `pip install -r re/requirements.txt`. They find the game through Steam, or set
  `VAGANTE_DIR` to its folder.
- `_local/` - gitignored, not part of this repo: my dev tools and tests, game data,
  and packaged builds. The build works without it.

## Build

Needs Visual Studio or its Build Tools (2019 or newer) with the C++ tools, and the .NET 9 SDK.

1. In `dll/`, run `build2.bat`. This makes `openal32.dll`.
2. Copy `dll/openal32.dll` to `manager/VUltra.dll` (the manager embeds it).
3. In `manager/`, run `dotnet build -c Release`.

## Install

Easiest is the manager app: it finds your Steam install and has an Install button.

1. Download latest release and unzip it into its own folder
2. Open VUltraManager.exe and click "Install" button at bottom
3. Start Vagante and click the small button on the top left in the main menu or lobby to change the settings

By hand: back up `openal32.dll` as `openal32.orig.dll`, copy it to
`openal32_real.dll`, then drop the built proxy in as `openal32.dll`. Put
`vultramod.ini` next to `vagante.exe`. Redo this after a Steam update or a file
verify, which both wipe `openal32.dll`.

Options are documented inline in `dll/vultramod.ini`.

## How it loads

V Ultra is a game mod, and it only ever runs inside Vagante. The manager copies the
proxy `openal32.dll` into Vagante's own folder, and Vagante loads it at startup the same
way it loads the real OpenAL library. It doesn't attach to other running programs or
change any other game. Uninstalling from the manager (or verifying the game files in
Steam) puts the original files back.

Online, every player needs the same version installed, and the host's settings apply to
everyone, so it doesn't give anyone an edge over unmodded players.


## License

Public domain, [The Unlicense](LICENSE). Do whatever you want with it.

It's a fan mod, not affiliated with or endorsed by the developers, and it gives you
no rights to the game itself.
