/**
 * @file dc_aica_voices.hpp
 * @brief Sound effects played by the sound chip's own voices
 *
 * SDL hands the sound chip one stereo stream (voices 0 and 1) that the processor has mixed:
 * every effect decoded, resampled and summed there, a few percent of the processor in a fight.
 * Effects that fit (plain WAV, at most 65534 samples) are instead copied into the chip's own
 * memory once and played by voices 2-63, which the chip mixes itself. Music, speech (FLAC) and
 * the videos' sound stay on SDL's stream.
 */
#pragma once

#ifdef __DREAMCAST__

#include <cstddef>
#include <cstdint>

namespace devilution {
namespace dc {

/** Set before the sound starts (script `n 1048576`): every effect mixed by the processor, as before. */
extern bool ChipVoicesDisabled;

/** After SDL's audio has started (it clears the chip's memory): an empty pool and idle voices. */
void ChipVoicesInit();
/** Before SDL's audio stops: every voice silenced, the pool forgotten. */
void ChipVoicesShutdown();

/**
 * Copies a WAV file's samples into the chip's memory.
 * @return the sound's number, or -1: not a WAV the chip can play, or no room (the processor plays it)
 */
int ChipSoundLoad(const uint8_t *file, size_t size);
/** Silences the sound's voices and gives its memory back. */
void ChipSoundFree(int sound);
/**
 * Plays the sound on a free voice (or the one that started longest ago).
 * @param attenuation the chip's total level: 0 is full volume, 255 the quietest, 0.375 dB a step
 * @param pan -15 (left only) to 15 (right only), 3 dB a step
 */
void ChipSoundPlay(int sound, int attenuation, int pan, bool loop);
bool ChipSoundIsPlaying(int sound);
void ChipSoundStop(int sound);
int ChipSoundLengthMs(int sound);

/** For the script's report: voices sounding now, plays and voices taken over since the last call, sounds loaded and refused, sound memory in use and free. */
void ChipVoicesStats(unsigned *busy, unsigned *plays, unsigned *stolen, unsigned *loaded, unsigned *refused, unsigned *usedKb, unsigned *freeKb);

/** Holds a sound's number and gives the sound back when it goes (moves with the sample). */
class ChipSoundHandle {
public:
	ChipSoundHandle() = default;
	explicit ChipSoundHandle(int sound)
	    : sound_(sound)
	{
	}
	ChipSoundHandle(ChipSoundHandle &&other) noexcept
	    : sound_(other.sound_)
	{
		other.sound_ = -1;
	}
	ChipSoundHandle &operator=(ChipSoundHandle &&other) noexcept
	{
		if (this != &other) {
			reset();
			sound_ = other.sound_;
			other.sound_ = -1;
		}
		return *this;
	}
	ChipSoundHandle(const ChipSoundHandle &) = delete;
	ChipSoundHandle &operator=(const ChipSoundHandle &) = delete;
	~ChipSoundHandle()
	{
		reset();
	}
	void reset()
	{
		if (sound_ >= 0)
			ChipSoundFree(sound_);
		sound_ = -1;
	}
	[[nodiscard]] int get() const
	{
		return sound_;
	}
	[[nodiscard]] bool has() const
	{
		return sound_ >= 0;
	}

private:
	int sound_ = -1;
};

} // namespace dc
} // namespace devilution

#endif
