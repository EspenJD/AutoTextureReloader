# Auto Texture Reloader

Save or replace a PNG or sprite-sheet PLIST inside Geometry Dash's `Resources` folder and existing sprites update automatically. Subfolders, resized PNGs, and repacked sprite sheets are supported. JPEG images also work.

PLIST atlas edits can move, rotate, trim, add, remove, and rename frames or aliases. Save both the PNG and its PLIST when repacking a sheet. Edit the quality variant currently used by the game (`-hd` or `-uhd`, where present). A missing, unfinished, or invalid file keeps its last valid version visible until it can be read again.

Other PLIST dictionaries are invalidated for future loads; already running particle effects and animation-description instances are not rebuilt. Fonts, audio, and shaders are outside this mod's scope.

Enabled by default. Image decoding runs in the background, and unchanged resources are not periodically rescanned on the game thread. Startup registration is spread across short updates to keep the menu responsive. PLIST-only edits avoid re-uploading unchanged images.

Enable **Defer changes while playing** to apply saved edits when you pause or leave a level. Live updates during play remain enabled by default; very large atlas edits or texture uploads can still briefly hitch the game.
