/**
 * @file dc_extras.hpp
 * @brief What the Dreamcast section of the settings menu switches: start-up fallbacks, rumble, the memory card's screen
 */
#pragma once

#ifdef __DREAMCAST__

namespace devilution {
namespace dc {

/**
 * Call once the settings have been loaded: applies the ones that take effect at start-up
 * (video-memory heap, page flipping, hardware report). Holding L+R+Start while the game starts
 * first puts the whole Dreamcast section back to its defaults, so a setting that spoils the
 * picture can always be undone.
 */
void ApplyStartupOptions();

/**
 * Call when the game to play (Diablo or Hellfire) has been settled at start-up: makes the
 * "Play Hellfire" setting show it, and switch it from then on.
 */
void SyncGameChoice();

/** For test scripts: sets the picture fit settings and switches the performance meter on. */
void TestSetPicture(int rows, int shift);

/** For test scripts: picture width and side position, the flicker filter, a short speed report. */
void TestSetPictureSide(int cols, int shift);
/** For test scripts: the Lighting by Video Chip setting. */
void TestSetChipLighting(bool on, bool smooth);
void TestSetFlickerFilter(int mode);
void TestSpeedReport();
/** For test scripts: the map key pressed this many times (map, transparent map, minimap, off). */
void TestCycleAutomap(int times);

/** A hit on the local hero: shakes the Jump Pack, harder for a larger share of his life. */
void RumbleForDamage(int damage, int maxLife);

/** Rumble effects the Jump Pack accepted since power-on (test scripts print it). */
extern unsigned RumblesSent;

/** Keeps the life and mana bars on the memory card's screen current. Call every frame. */
void UpdateVmuScreen();

} // namespace dc
} // namespace devilution

#endif
