# Validation

Version **1.3.2**, validated on 2026-12-25 on Windows 11 x64 with Geometry Dash 2.2091 and Geode 6.1.0. Built with the Geode 6.1.0 SDK and clang-cl.

Version 1.2.1 was built for Geode 5.7.1 and Geometry Dash 2.2081 and does not load in this version of the game. For the comparison below its unchanged logic was ported to the new API.

## Speed

All versions ran the same benchmark (`tests/BenchmarkTests.cpp`) in the same isolated game on a GeForce RTX 4080 SUPER, at 240 frames per second without vertical sync. Values are medians of two runs each. 1.3.1 and 1.3.2 took turns on 2026-12-25, 1.2.1 ran two days earlier. The scene shows 4000 sprites from copies of the game's own `GJ_GameSheet03-uhd` and `PixelSheet_01-uhd`.

*Time on screen* is the time from saving a file until the game shows it, in milliseconds. *Game thread* is the longest interruption of the game's own thread, which is what causes stutter, also in milliseconds.

| Edit | Time on screen: 1.2.1 | 1.3.1 | 1.3.2 | Game thread: 1.2.1 | 1.3.1 | 1.3.2 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 4096x4096 image, small repaint | 591 | 79 | **58** | 5.03 | 0.090 | **0.077** |
| 4096x4096 image, full repaint | 595 | 79 | **60** | 5.28 | 0.073 | **0.074** |
| PLIST with 571 frames, one offset | 445 | 46 | **42** | 10.9 | 0.042 | **0.043** |
| PLIST with 3444 frames, one offset | 516 | 46 | **42** | 76.1 | 0.056 | **0.042** |
| PLIST with 3444 frames, all offsets | 513 | 46 | **42** | 72.7 | 1.49 | **1.49** |
| Image and all 3444 offsets | 577 | 54 | **46** | 72.1 | 1.59 | **1.56** |
| All 3444 offsets with 24,000 sprites | 524 | 49 | **42** | 87.1 | 6.40 | **4.05** |
| Resized image without a new PLIST | 516 | 129 | **125** | 44.6 | 0.40 | **0.43** |

| Without edits | 1.2.1 | 1.3.1 | 1.3.2 |
| --- | ---: | ---: | ---: |
| Every frame, 4000 sprites or fewer | 0.52 µs | 0.08 µs | **0.06 µs** |
| Every frame, 20,000 more sprites | 27.6 µs | 0.14 µs | **0.12 µs** |
| Added to creating a sprite | 938 ns | 89 ns | **73 ns** |
| Added to `setDisplayFrame` | 174 ns | 24 ns | **22 ns** |
| Added to `setTextureRect` | 34 ns | 0 | **0** |
| Added to destroying a sprite | none at that moment | 32 ns | **29 ns** |
| Memory of 20,000 released sprites is freed after | 5.7 s | 15 ms | **15 ms** |

- Part of the time on screen is waiting on purpose: 35 ms after a save for the other file of a pair, or 120 ms for the PLIST of a resized image. For the PLISTs and the resized image above, that is nearly all of it. For a 4096x4096 image it is reading and decoding the file.
- The game shows an edit with its next frame. At 60 instead of 240 frames per second it takes up to 20 ms longer.
- The first save after a sheet was loaded takes longer than the later ones in the table, because there is nothing to compare it with: 65 ms on screen for the 4096x4096 image, and once 3.1 ms of the game thread for 3444 frames.
- Starting the game takes equally long with all versions, and finding frames by name costs the same. Loading an icon sheet takes 0.03 ms longer than the 1.3 ms without the mod.
- 1.3.2 uses as much memory as 1.3.1: 769 and 762 MiB for the whole game right after the edits, because the buffers are kept for the next one, and 666 and 668 MiB ten seconds later. Of 20,000 released sprites, nearly all of the 15 ms is the game deleting them.
- One run differs from the next by a few percent, and the longest interruption with 24,000 sprites by up to 20%, once by 60%. Results from other computers will differ more.

Reports: [benchmark.txt](benchmark.txt), [benchmark-1.2.1.txt](benchmark-1.2.1.txt).

## Tests

`tests/Run-Isolated.ps1` ran everything on the final sources.

- **Standalone** (`tests/CoreTests.cpp`, 21 tests): the directory watcher with moved, linked and synchronized folders, file reading while files are written, the sheet parser with all formats and unusual and damaged files, comparing sheets, PNG decoding with all filters, damaged files and without AVX2, incomplete JPEGs, and the worker with cancellation.
- **Scenarios** (288 checks, [scenario-tests.txt](scenario-tests.txt)): situations from editing textures. Every frame has its own color, so sprites are checked against the GPU's pixels in every rendered frame. Among them: edits before the mod starts and to unloaded sheets, an image and its PLIST saved up to 250 ms apart, slow and broken writers, files repaired after nine seconds, names used by two sheets, frames which are added, removed, or moved between sheets, sheets which another mod loads or a texture pack replaces in part, 27 series of quick saves, and objects deleted by other threads. It also compares about 8800 frames of the game's own sheets with what the game itself reads.
- **Runtime** (567 checks, [runtime-tests.txt](runtime-tests.txt)): object identity, rotation, flipping, batches, aliases, sampler settings, the garage, and the *Live texture reload* setting.
- **Native reloads** (31 checks, [reload-lifecycle-tests.txt](reload-lifecycle-tests.txt)): four changes of quality and resolution and two complete reloads, the latter with an edit waiting.
- **Gameplay** (19 checks, [performance-tests.txt](performance-tests.txt)): Stereo Madness without edits, and *Defer changes while playing*.

The PNG decoder was also compared with the one in Windows on all 828 RGBA images of the game: every pixel is equal, in 44% of the time. Its two ways of decoding, with and without AVX2, gave the same pixels for 4694 images of the game and 40,000 random ones.

The same four suites also pass together with Texture Loader 1.12.0, Extra High Quality, Async Load API, Image Plus and Node IDs, except for the five scenario checks which imitate Extra High Quality. They are left out when it is really there.

To see whether the tests can fail, 1.3.1 was broken on purpose in 320 places, one at a time. These tests notice 260 of the faults, and the random tests below 9 more. Judged one by one, the other 51 only cost some work or memory, matter in moments too short to repeat on purpose, have a second check behind them, or need a change of the display.

Two random tests outside of the game run the same source files against simple stand-ins for Cocos. One edits, loads and unloads sheets while sprites, particles and other threads hold on to frames, and compares the tables with the truth after every step (for 1.3.1 four million edits, and 600,000 more with AddressSanitizer; for 1.3.2 another 2.8 million and 280,000). The other saves images and sheets in random order, slowly, damaged or in parts, and looks for frames which mix two versions.

The code was reviewed completely by several models before the rewrite, after it, and again for 1.3.1. For 1.3.2, twelve reviewers looked only for lost time and memory.

## Limits of the validation

- No other mods than those above were tested.
- Switching to or from fullscreen was not tested, because the tests must not take over the screen. The mod releases its OpenGL objects before the game does so.
- JPEG files were not tested in the game.
- Nothing says that a PLIST will follow an image whose size stays the same. The image is shown 35 ms after the last save of any file, or after 0.4 seconds if other files are saved all the time. If its PLIST comes later than that, the new image has the old layout until then.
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
