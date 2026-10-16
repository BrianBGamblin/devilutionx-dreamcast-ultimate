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

namespace {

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
			ChannelReg(FirstVoice + v, 0) = voice.control;
			voice.keyed = false;
		}
	}
}

void KeyOff(int v)
{
	Voice &voice = Voices[v];
	ChannelReg(FirstVoice + v, 0) = voice.control | 0x8000;
	WaitBus();
	voice.keyed = false;
	voice.endMs = 0;
	voice.sound = -1;
}

struct WavInfo {
	const uint8_t *data;
	uint32_t bytes;
	uint32_t rate;
	uint16_t channels;
	uint16_t bits;
};

uint32_t Read32(const uint8_t *p)
{
	return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t Read16(const uint8_t *p)
{
	return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

bool ParseWav(const uint8_t *file, size_t size, WavInfo &info)
{
	if (size < 12 || std::memcmp(file, "RIFF", 4) != 0 || std::memcmp(file + 8, "WAVE", 4) != 0)
		return false;
	bool haveFormat = false;
	size_t at = 12;
	while (at + 8 <= size) {
		const uint8_t *chunk = file + at;
		const uint32_t length = Read32(chunk + 4);
		const size_t body = at + 8;
		if (std::memcmp(chunk, "fmt ", 4) == 0 && length >= 16 && body + 16 <= size) {
			if (Read16(file + body) != 1)
				return false; // not plain PCM
			info.channels = Read16(file + body + 2);
			info.rate = Read32(file + body + 4);
			info.bits = Read16(file + body + 14);
			haveFormat = true;
		} else if (std::memcmp(chunk, "data", 4) == 0) {
			if (!haveFormat)
				return false;
			info.data = file + body;
			info.bytes = static_cast<uint32_t>(std::min<size_t>(length, size - body));
			return (info.channels == 1 || info.channels == 2) && (info.bits == 8 || info.bits == 16) && info.rate >= 2000 && info.rate <= 48000;
		}
		at = body + length + (length & 1);
	}
	return false;
}

} // namespace

void ChipVoicesInit()
{
	if (ChipVoicesDisabled)
		return;
	mutex_lock(&Lock);
	snd_mem_init(PoolStart);
	std::memset(Sounds, 0, sizeof(Sounds));
	for (Voice &voice : Voices)
		voice = {};
	{
		const BusLock bus;
		for (int v = 0; v < NumVoices; v++) {
			ChannelReg(FirstVoice + v, 0) = 0x8000; // key bit off, applied
			ChannelReg(FirstVoice + v, 20) = 0x1f;  // let go at once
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

int ChipSoundLoad(const uint8_t *file, size_t size)
{
	if (!Ready)
		return -1;
	WavInfo wav {};
	if (!ParseWav(file, size, wav))
		return -1;
	const uint32_t frameBytes = wav.channels * (wav.bits / 8);
	const uint32_t frames = wav.bytes / frameBytes;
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

	// The copy, a piece at a time (each piece with interrupts off for a moment, inside spu_memload).
	alignas(32) uint8_t piece[1024];
	const uint32_t framesPerPiece = sizeof(piece) / sampleBytes;
	for (uint32_t done = 0; done < frames; done += framesPerPiece) {
		const uint32_t n = std::min(framesPerPiece, frames - done);
		const uint8_t *src = wav.data + done * frameBytes;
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
		spu_memload(addr + done * sampleBytes, piece, pieceBytes);
	}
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
	int chosen = -1;
	for (int v = 0; v < NumVoices && chosen < 0; v++) {
		if (!Voices[v].keyed || now >= Voices[v].endMs)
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
		ChannelReg(channel, 0) = voice.control | 0x8000; // this voice off first
		ChannelReg(channel, 8) = 0;                       // loop start
		ChannelReg(channel, 12) = sound.frames & 0xffff;  // end
		ChannelReg(channel, 24) = FrequencyRegister(sound.rate);
		ChannelReg(channel, 36) = panBits | (0xfU << 8);              // pan, full direct level
		ChannelReg(channel, 40) = 0x24 | (static_cast<uint32_t>(attenuation) << 8); // filter off, volume
		ChannelReg(channel, 16) = 0x1f;                   // no envelope
		ChannelReg(channel, 20) = 0x1f;                   // let go at once
		ChannelReg(channel, 4) = sound.addr & 0xffff;
		voice.control = (static_cast<uint32_t>(sound.format) << 7) | (sound.addr >> 16) | (loop ? 0x200U : 0U);
		ChannelReg(channel, 0) = voice.control | 0xc000; // key on, applied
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
