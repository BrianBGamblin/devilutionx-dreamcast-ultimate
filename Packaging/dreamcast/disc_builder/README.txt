DEVILUTIONX DREAMCAST ULTIMATE - DISC BUILDER
==============================================

DevilutionX Dreamcast Ultimate plays Diablo, and Hellfire if you have it, on the Sega Dreamcast.
This builder makes the disc image (.cdi) from your own copy of the game; the kit holds no game
data. It is unofficial and free, and not made or supported by Blizzard Entertainment.

WHAT YOU NEED
  - Diablo from GOG (or the original CD): the file DIABDAT.MPQ.
  - For Hellfire (optional): hellfire.mpq, hfmonk.mpq, hfmusic.mpq, hfvoice.mpq. GOG puts them
    in a "hellfire" folder inside the Diablo folder; the builder looks there and beside DIABDAT.MPQ.
  - About 3 GB of free disk space while it works (it cleans up after itself).

MAKING THE DISC
  Windows: double-click "DevilutionX DC Disc Builder.exe", check the folder (a GOG install is
  found by itself), press Build. It takes about a minute.

  Any system with Python 3 and numpy (pip install numpy):
      python build_disc.py --game "path/to/Diablo" --out devilutionx-dc.cdi
  Mac and Linux also need these two programs on the PATH:
      flac                    (brew install flac / apt install flac)
      unpack_and_minify_mpq   (build it from https://github.com/diasurgical/devilutionx-asset-optimizer)

PLAYING IT
  - Burn devilutionx-dc.cdi to an 80 minute CD-R with DiscJuggler or ImgBurn, at a slow speed
    (4x-8x), for a console that plays CD-Rs.
  - Or copy it to an optical drive emulator (GDEMU, MODE and the like).
  - Or open it in the Flycast emulator.

  Settings -> Dreamcast in the game menu has the console's own options (picture size, frame
  pacing, video chip drawing, lighting, the speed meter). Press Start on a second or third
  controller in town or a dungeon to join with another hero (local co-op).

ONLINE AND NETWORK PLAY (EXPERIMENTAL)
  With a Broadband Adapter the game can host or join games over a home network, and online
  through a relay server with a four-letter game code (Multi Player, Ethernet, "Set an online
  server"; anyone can run a relay, see relay/README.md in the source). This has only been
  tested in the Flycast emulator so far, not on a real console with the adapter. If you
  have one, please try it and report what happens (link below): multiplayer needs players.

The full credits are in CREDITS.md. The source of the game and of this builder:
  https://github.com/BrianBGamblin/devilutionx-dreamcast-ultimate
  Problems and test reports: https://github.com/BrianBGamblin/devilutionx-dreamcast-ultimate/issues
