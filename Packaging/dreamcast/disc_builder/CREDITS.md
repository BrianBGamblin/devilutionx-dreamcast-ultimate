# Credits

DevilutionX Dreamcast Ultimate is an unofficial, free, fan-made Dreamcast version of DevilutionX
that plays Diablo and Hellfire. It is not made, approved or supported by Blizzard Entertainment. Diablo and Hellfire are
trademarks of Blizzard Entertainment, Inc.; Hellfire was made by Synergistic Software for
Sierra. No game data comes with this project: the disc builder reads it from your own copy.

## This port

Made by **Brian Gamblin** (GamblinGames, creator of My Mysterious Creature) with **Claude**
(Anthropic): the Dreamcast Ultimate work on top of the ports below (video chip drawing and lighting, sound on the sound chip, local co-op for three,
  memory card saves, disc layout and loading, Broadband Adapter play and the relay (experimental),
  this builder).

## Built on

- **DevilutionX** by the diasurgical team and its contributors:
  https://github.com/diasurgical/devilutionX (Sustainable Use License, see LICENSE.md in the source).
- **The Dreamcast port of DevilutionX** by **Panagiotis Georgiadis**
  (diasurgical/devilutionX pull request #8489): the platform support this work starts from.
- **The earlier Dreamcast port** by **Azi Hassan** (diasurgical/devilutionX pull request #7453),
  studied as a reference.
- **Local co-op engine changes** by **Yuri Pourre** (diasurgical/devilutionX pull request #8354):
  about 600 lines of its engine changes are in the co-op mode here; the pads, camera and screen
  parts were written fresh for the Dreamcast. The co-op panels along the bottom of the screen
  (1.4) follow his design (diasurgical/DevilutionX issue #1237), shown at two thirds.
- **KallistiOS** (KOS), the Dreamcast development kit: https://github.com/KallistiOS/KallistiOS.
  Its ISO 9660 file system (Rock Ridge by Andrew Kieschnick, Joliet by Bero), Broadband Adapter
  driver and TCP code are carried here with changes, under the KOS license.
- **SDL 1.2 for the Dreamcast** by **GPF**: https://github.com/GPF/SDL-1.2 (LGPL 2.1).
- **libsmackerdec** (the video player, LGPL 2.1), via diasurgical:
  https://github.com/diasurgical/libsmackerdec.
- The other libraries DevilutionX uses (Lua, fmt, zlib, bzip2, libpng, SDL_audiolib and more),
  each under its own license in the source's `3rdParty` folder.

## The disc builder

- **unpack_and_minify_mpq**, DevilutionX's official data tool (public domain):
  https://github.com/diasurgical/devilutionx-asset-optimizer.
- **FLAC** by Xiph.Org: https://xiph.org/flac/ (command-line tool GPL 2, libFLAC BSD; their
  licenses are in `tools/`; source at https://github.com/xiph/flac).
- The `.cdi` writer follows **cdi4dc** from **img4dc** by **SiZiOUS** (GPL 3):
  https://github.com/sizious/img4dc. The builder itself is GPL 3 (LICENSE-GPL-3.0.txt).
- Disc sector error correction follows the CD-ROM standard (ECMA-130).

## Testing

- **Flycast**, the Dreamcast emulator (GPL 2): https://github.com/flyinghead/flycast.
