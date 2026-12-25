<h1 align="center">Auto Texture Reloader</h1>

<p align="center">
  <b>Save a texture. See it in the game.</b><br>
  A Geode mod for Geometry Dash that applies edited PNGs and sprite sheets while the game keeps running.
</p>

<p align="center">
  <a href="https://github.com/EspenJD/AutoTextureReloader/releases/latest"><img src="https://img.shields.io/github/v/release/EspenJD/AutoTextureReloader?style=flat-square&color=56D364" alt="Latest release"></a>
  <img src="https://img.shields.io/badge/Geometry%20Dash-2.2091-FFC439?style=flat-square" alt="Geometry Dash 2.2091">
  <img src="https://img.shields.io/badge/Geode-6.1.0%2B-FFC439?style=flat-square" alt="Geode 6.1.0 or newer">
  <img src="https://img.shields.io/badge/Windows-x64-30363D?style=flat-square" alt="Windows x64">
  <a href="LICENSE"><img src="https://img.shields.io/github/license/EspenJD/AutoTextureReloader?style=flat-square&color=30363D" alt="MIT license"></a>
</p>

<p align="center">
  <img src="docs/images/demo.gif" width="880" alt="A ship is drawn on in Paint.NET and saved, and the ship in the running game's icon kit changes at once. Then an offset is edited in the sheet's PLIST, and part of the ship moves.">
</p>

## Why

Making a texture pack usually means: edit, save, reload the textures or restart the game, walk back to the menu you were in, look, repeat.

With this mod you put your editor next to the game and press save. Menus, levels, and animations carry on where they were.

## Features

|  |  |
|---|---|
| 🎨 **Images** | Repaint, replace, or resize a PNG. JPEG images work too. |
| 🧩 **Sprite sheets** | Move, rotate, trim, add, remove, or rename frames in the PLIST. Formats 0–3 are supported. |
| ⚡ **Fast** | On screen about 40 to 80 ms after saving, or 130 ms if the image has a new size. Part of that is waiting for the editor to finish. |
| 🪶 **Smooth** | Files are read, decoded, and compared in the background. Only what changed is updated. |
| 🔗 **Pairs stay together** | Save a repacked PNG and its PLIST in either order. They are applied as one. |
| 🛟 **Safe** | Unfinished or broken files change nothing. The last valid version stays on screen. |

## Install

1. Install [Geode](https://geode-sdk.org) 6.1.0 or newer.
2. Download `snix.auto_texture_reloader.geode` from the [latest release](https://github.com/EspenJD/AutoTextureReloader/releases/latest).
3. Put it in the `geode/mods` folder of your game, and start Geometry Dash.

## Use

1. Open the menu, garage, editor, or level you want to look at.
2. Edit a PNG or PLIST in `Geometry Dash/Resources` or one of its subfolders, such as `Resources/icons`.
3. Save.

> [!TIP]
> Edit the files for your texture quality: `name-uhd.png` for High, `name-hd.png` for Medium, `name.png` for Low. And keep a copy of the originals.

| Setting | Default | |
|---|---|---|
| **Live texture reload** | On | While it is off, edits are remembered and applied when you turn it on again. |
| **Defer changes while playing** | Off | Holds edits back during an attempt and applies them when you pause or leave the level. |

## Performance

Medians on one computer with a GeForce RTX 4080 SUPER, with 4000 sprites from the game's own sheets on screen:

| Edit | Time until visible | Time taken from the game |
|---|---:|---:|
| 4096×4096 image, small repaint | 58 ms | 0.08 ms |
| 4096×4096 image, complete repaint | 60 ms | 0.07 ms |
| Sheet with 3444 frames, one offset | 42 ms | 0.04 ms |
| Sheet with 3444 frames, all offsets | 42 ms | 1.49 ms |
| Resized image without a new PLIST | 125 ms | 0.43 ms |
| No edits | – | 0.0001 ms per frame |

[docs/VALIDATION.md](docs/VALIDATION.md) has the comparison with versions 1.2.1 and 1.3.1, the tests, and what was not tested.

## Good to know

<details>
<summary><b>What happens when…</b></summary>
<br>

- **an image changes size:** it waits up to 120 ms for its PLIST, so the new image is not shown with the old layout. If it is too small for the frames in the PLIST, it is held back until the PLIST is saved too. Sprites which show a whole image follow its size; sprites with a rectangle of their own keep it.
- **a frame is removed from a sheet:** sprites which show it become blank.
- **a file is deleted:** nothing. The texture stays in the running game.
- **a sheet is not loaded:** the game reads the new version when it next needs it.
- **a sheet has aliases:** they are updated too. The game itself ignores aliases, but Texture Loader uses them.
- **the editor saves in an unusual way:** overwriting, writing slowly, replacing through a temporary file, and deleting followed by creating all work.
- **a file is damaged, or its contents do not match its name:** it is not applied, because the game could not load it either. The Geode log says why.

</details>

<details>
<summary><b>Limits</b></summary>
<br>

- Only files in the game's `Resources` folder are watched. If a texture pack overrides a file from another folder, editing the unused original changes nothing.
- Of the PLIST files, only sprite sheets are applied live. Others, such as particles and animation descriptions, are read again when the game next loads them. `.fnt` files, audio, shaders, and PVR textures are not handled.
- When a PLIST switches to another image file, a sprite batch can only follow if all of its sprites do, because Cocos allows one texture per batch. Otherwise it keeps the old image and a warning is logged.
- Images may have up to 256 MiB of decoded pixels, which is 8192×8192.
- Changing the size of a large image makes the GPU driver allocate it again, and a sheet with thousands of visible sprites takes a few milliseconds to update. **Defer changes while playing** avoids both during an attempt.
- PLIST files must be UTF-8. A JPEG needs its end marker, which a few programs leave out.
- Tested together with Texture Loader, Extra High Quality, Async Load API, and Image Plus. Image Plus rounds translucent colors differently, so after an edit they can be one of 255 levels brighter or darker than when it loads the image itself.

</details>

## How it works

```mermaid
flowchart LR
    A[Your editor] -- saves --> B[DirectoryWatcher]
    subgraph Background threads
        B --> C[ReloadWorker<br>read, decode, compare]
    end
    subgraph Game thread
        C -- differences --> D[LiveReload<br>pair image and PLIST]
        D --> E[TextureUpload<br>changed tiles]
        D --> F[FrameTable, SpriteTracker<br>changed sprites]
    end
```

| Part | Task |
|---|---|
| [`DirectoryWatcher`](src/DirectoryWatcher.hpp) | Receives change notifications from Windows for the whole Resources folder. |
| [`ReloadWorker`](src/ReloadWorker.hpp) | Reads and decodes images, parses sheets, and works out which 64×64 pixel tiles and which frames differ from the version on screen. [`PngDecoder`](src/PngDecoder.hpp) handles the PNG format of the game's sheets with libdeflate and AVX2 or SSE2; other images go through Windows. |
| [`LiveReload`](src/LiveReload.hpp) | Runs once per frame, pairs images with their sheets, and applies finished differences. |
| [`TextureUpload`](src/TextureUpload.hpp) | Hands changed tiles to the GPU from memory that the worker has already filled. |
| [`FrameTable`](src/FrameTable.hpp), [`SpriteTracker`](src/SpriteTracker.hpp) | Know which frames belong to which sheet and which live sprites show them. Hooks keep them up to date, so the game's objects never have to be searched or kept alive. |

Sprites, batches, and frames keep using the same texture object and OpenGL texture name, so the game never notices that anything happened.

## Build

You need Visual Studio 2022 with the C++ tools, LLVM, CMake, Ninja, the Geode CLI, and the Geode 6.1.0 SDK, with `GEODE_SDK` set to its folder. `clang-cl`, `cmake`, `ninja`, and `geode` must be on your `PATH`. Open the *x64 Native Tools Command Prompt for VS 2022*, start `powershell` in it, and run:

```powershell
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release `
    -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl `
    -DCMAKE_CXX_SCAN_FOR_MODULES=OFF -DFMT_MODULE=OFF -DATR_BUILD_TESTS=ON
cmake --build build/release
ctest --test-dir build/release --output-on-failure
```

The package is `build/release/snix.auto_texture_reloader.geode`. Building never changes the installed game. Visual Studio's own compiler cannot build the headers of Geode SDK 6.1.0.

<details>
<summary><b>Tests in the game</b></summary>
<br>

```powershell
./tests/Run-Isolated.ps1             # everything, about two minutes
./tests/Run-Isolated.ps1 -Benchmark  # and measure speed
```

This builds the mod with its tests, runs the standalone tests, and then runs the others inside a private copy of your installed game with its own save folder. Steam must be running and signed in, because the game does not start without it. They edit test images and sheets and read back the GPU's pixels and the sprites' texture coordinates. The copy is muted, stays in the background, and contains only Geode, this mod, and [`tests/quiet-host`](tests/quiet-host). Finally the installable package is built without the tests. Reports are written to `build/runtime-results`.

</details>

## License

[MIT](LICENSE). The mod includes [libdeflate](https://github.com/ebiggers/libdeflate) 1.25, Copyright 2016 Eric Biggers and 2024 Google LLC, also under the MIT license.

This is a fan project and is not affiliated with RobTop Games. Geometry Dash and its artwork, some of which is visible in the recording, belong to RobTop Games.
