/**
 * @file sound.cpp
 *
 * Implementation of functions setting up the audio pipeline.
 */
#ifdef __DREAMCAST__
#include "platform/dreamcast/dc_stream_buffer.hpp"

#include <cstdlib>

#include "platform/dreamcast/dc_init.hpp"
#endif
#include "engine/sound.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#ifdef USE_SDL3
#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_error.h>
#include <SDL3/SDL_timer.h>
#else
#include <Aulib/Stream.h>
#include <SDL.h>
#endif
#include <expected.hpp>

#include "appfat.h"
#include "engine/assets.hpp"
#include "game_mode.hpp"
#include "options.h"
#include "utils/log.hpp"
#include "utils/math.h"
#include "utils/sdl_mutex.h"
#include "utils/status_macros.hpp"
#include "utils/stdcompat/shared_ptr_array.hpp"
#include "utils/str_cat.hpp"
#include "utils/stubs.h"

#ifdef __DREAMCAST__
#include "platform/dreamcast/dc_vram_heap.hpp"
#endif

namespace devilution {

bool gbSndInited;

#ifdef USE_SDL3
SDL_AudioDeviceID CurrentAudioDeviceId;
#endif

/** The active background music track id. */
_music_id sgnMusicTrack = NUM_MUSIC;

bool gbMusicOn = true;
/** Specifies whether sound effects are enabled. */
bool gbSoundOn = true;

namespace {

SoundSample music;

std::string GetMp3Path(const char *path)
{
	std::string mp3Path = path;
	const std::string::size_type dot = mp3Path.find_last_of('.');
	mp3Path.replace(dot + 1, mp3Path.size() - (dot + 1), "mp3");
	return mp3Path;
}

#ifdef __DREAMCAST__
/**
 * A plain WAV effect straight from the disc into the sound chip's memory, 4 KB at a time: no copy
 * of it in video or main memory, and the chip's own voices play it (dc_aica_voices.hpp).
 * @return false: not such a WAV, too long, or no room there (the caller loads it as before)
 */
bool LoadOntoSoundChip(const std::string &path, SoundSample &result)
{
	if (!dc::ChipVoicesReady() || path.size() < 4 || path.compare(path.size() - 4, 4, ".wav") != 0)
		return false;
	AssetRef ref = FindAsset(path.c_str());
	if (!ref.ok())
		return false;
	const size_t size = ref.size();
	AssetHandle handle = OpenAsset(std::move(ref));
	if (!handle.ok())
		return false;
	alignas(4) uint8_t head[256];
	const size_t headBytes = std::min(size, sizeof(head));
	dc::ChipWav wav {};
	if (!handle.read(head, headBytes) || !dc::ChipWavParse(head, headBytes, size, wav))
		return false;
	dc::ChipSoundHandle chip(dc::ChipSoundBegin(wav));
	if (!chip.has() || !handle.seek(static_cast<long>(wav.dataOffset)))
		return false;
	const uint32_t frameBytes = wav.channels * (wav.bits / 8);
	// (the background loader's stack is 112 KB)
	alignas(4) uint8_t piece[4096];
	for (uint32_t done = 0; done < wav.dataBytes;) {
		const uint32_t bytes = std::min<uint32_t>(sizeof(piece), wav.dataBytes - done);
		if (!handle.read(piece, bytes))
			return false;
		dc::ChipSoundWrite(chip.get(), wav, done / frameBytes, piece, bytes / frameBytes);
		done += bytes;
	}
	result.SetChip(std::move(chip));
	return true;
}
#endif

tl::expected<void, std::string> LoadAudioFile(const char *path, bool stream, SoundSample &result)
{
#ifdef DEVILUTIONX_FLAC_AUDIO
	// The Dreamcast disc carries the speech as FLAC (tools/encode_speech.py) and no MP3s.
	bool isMp3 = false;
	std::string foundPath = GetMp3Path(path);
	foundPath.replace(foundPath.size() - 3, 3, "flac");
	AssetRef ref = FindAsset(foundPath.c_str());
#else
	bool isMp3 = true;
	std::string foundPath = GetMp3Path(path);
	AssetRef ref = FindAsset(foundPath.c_str());
#endif
	if (!ref.ok()) {
		ref = FindAsset(path);
		foundPath = path;
		isMp3 = false;
	}
	if (!ref.ok()) {
		return tl::make_unexpected(StrCat("Audio file not found\n", path, "\n", SDL_GetError(), "\n" __FILE__ ":", __LINE__));
	}

#ifdef STREAM_ALL_AUDIO_MIN_FILE_SIZE
#if STREAM_ALL_AUDIO_MIN_FILE_SIZE == 0
	stream = true;
#else
	size_t size;
	if (!stream) {
		size = ref.size();
		stream = size >= STREAM_ALL_AUDIO_MIN_FILE_SIZE;
	}
#endif
#endif

#ifdef __DREAMCAST__
	if (!stream && !isMp3 && LoadOntoSoundChip(foundPath, result))
		return {};
#endif
	if (stream) {
		if (result.SetChunkStream(foundPath, isMp3, /*logErrors=*/true) != 0) {
			return tl::make_unexpected(StrCat("Failed to load audio file\n", foundPath, "\n", SDL_GetError(), "\n" __FILE__ ":", __LINE__));
		}
	} else {
#if !defined(STREAM_ALL_AUDIO_MIN_FILE_SIZE) || STREAM_ALL_AUDIO_MIN_FILE_SIZE == 0
		const size_t size = ref.size();
#endif
		AssetHandle handle = OpenAsset(std::move(ref));
		if (!handle.ok()) {
			return tl::make_unexpected(StrCat("Failed to load audio file\n", foundPath, "\n", SDL_GetError(), "\n" __FILE__ ":", __LINE__));
		}
#ifdef __DREAMCAST__
		// Samples live in spare video memory when it has room: they are read a few KB per
		// second while playing, and a level's sounds are 1 MB or more of the 16 MB main RAM.
		ArraySharedPtr<std::uint8_t> waveFile;
		if (void *vram = dc::VramAlloc(size, /*high=*/dc::VramLevelScope::depth == 0); vram != nullptr) {
			waveFile = ArraySharedPtr<std::uint8_t>(static_cast<std::uint8_t *>(vram), dc::VramFree);
		} else if (!dc::OnGameThread()) {
			// The background loader: `new` would end the game when main memory is full (only the
			// game's thread can let go of things, and without exceptions a failed `new` cannot be
			// caught). With no room the sound is left out, as any sound that fails to load.
			void *ram = std::malloc(size);
			if (ram == nullptr)
				return tl::make_unexpected(StrCat("No room for ", foundPath));
			waveFile = ArraySharedPtr<std::uint8_t>(static_cast<std::uint8_t *>(ram), std::free);
		} else {
			waveFile = MakeArraySharedPtr<std::uint8_t>(size);
		}
#else
		auto waveFile = MakeArraySharedPtr<std::uint8_t>(size);
#endif
		if (!handle.read(waveFile.get(), size)) {
			return tl::make_unexpected(StrCat("Failed to read file\n", foundPath, ": ", SDL_GetError(), __FILE__ ":", __LINE__));
		}
		const int error = result.SetChunk(waveFile, size, isMp3);
		if (error != 0) {
			return tl::make_unexpected(SDL_GetError());
		}
	}
	return {};
}

std::list<std::unique_ptr<SoundSample>> duplicateSounds;
std::optional<SdlMutex> duplicateSoundsMutex;

SoundSample *DuplicateSound(const SoundSample &sound)
{
#ifdef USE_SDL3
	return nullptr;
#else
	auto duplicate = std::make_unique<SoundSample>();
	if (duplicate->DuplicateFrom(sound) != 0)
		return nullptr;
	auto *result = duplicate.get();
	decltype(duplicateSounds.begin()) it;
	{
		const std::lock_guard<SdlMutex> lock(*duplicateSoundsMutex);
		duplicateSounds.push_back(std::move(duplicate));
		it = duplicateSounds.end();
		--it;
	}
	result->SetFinishCallback([it]([[maybe_unused]] Aulib::Stream &stream) {
		const std::lock_guard<SdlMutex> lock(*duplicateSoundsMutex);
		duplicateSounds.erase(it);
	});
	return result;
#endif
}

/** Maps from track ID to track name in spawn. */
const char *const SpawnMusicTracks[NUM_MUSIC] = {
	"music\\stowne.wav",
	"music\\slvla.wav",
	"music\\slvla.wav",
	"music\\slvla.wav",
	"music\\slvla.wav",
	"music\\dlvlf.wav",
	"music\\dlvle.wav",
	"music\\sintro.wav",
};
/** Maps from track ID to track name. */
const char *const MusicTracks[NUM_MUSIC] = {
	"music\\dtowne.wav",
	"music\\dlvla.wav",
	"music\\dlvlb.wav",
	"music\\dlvlc.wav",
	"music\\dlvld.wav",
	"music\\dlvlf.wav",
	"music\\dlvle.wav",
	"music\\dintro.wav",
};

int CapVolume(int volume)
{
	return std::clamp(volume, VOLUME_MIN, VOLUME_MAX);
}

void OptionAudioChanged()
{
	effects_cleanup_sfx(false);
	music_stop();
	snd_deinit();
	snd_init();
	music_start(TMUSIC_INTRO);
	if (gbRunGame)
		sound_init();
	else
		ui_sound_init();
}

const auto OptionChangeSampleRate = (GetOptions().Audio.sampleRate.SetValueChangedCallback(OptionAudioChanged), true);
const auto OptionChangeChannels = (GetOptions().Audio.channels.SetValueChangedCallback(OptionAudioChanged), true);
const auto OptionChangeBufferSize = (GetOptions().Audio.bufferSize.SetValueChangedCallback(OptionAudioChanged), true);
const auto OptionChangeResamplingQuality = (GetOptions().Audio.resamplingQuality.SetValueChangedCallback(OptionAudioChanged), true);
const auto OptionChangeResampler = (GetOptions().Audio.resampler.SetValueChangedCallback(OptionAudioChanged), true);
const auto OptionChangeDevice = (GetOptions().Audio.device.SetValueChangedCallback(OptionAudioChanged), true);
#ifdef __DREAMCAST__
void OptionSoundLevelChanged()
{
	dc::ChipSetSoundLevel(*GetOptions().Dreamcast.soundLevel);
}
const auto OptionChangeSoundLevel = (GetOptions().Dreamcast.soundLevel.SetValueChangedCallback(OptionSoundLevelChanged), true);
#endif

} // namespace

void ClearDuplicateSounds()
{
	// Move sound samples to a temporary list,
	// avoiding a deadlock that involves SDL's
	// mixer lock being taken by finalizers
	std::list<std::unique_ptr<SoundSample>> drain;
	{
		const std::lock_guard<SdlMutex> lock(*duplicateSoundsMutex);
		drain = std::move(duplicateSounds);
		duplicateSounds.clear();
	}
}

void snd_play_snd(TSnd *pSnd, int lVolume, int lPan, int userVolume)
{
	if (pSnd == nullptr || !gbSoundOn) {
		return;
	}

	const uint32_t tc = SDL_GetTicks();
	if (tc - pSnd->start_tc < 80) {
		return;
	}

	SoundSample *sound = &pSnd->DSB;
#ifdef __DREAMCAST__
	// (on the sound chip a second play is simply another voice)
	if (sound->IsPlaying() && !sound->PlaysOnChip()) {
#else
	if (sound->IsPlaying()) {
#endif
		sound = DuplicateSound(*sound);
		if (sound == nullptr)
			return;
	}

	sound->PlayWithVolumeAndPan(lVolume, userVolume, lPan);
	pSnd->start_tc = tc;
}

tl::expected<std::unique_ptr<TSnd>, std::string> SoundFileLoadWithStatus(const char *path, bool stream)
{
	auto snd = std::make_unique<TSnd>();
	snd->start_tc = SDL_GetTicks() - 80 - 1;
#ifndef NOSOUND
	RETURN_IF_ERROR(LoadAudioFile(path, stream, snd->DSB));
#endif
	return snd;
}

std::unique_ptr<TSnd> sound_file_load(const char *path, bool stream)
{
	tl::expected<std::unique_ptr<TSnd>, std::string> result = SoundFileLoadWithStatus(path, stream);
#ifdef __DREAMCAST__
	// On Dreamcast, sound loading failures are non-fatal.
	// The 16MB RAM limit means some sounds may fail to load.
	if (!result.has_value()) {
		SDL_Log("sound_file_load: skipping %s (%s)", path, result.error().c_str());
		return nullptr;
	}
#else
	if (!result.has_value()) app_fatal(result.error());
#endif
	return std::move(result).value();
}

TSnd::~TSnd()
{
	if (DSB.IsLoaded())
		DSB.Stop();
	DSB.Release();
}

void snd_init()
{
	GetOptions().Audio.soundVolume.SetValue(CapVolume(*GetOptions().Audio.soundVolume));
	gbSoundOn = *GetOptions().Audio.soundVolume > VOLUME_MIN;
	sgbSaveSoundOn = gbSoundOn;

	GetOptions().Audio.musicVolume.SetValue(CapVolume(*GetOptions().Audio.musicVolume));
	gbMusicOn = *GetOptions().Audio.musicVolume > VOLUME_MIN;

	// Initialize the SDL_audiolib library. Set the output sample rate to
	// 22kHz, the audio format to 16-bit signed, use 2 output channels
	// (stereo), and a 2KiB output buffer.
#ifdef USE_SDL3
	const AudioOptions &audioOptions = GetOptions().Audio;
	SDL_AudioSpec specHint = {};
	specHint.format = SDL_AUDIO_S16LE;
	specHint.channels = *audioOptions.channels;
	specHint.freq = static_cast<int>(*audioOptions.sampleRate);
	const SDL_AudioDeviceID resolvedId = SDL_OpenAudioDevice(audioOptions.device.id(), &specHint);
	if (resolvedId == 0) {
		LogError(LogCategory::Audio, "Failed to open audio device: {}", SDL_GetError());
		SDL_ClearError();
		return;
	}
	CurrentAudioDeviceId = resolvedId;
#else
	if (!Aulib::init(*GetOptions().Audio.sampleRate, AUDIO_S16, *GetOptions().Audio.channels, *GetOptions().Audio.bufferSize, *GetOptions().Audio.device)) {
		LogError(LogCategory::Audio, "Failed to initialize audio (Aulib::init): {}", SDL_GetError());
		return;
	}
	LogVerbose(LogCategory::Audio, "Aulib sampleRate={} channels={} frameSize={} format={:#x}",
	    Aulib::sampleRate(), Aulib::channelCount(), Aulib::frameSize(), Aulib::sampleFormat());
#endif
#ifdef __DREAMCAST__
	// (after SDL's audio has started: it clears the sound chip's memory)
	dc::ChipVoicesInit();
	dc::ChipSetSoundLevel(*GetOptions().Dreamcast.soundLevel);
#endif

	duplicateSoundsMutex.emplace();
	gbSndInited = true;
}

void snd_deinit()
{
	if (gbSndInited) {
#ifdef USE_SDL3
		const AudioOptions &audioOptions = GetOptions().Audio;
		SDL_CloseAudioDevice(audioOptions.device.id());
#else
#ifdef __DREAMCAST__
		dc::ChipVoicesShutdown();
#endif
		Aulib::quit();
#endif
		duplicateSoundsMutex = std::nullopt;
	}

	gbSndInited = false;
}

_music_id GetLevelMusic(dungeon_type dungeonType)
{
	switch (dungeonType) {
	case DTYPE_TOWN:
		return TMUSIC_TOWN;
	case DTYPE_CATHEDRAL:
		return TMUSIC_CATHEDRAL;
	case DTYPE_CATACOMBS:
		return TMUSIC_CATACOMBS;
	case DTYPE_CAVES:
		return TMUSIC_CAVES;
	case DTYPE_HELL:
		return TMUSIC_HELL;
	case DTYPE_NEST:
		return TMUSIC_NEST;
	case DTYPE_CRYPT:
		return TMUSIC_CRYPT;
	default:
		return TMUSIC_INTRO;
	}
}

void music_stop()
{
#ifdef __DREAMCAST__
	dc::AbandonReadAhead(/*music=*/true);
#endif
	music.Release();
	sgnMusicTrack = NUM_MUSIC;
}

void music_start(_music_id nTrack)
{
	const char *trackPath;

	assert(nTrack < NUM_MUSIC);
	music_stop();
	if (!gbMusicOn)
		return;
	if (HaveFullMusic())
		trackPath = MusicTracks[nTrack];
	else
		trackPath = SpawnMusicTracks[nTrack];

#ifdef DISABLE_STREAMING_MUSIC
	const bool stream = false;
#else
	const bool stream = true;
#endif
	if (!LoadAudioFile(trackPath, stream, music).has_value()) {
		music_stop();
		return;
	}

	music.SetVolume(*GetOptions().Audio.musicVolume, VOLUME_MIN, VOLUME_MAX);
	if (!music.Play(/*numIterations=*/0)) {
		LogError(LogCategory::Audio, "Aulib::Stream::play (from music_start): {}", SDL_GetError());
		music_stop();
		return;
	}

	sgnMusicTrack = nTrack;
}

#ifdef __DREAMCAST__
namespace {
/** 0: no fade running. 1: armed, starts at the next update. Otherwise the tick it started at. */
uint32_t MusicFadeStartMs = 0;
constexpr uint32_t MusicFadeMs = 1800;
} // namespace

void DcMusicStartFaded(_music_id nTrack)
{
	music_start(nTrack);
	if (!music.IsLoaded())
		return;
	music.SetVolume(VOLUME_MIN, VOLUME_MIN, VOLUME_MAX);
	MusicFadeStartMs = 1;
}

void DcMusicPauseForLoad()
{
	if (music.IsLoaded())
		music.Pause(250);
}

void DcMusicResumeAfterLoad()
{
	if (music.IsLoaded())
		music.Resume(1500);
}

void DcMusicFadeUpdate()
{
	if (MusicFadeStartMs == 0)
		return;
	if (!music.IsLoaded()) {
		MusicFadeStartMs = 0;
		return;
	}
	const uint32_t now = SDL_GetTicks() | 2U;
	if (MusicFadeStartMs == 1)
		MusicFadeStartMs = now;
	const uint32_t elapsed = now - MusicFadeStartMs;
	const int target = *GetOptions().Audio.musicVolume;
	if (elapsed >= MusicFadeMs) {
		music.SetVolume(target, VOLUME_MIN, VOLUME_MAX);
		MusicFadeStartMs = 0;
		return;
	}
	// (the scale is logarithmic: the first third of it is next to nothing, so start there)
	const int from = VOLUME_MIN + (target - VOLUME_MIN) / 3;
	music.SetVolume(from + static_cast<int>(static_cast<int64_t>(target - from) * elapsed / MusicFadeMs), VOLUME_MIN, VOLUME_MAX);
}
#endif

void sound_disable_music(bool disable)
{
	if (disable) {
		music_stop();
	} else if (sgnMusicTrack != NUM_MUSIC) {
		music_start(sgnMusicTrack);
	}
}

int sound_get_or_set_music_volume(int volume)
{
	if (volume == 1)
		return *GetOptions().Audio.musicVolume;

	GetOptions().Audio.musicVolume.SetValue(volume);
#ifdef __DREAMCAST__
	MusicFadeStartMs = 0;
#endif

	if (music.IsLoaded())
		music.SetVolume(*GetOptions().Audio.musicVolume, VOLUME_MIN, VOLUME_MAX);

	return *GetOptions().Audio.musicVolume;
}

int sound_get_or_set_sound_volume(int volume)
{
	if (volume == 1)
		return *GetOptions().Audio.soundVolume;

	GetOptions().Audio.soundVolume.SetValue(volume);

	return *GetOptions().Audio.soundVolume;
}

int SoundGetOrSetAudioCuesVolume(int volume)
{
	if (volume == 1)
		return *GetOptions().Audio.audioCuesVolume;

	GetOptions().Audio.audioCuesVolume.SetValue(volume);

	return *GetOptions().Audio.audioCuesVolume;
}

void music_mute()
{
	if (music.IsLoaded())
		music.Mute();
}

void music_unmute()
{
	if (music.IsLoaded())
		music.Unmute();
}

} // namespace devilution
