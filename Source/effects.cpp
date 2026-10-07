/**
 * @file effects.cpp
 *
 * Implementation of functions for loading and playing sounds.
 */
#include "effects.h"

#include <array>
#include <cstdint>
#include <string_view>

#include <expected.hpp>
#include <magic_enum/magic_enum.hpp>
#ifdef USE_SDL3
#include <SDL3/SDL_timer.h>
#else
#include <SDL.h>
#endif

#include "data/file.hpp"
#include "data/iterators.hpp"
#include "data/record_reader.hpp"
#include "engine/random.hpp"
#include "engine/sound.h"
#ifdef __DREAMCAST__
#include "platform/dreamcast/dc_vram_heap.hpp"
#endif
#include "engine/sound_defs.hpp"
#include "engine/sound_position.hpp"
#include "game_mode.hpp"
#include "options.h"
#include "player.h"
#include "utils/is_of.hpp"

namespace devilution {

int sfxdelay;
SfxID sfxdnum = SfxID::None;

namespace {

#ifndef DISABLE_STREAMING_SOUNDS
constexpr bool AllowStreaming = true;
#else
constexpr bool AllowStreaming = false;
#endif

/** Specifies the sound file and the playback state of the current sound effect. */
TSFX *sgpStreamSFX = nullptr;

/** List of all sounds, except monsters and music */
std::vector<TSFX> sgSFX;

#ifdef __DREAMCAST__
// Dreamcast keeps a working set of effects loaded instead of every effect of the hero's class
// (3.7 MB): a sound is read from the disc the first time it is needed, played, and kept until it
// is among the least recently used. Nothing is skipped for having loaded late.
/** Loaded short effects; beyond this the least recently used go. About 20 KB each. */
constexpr int DreamcastMaxLoadedEffects = 64;
/** How many of them survive a level change, when the new level's graphics need the room. */
constexpr int DreamcastEffectsKeptOverLevelChange = 24;
/** Loaded speech files besides the one about to play. They are large and seldom repeated. */
constexpr int DreamcastMaxLoadedSpeech = 1;
/** A file that failed to load is not tried again for this long. */
constexpr uint32_t DreamcastMissingLoadRetryMs = 2000;

std::array<uint32_t, static_cast<size_t>(SfxID::LAST) + 1> SfxLoadRetryAfterMs {};
std::array<uint32_t, static_cast<size_t>(SfxID::LAST) + 1> SfxLastUsedMs {};

size_t GetSfxIndex(const TSFX *sfx)
{
	return static_cast<size_t>(sfx - sgSFX.data());
}

void MarkSfxUsed(const TSFX *sfx)
{
	const size_t index = GetSfxIndex(sfx);
	if (index < SfxLastUsedMs.size())
		SfxLastUsedMs[index] = SDL_GetTicks();
}

/**
 * Unloads the least recently used sounds that are not playing until at most `keep` of the kind
 * (speech, or short effects) are loaded. `exclude` is never unloaded.
 */
void EvictLeastRecentlyUsedSounds(const TSFX *exclude, bool speech, int keep)
{
	for (;;) {
		int loaded = 0;
		TSFX *oldest = nullptr;
		uint32_t oldestUse = 0;
		for (TSFX &sfx : sgSFX) {
			if (sfx.pSnd == nullptr || ((sfx.bFlags & sfx_STREAM) != 0) != speech)
				continue;
			loaded++;
			if (&sfx == exclude || sfx.pSnd->isPlaying())
				continue;
			const uint32_t lastUse = SfxLastUsedMs[GetSfxIndex(&sfx)];
			if (oldest == nullptr || lastUse < oldestUse) {
				oldest = &sfx;
				oldestUse = lastUse;
			}
		}
		if (loaded <= keep || oldest == nullptr)
			return;
		oldest->pSnd = nullptr;
	}
}

/** Loads the sound if it is not loaded. False if the file is missing or there is no memory. */
bool LoadSfxForPlayback(TSFX *sfx, bool stream)
{
	MarkSfxUsed(sfx);
	if (sfx->pSnd != nullptr)
		return true;
	const size_t index = GetSfxIndex(sfx);
	if (index < SfxLoadRetryAfterMs.size() && SDL_GetTicks() < SfxLoadRetryAfterMs[index])
		return false;
	const bool speech = (sfx->bFlags & sfx_STREAM) != 0;
	EvictLeastRecentlyUsedSounds(sfx, speech, speech ? DreamcastMaxLoadedSpeech : DreamcastMaxLoadedEffects - 1);
	// The disc is busy for a moment; the streamed music would stutter.
	music_mute();
	sfx->pSnd = sound_file_load(sfx->pszName.c_str(), stream);
	music_unmute();
	if (sfx->pSnd == nullptr) {
		if (index < SfxLoadRetryAfterMs.size())
			SfxLoadRetryAfterMs[index] = SDL_GetTicks() + DreamcastMissingLoadRetryMs;
		return false;
	}
	return true;
}
#endif

void StreamPlay(TSFX *pSFX, int lVolume, int lPan)
{
	assert(pSFX);
	assert(pSFX->bFlags & sfx_STREAM);
	stream_stop();

	if (lVolume >= VOLUME_MIN) {
		if (lVolume > VOLUME_MAX)
			lVolume = VOLUME_MAX;
#ifdef __DREAMCAST__
		if (!LoadSfxForPlayback(pSFX, AllowStreaming))
			return;
		if (pSFX->pSnd->DSB.IsLoaded())
			pSFX->pSnd->DSB.PlayWithVolumeAndPan(lVolume, sound_get_or_set_sound_volume(1), lPan);
#else
		if (pSFX->pSnd == nullptr)
			pSFX->pSnd = sound_file_load(pSFX->pszName.c_str(), AllowStreaming);
		if (pSFX->pSnd->DSB.IsLoaded())
			pSFX->pSnd->DSB.PlayWithVolumeAndPan(lVolume, sound_get_or_set_sound_volume(1), lPan);
#endif
		sgpStreamSFX = pSFX;
	}
}

void StreamUpdate()
{
	if (sgpStreamSFX != nullptr && !sgpStreamSFX->pSnd->isPlaying()) {
		stream_stop();
	}
}

void PlaySfxPriv(TSFX *pSFX, bool loc, Point position)
{
	if (MyPlayer->pLvlLoad != 0 && gbIsMultiplayer) {
		return;
	}
	if (!gbSndInited || !gbSoundOn || gbBufferMsgs != 0) {
		return;
	}

	if ((pSFX->bFlags & (sfx_STREAM | sfx_MISC)) == 0 && pSFX->pSnd != nullptr && pSFX->pSnd->isPlaying()) {
		return;
	}

	int lVolume = 0;
	int lPan = 0;
	if (loc && !CalculateSoundPosition(position, &lVolume, &lPan)) {
		return;
	}

	if ((pSFX->bFlags & sfx_STREAM) != 0) {
		StreamPlay(pSFX, lVolume, lPan);
		return;
	}

#ifdef __DREAMCAST__
	if (!LoadSfxForPlayback(pSFX, /*stream=*/false))
		return;
#else
	if (pSFX->pSnd == nullptr)
		pSFX->pSnd = sound_file_load(pSFX->pszName.c_str());
#endif

	if (pSFX->pSnd == nullptr || !pSFX->pSnd->DSB.IsLoaded())
		return;

	const auto id = static_cast<SfxID>(pSFX - sgSFX.data());
	const bool useCuesVolume = (id >= SfxID::AccessibilityWeapon && id <= SfxID::AccessibilityInteract);
	const int userVolume = useCuesVolume ? *GetOptions().Audio.audioCuesVolume : *GetOptions().Audio.soundVolume;
	snd_play_snd(pSFX->pSnd.get(), lVolume, lPan, userVolume);
}

SfxID RndSFX(SfxID psfx)
{
	switch (psfx) {
	case SfxID::Warrior69:
	case SfxID::Sorceror69:
	case SfxID::Rogue69:
	case SfxID::Monk69:
	case SfxID::Swing:
	case SfxID::SpellAcid:
	case SfxID::OperateShrine:
		return PickRandomlyAmong({ psfx, static_cast<SfxID>(static_cast<int16_t>(psfx) + 1) });
	case SfxID::Warrior14:
	case SfxID::Warrior15:
	case SfxID::Warrior16:
	case SfxID::Warrior2:
	case SfxID::Rogue14:
	case SfxID::Sorceror14:
	case SfxID::Monk14:
		return PickRandomlyAmong({ psfx, static_cast<SfxID>(static_cast<int16_t>(psfx) + 1), static_cast<SfxID>(static_cast<int16_t>(psfx) + 2) });
	default:
		return psfx;
	}
}

tl::expected<sfx_flag, std::string> ParseSfxFlag(std::string_view value)
{
	if (value == "Stream") return sfx_STREAM;
	if (value == "Misc") return sfx_MISC;
	if (value == "Ui") return sfx_UI;
	if (value == "Monk") return sfx_MONK;
	if (value == "Rogue") return sfx_ROGUE;
	if (value == "Warrior") return sfx_WARRIOR;
	if (value == "Sorcerer") return sfx_SORCERER;
	return tl::make_unexpected("Unknown enum value");
}

void LoadEffectsData()
{
	const std::string_view filename = "txtdata\\sound\\effects.tsv";
	DataFile dataFile = DataFile::loadOrDie(filename);
	dataFile.skipHeaderOrDie(filename);

	sgSFX.clear();
	sgSFX.reserve(dataFile.numRecords());
	for (DataFileRecord record : dataFile) {
		RecordReader reader { record, filename };
		TSFX &item = sgSFX.emplace_back();
		reader.advance(); // Skip the first column (effect ID).
		reader.readEnumList("flags", item.bFlags, ParseSfxFlag);
		reader.readString("path", item.pszName);
	}
	sgSFX.shrink_to_fit();
#ifdef __DREAMCAST__
	SfxLoadRetryAfterMs.fill(0);
	SfxLastUsedMs.fill(0);
#endif
}

void PrivSoundInit(uint8_t bLoadMask)
{
	if (!gbSndInited) {
		return;
	}

	if (sgSFX.empty()) LoadEffectsData();

#ifdef __DREAMCAST__
	// A level change: speech goes, and the working set of effects shrinks to the recently
	// used ones so the new level's sounds and graphics get the room.
	EvictLeastRecentlyUsedSounds(nullptr, /*speech=*/true, 0);
	EvictLeastRecentlyUsedSounds(nullptr, /*speech=*/false, DreamcastEffectsKeptOverLevelChange);
	// Effects that did not fit in video memory sit in the main heap, loaded late and so near
	// its top. Left there over a level change they split the room the next level's largest
	// file needs (the town's tile set is 2.3 MB): they all go.
	for (TSFX &sfx : sgSFX) {
		if (sfx.pSnd != nullptr && (sfx.bFlags & sfx_STREAM) == 0 && !sfx.pSnd->isPlaying()
		    && sfx.pSnd->DSB.FileData() != nullptr && !dc::IsVramPointer(sfx.pSnd->DSB.FileData()))
			sfx.pSnd = nullptr;
	}
	// The sounds heard all the time are always loaded, so they never cost a disc read in play.
	for (const SfxID id : { SfxID::Walk, SfxID::Swing, SfxID::Swing2, SfxID::ShootBow, SfxID::CastSpell,
	         SfxID::CastFire, SfxID::SpellFireHit, SfxID::ItemPotion, SfxID::ItemGold, SfxID::GrabItem,
	         SfxID::DoorOpen, SfxID::DoorClose, SfxID::ChestOpen, SfxID::MenuMove, SfxID::MenuSelect }) {
		const size_t index = static_cast<size_t>(id);
		if (index < sgSFX.size() && (sgSFX[index].bFlags & sfx_STREAM) == 0)
			LoadSfxForPlayback(&sgSFX[index], /*stream=*/false);
	}
	(void)bLoadMask;
	return;
#endif

	for (auto &sfx : sgSFX) {
		if (sfx.bFlags == 0 || sfx.pSnd != nullptr) {
			continue;
		}

		if ((sfx.bFlags & sfx_STREAM) != 0) {
			continue;
		}

		if ((sfx.bFlags & bLoadMask) == 0) {
			continue;
		}

		sfx.pSnd = sound_file_load(sfx.pszName.c_str());
	}
}

} // namespace

bool effect_is_playing(SfxID nSFX)
{
	if (!gbSndInited) return false;

	TSFX *sfx = &sgSFX[static_cast<int16_t>(nSFX)];
	if (sfx->pSnd != nullptr)
		return sfx->pSnd->isPlaying();

	if ((sfx->bFlags & sfx_STREAM) != 0)
		return sfx == sgpStreamSFX;

	return false;
}

void stream_stop()
{
	if (sgpStreamSFX != nullptr) {
		sgpStreamSFX->pSnd = nullptr;
		sgpStreamSFX = nullptr;
	}
}

void PlaySFX(SfxID psfx)
{
	psfx = RndSFX(psfx);

	if (!gbSndInited) return;

	PlaySfxPriv(&sgSFX[static_cast<int16_t>(psfx)], false, { 0, 0 });
}

void PlaySfxLoc(SfxID psfx, Point position, bool randomizeByCategory)
{
	if (randomizeByCategory) {
		psfx = RndSFX(psfx);
	}

	if (!gbSndInited) return;

	if (IsAnyOf(psfx, SfxID::Walk, SfxID::ShootBow, SfxID::CastSpell, SfxID::Swing)) {
		TSnd *pSnd = sgSFX[static_cast<int16_t>(psfx)].pSnd.get();
		if (pSnd != nullptr)
			pSnd->start_tc = 0;
	}

	PlaySfxPriv(&sgSFX[static_cast<int16_t>(psfx)], true, position);
}

void sound_stop()
{
	if (!gbSndInited)
		return;
	ClearDuplicateSounds();
	for (auto &sfx : sgSFX) {
		if (sfx.pSnd != nullptr && sfx.pSnd->DSB.IsLoaded()) {
			sfx.pSnd->DSB.Stop();
		}
	}
}

void sound_update()
{
	if (!gbSndInited) {
		return;
	}

	StreamUpdate();
}

void effects_cleanup_sfx(bool fullUnload)
{
	sound_stop();

	if (fullUnload) {
		sgSFX.clear();
#ifdef __DREAMCAST__
		SfxLoadRetryAfterMs.fill(0);
#endif
		return;
	}

	for (auto &sfx : sgSFX)
		sfx.pSnd = nullptr;
}

void sound_init()
{
	uint8_t mask = sfx_MISC;
	if (gbIsMultiplayer) {
		mask |= (sfx_WARRIOR | sfx_MONK);
		if (!gbIsSpawn)
			mask |= (sfx_ROGUE | sfx_SORCERER);
	} else {
		switch (MyPlayer->_pClass) {
		case HeroClass::Warrior:
		case HeroClass::Barbarian:
			mask |= sfx_WARRIOR;
			break;
		case HeroClass::Rogue:
		case HeroClass::Bard:
			mask |= sfx_ROGUE;
			break;
		case HeroClass::Sorcerer:
			mask |= sfx_SORCERER;
			break;
		case HeroClass::Monk:
			mask |= sfx_MONK;
			break;
		default:
			if (static_cast<size_t>(MyPlayer->_pClass) < GetNumPlayerClasses()) {
				// this is a custom class, so we need to add init sounds, since we can't determine which ones will be used by it
				mask |= (sfx_WARRIOR | sfx_MONK);
				if (!gbIsSpawn)
					mask |= (sfx_ROGUE | sfx_SORCERER);
			} else {
				app_fatal("effects:1");
			}
		}
	}

	PrivSoundInit(mask);
}

void ui_sound_init()
{
	PrivSoundInit(sfx_UI);
}

void effects_play_sound(SfxID id)
{
	if (!gbSndInited || !gbSoundOn) {
		return;
	}

	TSFX &sfx = sgSFX[static_cast<int16_t>(id)];
	if (sfx.pSnd != nullptr && !sfx.pSnd->isPlaying()) {
		snd_play_snd(sfx.pSnd.get(), 0, 0, *GetOptions().Audio.soundVolume);
	}
}

int GetSFXLength(SfxID nSFX)
{
	TSFX &sfx = sgSFX[static_cast<int16_t>(nSFX)];
	if (sfx.pSnd == nullptr) {
#ifdef __DREAMCAST__
		music_mute();
#endif
		sfx.pSnd = sound_file_load(sfx.pszName.c_str(),
		    /*stream=*/AllowStreaming && (sfx.bFlags & sfx_STREAM) != 0);
#ifdef __DREAMCAST__
		music_unmute();
#endif
	}
	if (sfx.pSnd == nullptr)
		return 0;
	return sfx.pSnd->DSB.GetLength();
}

tl::expected<HeroSpeech, std::string> ParseHeroSpeech(std::string_view value)
{
	const std::optional<HeroSpeech> enumValueOpt = magic_enum::enum_cast<HeroSpeech>(value);
	if (enumValueOpt.has_value()) {
		return enumValueOpt.value();
	}
	return tl::make_unexpected("Unknown enum value.");
}

tl::expected<SfxID, std::string> ParseSfxId(std::string_view value)
{
	const std::optional<SfxID> enumValueOpt = magic_enum::enum_cast<SfxID>(value);
	if (enumValueOpt.has_value()) {
		return enumValueOpt.value();
	}
	return tl::make_unexpected("Unknown enum value.");
}

} // namespace devilution
