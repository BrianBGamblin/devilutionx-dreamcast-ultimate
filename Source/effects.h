/**
 * @file effects.h
 *
 * Interface of functions for loading and playing sounds.
 */
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include <expected.hpp>

#include "engine/sound.h"
#include "sound_effect_enums.h"

namespace devilution {

struct TSFX {
	uint8_t bFlags;
	std::string pszName;
	std::unique_ptr<TSnd> pSnd;
};

extern int sfxdelay;
extern SfxID sfxdnum;

bool effect_is_playing(SfxID nSFX);
void stream_stop();
void PlaySFX(SfxID psfx);
void PlaySfxLoc(SfxID psfx, Point position, bool randomizeByCategory = true);
void sound_stop();
void sound_update();
void effects_cleanup_sfx(bool fullUnload = true);
void sound_init();
#ifdef __DREAMCAST__
/**
 * Call on the main thread as a loading screen begins: notes the sound effects and spell
 * graphics in use, and writes the settings to the memory card when that list has grown
 * noticeably (a card write stops the game for seconds, so not for every new sound, and never
 * during play). Leaving a menu or the game saves it in any case.
 */
void DcWarmCheckpoint();
/** Where the records of the menu's two sounds are in memory, for the test rig's heap report (null: not loaded). */
void DcMenuSoundRecords(const void **move, const void **select);
/** Loads an effect (and the ones it alternates with) now, if spare video memory has room. */
void DcPreloadSfx(SfxID id);
/**
 * Leaving a level: waits for the sound being fetched in the background, throws away it and
 * everything else on its way, and has sounds load at once until DcResumeBackgroundSounds. A
 * sound that arrived while the level was unloaded and the next one loaded sat in the middle
 * of the heap just then, and Hellfire found no room for the town's tile set (one run in a few).
 */
void DcPauseBackgroundSounds();
/** The new level is in memory. */
void DcResumeBackgroundSounds();
/** Sounds fetched in the background so far, and how many of them came too late to be played; the most its thread has used of its stack. */
void DcBackgroundSoundStats(unsigned *loads, unsigned *late, unsigned *stackPeak);
/**
 * Effects since start-up, for the meter: asked for, started at once, not started because the same
 * one was still playing (as in the original), sent to be loaded, and loaded too late to play.
 */
void DcSfxCounts(unsigned *asked, unsigned *started, unsigned *busy, unsigned *loads, unsigned *late);
/** How many of the effects meant to be loaded all the time are not. */
unsigned DcAlwaysLoadedMissing();
#endif
void ui_sound_init();
void effects_play_sound(SfxID);
int GetSFXLength(SfxID nSFX);

tl::expected<HeroSpeech, std::string> ParseHeroSpeech(std::string_view value);
tl::expected<SfxID, std::string> ParseSfxId(std::string_view value);

} // namespace devilution
