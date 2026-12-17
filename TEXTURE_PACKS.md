# Texture packs

A texture pack is a folder of PNGs that are drawn in place of the game's own textures. Each picture is matched to a
texture by a hash of that texture's contents, so a pack works in every level and cutscene that uses the texture, and
the game's files are never touched. Texture packs need the Vulkan renderer. D3D11 and OpenGL ignore them.

## Installing a pack

Put the pack's pictures in the `textures` folder:

| Platform | Folder |
| --- | --- |
| Linux | `$XDG_CONFIG_HOME/LiveAndRecompiled/textures` (by default `~/.config/LiveAndRecompiled/textures`) |
| Windows | `%APPDATA%\LiveAndRecompiled\textures` |
| Portable (`portable.txt` beside the executable) | `textures` beside the executable |

The menu shows the exact path in the Mods tab, under **Installing → Texture pack**, and **Open folder** opens it, creating the folder if it
doesn't exist yet. The pictures can be split into any folders under `textures`, nested as deep as you like. The folder
is read once, when the renderer starts, so pictures you add or remove take effect at the next launch. Replacing a
picture you've already added also takes effect at the next launch.

In the Mods tab's **Texture pack** section, the menu shows how many pictures were found, and **Enabled** switches between the pack
and the game's own textures while you play. Without a pack, it says that none is installed.

## How a picture is named

The game looks up each texture by its **key**: 16 hex digits made from the texture's format, its size and its first
mip level's bytes. A picture is found in one of two ways:

1. **By key:** `<key>.png`, for example `3f9a0c1e8b7d2a64.png`, anywhere under `textures`. Upper or lower case
   both work.
2. **By name, through an `index.tsv`:** a texture dump (see below) writes an `index.tsv` that gives each texture's
   name together with its keys. A name is the texture's path in the game's data, so it has one or more folders,
   such as `Avatars/BloodPaw` or `globaleffects/sights/SNIPER_SURROUND_OLD_WAR`. A picture at that path, relative to
   the folder the `index.tsv` is in, is used for those keys:
   `globaleffects/sights/SNIPER_SURROUND_OLD_WAR.png`. An animated texture has one key per frame. Its first frame is
   `<name>.png` and the others are `<name>.1.png`, `<name>.2.png` and so on.

Because of the index, an upscaled copy of a dump works as it is. You don't need to rename anything to keys. If two
files give the same key, for example an upscaled copy and the dump it was made from, the wider picture is used. The
log counts such keys.

## Picture size

A picture must be its texture's size, or that size times a power of two (2x, 4x, 8x or 16x), with the same factor
across and down. A 64×32 texture takes a 64×32, 128×64, 256×128 picture and so on. A picture of any other size is
skipped, and the log names it (`texture pack: <file> is WxH, not a power of two times the texture's WxH`). A 1x picture
is a retouch at the original resolution.

Only some textures are looked up: flat 2D textures between 16 and 1024 pixels on each side, in a colour format. Linear
(unswizzled) textures, cube maps, volume textures, depth textures and the refraction effects' offset maps keep the
game's own pictures.

## How a picture is drawn

- **Alpha:** a picture whose pixels are all fully opaque is compressed to BC1. Any other picture is compressed to BC3
  and keeps its alpha. The game often uses alpha as a mask rather than as coverage, so colour under fully transparent
  pixels is kept. Leave it as it is in the dump rather than painting it black.
- **Mip levels:** the smaller levels are made from the picture by averaging each channel separately. A 4x picture
  gets two levels above the game's level 0, then as many as the game's texture has under it.
- **Loading:** a texture shows the game's own picture until the pack's picture is ready. The PNG is decoded and
  compressed on worker threads the first time the texture is drawn, so a large pack doesn't slow the launch. Ready
  pictures stay in memory up to 384 MB beyond those in use.
- **Cache:** each prepared picture is saved as `texture_pack/<key>.bin` in the cache directory
  (`~/.cache/LiveAndRecompiled` on Linux, `%LOCALAPPDATA%\LiveAndRecompiled` on Windows). It is made again
  whenever the PNG's size or modification time changes. You can delete the cache at any time.
- **Redrawn HUD:** with **Redrawn HUD** on, its vector art replaces the HUD pictures it covers ahead of a pack.

## Making a pack

`tools/extract/dump_textures.py` dumps the game's textures as PNGs, with an `index.tsv` of their names and keys. It reads the
extracted game data in `assets/dvddata/aid` in a source checkout and needs Python 3 with Pillow:

```sh
python3 tools/extract/dump_textures.py dump            # every texture
python3 tools/extract/dump_textures.py dump hud        # only the HUD's flat art
python3 tools/extract/dump_textures.py dump conker     # only names containing "conker"
```

Named textures go to `dump/<name>.png`, in the folders their names give, so `Avatars/BloodPaw` is written as
`dump/Avatars/BloodPaw.png`. Some names are up to five folders deep. Textures without a name, which covers most level and model textures, go to
`dump/unnamed/<package>/<key>.png`, each written once across packages. Those are already named by key.

To make a pack:

1. Dump the textures.
2. Edit or upscale the pictures you want to change, keeping each file's name, its folder and its size factor.
   Delete the ones you leave alone, but keep `index.tsv` at the top of the dump: the named pictures' paths are
   relative to it.
3. Copy the folder into `textures` and start the game.

Check the log after a launch. `Texture pack: N pictures in <folder>` gives the count found, and any picture that
didn't load is logged with the reason.
