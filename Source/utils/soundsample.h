#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "engine/sound_defs.hpp"
#include "utils/stdcompat/shared_ptr_array.hpp"

#ifndef USE_SDL3
// Forward-declares Aulib::Stream to avoid adding dependencies
// on SDL_audiolib to every user of this header.
namespace Aulib {
class Stream;
} // namespace Aulib
#endif

#ifdef __DREAMCAST__
/** Sounds may be FLAC files: <name>.flac is looked for before <name>.wav. */
#define DEVILUTIONX_FLAC_AUDIO
#include "platform/dreamcast/dc_aica_voices.hpp"
#endif

namespace devilution {

class SoundSample final {
public:
	SoundSample() = default;
	SoundSample(SoundSample &&) noexcept = default;
	SoundSample &operator=(SoundSample &&) noexcept = default;

	[[nodiscard]] bool IsLoaded() const
	{
#ifdef __DREAMCAST__
		if (chip_.has())
			return true;
#endif
#ifdef USE_SDL3
		return false;
#else
		return stream_ != nullptr;
#endif
	}

	void Release();
	bool IsPlaying();

	// Returns 0 on success.
	int SetChunkStream(std::string filePath, bool isMp3, bool logErrors = true);

#ifndef USE_SDL3
	void SetFinishCallback(std::function<void(Aulib::Stream &)> &&callback);
#endif

	/**
	 * @brief Sets the sample's WAV, FLAC, or Ogg/Vorbis data.
	 * @param fileData Buffer containing the data
	 * @param dwBytes Length of buffer
	 * @param isMp3 Whether the data is an MP3
	 * @return 0 on success, -1 otherwise
	 */
	int SetChunk(ArraySharedPtr<std::uint8_t> fileData, std::size_t dwBytes, bool isMp3);

	/** The sample's bytes (not for streamed sounds), to tell where they are kept. */
	[[nodiscard]] const std::uint8_t *FileData() const
	{
		return file_data_.get();
	}

	[[nodiscard]] bool IsStreaming() const
	{
#ifdef __DREAMCAST__
		if (chip_.has())
			return false;
#endif
		return file_data_ == nullptr;
	}

	int DuplicateFrom(const SoundSample &other)
	{
		if (other.IsStreaming())
			return SetChunkStream(other.file_path_, other.isMp3_);
		return SetChunk(other.file_data_, other.file_data_size_, other.isMp3_);
	}

	/**
	 * @brief Start playing the sound for a given number of iterations (0 means loop).
	 */
	bool Play(int numIterations = 1);

	/**
	 * @brief Start playing the sound with the given sound and user volume, and a stereo position.
	 */
	bool PlayWithVolumeAndPan(int logSoundVolume, int logUserVolume, int logPan)
	{
		SetVolume(logSoundVolume + logUserVolume * (ATTENUATION_MIN / VOLUME_MIN), ATTENUATION_MIN, 0);
		SetStereoPosition(logPan);
		return Play();
	}

	/**
	 * @brief Stop playing the sound
	 */
	void Stop();

	void SetVolume(int logVolume, int logMin, int logMax);
	void SetStereoPosition(int logPan);

	void Mute();
	void Unmute();
#ifdef __DREAMCAST__
	/** Fades out and stops asking for data (a stream then leaves the drive alone); and back. */
	void Pause(int fadeMs);
	void Resume(int fadeMs);
#endif

	/**
	 * @return Audio duration in ms
	 */
	int GetLength() const;

#ifdef __DREAMCAST__
	/** Played by the sound chip's own voices (dc_aica_voices.hpp): a second play is another voice, not a copy of the sample. */
	[[nodiscard]] bool PlaysOnChip() const
	{
		return chip_.has();
	}
	/** The sound is in the sound chip's memory only: nothing for the processor to play from. */
	void SetChip(dc::ChipSoundHandle &&chip);
#endif

private:
#ifdef __DREAMCAST__
	dc::ChipSoundHandle chip_;
	/** For the chip: total level (0.375 dB steps) and pan (3 dB steps), from SetVolume and SetStereoPosition. */
	int chipAttenuation_ = 0;
	int chipPan_ = 0;
#endif
	// Non-streaming audio fields:
	ArraySharedPtr<std::uint8_t> file_data_;
	std::size_t file_data_size_;

	// Set for streaming audio to allow for duplicating it:
	std::string file_path_;

	bool isMp3_;

#ifndef USE_SDL3
	std::unique_ptr<Aulib::Stream> stream_;
#endif
};

} // namespace devilution
