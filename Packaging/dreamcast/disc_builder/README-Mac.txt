DEVILUTIONX DREAMCAST ULTIMATE - DISC BUILDER FOR MAC
=====================================================

DevilutionX Dreamcast Ultimate plays Diablo, and Hellfire if you have it, on the Sega Dreamcast.
This builder makes the disc image (.cdi) from your own copy of the game; the kit holds no game
data. It is unofficial and free, and not made or supported by Blizzard Entertainment.

For Macs with Apple Silicon (M1 and later), macOS 11 or newer.

WHAT YOU NEED
  - Diablo's data file DIABDAT.MPQ, from GOG or the original CD. GOG's installer is for
    Windows, so copy the file from a PC where the game is installed, or from the CD.
  - For Hellfire (optional): hellfire.mpq, hfmonk.mpq, hfmusic.mpq, hfvoice.mpq, in the same
    folder as DIABDAT.MPQ or in a "hellfire" folder inside it (GOG puts them there).
  - About 3 GB of free disk space while it works (it cleans up after itself).

OPENING THE APP THE FIRST TIME
  The app is not signed with an Apple developer certificate, so macOS stops it the first
  time. Either:
  - Double-click "DevilutionX DC Disc Builder". When macOS says it cannot be opened, press
    Done, open System Settings > Privacy & Security, scroll down to the message about the
    app and press "Open Anyway".
  - Or, in Terminal, clear the download mark from the unzipped folder and open it normally:
        xattr -dr com.apple.quarantine ~/Downloads/DevilutionX-DC-Ultimate-Builder-Mac

MAKING THE DISC
  Open the app, choose the folder that holds DIABDAT.MPQ, press Build. It takes a minute or
  two. macOS may ask whether the app may use the folders you chose: allow it.

  From Terminal, without the window:
      "DevilutionX DC Disc Builder.app/Contents/MacOS/DevilutionX DC Disc Builder" \
          --game /path/to/Diablo --out ~/Desktop/devilutionx-dc.cdi

PLAYING IT
  - Burn devilutionx-dc.cdi to an 80 minute CD-R at a slow speed (4x-8x), for a console that
    plays CD-Rs. The .cdi format needs a burning program that knows it.
  - Or copy it to an optical drive emulator (GDEMU, MODE and the like).
  - Or open it in the Flycast emulator.

  The README of the Windows kit and the project page describe the game's own options
  (Settings -> Dreamcast), local co-op, memory cards and network play:
  https://github.com/BrianBGamblin/devilutionx-dreamcast-ultimate

The full credits are in CREDITS.md; the licenses of the two tools inside the app (flac,
unpack_and_minify_mpq) are in the licenses folder. The builder itself is GPL 3.
  Problems and test reports: https://github.com/BrianBGamblin/devilutionx-dreamcast-ultimate/issues
