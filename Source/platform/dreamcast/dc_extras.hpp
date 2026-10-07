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

/** A hit on the local hero: shakes the Jump Pack, harder for a larger share of his life. */
void RumbleForDamage(int damage, int maxLife);

/** Rumble effects the Jump Pack accepted since power-on (test scripts print it). */
extern unsigned RumblesSent;

/** Keeps the life and mana bars on the memory card's screen current. Call every frame. */
void UpdateVmuScreen();

} // namespace dc
} // namespace devilution

#endif
