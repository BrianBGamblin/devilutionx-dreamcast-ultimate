DIABLO DREAMCAST ULTIMATE - DISC BUILDER
=========================================

Makes a Dreamcast disc image (.cdi) of Diablo, and Hellfire if you have it, from your own copy
of the game. This kit holds no game data. It is unofficial and free, and not made or
supported by Blizzard Entertainment.

WHAT YOU NEED
  - Diablo from GOG (or the original CD): the file DIABDAT.MPQ.
  - For Hellfire (optional): hellfire.mpq, hfmonk.mpq, hfmusic.mpq, hfvoice.mpq. GOG puts them
    in a "hellfire" folder inside the Diablo folder; the builder looks there and beside DIABDAT.MPQ.
  - About 3 GB of free disk space while it works (it cleans up after itself).

MAKING THE DISC
  Windows: double-click "Diablo DC Disc Builder.exe", check the folder (a GOG install is found
  by itself), press Build. It takes a few minutes.

  Any system with Python 3 and numpy (pip install numpy):
      python build_disc.py --game "path/to/Diablo" --out diablo-dc.cdi
  Mac and Linux also need these two programs on the PATH:
      flac                    (brew install flac / apt install flac)
      unpack_and_minify_mpq   (build it from https://github.com/diasurgical/devilutionx-asset-optimizer)

PLAYING IT
  - Burn diablo-dc.cdi to an 80 minute CD-R with DiscJuggler or ImgBurn, at a slow speed
    (4x-8x), for a console that plays CD-Rs.
  - Or copy it to an optical drive emulator (GDEMU, MODE and the like).
  - Or open it in the Flycast emulator.

  Settings -> Dreamcast in the game menu has the console's own options (picture size, frame
  pacing, video chip drawing, lighting, the speed meter). Press Start on a second or third
  controller in town or a dungeon to join with another hero (local co-op).

The full credits are in CREDITS.md. The source of the game and of this builder:
  (link to the public repository goes here)
