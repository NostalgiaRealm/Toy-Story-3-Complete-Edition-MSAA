# Toy Story 3 Complete Edition MSAA

Real 8x MSAA and 16x anisotropic filtering for Toy Story 3: Complete Edition
(PC, 2026). Not for the original PC version from 2010; for that one, see
[Toy Story 3 PC Original Fixes](https://github.com/NostalgiaRealm/Toy-Story-3-PC-Original-Fixes).

- **MSAA:** smooth edges on characters, objects and scenery. The game draws
  every 3D image with one sample per pixel, so it has no multisampling of its
  own.
- **Anisotropic filtering:** sharp ground and wall textures at an angle. The
  game asks for it on some textures, but never turns it on.

![Left: with the mod. Right: the original game.](docs/comparison.png)

*Left: with the mod. Right: the original game. Enlarged crops at 2560x1440.*

**Download:** [latest release](https://github.com/NostalgiaRealm/Toy-Story-3-Complete-Edition-MSAA/releases/latest)

## Install

1. Copy `d3d12.dll` and `ts3_msaa.ini` into the game folder, next to
   `Toy Story 3 Complete Edition.exe`.
2. Linux (Wine, Lutris, Proton) only: set the DLL override `d3d12=n,b`.
   - Steam launch options: `WINEDLLOVERRIDES="d3d12=n,b" %command%`
   - Lutris: *Configure > Runner options > DLL overrides*: key `d3d12`, value `n,b`
3. Start the game. `ts3_msaa.log` in the game folder shows what is active.

To remove the mod, delete `d3d12.dll`, `ts3_msaa.ini` and `ts3_msaa.log`. No
game files are changed.

## Settings

`ts3_msaa.ini` is read when the game starts.

| Setting | Values |
| --- | --- |
| `samples` | `8` (default), `4`, `2`, `0` = off |
| `anisotropy` | `2` to `16` (default `16`), `1` = the game's own filtering |

If the game runs too slowly, try `samples=4` first.

## Works with the BTB Patch

The mod works with and without the
[BTB Patch](https://www.nexusmods.com/toystory3completeedition/mods/10). The
`Multisample` value that patch sets in `assets/data.zip` does not reach the
graphics card, because the game's program has a fixed sample count of 1. This
mod adds the missing part.

## Tested

Linux with Proton (GE-Proton 11-20, vkd3d-proton), Radeon RX 6700 XT, 2560x1440:

- Good: menus, game board, Toy Box, pause menu, vertical split-screen and part
  of the Loco Motives level. Without the BTB Patch: menus and game board.
- **Not tested:** Windows, NVIDIA and Intel graphics cards, most levels,
  horizontal split-screen and changing the resolution in the game.

## How it works

`d3d12.dll` passes everything on to the system's own Direct3D 12. It gives the
3D scene's depth and colour targets a multisampled twin, draws the scene to
those twins, and resolves each twin into the game's own texture right before
the game reads it. Shaders, HUD, shadow maps and half-resolution effects are
unchanged.

## Building

```sh
sh src/build.sh   # MinGW-w64; result in src/out/d3d12.dll
```

`sh src/build.sh dev` adds a test harness (gamepad input from a file and a
frame rate log).

## AI disclosure

The mod and this documentation were written with an AI coding assistant
(Claude) (REAL AI rating: Level 5, Full AI).

## License

[0BSD](LICENSE): do whatever you want with the source and the builds, also
commercially. No conditions, no credit needed. This also applies to version
1.0.0, which came with the MIT license.

No game files are included. Toy Story 3 and what the screenshots show are
© Disney / Pixar.
