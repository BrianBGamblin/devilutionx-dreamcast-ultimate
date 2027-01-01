# DevilutionX Dreamcast Ultimate

<sub>A GamblinGames project · by Brian Gamblin</sub>

Diablo and Hellfire on the Sega Dreamcast. An unofficial, free Dreamcast edition of
[DevilutionX](https://github.com/diasurgical/devilutionX), made to feel at home on the console:

- drawn and lit by the Dreamcast's video chip (Smooth Lighting, coloured spell light)
- sound and music on the sound chip, speech streamed from the disc
- **local co-op for up to three players** on one console, each with a panel of their own
  (Yuri Pourre's design)
- saves on the VMU / memory card
- **LAN and online play over the Broadband Adapter** (experimental, see below)

Not made, approved or supported by Blizzard Entertainment. No game data comes with this project:
you make the disc from your own copy of Diablo.

<p align="center">
  <img src="Packaging/dreamcast/screenshots/4-hive-spells.jpg" width="49%" alt="Three heroes casting spells in Hellfire's hive">
  <img src="Packaging/dreamcast/screenshots/5-lava-crypt.jpg" width="49%" alt="A crowd of undead in Hellfire's crypt">
  <img src="Packaging/dreamcast/screenshots/2-three-heroes-in-town.jpg" width="49%" alt="Three heroes together in Tristram">
  <img src="Packaging/dreamcast/screenshots/1-coop-join.jpg" width="49%" alt="A second player picking a hero to join">
</p>
<p align="center">
  <img src="Packaging/dreamcast/screenshots/7-yuri-panels.jpg" width="70%" alt="Three heroes in town, each with a small panel of their own along the bottom">
</p>
<p align="center"><sub>Local co-op in the Flycast emulator; the panels along the bottom came in 1.4. Below: the Dreamcast
settings page on a real console and a Sony PVM.</sub></p>
<p align="center">
  <img src="Packaging/dreamcast/screenshots/0-real-dreamcast-pvm.jpg" width="40%" alt="The Dreamcast settings page on a real Dreamcast, shown on a Sony PVM monitor">
</p>

## Play it

1. Download the disc builder from the [latest release](../../releases/latest) and unzip it.
2. Run `DevilutionX DC Disc Builder.exe`, point it at your Diablo folder (GOG or the original CD;
   Hellfire is added when its archives are there) and press **Build**. About two minutes.
3. Burn the `.cdi` to an 80-minute CD-R at a slow speed (4x-8x), copy it to an optical drive
   emulator (GDEMU, MODE...), or open it in [Flycast](https://github.com/flyinghead/flycast).

Mac and Linux: run `build_disc.py` from the kit with Python 3 + numpy, with `flac` and
`unpack_and_minify_mpq` on the PATH (details in the kit's README.txt).

In the game, **Settings → Dreamcast** has the console's own options (picture size, frame pacing,
lighting, sound level, mouse speed, a speed meter). Press **Start on a second or third controller** in town or a
dungeon to join with another hero.

A hero can be played with a **Dreamcast keyboard and mouse** instead of a controller: with a
controller plugged in as well, press **F2** on the keyboard in town or a dungeon, pick the hero with
left and right and press Enter. That hero has a pointer of its own: the left button walks, attacks,
picks up and opens, the right button casts the readied spell, 1 to 8 use the belt, F5 to F8 pick a
quick spell. Any other key (I, C, B, S, Tab, Esc...) takes the main panel for that hero and does
what the key does; Start on a controller takes the panel back.

In co-op a fallen hero stays on the level where they fell, and the party can go on without them. To
bring them back, someone has to return to that level and use **Resurrect** (Adria sells the
scrolls); the fallen hero's panel names the level. If the whole party falls, *Restart in Town*
brings everyone back with 1 life, and what each hero was wearing stays on the floor where they fell,
to be fetched (the inventory, belt and gold are kept). To take part of a gold pile, press **Y** on it in the inventory and set the amount with the
d-pad (up and down by 1, left and right by 100; hold to repeat), then **B** or **Y** to take it,
**A** to cancel.

## Also from us: more games for the Dreamcast

If you like this one, have a look at **Resident Evil 1: Ultimate Dreamcast Edition**: the 1996 game
on a real Dreamcast, with lamps that flicker, storms outside the windows, and a new scenario, The
Lost Brothers. Sharper pictures, Director's Cut content and the Saturn version's Battle Game (with
the Director's Cut disc, for now) are optional extras. It is free too, and you make the disc from your own copy of the game. It is built
with a script, so it takes a little more setup than this one; the page has the steps.

**[github.com/BrianBGamblin/resident-evil-1-ultimate-dreamcast-edition](https://github.com/BrianBGamblin/resident-evil-1-ultimate-dreamcast-edition)**

And **Golden Axe: The Revenge of Death Adder - Dreamcast Edition**: Sega's 1992 arcade game running
natively on the Dreamcast, for up to four players. It is free, and one double-click builds the disc
on your Windows PC from your own arcade ROM set.

**[github.com/BrianBGamblin/golden-axe-revenge-of-death-adder-dreamcast](https://github.com/BrianBGamblin/golden-axe-revenge-of-death-adder-dreamcast)**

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

## How it uses the Dreamcast

- **Video chip (PowerVR2):** the dungeon is drawn by the video chip instead of the CPU. That is
  what makes Smooth Lighting and coloured light from fire, lightning and holy spells possible,
  which the PC original never had.
- **Sound chip (AICA):** sound effects and music play on the Dreamcast's own sound processor.
  Speech is stored as lossless FLAC and streamed from the disc while you play, so it never has
  to fit in memory.
- **Memory:** the game is fitted into the console's 16 MB. Recoloured monsters share one set of
  sprites, and frames go straight to video memory through the CPU's store queues.
- **VMU:** saves and settings go to the memory card, compressed so a whole game fits. A full
  game takes most of one card (up to about 170 of its 200 blocks), so a card kept just for this
  game is best. With more than one card plugged in, **Settings > Dreamcast > Memory Card** picks
  the one to use; the game remembers it, in whichever slot the card is.
- **Restored:** the intro videos, the stash and the extra Hellfire content that earlier ports
  left out.

## How it was made

Built over about six weeks, starting from Panagiotis Georgiadis's DevilutionX Dreamcast port.
Most of the work was tested in Flycast using scripted play sessions, with checks for crashes
that only happen on real hardware. Each milestone was then burned to CD-R and played on a real
Dreamcast and a Sony PVM.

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
