# 1.3.4

- New icon for the mod

# 1.3.3

- Added an icon for the mod

# 1.3.2

- Large images are on screen sooner after saving: about 60 instead of 80 ms for a 4096x4096 sheet
- Exporting many images and PLISTs at once shows each pair as soon as both files are saved
- Edits take less of the game's time when tens of thousands of sprites are loaded
- Fixed a short freeze when another mod replaced a sheet which thousands of sprites were using
- Fixed an image which is saved again and again holding up all other edits
- Fixed some memory never being given back after editing a large image or leaving a large level

# 1.3.1

- Works together with Texture Loader and other mods which load sprite sheets or textures in their own way
- Works when the path of the game contains letters like å or é, leads through a link, or is synchronized by OneDrive
- Fixed the older of two quick saves sometimes staying on screen
- Fixed a new image being shown with the old layout while its PLIST was still being written, or was damaged
- Fixed robots, spiders, particles and glowing sprites sometimes keeping their old layout or changing their colors
- Fixed sprites sometimes getting the image of another sheet after a frame with the same name had been removed
- Fixed edits being given up if they had been waiting for more than eight seconds, for example during a level
- Damaged images, and images of another type than their name says, are no longer applied, because the game cannot load them
- PLIST files which name an image on another computer can no longer make Windows connect to it

# 1.3.0

- Works with Geometry Dash 2.2091 and Geode 6.1.0
- Saved edits are on screen about 50 to 80 ms later instead of half a second
- Edits hardly make the game stutter: changing one offset in a large sheet takes 0.03 ms of the game's time instead of 76 ms
- Images and PLISTs which belong together are applied together, in whichever order they are saved
- Fixed edits being lost when they were made to a sheet the game had loaded and unloaded again
- Fixed released sprites and unloaded sheets staying in memory
- Fixed edits being blocked when two sheets contain a frame with the same name
- Fixed editors sometimes failing to save because the mod was reading the file
