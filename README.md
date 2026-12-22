# Auto Texture Reloader

A Windows Geode mod for Geometry Dash 2.2081 that applies saved texture edits to the running game. Existing sprites, sprite batches, menus, and levels keep using the same texture object and OpenGL texture name.

## Use

1. Copy `dist/snix.auto_texture_reloader.geode` into your game's `geode/mods` folder, then launch Geometry Dash. Installing a new mod requires this initial launch.
2. Open the menu, garage, editor, or level you want to preview.
3. Edit or replace its PNG or sprite-sheet PLIST in `Geometry Dash/Resources`, including subfolders such as `Resources/icons`.
4. Save. After the file has settled for about 400 ms, the loaded texture and its existing sprites update automatically. There is no reload button or scene reset. When repacking a sheet, save both its PNG and PLIST.

The setting **Live texture reload** is on by default. Turn it off in this mod's settings to pause watching. Turning it back on checks loaded resources for edits made while watching was off.

**Defer changes while playing** is off by default. Enable it to queue saved edits during a level attempt and apply them when you pause or leave the level. This avoids texture-upload interruptions while playing, particularly when replacing large sheets.

## Supported edits

- PNG pixel changes, transparency changes, complete image replacement, and image resizing. JPEG images are also handled.
- Sprite-sheet PLIST formats 0–3: frame rectangles, rotation, trim offsets, original sizes, frame additions/removals, aliases, and atlas image references.
- PNG and PLIST changes are prepared and checked together before applying new atlas geometry. Existing canonical frame objects are updated in place so retained animations can use the new geometry.
- Images and sprite sheets already loaded in the texture cache, including sprites already visible on screen.
- The actual image used by your current texture quality: edit `name-uhd.png` for High, `name-hd.png` for Medium, or `name.png` for Low, where those variants exist.
- The entire Resources tree receives recursive change notifications, including new files, subfolders, editor temp-file/rename saves, and deletion followed by replacement. Busy or invalid files are retried a limited number of times while the last valid resource stays visible.
- Filtering, wrapping, mipmaps, texture references, and the original premultiplied-alpha convention are preserved.

Full-image sprites follow resized images. Sprites with explicitly assigned subrectangles keep those rectangles and receive updated UV coordinates. Removed atlas frames are blanked; renamed frames need corresponding game references or aliases if the game should continue requesting their old names. Files that are not in use are read normally when the game needs them. Deleting a file keeps the last valid loaded resource; it does not erase a texture from the running game.

PLIST is a general data format. The live instance refresh covers **sprite-sheet atlas PLISTs**. Other PLIST dictionaries have their content cache invalidated for future loads, but running particle systems, animation-description managers, and arbitrary mod-specific consumers are not recreated. `.fnt` metrics, audio, shaders, and compressed PVR textures are outside this mod's scope.

Only resolved textures inside the game's `Resources` directory are watched. If a texture pack overrides a file from a different folder, replacing the unused base resource will not override that pack. Combining this mod with other texture-replacement mods has not been validated.

Changing a PLIST's image filename also migrates a sprite batch when all its children can use the replacement texture. A batch that mixes incompatible textures or contains untracked sprites keeps its current sprite state and logs the skipped update, because Cocos requires one texture per batch.

Directory notifications, fallback metadata checks, and image decoding run in background workers. The game thread updates its inventory when caches change and performs bounded sprite cleanup instead of rescanning all resources every half-second. Unchanged-size PNG edits skip sprite geometry updates when the atlas metadata is already current. PLIST-only edits use the existing image and update only sprites associated with changed frames or aliases. Duplicate notifications for an already-applied file version are ignored.

Startup inventory reuses the atlas dictionaries already parsed by the native loader. Fallback XML reads and file-version checks run on a worker, and cached frame registration is spread across updates with a 1 ms / 256-operation budget. Edits made during startup wait for ownership registration and then apply normally; native graphics reloads cancel stale work.

Parsing and validating an actual atlas edit, frame-cache commits, and GPU uploads remain on the game's render thread, at most one queued resource transaction per frame. A large atlas edit or image upload can still cause a brief hitch; use **Defer changes while playing** for uninterrupted attempts. Prepared images are limited to 256 MiB of decoded RGBA data, and superseded results are discarded after file replacement or a native graphics reload.

## Build

Requires Visual Studio 2022 C++ tools, CMake, Geode CLI, and the Geode 5.7.1 SDK. Set `GEODE_SDK` to the installed SDK directory.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --parallel 8
ctest --test-dir build -C Release --output-on-failure
```

The package is produced at `build/snix.auto_texture_reloader.geode`. Builds use `DONT_INSTALL` so compiling does not change your active game installation.

## Verification

Standalone tests exercise both filesystem watchers and the background atlas inventory reader, including recursive file creation, save settling, atomic replacement, missing files, retries, subscriptions, supported atlas formats, aliases, worker cancellation, and shutdown.

The opt-in native integration harness runs an isolated copy of Geometry Dash and Geode, edits test PNGs and atlas PLISTs, and reads GPU pixels and native frame metadata back to verify automatic replacement. It measures the first five seconds of menu updates, including edits made during initial atlas registration. It also checks resolution reloads, batch lifetime regressions, metadata/pixel fast paths, and idle update cost in the native Stereo Madness PlayLayer. It uses a renamed executable and checks that save paths are isolated before making test changes. Only this mod and the Geode loader are copied into the test installation.

```powershell
./tests/Run-Isolated.ps1
```

The runner requires a fresh `RESULT PASS` report and a normal engine exit. It restores a production build with the runtime harness excluded afterward. Reports live in `build/runtime-results`.
