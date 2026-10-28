# DevilutionX Dreamcast Ultimate

An unofficial Dreamcast version of DevilutionX that plays Diablo and Hellfire on the console:
drawn and lit by the video chip, its sound on the sound chip, local co-op for up to three
players, memory card saves, and (experimental, tested only in the Flycast emulator so far) LAN
and online play over the Broadband Adapter. Not made or supported by Blizzard Entertainment.
Credits: [disc_builder/CREDITS.md](disc_builder/CREDITS.md).

## Playing

No game data comes with this project. Download the disc builder kit from the releases page,
point it at your own Diablo (GOG or the original CD; Hellfire optional) and it makes the `.cdi`
disc image. See [disc_builder/README.txt](disc_builder/README.txt).

## Building from source

Built and tested with [DreamSDK](https://dreamsdk.org) on Windows (KallistiOS 2.2.2, GCC 13.2).
Keep the source in a short folder such as `C:\dcdev\diablo` (the build's own paths are long and
Windows stops at 260 characters). In the DreamSDK shell:

```sh
sh Packaging/dreamcast/build_ultimate.sh          # LINK=1 for the Broadband Adapter build
python build-dreamcast-ultimate/kit/build_disc.py --game "path/to/Diablo" --out devilutionx-dc.cdi
```

The script builds bzip2 and [GPF's SDL 1.2](https://github.com/GPF/SDL-1.2) (at the tested commit,
with this port's changes in `SDL-gpf-kos-2025-11.patch`) into its own folder, so a shared KOS
install is left alone; then the game; then the kit in `build-dreamcast-ultimate/kit/`.

`build.sh` is the Linux script from the original Dreamcast port. It has not been checked with
these changes yet.

## The disc

- Data session of an audio/data CD-R (MSINFO 0,11702), ISO 9660 with Joliet names.
- Blizzard's archives are unpacked and converted by DevilutionX's own tool
  (`unpack_and_minify_mpq`), so loading reads plain files; speech is lossless FLAC.
- Files sit in the order the game first loads them (`disc_builder/sort.txt`), and the game
  reads a file index (`dcindex.bin`) instead of the disc's directories (see
  `Source/platform/dreamcast/kos_fs_iso9660.c`).
