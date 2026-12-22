# 1.3.0

- Works with Geometry Dash 2.2091 and Geode 6.1.0
- Saved edits are on screen about 50 to 80 ms later instead of half a second
- Edits hardly make the game stutter: changing one offset in a large sheet takes 0.03 ms of the game's time instead of 76 ms
- Images and PLISTs which belong together are applied together, in whichever order they are saved
- Fixed edits being lost when they were made to a sheet the game had loaded and unloaded again
- Fixed released sprites and unloaded sheets staying in memory
- Fixed edits being blocked when two sheets contain a frame with the same name
- Fixed editors sometimes failing to save because the mod was reading the file
