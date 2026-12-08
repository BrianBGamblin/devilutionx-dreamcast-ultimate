/**
 * @file dc_input_script.hpp
 * @brief Timed input script for unattended test runs
 *
 * If the disc has /cd/input.txt, its lines are replayed as input events:
 *   <ms> k <SDLKey>     key tap
 *   <ms> j <button>     controller button tap (SDL_DC_button numbers)
 *   <ms> h <hat value>  d-pad tap (SDL_HAT_* bits)
 *   <ms> P <mask> [hold] hold real pad buttons (KOS CONT_ bits: C 1, B 2, A 4, START 8, UP 16,
 *                       DOWN 32, LEFT 64, RIGHT 128, Y 512, X 1024); goes through the pad driver,
 *                       unlike j and h
 *   <ms> T <n> [hold]   hold the left (0) or right (1) trigger, or push the stick right (2),
 *                       left (3), down (4), up (5)
 *   <ms> c <x> <y>      left mouse click at screen position (walks the hero there)
 *   <ms> r <x> <y>      right mouse click at screen position (casts the readied spell there)
 *   <ms> l <level>      go to dungeon level <level> (the call the stairs make)
 *   <ms> g <count>      spawn <count> monsters of the level's types on the tiles nearest the hero
 *   <ms> x 0            kill the monsters within 12 tiles of the hero; `x 1` kills the whole level
 *   <ms> f <duration>   print the average frame rate over the next <duration> ms
 *   <ms> v <id>         play sound effect <id> (row of effects.tsv, first row 0), or report that
 *                       it is still playing
 *   <ms> z 0            fail an internal check on purpose (shows the on-screen error report)
 *   <ms> b <blocks>     pretend the memory card has at most <blocks> blocks available (-1: no limit)
 *   <ms> i 0            give the hero 30000 life (so he survives a benchmark crowd); `i 1` to
 *                       `i 4`: every hero on this console gets that life, mana to match and one
 *                       of the large spells on the spell button (a different set for each number)
 *   <ms> V 0            the whole level's map counts as seen (the map at its most expensive);
 *                       `V 1`: check every remembered map against one worked out afresh (MAPCHECK)
 *   <ms> E <KB>         take main memory until only <KB> are spare (to test running out); `E 0`
 *                       gives it back
 *   <ms> m 0            print heap usage; `m 1` also prints the allocation table of a
 *                       DC_MEMTRACK build (tools/memtrack.py names the call sites); `m 2` also
 *                       finds the largest block one request can get (MEMPIECE; KOS prints
 *                       "Out of memory" for every size tried that does not fit)
 *   <ms> t 0            print every thread with its program counter
 *   <ms> a 1 / a 0      start the disc access log / print it (tools/cdlog.py summarises it)
 *   <ms> p <duration>   sample every thread each 10 ms for <duration> ms, then print the samples
 *                       (tools/profile.py turns them into a per-function breakdown)
 * "0 p <duration>" and "0 a 1" start at power-on, before the game initialises (boot profiling).
 * "0 n <mask>" turns hardware tricks off as holding X/Y at start-up does (dc_init.hpp):
 * 1 = no heap in video memory, 2 = no page flipping, 4 = show the hardware report for 6 s,
 * 8 = turn the Hand Pointer setting on, 16 = turn the Steady 30 FPS setting on.
 * 128 = Zoom on, 256 = flicker filter on a VGA display too, 512 = report the video-memory test
 * as failed (the fallback path). 2097152 = the game in Spanish.
 *   <ms> G <cols> <100+shift>  picture width and side position (as F does for height)
 *   <ms> K <mode>       flicker filter 0 off, 1 panel and menus, 2 everything
 *   <ms> R 0            a 6-second speed report, shown for 3 seconds
 * "0 y 1" plays the intro videos at start-up; scripted runs skip them otherwise.
 * "0 s <seed>" fixes the game seed, so every run generates the same dungeon levels (benchmarks).
 * k, j and h take an optional fourth number: how long to hold, in ms (default 120).
 * Times are milliseconds from the first event poll. Without the file this does nothing.
 */
#pragma once

#ifdef __DREAMCAST__

#include <cstdint>

namespace devilution {
namespace dc {

void PumpInputScript();
/**
 * The last stall in play (the game away from its loop for over a second) in the last minute: its
 * length, how long ago, and where the game's thread stood a second in (6 code addresses, 0 for
 * none), and what it waited for in words. Shown over the view; false: none.
 */
bool LastStall(uint32_t &ms, uint32_t &agoMs, const uint32_t *&at, const char *&wait);
/** A name for a lock or the like, shown when the game's thread is found waiting on it in a stall. */
void NameWaitObject(const void *obj, const char *name);
/** Test runs: the hero was placed at another spot (script `i -2..`). */
void TestNextSpot();
/** Test runs, once a spot was set: the spot's number and the last `X` code, stamped in the frame's top right corner for screenshots (tools/spot_ab.py). */
bool TestMarks(int &spot, int &parts);
/** Whether a game is being played and no level is loading (its progress screen); defined in interfac.cpp. */
bool TestInPlay();

/** Test hook for the `l` script command; defined in interfac.cpp, next to the loading code. */
void TestGotoLevel(int level);
/** Test hooks for the `g` and `x` script commands; defined in interfac.cpp. */
void TestSpawnMonsters(int count);
void TestKillMonsters(bool wholeLevel);
void TestToughHero(int spellSet = 0);
/** Test hook (automap.cpp): the whole level counts as seen, so the map is as full as it gets. */
void TestRevealMap(int mode);
bool TestPlaySfx(int id);
/** Whether the intro videos play at start-up; defined in diablo.cpp. */
void TestSetShowIntro(bool show);

/** Game seed from the script's `0 s <seed>` line, or 0 for a random game. */
uint32_t TestGameSeed();

/** Address from the script's `0 J <address>` line that "Join by address" starts from, or "". */
const char *TestLinkHost();

/** Relay server from the script's `0 Y <host:port>` line (online games), or "". */
const char *TestRelay();

/** Whether the disc has a test script (a test run, not a player's disc). */
bool TestScriptOnDisc();

/**
 * Buttons and stick a test script is holding on controller `pad` (1 or 2), OR-ed into the
 * arguments. Returns whether the script uses that controller at all.
 */
bool TestPadState(int pad, uint32_t &buttons, int &stickX, int &stickY, bool &leftTrigger, bool &rightTrigger);

/** Starts the hang watchdog when the disc carries an input script. Call once at startup. */
void StartHangWatchdog();

} // namespace dc
} // namespace devilution

#endif
