# DevilutionX Dreamcast Ultimate

<sub>A GamblinGames project · by Brian Gamblin</sub>

Diablo and Hellfire on the Sega Dreamcast. An unofficial, free Dreamcast edition of
[DevilutionX](https://github.com/diasurgical/devilutionX), made to feel at home on the console:

- drawn and lit by the Dreamcast's video chip (Smooth Lighting, coloured spell light)
- sound and music on the sound chip, speech streamed from the disc
- **local co-op for up to three players** on one console
- saves on the VMU / memory card
- **LAN and online play over the Broadband Adapter** (experimental, see below)

Not made, approved or supported by Blizzard Entertainment. No game data comes with this project:
you make the disc from your own copy of Diablo.

## Play it

1. Download the disc builder from the [latest release](../../releases/latest) and unzip it.
2. Run `DevilutionX DC Disc Builder.exe`, point it at your Diablo folder (GOG or the original CD;
   Hellfire is added when its archives are there) and press **Build**. About two minutes.
3. Burn the `.cdi` to an 80-minute CD-R at a slow speed (4x-8x), copy it to an optical drive
   emulator (GDEMU, MODE...), or open it in [Flycast](https://github.com/flyinghead/flycast).

Mac and Linux: run `build_disc.py` from the kit with Python 3 + numpy, with `flac` and
`unpack_and_minify_mpq` on the PATH (details in the kit's README.txt).

In the game, **Settings → Dreamcast** has the console's own options (picture size, frame pacing,
lighting, sound level, a speed meter). Press **Start on a second or third controller** in town or a
dungeon to join with another hero.

## Help test multiplayer

Multiplayer is the part that most needs players. Single player has been played on a real
Dreamcast; local co-op and network play have mostly run in the Flycast emulator so far, and
network play never on a real console with a Broadband Adapter. If you have extra controllers or
an adapter, you can help:

| Mode | How | Tested on |
|---|---|---|
| Local co-op | Start on controller 2 or 3 in town or a dungeon | Flycast (real-console reports wanted) |
| LAN | Multi Player → Ethernet: one console hosts, the other joins by its address | Flycast only |
| Online | Multi Player → Ethernet → *Set an online server*, then host or join with a four-letter game code | Flycast only |

Online play goes through a small relay server that anyone can run: see
[Packaging/dreamcast/relay](Packaging/dreamcast/relay/README.md).

Please [open an issue](../../issues/new) for anything you find. These help most:
- console or emulator (and which Broadband Adapter: HIT-0400 / HIT-0401 or the LAN adapter)
- which mode, how many players, which level
- what happened, and a photo of the screen if something looks wrong
- with the speed meter on (Settings → Dreamcast), a photo of its numbers

This is left to the community: I add things now and then, when I get to them, and the source is
open for anyone to fix, extend or take further.

## Build from source

See [Packaging/dreamcast/README.md](Packaging/dreamcast/README.md) (DreamSDK on Windows; one script
builds the game and the disc builder kit).

## Credits

Made by Brian Gamblin (GamblinGames) with Claude (Anthropic), on top of the DevilutionX Dreamcast
port by Panagiotis Georgiadis ([#8489](https://github.com/diasurgical/devilutionX/pull/8489)),
local co-op engine work by Yuri Pourre ([#8354](https://github.com/diasurgical/devilutionX/pull/8354)),
and [DevilutionX](https://github.com/diasurgical/devilutionX) by the diasurgical team. Full credits
and licenses: [CREDITS.md](Packaging/dreamcast/disc_builder/CREDITS.md). The source is under
DevilutionX's Sustainable Use License ([LICENSE.md](LICENSE.md)): free and non-commercial.

Diablo and Hellfire are trademarks of Blizzard Entertainment, Inc.
