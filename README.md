<div align="center">

<img src="logo.jpg" width="160" alt="Purple gamepad logo">

# Switch Picker for Godot and Ren'Py

Browse, download and play Godot 3, Godot 4 and Ren'Py games on a homebrew-enabled Nintendo Switch.

[![Latest release](https://img.shields.io/github/v/release/SnepOMatic/Switch-Picker-for-Godot-and-RenPy?label=release)](https://github.com/SnepOMatic/Switch-Picker-for-Godot-and-RenPy/releases/latest)
[![Build](https://github.com/SnepOMatic/Switch-Picker-for-Godot-and-RenPy/actions/workflows/release.yml/badge.svg)](https://github.com/SnepOMatic/Switch-Picker-for-Godot-and-RenPy/actions/workflows/release.yml)

[Install](#install) · [Add games](#add-games) · [Controls](#controls) · [Settings](#settings) · [Troubleshooting](#troubleshooting)

</div>

---

Put your games on the SD card, pick one from the grid, and the picker starts it with the right engine.
It installs the engines for you and keeps them up to date.

## Features

- **One grid for everything:** Godot 3, Godot 4 and Ren'Py games with their own icons and titles.
- **Engines built in to the menu:** install and update them, and the picker itself, from the Switch.
- **Runs Android builds as they are:** just copy the `.apk` over.
- **itch.io browser:** search by tag or text and download games straight to the SD card.
- **Fast graphics:** Godot games use the native deko3d renderer, with OpenGL as a fallback.
- **Settings for each game:** performance mode, render scale, sharpening, button mapping, icon and more.
- **Keyboard-only games work too:** the picker can suggest a button mapping from the game's own controls.
- **Parental lock:** put a PIN on the itch.io tab.

## Install

You need a Switch that runs homebrew, with the homebrew menu in **full-memory mode** (hold <kbd>R</kbd>
while starting an installed game). In applet mode, started from the album, there isn't enough memory for the engines.

1. Download `game_picker.nro` from the [latest release](https://github.com/SnepOMatic/Switch-Picker-for-Godot-and-RenPy/releases/latest).
2. Copy it to `sdmc:/switch/` on the SD card.
3. Start **Game Picker**, press <kbd>+</kbd> and install the engines you want.

<details>
<summary>Installing the engines by hand</summary>

Copy them to `sdmc:/switch/engines/`:

| File | From |
| --- | --- |
| `godot3_loader.nro`, `godot4_loader.nro` | [SnepOMatic/Godot-for-Nintendo-Switch](https://github.com/SnepOMatic/Godot-for-Nintendo-Switch/releases/latest) |
| `renpy_loader.nro` | [SnepOMatic/RenPy-Switch](https://github.com/SnepOMatic/RenPy-Switch/releases/latest) |

</details>

## Add games

| Engine | Folder | Files |
| --- | --- | --- |
| Godot 3 and 4 | `sdmc:/godot/` | `.pck`, `.apk` |
| Ren'Py | `sdmc:/renpy/` | `.zip`, `.apk` |

The picker works out the Godot version by itself. Games downloaded in the itch.io tab go to the right
folder, and a Godot `.zip` or Windows/Linux executable is turned into a `.pck` on the way.

**C# games** (Godot 3 and 4) also need the .NET class library: install ".NET (C# games)" in Settings
(<kbd>+</kbd>). It is built by [mono-nx](https://github.com/exelix11/mono-nx) and goes to `sdmc:/switch/godot4/dotnet/`.

**Mods and patches** (Godot 4): put a patch pack next to the game with `.patch` added to its name, such as
`MyGame.pck.patch`. Its files are used instead of the game's, and the game's own file isn't changed. Delete the
patch to undo it. The easiest way to make one is Godot's own patch export. The log says whether it was loaded.

Not every game will run. Games that rely on Windows or Android plugins, for example, may not work.

## Controls

| Button | Games | itch.io |
| --- | --- | --- |
| <kbd>A</kbd> or tap | Play | Show the downloads |
| <kbd>A</kbd> or finger, held for 2 seconds | Delete the game | |
| <kbd>L</kbd> + <kbd>A</kbd> | Play with the other renderer | |
| <kbd>Y</kbd> | Settings for this game (Godot) | Search by tag |
| <kbd>B</kbd> | Exit | Search by text |
| <kbd>X</kbd> | | Load more |
| <kbd>-</kbd> | | Parental lock |
| <kbd>ZL</kbd> / <kbd>ZR</kbd> | Switch tabs | Switch tabs |
| <kbd>+</kbd> | Settings and updates | Settings and updates |

## Settings

Press <kbd>+</kbd> on either tab.

- **Engines:** install or update Godot 3, Godot 4, Ren'Py and the picker. When there is something new,
  **+: Update(s) available** shows in the top right. An engine you built yourself also shows *Update*, but is never
  reported as out of date.
- **3D renderer:** deko3d (default) or OpenGL, for all Godot games.
- **Order of the games:** choose from *Engine*, *A-Z* and *Z-A*. The first one you choose counts first, so
  *Engine, A-Z* lists the Godot 3 games from A to Z, then Godot 4, then Ren'Py.
- **Check for updates at start:** on or off.

Updates come from this project's GitHub releases over a verified connection, and are only installed if their
checksum matches.

### Settings for one game

Press <kbd>Y</kbd> on a Godot game for performance mode, 3D render scale, sharpening, anti-aliasing, glow, shadows,
physics rate, shader compiling, its icon, and mapping buttons to keyboard keys. Some of these are for Godot 4 only.

### Deleting a game

Hold <kbd>A</kbd>, or keep a finger still on a game, for 2 seconds. You can delete its saves too; the picker shows which
folder that is. For a Ren'Py game, start it once first, so the picker knows where its saves are.

### Parental lock

Press <kbd>-</kbd> on the itch.io tab to set a PIN of 4 to 8 digits. The tab then asks for it on every visit and
doesn't contact itch.io before that. Games already on the SD card aren't affected.

Forgotten the PIN? Delete `sdmc:/switch/game_picker.lock`. Anyone who can edit the SD card can do the same.

## Troubleshooting

| Problem | Try this |
| --- | --- |
| "Full-memory mode required" | Hold <kbd>R</kbd> while starting an installed game to open the homebrew menu, not the album. |
| A game is greyed out | Its engine isn't installed (<kbd>+</kbd>), or it's a C# game and .NET isn't installed (<kbd>+</kbd>). |
| The first run stutters | Godot 4 is compiling the game's shaders. They're saved, so later runs are smoother. You can also [compile them on a PC](#compiling-shaders-on-a-pc). |
| Graphics look wrong | Hold <kbd>L</kbd> while starting the game to use the other renderer. |
| Buttons do nothing | The game may only read the keyboard. Press <kbd>Y</kbd> on it to map the buttons. |

Still stuck? [Open an issue](https://github.com/SnepOMatic/Switch-Picker-for-Godot-and-RenPy/issues) with the name of the
game and these files if you have them: `sdmc:/switch/game_picker.log` and the newest one in `sdmc:/godot/logs/`.

## Compiling shaders on a PC

This is optional, and only for Godot 4 games. It avoids the stutter of the first run.

1. Once, in WSL or Ubuntu: `sudo apt install python3 xvfb mesa-vulkan-drivers libvulkan1`, then
   `./build_engines.sh baker`. Do this again after engine changes.
2. Drag the game (`.pck`, `.apk`, `.zip` or Godot `.exe`) onto `prebuild_shaders.bat`, or run
   `./prebuild_shaders.sh <game>` in WSL.
3. Unzip `prebuilt_shaders/<game>_switch.zip` at the root of the SD card. It holds the game and its shaders.

<details>
<summary>Options</summary>

- `--play` also opens the game on the PC. Play for a while and close it, and the shader variants it used are included.
  This needs a GPU Vulkan driver in WSL, which Ubuntu's Mesa leaves out:
  `sudo add-apt-repository ppa:kisak/kisak-mesa && sudo apt upgrade` adds it.
- `--no-game` leaves the game out of the zip.

</details>

## Building

With [devkitPro](https://devkitpro.org/wiki/Getting_Started) installed:

```bash
sudo dkp-pacman -S switch-dev switch-sdl2 switch-sdl2_image switch-sdl2_ttf switch-curl
./build_loader.sh
```

`build_engines.sh` builds the engines too. It expects their repositories in folders next to this one, which its
comments describe. Releases are built by GitHub Actions: see [RELEASING.md](RELEASING.md).

## Related projects

- [SnepOMatic/Godot-for-Nintendo-Switch](https://github.com/SnepOMatic/Godot-for-Nintendo-Switch): Godot 3 and 4 for the Switch
- [SnepOMatic/RenPy-Switch](https://github.com/SnepOMatic/RenPy-Switch): Ren'Py for the Switch
- [SnepOMatic/SDL3-Switch](https://github.com/SnepOMatic/SDL3-Switch): SDL3 for the Switch

Built with [devkitPro](https://devkitpro.org) and libnx. Thanks to the [Godot](https://godotengine.org) and
[Ren'Py](https://www.renpy.org) projects, and to [mono-nx](https://github.com/exelix11/mono-nx) for .NET on the Switch.

## License

[MIT](LICENSE). The bundled DejaVu Sans font has [its own license](https://dejavu-fonts.github.io/License.html), as do the engines.

This is a personal, unofficial project. It isn't affiliated with Nintendo, the Godot Foundation, Ren'Py or itch.io, and
comes without any warranty. Please only play games you have the right to use.
