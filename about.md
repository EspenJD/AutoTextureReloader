# Auto Texture Reloader

Save or replace a PNG or sprite-sheet PLIST inside Geometry Dash's `Resources` folder, and the sprites on screen update within a tenth of a second. Subfolders, resized images, and repacked sprite sheets are supported. JPEG images also work.

PLIST edits can move, rotate, trim, add, remove, and rename frames or aliases. Save both the PNG and its PLIST when repacking a sheet. Edit the quality variant currently used by the game (`-hd` or `-uhd`, where present). A missing, unfinished, or invalid file keeps its last valid version visible.

Other PLIST files are read again when the game next loads them; running particle effects and animations are not rebuilt. Fonts, audio, and shaders are not handled.

Reading, decoding, and comparing files happens in the background, and only what changed is updated.

Enable **Defer changes while playing** to apply saved edits when you pause or leave a level instead of during an attempt.

## Licenses

Auto Texture Reloader is available under the MIT license, and its [source code](https://github.com/EspenJD/AutoTextureReloader) is on GitHub.

It includes libdeflate:

> Copyright 2016 Eric Biggers
> Copyright 2024 Google LLC
>
> Permission is hereby granted, free of charge, to any person
> obtaining a copy of this software and associated documentation files
> (the "Software"), to deal in the Software without restriction,
> including without limitation the rights to use, copy, modify, merge,
> publish, distribute, sublicense, and/or sell copies of the Software,
> and to permit persons to whom the Software is furnished to do so,
> subject to the following conditions:
>
> The above copyright notice and this permission notice shall be
> included in all copies or substantial portions of the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
> EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
> MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
> NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
> BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
> ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
> CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
> SOFTWARE.
