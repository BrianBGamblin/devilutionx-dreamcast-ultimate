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
/** Everything the sound chip plays this many dB (0, -3, ... -42) under full level. */
void ChipSetSoundLevel(int db);
/** Before SDL's audio stops: every voice silenced, the pool forgotten. */
void ChipVoicesShutdown();

/** The chip's voices are set up (and not switched off for the run). */
bool ChipVoicesReady();

/** Where a WAV file's samples are and what they are. */
struct ChipWav {
	uint32_t dataOffset;
	uint32_t dataBytes;
	uint32_t rate;
	uint16_t channels;
	uint16_t bits;
};
/**
 * Reads a WAV header from the start of a file (`headBytes` of it; the file is `fileSize` long).
 * @return false: not plain PCM the chip can play, or its sample data does not start within `head`
 */
bool ChipWavParse(const uint8_t *head, size_t headBytes, size_t fileSize, ChipWav &wav);
/**
 * Room in the chip's memory for a sound (mono: stereo is mixed down as it is written).
 * @return the sound's number, or -1: too long for the chip (65534 samples), or no room
 */
int ChipSoundBegin(const ChipWav &wav);
/**
 * Copies `frames` of the file's sample data (from frame `firstFrame` on) into the sound's memory.
 * The chip's memory is written a word at a time: every piece but the last must end on a 4-byte
 * boundary there (pieces of 4096 file bytes do).
 */
void ChipSoundWrite(int sound, const ChipWav &wav, uint32_t firstFrame, const uint8_t *data, uint32_t frames);
/**
 * Copies a whole WAV file in memory into the chip's memory.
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
