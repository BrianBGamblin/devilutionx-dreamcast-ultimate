/**
 * @file effects.cpp
 *
 * Implementation of functions for loading and playing sounds.
 */
#ifdef __DREAMCAST__
#include "platform/dreamcast/dc_input_script.hpp"
#include "platform/dreamcast/dc_stream_buffer.hpp"
#endif
#include "effects.h"

#include <cstring>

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
#include <kos/mutex.h>
#include <kos/sem.h>
#include <kos/thread.h>

#include "platform/dreamcast/dc_vram_heap.hpp"
#endif
#include "engine/sound_defs.hpp"
#include "engine/sound_position.hpp"
#include "game_mode.hpp"
#include "options.h"
#include "player.h"
#include "utils/is_of.hpp"
#include "utils/log.hpp"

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
/**
 * How many of them survive a level change, when the new level's graphics need the room, and
 * how much of video memory is theirs (with the 256 KB of audio read-ahead). Diablo's levels
 * use at most 2.8 of the 5.1 MB of video memory, Hellfire's all of it.
 */
constexpr int KeptEffectsDiablo = 56;
constexpr int KeptEffectsHellfire = 24;
constexpr size_t KeptBytesDiablo = 1344 * 1024;
constexpr size_t KeptBytesHellfire = 640 * 1024;
/** The effects every game needs: always loaded, so they never cost a disc read in play. */
constexpr SfxID AlwaysLoaded[] = { SfxID::Walk, SfxID::Swing, SfxID::Swing2, SfxID::ShootBow, SfxID::CastSpell,
	SfxID::CastFire, SfxID::SpellFireHit, SfxID::ItemPotion, SfxID::ItemGold, SfxID::GrabItem,
	SfxID::DoorOpen, SfxID::DoorClose, SfxID::ChestOpen, SfxID::MenuMove, SfxID::MenuSelect,
	SfxID::Sarcophagus, SfxID::BarrelBreak, SfxID::BarrelExpload };
/** Effects remembered on the memory card as used (options.h, warmSounds). */
constexpr size_t MaxWarmSounds = 40;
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

bool IsAlwaysLoaded(size_t index)
{
	for (const SfxID id : AlwaysLoaded) {
		if (static_cast<size_t>(id) == index)
			return true;
	}
	return false;
}

/**
 * Notes which effects are in use (loaded, not speech, not the always-loaded ones; the most
 * recently used first) in the settings, where the memory card keeps them.
 */
void RememberWarmSounds()
{
	struct Used {
		uint32_t lastUse;
		uint16_t index;
	};
	Used used[MaxWarmSounds];
	size_t count = 0;
	const auto add = [&](Used entry) {
		// insertion into the list of the most recently used
		size_t at = count < MaxWarmSounds ? count : MaxWarmSounds;
		while (at > 0 && used[at - 1].lastUse < entry.lastUse) {
			if (at < MaxWarmSounds)
				used[at] = used[at - 1];
			at--;
		}
		if (at < MaxWarmSounds) {
			used[at] = entry;
			if (count < MaxWarmSounds)
				count++;
		}
	};
	for (size_t i = 0; i < sgSFX.size() && i < 0xFFF; i++) {
		const TSFX &sfx = sgSFX[i];
		if (sfx.pSnd == nullptr || (sfx.bFlags & sfx_STREAM) != 0 || IsAlwaysLoaded(i))
			continue;
		// (never 0: that is for the ones only the card remembers)
		add({ SfxLastUsedMs[i] | 1U, static_cast<uint16_t>(i) });
	}
	// What the card remembers and this session has not needed (yet) stays, behind everything
	// that is loaded now: the list is a memory of many sessions, not of this moment.
	for (const char *text = GetOptions().Dreamcast.warmSounds; text[0] != 0 && text[1] != 0 && text[2] != 0; text += 3) {
		size_t index = 0;
		for (int i = 0; i < 3; i++) {
			const char c = text[i];
			index = index * 16 + static_cast<size_t>(c >= 'a' ? c - 'a' + 10 : c - '0');
		}
		if (index >= sgSFX.size() || sgSFX[index].pSnd != nullptr || (sgSFX[index].bFlags & sfx_STREAM) != 0 || IsAlwaysLoaded(index))
			continue;
		add({ 0, static_cast<uint16_t>(index) });
	}
	// by number, so that the same set always makes the same text (and no card write)
	for (size_t i = 1; i < count; i++) {
		const Used entry = used[i];
		size_t at = i;
		while (at > 0 && used[at - 1].index > entry.index) {
			used[at] = used[at - 1];
			at--;
		}
		used[at] = entry;
	}
	char *text = GetOptions().Dreamcast.warmSounds;
	const size_t room = sizeof(GetOptions().Dreamcast.warmSounds);
	size_t length = 0;
	for (size_t i = 0; i < count && length + 4 <= room; i++) {
		static const char digits[] = "0123456789abcdef";
		text[length++] = digits[(used[i].index >> 8) & 15];
		text[length++] = digits[(used[i].index >> 4) & 15];
		text[length++] = digits[used[i].index & 15];
	}
	text[length] = '\0';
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
	// (The music used to be muted here while the drive was busy. It has its own read-ahead
	// now, and the mute itself was a hole in the music at every first use of a sound.)
	sfx->pSnd = sound_file_load(sfx->pszName.c_str(), stream);
	if (sfx->pSnd == nullptr) {
		if (index < SfxLoadRetryAfterMs.size())
			SfxLoadRetryAfterMs[index] = SDL_GetTicks() + DreamcastMissingLoadRetryMs;
		return false;
	}
	return true;
}

// --- Loading in the background ------------------------------------------------------------
// The first use of a sound stopped the game while the drive fetched it: half a second and
// more on a console, picture and music standing still (a speech line has to wait for its
// first 64 KB as well). In play the request now goes to a thread of its own. The game goes
// on; the sound is played when it has arrived - an effect only if that is soon enough to
// still belong to what caused it, speech always.

/** An effect that arrives later than this after it was asked for is kept but not played. */
constexpr uint32_t LateEffectMs = 700;

// (Nothing here may take memory from the heap while a level is running: a block made then
// sits above the level and is still there when the level has gone, in the middle of the room
// the next one needs. So a fixed table of requests, and the file's name in the request.)
struct SfxLoadRequest {
	/** 0: the slot is free. */
	uint32_t id = 0;
	size_t index = 0;
	/** Of the effects table when asked: a result for an older table is thrown away. */
	uint32_t tableSerial = 0;
	/** Of the speech wanted when asked: only the latest speech line is played. */
	uint32_t streamSerial = 0;
	char path[120] = {};
	bool stream = false;
	/**
	 * A speech line (StreamPlay asked), whether or not its file is read as a stream: this build
	 * reads none as a stream, and the speech rules below went by `stream`, so they never applied.
	 */
	bool speech = false;
	int volume = 0;
	int pan = 0;
	int userVolume = 0;
	uint32_t requestedMs = 0;
	bool taken = false;
	bool finished = false;
	std::unique_ptr<TSnd> result;
};

mutex_t SfxLoadMutex = MUTEX_INITIALIZER;
semaphore_t SfxLoadWake = SEM_INITIALIZER(0);
/** Guarded by SfxLoadMutex. Served in the order of the ids. */
std::array<SfxLoadRequest, 8> SfxLoadQueue;
kthread_t *SfxLoadThreadHandle = nullptr;
uint32_t SfxLoadNextId = 1;
uint32_t SfxTableSerial = 1;
volatile uint32_t WantedStreamSerial = 1;
/** The speech line that is on its way, if any. */
TSFX *PendingStreamSfx = nullptr;
/** Between leaving a level and the next one being ready: see DcPauseBackgroundSounds. */
bool BackgroundLoadsPaused = false;
unsigned SfxBackgroundLoads = 0;
unsigned SfxBackgroundLate = 0;
unsigned SfxAsked = 0;
unsigned SfxStarted = 0;
unsigned SfxBusy = 0;
unsigned SfxLoadsAsked = 0;

/** How much of its stack the loading thread has used at most (its unused part keeps a pattern). */
size_t SfxLoadStackPeak()
{
	const kthread_t *thread = SfxLoadThreadHandle;
	if (thread == nullptr || thread->stack == nullptr)
		return 0;
	const auto *stack = static_cast<const uint8_t *>(thread->stack);
	size_t untouched = 0;
	while (untouched < thread->stack_size && stack[untouched] == 0xA5)
		untouched++;
	return thread->stack_size - untouched;
}

void *SfxLoadThread(void *)
{
	{
		// (all of it but the top, where this function already is)
		kthread_t *self = thd_get_current();
		if (self->stack != nullptr && self->stack_size > 8192)
			std::memset(self->stack, 0xA5, self->stack_size - 8192);
	}
	for (;;) {
		sem_wait(&SfxLoadWake);
		uint32_t id = 0;
		char path[sizeof(SfxLoadRequest::path)];
		bool stream = false;
		bool wanted = true;
		mutex_lock(&SfxLoadMutex);
		{
			SfxLoadRequest *oldest = nullptr;
			for (SfxLoadRequest &request : SfxLoadQueue) {
				if (request.id != 0 && !request.taken && (oldest == nullptr || request.id < oldest->id))
					oldest = &request;
			}
			if (oldest != nullptr) {
				oldest->taken = true;
				id = oldest->id;
				std::memcpy(path, oldest->path, sizeof(path));
				stream = oldest->stream;
				// a speech line that another has replaced meanwhile is not worth the drive's time
				wanted = !oldest->speech || oldest->streamSerial == WantedStreamSerial;
			}
		}
		mutex_unlock(&SfxLoadMutex);
		if (id == 0)
			continue;
		std::unique_ptr<TSnd> result;
		if (wanted)
			result = sound_file_load(path, stream);
		mutex_lock(&SfxLoadMutex);
		for (SfxLoadRequest &request : SfxLoadQueue) {
			if (request.id != id)
				continue;
			request.result = std::move(result);
			request.finished = true;
			break;
		}
		mutex_unlock(&SfxLoadMutex);
		// (a request that is gone from the queue: `result` is released here)
	}
	return nullptr;
}

/**
 * Started with the game's sound, not at the first request: its stack is there for good, and
 * made in the middle of a level it sat in the middle of the heap ever after (Hellfire then
 * found no room for the town's tile set on the way up from level 24).
 */
void StartSfxLoadThread()
{
	if (SfxLoadThreadHandle != nullptr)
		return;
	dc::NameWaitObject(&SfxLoadMutex, "sound loads");
	kthread_attr_t attr {};
	// Opening a FLAC speech file takes 79 KB of it (measured: the SFXBG line of a test run);
	// with 64 KB the console restarted without a word.
	attr.stack_size = 112 * 1024;
	// The game's own priority, not ahead of it like the read-ahead threads: this thread takes
	// SDL's locks (the audio library does, when a sound is made or released), and on the
	// Dreamcast those are spinlocks. A thread ahead of the lock's holder spins on thd_pass()
	// for ever, because the holder never runs again: the game stopped dead that way, once in
	// about ten runs. At the same priority the pass goes to the holder.
	attr.prio = PRIO_DEFAULT;
	attr.label = "sfxload";
	attr.create_detached = true;
	SfxLoadThreadHandle = thd_create_ex(&attr, SfxLoadThread, nullptr);
}

/** Whether a sound that is not loaded is fetched in the background (in play) or at once. */
bool LoadsInBackground()
{
	return gbRunGame && !BackgroundLoadsPaused && *GetOptions().Dreamcast.backgroundSounds;
}

/** Whether the sound is now on its way (false: it is not played this time). */
bool RequestSfxLoad(TSFX *sfx, bool stream, int volume, int pan, int userVolume)
{
	MarkSfxUsed(sfx);
	const size_t index = GetSfxIndex(sfx);
	if (index < SfxLoadRetryAfterMs.size() && SDL_GetTicks() < SfxLoadRetryAfterMs[index])
		return false;
	StartSfxLoadThread();
	if (SfxLoadThreadHandle == nullptr)
		return false;
	const bool speech = (sfx->bFlags & sfx_STREAM) != 0;
	EvictLeastRecentlyUsedSounds(sfx, speech, speech ? DreamcastMaxLoadedSpeech : DreamcastMaxLoadedEffects - 1);
	if (sfx->pszName.size() >= sizeof(SfxLoadRequest::path))
		return false;
	mutex_lock(&SfxLoadMutex);
	bool queued = false;
	SfxLoadRequest *freeSlot = nullptr;
	for (SfxLoadRequest &request : SfxLoadQueue) {
		if (request.id == 0)
			freeSlot = &request;
		else if (request.index == index && request.tableSerial == SfxTableSerial && (!speech || request.streamSerial == WantedStreamSerial))
			queued = true;
	}
	// (a full table: the sound is not played this time)
	const bool onItsWay = queued || freeSlot != nullptr;
	if (freeSlot == nullptr)
		queued = true;
	if (!queued) {
		SfxLoadRequest &request = *freeSlot;
		request.id = SfxLoadNextId++;
		request.taken = false;
		request.finished = false;
		request.index = index;
		request.tableSerial = SfxTableSerial;
		request.streamSerial = WantedStreamSerial;
		std::memcpy(request.path, sfx->pszName.c_str(), sfx->pszName.size() + 1);
		request.stream = stream;
		request.speech = speech;
		request.volume = volume;
		request.pan = pan;
		request.userVolume = userVolume;
		request.requestedMs = SDL_GetTicks();
	}
	mutex_unlock(&SfxLoadMutex);
	if (!queued)
		sem_signal(&SfxLoadWake);
	return onItsWay;
}

/** Once a frame: takes over what the thread has loaded and plays what is still wanted. */
void FinishBackgroundLoads()
{
	for (;;) {
		SfxLoadRequest done;
		bool found = false;
		mutex_lock(&SfxLoadMutex);
		for (SfxLoadRequest &request : SfxLoadQueue) {
			if (request.id == 0 || !request.finished)
				continue;
			done = std::move(request);
			request.id = 0;
			request.result = nullptr;
			found = true;
			break;
		}
		mutex_unlock(&SfxLoadMutex);
		if (!found)
			return;
		if (done.tableSerial != SfxTableSerial || done.index >= sgSFX.size())
			continue;
		TSFX &sfx = sgSFX[done.index];
		const bool latestSpeech = done.speech && done.streamSerial == WantedStreamSerial;
		if (latestSpeech)
			PendingStreamSfx = nullptr;
		if (done.result == nullptr) {
			if (done.index < SfxLoadRetryAfterMs.size() && (!done.speech || latestSpeech))
				SfxLoadRetryAfterMs[done.index] = SDL_GetTicks() + DreamcastMissingLoadRetryMs;
			continue;
		}
		if (sfx.pSnd != nullptr || (done.speech && !latestSpeech))
			continue;
		sfx.pSnd = std::move(done.result);
		SfxBackgroundLoads++;
		if (!sfx.pSnd->DSB.IsLoaded())
			continue;
		if (done.speech) {
			sfx.pSnd->DSB.PlayWithVolumeAndPan(done.volume, sound_get_or_set_sound_volume(1), done.pan);
			sgpStreamSFX = &sfx;
		} else if (SDL_GetTicks() - done.requestedMs <= LateEffectMs && gbSoundOn) {
			snd_play_snd(sfx.pSnd.get(), done.volume, done.pan, done.userVolume);
		} else {
			SfxBackgroundLate++;
		}
	}
}

/** The effects table is about to change or be emptied: nothing on its way belongs to it any more. */
void ForgetBackgroundLoads()
{
	SfxTableSerial++;
	WantedStreamSerial = WantedStreamSerial + 1;
	PendingStreamSfx = nullptr;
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
		if (pSFX->pSnd == nullptr && LoadsInBackground()) {
			// (stream_stop above has already made every earlier request stale)
			// (a line that could not be asked for is not on its way: what waits for its end would wait for ever)
			PendingStreamSfx = RequestSfxLoad(pSFX, AllowStreaming, lVolume, lPan, 0) ? pSFX : nullptr;
			return;
		}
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

#ifdef __DREAMCAST__
	SfxAsked++;
#endif
	if ((pSFX->bFlags & (sfx_STREAM | sfx_MISC)) == 0 && pSFX->pSnd != nullptr && pSFX->pSnd->isPlaying()) {
#ifdef __DREAMCAST__
		SfxBusy++;
#endif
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

	const auto id = static_cast<SfxID>(pSFX - sgSFX.data());
	const bool useCuesVolume = (id >= SfxID::AccessibilityWeapon && id <= SfxID::AccessibilityInteract);
	const int userVolume = useCuesVolume ? *GetOptions().Audio.audioCuesVolume : *GetOptions().Audio.soundVolume;

#ifdef __DREAMCAST__
	if (pSFX->pSnd == nullptr && LoadsInBackground()) {
		SfxLoadsAsked++;
		RequestSfxLoad(pSFX, /*stream=*/false, lVolume, lPan, userVolume);
		return;
	}
	if (!LoadSfxForPlayback(pSFX, /*stream=*/false))
		return;
#else
	if (pSFX->pSnd == nullptr)
		pSFX->pSnd = sound_file_load(pSFX->pszName.c_str());
#endif

	if (pSFX->pSnd == nullptr || !pSFX->pSnd->DSB.IsLoaded())
		return;

#ifdef __DREAMCAST__
	SfxStarted++;
#endif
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
	ForgetBackgroundLoads();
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
	const int kept = gbIsHellfire ? KeptEffectsHellfire : KeptEffectsDiablo;
	dc::SetVramKeptBytes(gbIsHellfire ? KeptBytesHellfire : KeptBytesDiablo);
	if ((bLoadMask & sfx_MISC) != 0)
		RememberWarmSounds();
	EvictLeastRecentlyUsedSounds(nullptr, /*speech=*/true, 0);
	EvictLeastRecentlyUsedSounds(nullptr, /*speech=*/false, kept);
	// Effects that did not fit in video memory sit in the main heap, loaded late and so near
	// its top. Left there over a level change they split the room the next level's largest
	// file needs (the town's tile set is 2.3 MB): they all go.
	for (TSFX &sfx : sgSFX) {
		if (sfx.pSnd != nullptr && (sfx.bFlags & sfx_STREAM) == 0 && !sfx.pSnd->isPlaying()
		    && sfx.pSnd->DSB.FileData() != nullptr && !dc::IsVramPointer(sfx.pSnd->DSB.FileData()))
			sfx.pSnd = nullptr;
	}
	// The sounds heard all the time are always loaded, so they never cost a disc read in play;
	// and with a game running, the ones this card's heroes have used before (their spells,
	// the things they open, their own cries). Only into video memory: in main RAM, this early
	// in a level's loading, they would be in the way of its largest files.
	const auto preload = [](size_t index) {
		if (index >= sgSFX.size() || (sgSFX[index].bFlags & sfx_STREAM) != 0 || sgSFX[index].pSnd != nullptr)
			return;
		if (dc::VramKeptLargestFree() < 72 * 1024)
			return;
		LoadSfxForPlayback(&sgSFX[index], /*stream=*/false);
	};
	// (In the menus only the menu's own two: the rest would be read from the disc on every
	// visit to the main menu and every switch between Diablo and Hellfire, for nothing.)
	const bool inGame = (bLoadMask & sfx_MISC) != 0;
	for (const SfxID id : AlwaysLoaded) {
		if (inGame || id == SfxID::MenuMove || id == SfxID::MenuSelect)
			preload(static_cast<size_t>(id));
	}
	if ((bLoadMask & sfx_MISC) != 0) {
		int loaded = 0;
		int warmed = 0;
		for (const TSFX &sfx : sgSFX)
			loaded += sfx.pSnd != nullptr && (sfx.bFlags & sfx_STREAM) == 0 ? 1 : 0;
		for (const char *text = GetOptions().Dreamcast.warmSounds; text[0] != 0 && text[1] != 0 && text[2] != 0 && loaded < kept; text += 3) {
			size_t index = 0;
			for (int i = 0; i < 3; i++) {
				const char c = text[i];
				index = index * 16 + static_cast<size_t>(c >= 'a' ? c - 'a' + 10 : c - '0');
			}
			if (index < sgSFX.size() && sgSFX[index].pSnd == nullptr) {
				preload(index);
				loaded++;
				warmed += sgSFX[index].pSnd != nullptr ? 1 : 0;
			}
		}
		Log("Sounds used before, loaded with the level: {} (effects loaded in all: {})", warmed, loaded);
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
#ifdef __DREAMCAST__
	// a speech line that is still on its way from the disc has not finished
	if (sfx == PendingStreamSfx)
		return true;
#endif
	if (sfx->pSnd != nullptr)
		return sfx->pSnd->isPlaying();

	if ((sfx->bFlags & sfx_STREAM) != 0)
		return sfx == sgpStreamSFX;

	return false;
}

#ifdef __DREAMCAST__
/** Test runs: where a speech line stands. */
void DcPrintSpeechState(SfxID nSFX)
{
	TSFX *sfx = &sgSFX[static_cast<int16_t>(nSFX)];
	std::printf("SPEECH pending %d loaded %d playing %d current %d wanted serial %u ticks %u\n",
	    sfx == PendingStreamSfx ? 1 : 0, sfx->pSnd != nullptr ? 1 : 0,
	    sfx->pSnd != nullptr && sfx->pSnd->isPlaying() ? 1 : 0, sfx == sgpStreamSFX ? 1 : 0,
	    static_cast<unsigned>(WantedStreamSerial), static_cast<unsigned>(SDL_GetTicks()));
	mutex_lock(&SfxLoadMutex);
	for (const SfxLoadRequest &request : SfxLoadQueue) {
		if (request.id != 0)
			std::printf("SPEECH queue id %u index %u taken %d finished %d stream %d serial %u\n", static_cast<unsigned>(request.id),
			    static_cast<unsigned>(request.index), request.taken ? 1 : 0, request.finished ? 1 : 0, request.stream ? 1 : 0, static_cast<unsigned>(request.streamSerial));
	}
	mutex_unlock(&SfxLoadMutex);
}
#endif

void stream_stop()
{
#ifdef __DREAMCAST__
	WantedStreamSerial = WantedStreamSerial + 1;
	PendingStreamSfx = nullptr;
#endif
	if (sgpStreamSFX != nullptr) {
#ifdef __DREAMCAST__
		dc::AbandonReadAhead(/*music=*/false);
#endif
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

#ifdef __DREAMCAST__
	FinishBackgroundLoads();
	DcMusicFadeUpdate();
#endif
	StreamUpdate();
}

void effects_cleanup_sfx(bool fullUnload)
{
	sound_stop();
#ifdef __DREAMCAST__
	ForgetBackgroundLoads();
#endif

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

#ifdef __DREAMCAST__
void DcPreloadSfx(SfxID id)
{
	if (!gbSndInited || id == SfxID::None)
		return;
	// (with the others RndSFX picks among)
	size_t count = 1;
	switch (id) {
	case SfxID::Warrior69:
	case SfxID::Sorceror69:
	case SfxID::Rogue69:
	case SfxID::Monk69:
	case SfxID::Swing:
	case SfxID::SpellAcid:
	case SfxID::OperateShrine:
		count = 2;
		break;
	default:
		break;
	}
	for (size_t i = 0; i < count; i++) {
		const size_t index = static_cast<size_t>(static_cast<int16_t>(id)) + i;
		if (index >= sgSFX.size() || (sgSFX[index].bFlags & sfx_STREAM) != 0 || sgSFX[index].pSnd != nullptr)
			continue;
		// only into video memory, as the level's other preloaded effects
		if (dc::VramKeptLargestFree() < 72 * 1024)
			return;
		LoadSfxForPlayback(&sgSFX[index], /*stream=*/false);
	}
}

void DcPauseBackgroundSounds()
{
	BackgroundLoadsPaused = true;
	PendingStreamSfx = nullptr;
	if (SfxLoadThreadHandle == nullptr)
		return;
	for (;;) {
		bool busy = false;
		mutex_lock(&SfxLoadMutex);
		for (SfxLoadRequest &request : SfxLoadQueue) {
			if (request.id == 0)
				continue;
			if (request.taken && !request.finished) {
				busy = true;
				continue;
			}
			request.result = nullptr;
			request.id = 0;
		}
		mutex_unlock(&SfxLoadMutex);
		if (!busy)
			break;
		thd_sleep(5);
	}
}

void DcResumeBackgroundSounds()
{
	BackgroundLoadsPaused = false;
}

void DcBackgroundSoundStats(unsigned *loads, unsigned *late, unsigned *stackPeak)
{
	*loads = SfxBackgroundLoads;
	*late = SfxBackgroundLate;
	*stackPeak = static_cast<unsigned>(SfxLoadStackPeak());
}

void DcSfxCounts(unsigned *asked, unsigned *started, unsigned *busy, unsigned *loads, unsigned *late)
{
	*asked = SfxAsked;
	*started = SfxStarted;
	*busy = SfxBusy;
	*loads = SfxLoadsAsked;
	*late = SfxBackgroundLate;
}

void DcMenuSoundRecords(const void **move, const void **select)
{
	const auto record = [](SfxID id) -> const void * {
		const size_t index = static_cast<size_t>(id);
		return index < sgSFX.size() ? sgSFX[index].pSnd.get() : nullptr;
	};
	*move = record(SfxID::MenuMove);
	*select = record(SfxID::MenuSelect);
}

unsigned DcAlwaysLoadedMissing()
{
	unsigned missing = 0;
	for (const SfxID id : AlwaysLoaded) {
		const size_t index = static_cast<size_t>(id);
		missing += index < sgSFX.size() && sgSFX[index].pSnd == nullptr ? 1 : 0;
	}
	return missing;
}

void DcWarmCheckpoint()
{
	static size_t savedSoundsLength = static_cast<size_t>(-1);
	static char savedMissiles[sizeof(GetOptions().Dreamcast.warmMissiles)];
	DreamcastOptions &settings = GetOptions().Dreamcast;
	if (savedSoundsLength == static_cast<size_t>(-1)) {
		// first call: what the card held when the game started
		savedSoundsLength = std::strlen(settings.warmSounds);
		std::memcpy(savedMissiles, settings.warmMissiles, sizeof(savedMissiles));
	}
	if (sgSFX.empty() || !gbSndInited)
		return;
	RememberWarmSounds();
	DcRememberWarmMissiles();
	const size_t length = std::strlen(settings.warmSounds);
	const bool soundsGrew = length >= savedSoundsLength + 9; // three more effects
	const bool missilesChanged = std::strcmp(savedMissiles, settings.warmMissiles) != 0;
	if (!soundsGrew && !missilesChanged)
		return;
	savedSoundsLength = length;
	std::memcpy(savedMissiles, settings.warmMissiles, sizeof(savedMissiles));
	SaveOptions();
}
#endif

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
#ifdef __DREAMCAST__
	if (gbSndInited)
		StartSfxLoadThread();
#endif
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
		sfx.pSnd = sound_file_load(sfx.pszName.c_str(),
		    /*stream=*/AllowStreaming && (sfx.bFlags & sfx_STREAM) != 0);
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
