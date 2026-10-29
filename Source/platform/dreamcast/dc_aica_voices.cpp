/**
 * @file dc_aica_voices.cpp
 * @brief Sound effects played by the sound chip's own voices (see dc_aica_voices.hpp)
 *
 * The voices are programmed from here, the way SDL's driver programs its two (aica.h in
 * SDL's Dreamcast audio): no program runs on the chip's ARM, which SDL keeps idle. SDL's two
 * buffers sit at 0x11000-0x15000 of the chip's 2 MB; the sounds go above 0x20000.
 */
#ifdef __DREAMCAST__

#include "platform/dreamcast/dc_aica_voices.hpp"
#include "platform/dreamcast/dc_input_script.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>

#include <arch/irq.h>
#include <arch/timer.h>
#include <dc/sound/sound.h>
#include <dc/spu.h>
#include <kos/mutex.h>

namespace devilution {
namespace dc {

bool ChipVoicesDisabled = false;

} // namespace dc
} // namespace devilution

extern "C" unsigned int SDL_DC_AudioDirectLevel;

namespace devilution {
namespace dc {

namespace {

/** The voices' direct output level (0-15, 3 dB a step; 15 is full): ChipSetSoundLevel. */
uint32_t DirectLevel = 15;

constexpr uint32_t PoolStart = 0x20000;
constexpr int FirstVoice = 2;
constexpr int NumVoices = 64 - FirstVoice;
constexpr int MaxSounds = 2048;
constexpr uint32_t MaxFrames = 65534;
constexpr int IndexBits = 11;

struct Sound {
	uint32_t addr;
	uint32_t frames;
	uint32_t rate;
	/** 0: 16-bit samples, 1: 8-bit (the chip's PCMS field). */
	uint8_t format;
	bool used;
	uint16_t generation;
};

struct Voice {
	int sound = -1;
	uint64_t startMs = 0;
	uint64_t endMs = 0;
	/** The voice's key bit is set (it was started and not yet let go). */
	bool keyed = false;
	/** Its first register as last written, the key bits left out. */
	uint32_t control = 0;
};

bool Ready = false;
mutex_t Lock = MUTEX_INITIALIZER;
Sound Sounds[MaxSounds];
Voice Voices[NumVoices];
int NextFree = 0;
unsigned Plays = 0;
unsigned Stolen = 0;
unsigned Loaded = 0;
unsigned Refused = 0;

volatile uint32_t &ChannelReg(int channel, int offset)
{
	return *reinterpret_cast<volatile uint32_t *>(0xa0700000 + 0x80 * channel + offset);
}

/** Interrupts off and the G2 bus's write buffer empty, as SDL's driver does around its writes. */
class BusLock {
public:
	BusLock()
	    : irq_(irq_disable())
	{
		while ((*reinterpret_cast<volatile uint32_t *>(0xa05f688c) & 0x20) != 0) { }
	}
	~BusLock()
	{
		irq_restore(irq_);
	}

private:
	int irq_;
};

void WaitBus()
{
	const auto *fifo = reinterpret_cast<volatile uint32_t *>(0xa05f688c);
	for (int i = 0; i < 0x1800; i++) {
		if ((*fifo & 0x11) == 0)
			break;
	}
}

/**
 * One register write, with the bus's queue drained first. The queue holds 8 writes; KallistiOS
 * asks for a drain at least every 8 (g2bus.h), and a voice's start was 11 writes and more in a
 * row (plus one for each voice let go): on a console, past the queue's room, writes can be
 * lost - a sound that never starts, or starts wrong. Emulators take them all.
 */
void Put(int channel, int offset, uint32_t value)
{
	WaitBus();
	ChannelReg(channel, offset) = value;
}

/** The chip's pitch: 44100 * 2^octave * (1 + fraction / 1024). */
uint32_t FrequencyRegister(uint32_t rate)
{
	int octave = 0;
	uint32_t base = 44100;
	while (rate < base && octave > -8) {
		base >>= 1;
		octave--;
	}
	while (rate >= base * 2 && octave < 7) {
		base <<= 1;
		octave++;
	}
	uint32_t fraction = ((rate - base) * 1024 + base / 2) / base;
	if (fraction > 1023)
		fraction = 1023;
	return (static_cast<uint32_t>(octave & 0xF) << 11) | fraction;
}

uint64_t NowMs()
{
	return timer_ms_gettime64();
}

int IndexOf(int sound)
{
	const int index = sound & ((1 << IndexBits) - 1);
	if (sound < 0 || index >= MaxSounds || !Sounds[index].used || Sounds[index].generation != (sound >> IndexBits))
		return -1;
	return index;
}

/**
 * Key bits off for the voices whose sound has ended. Starting or stopping any voice applies
 * every voice's key bit again (KYONEX): a finished sound with its bit still set could start over.
 */
void LetGoOfFinished(uint64_t now)
{
	for (int v = 0; v < NumVoices; v++) {
		Voice &voice = Voices[v];
		if (voice.keyed && now >= voice.endMs) {
			Put(FirstVoice + v, 0, voice.control);
			voice.keyed = false;
		}
	}
}

void KeyOff(int v)
{
	Voice &voice = Voices[v];
	Put(FirstVoice + v, 0, voice.control | 0x8000);
	WaitBus();
	voice.keyed = false;
	voice.endMs = 0;
	voice.sound = -1;
}

uint32_t Read32(const uint8_t *p)
{
	return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t Read16(const uint8_t *p)
{
	return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

} // namespace

bool ChipVoicesReady()
{
	return Ready;
}

bool ChipWavParse(const uint8_t *head, size_t headBytes, size_t fileSize, ChipWav &wav)
{
	if (headBytes < 12 || std::memcmp(head, "RIFF", 4) != 0 || std::memcmp(head + 8, "WAVE", 4) != 0)
		return false;
	bool haveFormat = false;
	size_t at = 12;
	while (at + 8 <= headBytes) {
		const uint8_t *chunk = head + at;
		const uint32_t length = Read32(chunk + 4);
		const size_t body = at + 8;
		if (std::memcmp(chunk, "fmt ", 4) == 0 && length >= 16 && body + 16 <= headBytes) {
			if (Read16(head + body) != 1)
				return false; // not plain PCM
			wav.channels = Read16(head + body + 2);
			wav.rate = Read32(head + body + 4);
			wav.bits = Read16(head + body + 14);
			haveFormat = true;
		} else if (std::memcmp(chunk, "data", 4) == 0) {
			if (!haveFormat || body > fileSize)
				return false;
			wav.dataOffset = static_cast<uint32_t>(body);
			wav.dataBytes = static_cast<uint32_t>(std::min<size_t>(length, fileSize - body));
			return (wav.channels == 1 || wav.channels == 2) && (wav.bits == 8 || wav.bits == 16) && wav.rate >= 2000 && wav.rate <= 48000;
		}
		at = body + length + (length & 1);
	}
	return false;
}

void ChipSetSoundLevel(int db)
{
	// Voices started from now on, and SDL's two channels (music, speech, videos) at its next
	// buffer (SDL_dcaudio.c): loud music at full level crackled on a console (Brian, disc 17).
	DirectLevel = static_cast<uint32_t>(15 - std::clamp(-db / 3, 0, 14));
	SDL_DC_AudioDirectLevel = DirectLevel;
}

void ChipVoicesInit()
{
	if (ChipVoicesDisabled)
		return;
	NameWaitObject(&Lock, "sound chip");
	mutex_lock(&Lock);
	snd_mem_init(PoolStart);
	std::memset(Sounds, 0, sizeof(Sounds));
	for (Voice &voice : Voices)
		voice = {};
	{
		const BusLock bus;
		for (int v = 0; v < NumVoices; v++) {
			Put(FirstVoice + v, 0, 0x8000); // key bit off, applied
			Put(FirstVoice + v, 20, 0x1f);  // let go at once
			WaitBus();
		}
	}
	Ready = true;
	mutex_unlock(&Lock);
}

void ChipVoicesShutdown()
{
	if (!Ready)
		return;
	mutex_lock(&Lock);
	{
		const BusLock bus;
		for (int v = 0; v < NumVoices; v++) {
			if (Voices[v].keyed)
				KeyOff(v);
		}
	}
	for (Sound &sound : Sounds)
		sound.used = false;
	snd_mem_shutdown();
	Ready = false;
	mutex_unlock(&Lock);
}

int ChipSoundBegin(const ChipWav &wav)
{
	if (!Ready)
		return -1;
	const uint32_t frameBytes = wav.channels * (wav.bits / 8);
	const uint32_t frames = wav.dataBytes / frameBytes;
	if (frames == 0 || frames > MaxFrames) {
		Refused++;
		return -1;
	}
	// mono on the chip: 8-bit samples stay 8-bit (made signed), 16-bit stay 16-bit
	const uint32_t sampleBytes = wav.bits / 8;
	const uint32_t bytes = (frames * sampleBytes + 3) & ~3U;
	mutex_lock(&Lock);
	int index = -1;
	for (int i = 0; i < MaxSounds; i++) {
		const int candidate = (NextFree + i) % MaxSounds;
		if (!Sounds[candidate].used) {
			index = candidate;
			break;
		}
	}
	const uint32_t addr = index >= 0 ? snd_mem_malloc(bytes) : 0;
	if (addr == 0) {
		Refused++;
		mutex_unlock(&Lock);
		return -1;
	}
	Sound &sound = Sounds[index];
	sound.used = true;
	sound.addr = addr;
	sound.frames = frames;
	sound.rate = wav.rate;
	sound.format = wav.bits == 8 ? 1 : 0;
	sound.generation = static_cast<uint16_t>((sound.generation + 1) & 0x7fff);
	const int handle = index | (sound.generation << IndexBits);
	NextFree = (index + 1) % MaxSounds;
	Loaded++;
	mutex_unlock(&Lock);
	return handle;
}

void ChipSoundWrite(int handle, const ChipWav &wav, uint32_t firstFrame, const uint8_t *data, uint32_t frames)
{
	mutex_lock(&Lock);
	const int index = IndexOf(handle);
	const uint32_t addr = index >= 0 ? Sounds[index].addr : 0;
	const uint32_t total = index >= 0 ? Sounds[index].frames : 0;
	mutex_unlock(&Lock);
	if (addr == 0 || firstFrame >= total)
		return;
	frames = std::min(frames, total - firstFrame);
	const uint32_t frameBytes = wav.channels * (wav.bits / 8);
	const uint32_t sampleBytes = wav.bits / 8;
	// The copy, a piece at a time (each piece with interrupts off for a moment, inside spu_memload).
	alignas(32) uint8_t piece[1024];
	const uint32_t framesPerPiece = sizeof(piece) / sampleBytes;
	for (uint32_t done = 0; done < frames; done += framesPerPiece) {
		const uint32_t n = std::min(framesPerPiece, frames - done);
		const uint8_t *src = data + done * frameBytes;
		if (wav.bits == 8) {
			for (uint32_t i = 0; i < n; i++) {
				const int value = wav.channels == 1 ? src[i] : (src[2 * i] + src[2 * i + 1]) / 2;
				piece[i] = static_cast<uint8_t>(value ^ 0x80); // WAV's 8-bit is unsigned, the chip's signed
			}
		} else {
			auto *out = reinterpret_cast<int16_t *>(piece);
			for (uint32_t i = 0; i < n; i++) {
				if (wav.channels == 1) {
					out[i] = static_cast<int16_t>(Read16(src + 2 * i));
				} else {
					const int left = static_cast<int16_t>(Read16(src + 4 * i));
					const int right = static_cast<int16_t>(Read16(src + 4 * i + 2));
					out[i] = static_cast<int16_t>((left + right) / 2);
				}
			}
		}
		const uint32_t pieceBytes = (n * sampleBytes + 3) & ~3U;
		spu_memload(addr + (firstFrame + done) * sampleBytes, piece, pieceBytes);
	}
}

int ChipSoundLoad(const uint8_t *file, size_t size)
{
	ChipWav wav {};
	if (!ChipWavParse(file, size, size, wav))
		return -1;
	const int handle = ChipSoundBegin(wav);
	if (handle >= 0)
		ChipSoundWrite(handle, wav, 0, file + wav.dataOffset, wav.dataBytes / (wav.channels * (wav.bits / 8)));
	return handle;
}

void ChipSoundFree(int handle)
{
	mutex_lock(&Lock);
	const int index = IndexOf(handle);
	if (index >= 0) {
		{
			const BusLock bus;
			LetGoOfFinished(NowMs());
			for (int v = 0; v < NumVoices; v++) {
				if (Voices[v].sound == handle && Voices[v].keyed)
					KeyOff(v);
				if (Voices[v].sound == handle)
					Voices[v].sound = -1;
			}
		}
		snd_mem_free(Sounds[index].addr);
		Sounds[index].used = false;
	}
	mutex_unlock(&Lock);
}

void ChipSoundPlay(int handle, int attenuation, int pan, bool loop)
{
	mutex_lock(&Lock);
	const int index = IndexOf(handle);
	if (index < 0) {
		mutex_unlock(&Lock);
		return;
	}
	const Sound &sound = Sounds[index];
	const uint64_t now = NowMs();
	// A voice that is off first, then one whose sound has ended (its key bit still set)
	int chosen = -1;
	for (int v = 0; v < NumVoices && chosen < 0; v++) {
		if (!Voices[v].keyed)
			chosen = v;
	}
	for (int v = 0; v < NumVoices && chosen < 0; v++) {
		if (now >= Voices[v].endMs)
			chosen = v;
	}
	if (chosen < 0) {
		chosen = 0;
		for (int v = 1; v < NumVoices; v++) {
			if (Voices[v].startMs < Voices[chosen].startMs)
				chosen = v;
		}
		Stolen++;
	}
	attenuation = std::clamp(attenuation, 0, 255);
	pan = std::clamp(pan, -15, 15);
	const uint32_t panBits = pan < 0 ? (0x10U | static_cast<uint32_t>(-pan)) : static_cast<uint32_t>(pan);
	Voice &voice = Voices[chosen];
	const int channel = FirstVoice + chosen;
	{
		const BusLock bus;
		LetGoOfFinished(now);
		Put(channel, 0, voice.control | 0x8000); // this voice off first
		// The chip looks at the key bits once a sample (22.7 us): an off and an on inside one
		// sample are, to a voice still on, no change at all, and it does not start again. The
		// writes below took less than that, so on a console the first sound after a quiet
		// spell (its voice's last sound over but its key never let go) was often not heard:
		// a sarcophagus opened while exploring, the first swing of a fight (Brian, disc 15).
		// Emulators apply each write at once. Two samples' wait from the off reaching the chip.
		WaitBus();
		const uint64_t offAt = timer_us_gettime64();
		Put(channel, 8, 0);                       // loop start
		Put(channel, 12, sound.frames & 0xffff);  // end
		Put(channel, 24, FrequencyRegister(sound.rate));
		Put(channel, 36, panBits | (DirectLevel << 8));       // pan, direct level
		Put(channel, 40, 0x24 | (static_cast<uint32_t>(attenuation) << 8)); // filter off, volume
		Put(channel, 16, 0x1f);                   // no envelope
		Put(channel, 20, 0x1f);                   // let go at once
		Put(channel, 4, sound.addr & 0xffff);
		voice.control = (static_cast<uint32_t>(sound.format) << 7) | (sound.addr >> 16) | (loop ? 0x200U : 0U);
		WaitBus();
		while (timer_us_gettime64() - offAt < 50) { }
		Put(channel, 0, voice.control | 0xc000); // key on, applied
	}
	WaitBus();
	voice.sound = handle;
	voice.keyed = true;
	voice.startMs = now;
	voice.endMs = loop ? UINT64_MAX : now + (static_cast<uint64_t>(sound.frames) * 1000 + sound.rate - 1) / sound.rate + 20;
	Plays++;
	mutex_unlock(&Lock);
}

bool ChipSoundIsPlaying(int handle)
{
	if (handle < 0)
		return false;
	const uint64_t now = NowMs();
	mutex_lock(&Lock);
	bool playing = false;
	for (const Voice &voice : Voices) {
		if (voice.sound == handle && voice.keyed && now < voice.endMs) {
			playing = true;
			break;
		}
	}
	mutex_unlock(&Lock);
	return playing;
}

void ChipSoundStop(int handle)
{
	mutex_lock(&Lock);
	{
		const BusLock bus;
		LetGoOfFinished(NowMs());
		for (int v = 0; v < NumVoices; v++) {
			if (Voices[v].sound == handle && Voices[v].keyed)
				KeyOff(v);
		}
	}
	mutex_unlock(&Lock);
}

int ChipSoundLengthMs(int handle)
{
	mutex_lock(&Lock);
	const int index = IndexOf(handle);
	const int ms = index < 0 ? 0 : static_cast<int>(static_cast<uint64_t>(Sounds[index].frames) * 1000 / Sounds[index].rate);
	mutex_unlock(&Lock);
	return ms;
}

void ChipVoicesStats(unsigned *busy, unsigned *plays, unsigned *stolen, unsigned *loaded, unsigned *refused, unsigned *usedKb, unsigned *freeKb)
{
	const uint64_t now = NowMs();
	mutex_lock(&Lock);
	*busy = 0;
	for (const Voice &voice : Voices)
		*busy += voice.keyed && now < voice.endMs ? 1 : 0;
	*plays = Plays;
	*stolen = Stolen;
	*loaded = Loaded;
	*refused = Refused;
	Plays = Stolen = 0;
	uint32_t used = 0;
	for (const Sound &sound : Sounds) {
		if (sound.used)
			used += (sound.frames * (sound.format == 1 ? 1 : 2) + 31) & ~31U;
	}
	*usedKb = used / 1024;
	*freeKb = Ready ? snd_mem_available() / 1024 : 0;
	mutex_unlock(&Lock);
}

} // namespace dc
} // namespace devilution

#endif
