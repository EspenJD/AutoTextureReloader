# Validation

Version **1.2.1**, validated on 2026-10-04 using Windows x64, Geometry Dash 2.2081, and installed Geode 5.10.1. The build uses Geode SDK 5.7.1, MSVC 19.44, and bindings revision `d641858f3e1cd2c6d86013c799f224ebdb8ec1cd`.

## Results

- Release DLL compilation and `.geode` packaging passed.
- The immediate startup run passed **51 checks**, including PNG edits, native atlas membership removal, retained-frame blanking, and a PLIST offset edit through the worker-only fallback while initial registration was pending. All native-load overloads are registered separately because Geode 5.7 keys each modify class's hooks by method name. The test confirms native snapshots actually exist before discarding one to exercise the worker fallback. See [startup-tests.txt](startup-tests.txt).
- CTest passed both standalone suites: the filesystem watchers (eight scenarios) and the background atlas inventory reader (five groups covering formats 0–3, metadata fallbacks, frame names/aliases, invalid/missing/binary input handling, version batches, and cancellation). Watcher cases include baseline/change detection, rapid writes, deletion/recreation, bounded delayed retries, subscription changes, shutdown, same-size edits with restored timestamps, and recursive PNG/PLIST creation including subfolders.
- The isolated native game harness passed **599 assertions**, with a fresh `RESULT PASS` report and normal engine exit code `1`. See [runtime-tests.txt](runtime-tests.txt). This includes independent weak-reference identity, retain-count, and sprite cleanup checks across repeated texture switches. New checks confirm zero discovery runs during a settled idle interval, PNG pixel-only updates without atlas commits, PLIST-only edits without image decoding/upload, catching up after re-enabling, and retained-frame safety after cache eviction.
- A copy of the real `icons/ship_01-uhd.png` and PLIST was loaded under unique fixture names with a native `GJGarageLayer` present. The watcher applied the reported `spriteOffset` change from `{0,0}` to `{10,0}` and back. Assertions checked retained frame identity, sprite trim offset, texture identity, rectangle preservation, and unrelated scene state. Separate regressions exercised a sprite retained after batch destruction and a live batch with a null texture-atlas field through both atlas and texture refresh paths.
- A second native run passed **27 checks**, with a fresh `RESULT PASS` and normal exit code `1`: four native graphics-setting transitions alternating 800x600/Low and 1024x768/High, followed by two complete resource reloads. Each transition returned to the real menu with the expected resolution and a usable atlas sprite. A subsequent PNG replacement updated GPU pixels without restarting the game. See [reload-lifecycle-tests.txt](reload-lifecycle-tests.txt).
- The gameplay run passed **19 checks**, with a fresh `RESULT PASS` and normal exit code `1`, in the official Stereo Madness `PlayLayer`. After three seconds of settling, the five-second sample captured 893 frames with **zero resource discoveries and zero image uploads**. The reload service averaged **0.004 ms** per tick and peaked at **0.046 ms**. Actual frame intervals were p50 **5.554 ms**, p95 **5.762 ms**, p99 **6.009 ms**, and maximum **36.340 ms**. These are one isolated-run measurements, not a before/after speedup comparison; the whole game's maximum frame interval includes work outside the reload service. See [performance-tests.txt](performance-tests.txt).
- The same gameplay run enabled **Defer changes while playing**, saved a new PNG while the native level was unpaused, and confirmed zero uploads and unchanged GPU pixels. It then invoked the native pause path and confirmed that the queued image uploaded and the GPU pixels changed.
- The harness replaced files through ordinary saves and atomic rename while a native Cocos scene, sprites, and sprite batches remained alive. GPU readback confirmed pixel and transparency updates, repeated saves, invalid PNG preservation/repair, and a 4x4 to 8x4 resize. Texture objects, GL names, sampler settings, and a separately loaded quality image were checked.
- Native atlas tests covered pixel-only edits; PLIST-only rectangles, rotation, trim offsets and original sizes; paired PNG/PLIST resizing from 8x4 to 12x6; frame addition/removal; retained-frame blanking; alias additions/removals and a visible alias sprite retargeting between frames; truncated XML preservation and repair; and switching the PLIST to a second PNG while existing sprites and a uniform batch migrated. Full-image and atlas sprites were flipped before these edits to exercise internal rectangle refreshes.
- The runner rebuilt the production package with `ATR_RUNTIME_TESTS=OFF`. ZIP and metadata inspection passed, the packaged DLL is x64 (`0x8664`), and the runtime harness launch flag and fixture identifiers are absent from the DLL.
- Full source, build configuration, and test changes were reviewed; `git diff --check` passed. Performance review fixes included clearing in-flight upload state across native reloads, reconciling edits after re-enabling, repairing native format-3 alias omissions before using the pixel-only path, and using weak frame identities to recover safely from cache eviction. Earlier fixes for removed-frame lifetime, rotated atlas bounds, alias hook ordering, shared-image validation, and directory events remain covered.

## Startup measurements

The instrumented 1.2.0 build reproduced the user's stall in its first menu resource-discovery tick. Two baseline runs spent **183.309 ms** and **217.690 ms** in `discover()`, reparsing atlas XML and creating thousands of temporary frame objects. A diagnostic run that skipped discovery reduced the worst service tick to **0.204 ms** and the worst menu interval to **9.231 ms**. These control logs are retained in [startup-baseline.txt](startup-baseline.txt).

| Measurement | 1.2.0 baseline runs | Final 1.2.1 startup run |
| --- | ---: | ---: |
| Worst reload-service tick | 183.327 / 217.708 ms | 1.425 ms |
| Worst menu frame interval | 185.082 / 219.163 ms | 6.765 ms |

The final run sampled 900 frame intervals over the first five seconds: p50 **5.557 ms**, p95 **5.767 ms**, and p99 **5.951 ms**. It registered 8,350 frame entries across three inventory passes and applied one image upload plus two atlas commits. Native path/version bookkeeping totaled **2.713 ms**, with a **0.247 ms** maximum per call; native membership capture totaled **1.346 ms**, with a **0.533 ms** maximum. These measurements include native loads before the first menu update, verifying that the removed stall was not simply moved into the new capture callback.

These are isolated diagnostic runs rather than a controlled whole-game FPS benchmark. The before/after harnesses differ, and the final startup test also performs live edits and occasional GPU readback. They establish removal of the measured discovery stall; they do not measure startup work performed by other installed mods.

## Performance changes

Version 1.2.1 removes the synchronous startup inventory pass. The native atlas hooks capture frame membership from the dictionary Cocos has already parsed, preserving the original loaded membership if the file is edited before registration finishes. A worker reads fallback XML inventories and file versions without touching Cocos objects. Ownership registration and refresh use a 1 ms / 256-operation budget per tick; no temporary sprite frames are built just to discover an atlas. A reverse texture index avoids repeatedly scanning the entire texture cache for each atlas frame.

Edits remain queued until registration completes. First notifications reconcile image and worker-only atlas baselines that may already include an edit, and native reloads cancel stale worker generations. Missing/busy worker reads and temporarily unresolved texture ownership get bounded retries. XML fallback inventories are limited to 256 MiB; native capture retains the native loader's format support.

The half-second resource rediscovery pass has been removed. Cache changes and native reloads trigger inventory updates; ordinary file events identify the affected resources. Sprite cleanup visits at most 28 sprite records and four prior-texture records per tick. Reverse indexes limit atlas refreshes to the changed frame identities and requested frame/alias names.

PNG reads and WIC decoding run on a background worker. Requests and results are bounded, checked against file identity/size/write/change times, and discarded when a native reload invalidates them. Same-size pixel edits skip atlas parsing and sprite geometry updates when metadata is current. PLIST-only edits use the existing image. Directory events and a two-second background polling fallback share version checks to avoid duplicate uploads.

The optional defer setting defaults to off, preserving live updates during play. Enabling it queues edits until pause or exit. Parsing/validating an actual atlas edit, cache commits, and GPU uploads remain on the main/render thread, so applying a large edit can still cause a hitch. A PLIST switching to an uncached image also still uses the native image-loading path. The optimization removes the initial inventory stall, recurring idle work, and unnecessary work on ordinary saves.

## Delivery

Package: `dist/snix.auto_texture_reloader.geode`

SHA-256: `EA59CD905F37B46432E78CA555695608B9D6B3A34AEDF68C4794FA596F0C1A92`

The production package was also installed at:

`C:\Program Files (x86)\Steam\steamapps\common\Geometry Dash\geode\mods\snix.auto_texture_reloader.geode`

Build, distribution, and installed package SHA-256 hashes matched. The packaged DLL is AMD64 and excludes the runtime test harness. Launch the game again to load the newly installed mod.

Optimized builds produce a local PDB for future address attribution. The matching production package, DLL, and symbols are retained under `dist/symbols/1.2.1/`; the PDB is not included in the mod package. The previous 1.2.0 package and symbols and the 1.1.2 symbols are also retained.

## Garage PLIST crash investigation

The 20:19:28 UTC crash report identifies v1.1.1 at DLL RVA `0x2a0c9`. Disassembly and the corresponding object-file section map that instruction to `Registry::prepareBatchTexture`, specifically the inline `CCSpriteBatchNode::getTexture()` call. The dump contains a non-null batch pointer (`0xc40c850`) but a null texture-atlas field at batch offset `0x140`. Calling through that null atlas caused the read at address `0x10`. The dump does not include enough heap memory to establish whether the batch allocation itself had been freed.

The changed resource was a valid `ship_01-uhd.plist`; its first frame's offset changed from `{0,0}` to `{10,0}`. The user reported being in the icon kit/garage. Version 1.1.2 tracks batch lifetime with a non-retaining marker captured by the native batch setter, rejects expired or untracked batch associations during automatic refresh, and checks the texture atlas before calling batch methods. A temporary strong reference protects each validated batch during native sprite updates. PLIST refresh is also scoped to the affected texture instead of reapplying unrelated sprites throughout the game. Both native test suites were rebuilt and rerun after the final implementation changes.

## Resolution crash investigation

The real-game Windows events and dumps from 22:00:35 and 22:02:22 on 2026-10-03 report `0xc0000374` heap corruption in `ntdll.dll`. Both Geode logs end during resource preloading after a native texture reload. The mod's original use of Geode 5.x `WeakRef::swap(T*)` could retarget a shared controller without updating its pool key or retain relationship. The fix creates a fresh weak reference and releases the previous reference through its normal destructor.

The new isolated graphics test also reproduced a null sprite-frame crash while rebuilding the menu on the second quality/resolution transition. The mod now releases its old sprite/frame records and clears file/cache inventories before `GameManager::reloadAll`, suspends tracking and discovery during native loading, and resumes before the new menu is constructed. Filesystem events remain queued while loading. Both native suites passed on the final source. The registry's process lifetime and test fixture cleanup also avoid depending on cross-module static teardown ordering.

The real heap-corruption dumps contain matching mod address candidates, but they do not provide a symbolized trace proving the original corrupting instruction. The concrete reference-lifetime bug and the reproduced reload failure were corrected; validation of the user's full mod collection remains a separate compatibility boundary.

## Validation boundaries

The native runs used an isolated copy of the installed game with only this mod and Geode. They tested synthetic PNG/PLIST fixtures, a copied real ship atlas with a native garage present, sprites, batching, native resolution/quality transitions, full resource reloads, a five-second native level timing sample, and the defer setting through a native pause. They do not establish compatibility with the user's complete 48-mod collection or replace a manual playthrough. JPEG reloads, mipmapped textures, other pixel formats, atlas formats 0–2, and external texture-pack interactions were not separately exercised by the native harness.

Only the mod package was added to the active game installation. The user's Resources files and saves were not edited. Live PLIST instance refresh covers texture atlases; other PLIST dictionaries are invalidated for future loads, but running particle effects and animation-description managers are not rebuilt. Mixed or untracked sprite batches cannot migrate to incompatible texture identities and keep their existing state. Missing/deleted or invalid files retain the last valid loaded resource. Large atlas parsing/commits and GPU uploads can still cause a frame hitch; decoded images are limited to 256 MiB of RGBA pixels.
