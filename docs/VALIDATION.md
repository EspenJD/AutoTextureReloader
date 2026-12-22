# Validation

Version **1.3.0**, validated on 2026-12-22 on Windows 11 x64 with Geometry Dash 2.2091 and Geode 6.1.0. Built with the Geode 6.1.0 SDK and clang-cl.

Version 1.2.1 was built for Geode 5.7.1 and Geometry Dash 2.2081 and does not load in this version of the game. For the comparison below its unchanged logic was ported to the new API.

## Speed

Both versions ran the same benchmark (`tests/BenchmarkTests.cpp`) in the same isolated game on a GeForce RTX 4080 SUPER, at 240 frames per second without vertical sync. Values are medians of two runs each. The scene shows 4000 sprites from copies of the game's own `GJ_GameSheet03-uhd` and `PixelSheet_01-uhd`.

*Time on screen* is the time from saving a file until the game shows it. *Game thread* is the longest interruption of the game's own thread, which is what causes stutter.

| Edit | Time on screen, 1.2.1 → 1.3.0 | | Game thread, 1.2.1 → 1.3.0 | |
| --- | ---: | ---: | ---: | ---: |
| 4096x4096 image, small repaint | 591 → 75 ms | 7.9x | 5.03 → 0.08 ms | 62x |
| 4096x4096 image, full repaint | 595 → 79 ms | 7.5x | 5.28 → 0.06 ms | 87x |
| PLIST with 571 frames, one offset | 445 → 46 ms | 9.7x | 10.9 → 0.026 ms | 410x |
| PLIST with 3444 frames, one offset | 516 → 46 ms | 11x | 76.1 → 0.028 ms | 2800x |
| PLIST with 3444 frames, all offsets | 513 → 46 ms | 11x | 72.7 → 1.28 ms | 57x |
| Image and all 3444 offsets | 577 → 46 ms | 13x | 72.1 → 1.51 ms | 48x |
| All 3444 offsets with 24,000 sprites | 524 → 46 ms | 11x | 87.1 → 4.27 ms | 20x |
| Resized image without a new PLIST | 516 → 129 ms | 4x | 44.6 → 0.47 ms | 94x |

| Without edits | 1.2.1 | 1.3.0 | |
| --- | ---: | ---: | ---: |
| Every frame, 4000 sprites or fewer | 0.52 µs | 0.13 µs | 3.9x |
| Every frame, 20,000 more sprites | 27.6 µs | 0.16 µs | 180x |
| Added to creating a sprite | 938 ns | 83 ns | 11x |
| Added to `setDisplayFrame` | 174 ns | 22 ns | 8x |
| Added to `setTextureRect` | 34 ns | 0 | |
| Added to destroying a sprite | none at that moment | 32 ns | |
| Memory of 20,000 released sprites is freed after | 5.7 s | 14 ms | 400x |

- Most of the time on screen is waiting on purpose: 8 ms for the file to settle and 35 ms for the other file of a pair, or 120 ms for the PLIST of a resized image. It cannot improve much more without showing half of an edit.
- Starting the game takes equally long with both versions, and finding frames by name and loading icon sheets cost the same.
- 1.3.0 uses more memory while editing: 758 MiB against 580 MiB for the whole game right after the edits, because it keeps its buffers for the next one. Ten seconds later this is 618 MiB against 589 MiB.
- One run differs from the next by a few percent. Results from other computers will differ more.

Reports: [benchmark.txt](benchmark.txt), [benchmark-1.2.1.txt](benchmark-1.2.1.txt).

## Tests

`tests/Run-Isolated.ps1` ran everything on the final sources.

- **Standalone** (`tests/CoreTests.cpp`, 14 tests): the directory watcher, file reading while files are written, the sheet parser with all formats and damaged files, comparing sheets, PNG decoding with all filters and damaged files, incomplete JPEGs, and the worker with cancellation.
- **Scenarios** (84 checks, [scenario-tests.txt](scenario-tests.txt)): situations from editing textures. Every frame has its own color, so sprites are checked against the GPU's pixels in every rendered frame. Among them: edits before the mod starts and to unloaded sheets, an image and its PLIST saved up to 250 ms apart, slow and broken writers, names used by two sheets, frames which are added, removed, or moved between sheets, 27 series of quick saves, and objects deleted by other threads. It also compares about 8800 frames of the game's own sheets with what the game itself reads.
- **Runtime** (567 checks, [runtime-tests.txt](runtime-tests.txt)): object identity, rotation, flipping, batches, aliases, sampler settings, the garage, and the *Live texture reload* setting.
- **Native reloads** (31 checks, [reload-lifecycle-tests.txt](reload-lifecycle-tests.txt)): four changes of quality and resolution and two complete reloads, the latter with an edit waiting.
- **Gameplay** (19 checks, [performance-tests.txt](performance-tests.txt)): Stereo Madness without edits, and *Defer changes while playing*.

The PNG decoder was also compared with the one in Windows on all 828 RGBA images of the game: every pixel is equal, in 42% of the time.

The code was reviewed completely by two models before the rewrite and again after it. The tests for the most serious problems found in the second round were run with each fix removed, to make sure that they fail without it.

## Limits of the validation

- Only this mod and Geode were installed. Other mods, in particular ones which replace textures, were not tested.
- Switching to or from fullscreen was not tested, because the tests must not take over the screen. The mod releases its OpenGL objects before the game does so.
- JPEG files, mipmapped textures and textures in other pixel formats were not tested in the game.
- All measurements come from one computer.

## Earlier investigations

These describe versions 1.1.1 to 1.2.1. The code they refer to has been replaced; the batch and reload situations are still covered by the runtime and native reload tests.

### Garage PLIST crash investigation

The 20:19:28 UTC crash report identifies v1.1.1 at DLL RVA `0x2a0c9`. Disassembly and the corresponding object-file section map that instruction to `Registry::prepareBatchTexture`, specifically the inline `CCSpriteBatchNode::getTexture()` call. The dump contains a non-null batch pointer (`0xc40c850`) but a null texture-atlas field at batch offset `0x140`. Calling through that null atlas caused the read at address `0x10`. The dump does not include enough heap memory to establish whether the batch allocation itself had been freed.

The changed resource was a valid `ship_01-uhd.plist`; its first frame's offset changed from `{0,0}` to `{10,0}`. The user reported being in the icon kit/garage. Version 1.1.2 tracks batch lifetime with a non-retaining marker captured by the native batch setter, rejects expired or untracked batch associations during automatic refresh, and checks the texture atlas before calling batch methods. A temporary strong reference protects each validated batch during native sprite updates. PLIST refresh is also scoped to the affected texture instead of reapplying unrelated sprites throughout the game. Both native test suites were rebuilt and rerun after the final implementation changes.

### Resolution crash investigation

The real-game Windows events and dumps from 22:00:35 and 22:02:22 on 2026-10-03 report `0xc0000374` heap corruption in `ntdll.dll`. Both Geode logs end during resource preloading after a native texture reload. The mod's original use of Geode 5.x `WeakRef::swap(T*)` could retarget a shared controller without updating its pool key or retain relationship. The fix creates a fresh weak reference and releases the previous reference through its normal destructor.

The new isolated graphics test also reproduced a null sprite-frame crash while rebuilding the menu on the second quality/resolution transition. The mod now releases its old sprite/frame records and clears file/cache inventories before `GameManager::reloadAll`, suspends tracking and discovery during native loading, and resumes before the new menu is constructed. Filesystem events remain queued while loading. Both native suites passed on the final source. The registry's process lifetime and test fixture cleanup also avoid depending on cross-module static teardown ordering.

The real heap-corruption dumps contain matching mod address candidates, but they do not provide a symbolized trace proving the original corrupting instruction. The concrete reference-lifetime bug and the reproduced reload failure were corrected; validation of the user's full mod collection remains a separate compatibility boundary.
