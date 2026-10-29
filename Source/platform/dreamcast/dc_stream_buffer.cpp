/**
 * @file dc_stream_buffer.cpp
 * @brief Read-ahead for audio that is streamed from the disc
 */
#ifdef __DREAMCAST__

#include "dc_stream_buffer.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>

#include <kos/mutex.h>
#include <kos/sem.h>
#include <kos/thread.h>
#include <arch/timer.h>

#include "dc_input_script.hpp"
#include "dc_vram_heap.hpp"

namespace devilution {
namespace dc {

namespace {

/** What an empty ring is given first, and what a new stream waits for before it starts. */
constexpr size_t FirstFetch = 32 * 2048;

struct ReadAhead {
	const char *label;
	size_t capacity;

	uint8_t *ring = nullptr;
	/** From the stream's opening until its reader thread has let go of everything (Close does not wait for that). */
	volatile bool inUse = false;

	SDL_RWops *inner = nullptr;
	/** Guards the ring and the positions. Never held across a drive read. */
	mutex_t stateMutex = MUTEX_INITIALIZER;
	/** Held by the reader thread while it reads from the drive. */
	mutex_t ioMutex = MUTEX_INITIALIZER;
	/** Where a seek wants the drive to go next (-1: nowhere): the reader moves it, so a seek does not wait for a drive read. */
	int64_t pendingSeek = -1;
	/**
	 * The ring's own reader, made once with it: a thread made for each stream and left to end
	 * by itself (so Close need not wait for its drive read) was freed by KallistiOS's reaper only
	 * when the busy game let that run; in a co-op fight a dozen of them held 150 KB of the heap
	 * and broke it into pieces (verify v41: out of memory). It sleeps on `wake` between streams.
	 */
	kthread_t *thread = nullptr;
	semaphore_t wake = SEM_INITIALIZER(0);
	volatile bool quit = false;
	/** About to be closed (AbandonReadAhead): seeks and reads no longer wait for the drive. */
	volatile bool abandoned = false;

	size_t head = 0;  // ring index of the next byte to hand out
	size_t count = 0; // bytes in the ring
	int64_t readPos = 0;  // file position of the next byte to hand out
	int64_t fetchPos = 0; // file position the drive will read next
	int64_t fileSize = 0;
	uint32_t generation = 0; // bumped by a seek: a read that was in flight is thrown away

	// The consumer's own copy of the next few KB (touched by the consuming thread only).
	// `readPos` is the file position after it.
	size_t localPos = 0;
	size_t localLen = 0;
	uint8_t local[4096];
};

ReadAhead Buffers[] = {
	// Music: about 2 s of the stereo tracks, 4 s of the mono ones. Speech: 2 s or more, two of
	// them: a speech line stopped for the next one (the hero's cry at every hit he takes) is still
	// being let go of by its reader while the next one starts.
	{ "music", 192 * 1024 },
	{ "speech", 64 * 1024 },
	{ "speech2", 64 * 1024 },
};

unsigned Waits = 0;

/** Test runs only: what the streams do (RA lines), to line up with a recording of the sound. */
#define RA_TRACE(...) \
	do { \
		if (TestScriptOnDisc()) \
			std::printf(__VA_ARGS__); \
	} while (false)
} // namespace
bool TestNoVideoReadAhead = false;
namespace {

/**
 * Fetches when the ring is down to half, and then everything there is room for in one go.
 * Topping it up 32 KB at a time, as the first version did, meant that while the game was
 * loading something the drive went to and fro between the two all the time, a seek each way:
 * the load took far longer and the ring still ran dry. An empty ring gets a first 64 KB at
 * once, so a stream starts (or recovers) quickly.
 */
void ServeStream(ReadAhead *ra);

void *ReaderThread(void *param)
{
	auto *ra = static_cast<ReadAhead *>(param);
	{
		// (all of the stack but the top, where this function already is: StreamReaderStackPeak)
		kthread_t *self = thd_get_current();
		if (self->stack != nullptr && self->stack_size > 2048)
			std::memset(self->stack, 0xA5, self->stack_size - 2048);
	}
	for (;;) {
		sem_wait(&ra->wake);
		ServeStream(ra);
		RA_TRACE("RA t=%u %s reader done\n", static_cast<unsigned>(timer_ms_gettime64()), ra->label);
		// (Close does not wait for this: the file and the ring are let go of here)
		SDL_RWclose(ra->inner);
		ra->inner = nullptr;
		ra->inUse = false;
	}
	return nullptr;
}

/** Reads ahead for one stream, until it is closed. */
void ServeStream(ReadAhead *ra)
{
	bool filling = true;
	while (!ra->quit) {
		mutex_lock(&ra->stateMutex);
		const int64_t seekTo = ra->pendingSeek;
		ra->pendingSeek = -1;
		const size_t room = ra->capacity - ra->count;
		const bool more = ra->fetchPos < ra->fileSize;
		const uint32_t generation = ra->generation;
		const size_t tail = (ra->head + ra->count) % ra->capacity;
		if (ra->count * 2 <= ra->capacity)
			filling = true;
		// one stretch of the ring's memory, whole sectors (so the drive's reads stay
		// aligned) except for the last bytes of the file
		size_t want = std::min(room, ra->capacity - tail);
		if (ra->count == 0)
			want = std::min(want, FirstFetch);
		if (more && static_cast<int64_t>(want) >= ra->fileSize - ra->fetchPos)
			want = static_cast<size_t>(ra->fileSize - ra->fetchPos);
		else
			want &= ~static_cast<size_t>(2047);
		mutex_unlock(&ra->stateMutex);
		if (seekTo >= 0) {
			RA_TRACE("RA t=%u %s reader seeks to %d\n", static_cast<unsigned>(timer_ms_gettime64()), ra->label, static_cast<int>(seekTo));
			mutex_lock(&ra->ioMutex);
			SDL_RWseek(ra->inner, static_cast<int>(seekTo), RW_SEEK_SET);
			mutex_unlock(&ra->ioMutex);
			filling = true;
			continue;
		}
		if (!more || want == 0)
			filling = false;
		if (!filling) {
			thd_sleep(5);
			continue;
		}

		// Straight into the ring: the audio thread only touches what `count` covers, and
		// this is beyond it.
		mutex_lock(&ra->ioMutex);
		size_t got = 0;
		const uint64_t readStart = timer_ms_gettime64();
		if (generation == ra->generation)
			got = SDL_RWread(ra->inner, ra->ring + tail, 1, want);
		mutex_unlock(&ra->ioMutex);
		RA_TRACE("RA t=%u %s read %u at %d tail %u got %u in %u ms%s\n", static_cast<unsigned>(readStart), ra->label, static_cast<unsigned>(want), static_cast<int>(ra->fetchPos), static_cast<unsigned>(tail), static_cast<unsigned>(got), static_cast<unsigned>(timer_ms_gettime64() - readStart), generation == ra->generation ? "" : " (thrown away)");

		mutex_lock(&ra->stateMutex);
		if (generation == ra->generation) {
			if (got == 0) {
				// a read error: treat what is left as missing rather than spin on it
				ra->fileSize = ra->fetchPos;
			} else {
				ra->count += got;
				ra->fetchPos += static_cast<int64_t>(got);
			}
		}
		mutex_unlock(&ra->stateMutex);
	}
}

ReadAhead *Self(SDL_RWops *context)
{
	return static_cast<ReadAhead *>(context->hidden.unknown.data1);
}

/** Takes up to `want` bytes out of the ring; `atEnd` says whether the file ends there. */
size_t TakeFromRing(ReadAhead *ra, uint8_t *out, size_t want, bool &atEnd)
{
	mutex_lock(&ra->stateMutex);
	const size_t take = std::min(want, ra->count);
	const size_t first = std::min(take, ra->capacity - ra->head);
	std::memcpy(out, ra->ring + ra->head, first);
	std::memcpy(out + first, ra->ring, take - first);
	ra->head += take;
	if (ra->head >= ra->capacity)
		ra->head -= ra->capacity;
	ra->count -= take;
	ra->readPos += static_cast<int64_t>(take);
	atEnd = ra->readPos >= ra->fileSize;
	mutex_unlock(&ra->stateMutex);
	return take;
}

int Read(SDL_RWops *context, void *ptr, int size, int maxnum)
{
	ReadAhead *ra = Self(context);
	if (size <= 0 || maxnum <= 0)
		return 0;
	auto *out = static_cast<uint8_t *>(ptr);
	size_t need = static_cast<size_t>(size) * static_cast<size_t>(maxnum);
	size_t done = 0;
	bool waited = false;
	while (need > 0) {
		// Small reads come out of the stream's own few KB without a lock: the video decoder
		// asks for its data a byte at a time, and a lock per byte cost more than the decoding.
		if (ra->localPos < ra->localLen) {
			const size_t take = std::min(need, ra->localLen - ra->localPos);
			std::memcpy(out + done, ra->local + ra->localPos, take);
			ra->localPos += take;
			done += take;
			need -= take;
			continue;
		}
		bool atEnd = false;
		size_t got;
		if (need >= sizeof(ra->local)) {
			got = TakeFromRing(ra, out + done, need, atEnd);
			done += got;
			need -= got;
			ra->localPos = ra->localLen = 0;
		} else {
			got = TakeFromRing(ra, ra->local, sizeof(ra->local), atEnd);
			ra->localPos = 0;
			ra->localLen = got;
		}
		if (got != 0)
			continue;
		if (atEnd || ra->abandoned)
			break;
		// The ring ran dry: the drive has been busy elsewhere for longer than it holds.
		if (!waited) {
			waited = true;
			Waits++;
			RA_TRACE("RA t=%u %s dry at %d\n", static_cast<unsigned>(timer_ms_gettime64()), ra->label, static_cast<int>(ra->readPos));
		}
		thd_sleep(2);
	}
	return static_cast<int>(done / static_cast<size_t>(size));
}

int Seek(SDL_RWops *context, int offset, int whence)
{
	ReadAhead *ra = Self(context);
	if (ra->abandoned)
		return offset < 0 ? 0 : offset;
	// (the reader's position in the file is behind the ring's by what the small buffer holds)
	const int64_t localStart = ra->readPos - static_cast<int64_t>(ra->localLen);
	int64_t target = offset;
	if (whence == RW_SEEK_CUR)
		target += localStart + static_cast<int64_t>(ra->localPos);
	else if (whence == RW_SEEK_END)
		target += ra->fileSize;
	target = std::clamp<int64_t>(target, 0, ra->fileSize);
	if (ra->localLen != 0 && target >= localStart && target <= ra->readPos) {
		// Inside the small buffer, forwards or back (the decoders step back a little after
		// looking at a header: that used to throw the whole ring away).
		ra->localPos = static_cast<size_t>(target - localStart);
		return static_cast<int>(target);
	}
	ra->localPos = ra->localLen = 0;

	mutex_lock(&ra->stateMutex);
	if (target >= ra->readPos && target <= ra->readPos + static_cast<int64_t>(ra->count)) {
		// Inside what is buffered (the decoders skip ahead a little while reading headers).
		const size_t skip = static_cast<size_t>(target - ra->readPos);
		ra->head = (ra->head + skip) % ra->capacity;
		ra->count -= skip;
		ra->readPos = target;
		mutex_unlock(&ra->stateMutex);
		return static_cast<int>(target);
	}
	// Elsewhere (a loop back to the start): drop the ring, and the reader moves the drive's
	// position before its next read. (Waiting here for a read in flight to finish, as before,
	// stopped the thread that seeked - the game itself, when it started a speech line again -
	// for as long as the drive took, seconds on a console busy with other files.)
	// Whole chunks only, so the drive reads keep going straight into the aligned buffer.
	const int64_t fetchFrom = target - (target % static_cast<int64_t>(2048));
	RA_TRACE("RA t=%u %s seek from %d to %d\n", static_cast<unsigned>(timer_ms_gettime64()), ra->label, static_cast<int>(ra->readPos), static_cast<int>(target));
	ra->pendingSeek = fetchFrom;
	ra->fetchPos = fetchFrom;
	ra->readPos = fetchFrom;
	ra->head = 0;
	ra->count = 0;
	ra->generation++;
	mutex_unlock(&ra->stateMutex);

	// Throw away the bytes between the sector boundary and the target.
	uint8_t skipped[256];
	int64_t left = target - fetchFrom;
	while (left > 0) {
		const int n = Read(context, skipped, 1, static_cast<int>(std::min<int64_t>(left, sizeof(skipped))));
		if (n <= 0)
			break;
		left -= n;
	}
	return static_cast<int>(target - left);
}

int Write(SDL_RWops * /*context*/, const void * /*ptr*/, int /*size*/, int /*num*/)
{
	return 0;
}

int Close(SDL_RWops *context)
{
	// The reader lets go of the file and the ring when it sees `quit`: waiting for it here
	// waited for its drive read in flight (the game stopped while a speech line was cut short
	// by the next).
	ReadAhead *ra = Self(context);
	RA_TRACE("RA t=%u %s close at %d of %d\n", static_cast<unsigned>(timer_ms_gettime64()), ra->label, static_cast<int>(ra->readPos), static_cast<int>(ra->fileSize));
	ra->abandoned = true;
	ra->quit = true;
	SDL_FreeRW(context);
	return 0;
}

bool Prepare(ReadAhead &ra)
{
	if (ra.ring == nullptr) {
		// Kept for good once made. Spare video memory first: the main heap is the tight one.
		ra.ring = static_cast<uint8_t *>(VramAlloc(ra.capacity, /*high=*/true));
		if (ra.ring == nullptr)
			ra.ring = static_cast<uint8_t *>(memalign(32, ra.capacity));
	}
	if (ra.ring != nullptr && ra.thread == nullptr) {
		kthread_attr_t attr {};
		attr.stack_size = 16 * 1024;
		// Above the game (PRIO_DEFAULT): on a console the game uses every millisecond it is
		// given, and a reader that has to queue behind it lets the ring run dry.
		attr.prio = PRIO_DEFAULT - 1;
		attr.label = ra.label;
		attr.create_detached = true;
		ra.thread = thd_create_ex(&attr, ReaderThread, &ra);
	}
	return ra.ring != nullptr && ra.thread != nullptr;
}

} // namespace

SDL_RWops *WrapWithReadAhead(SDL_RWops *inner)
{
	if (inner == nullptr)
		return nullptr;
	const int size = SDL_RWseek(inner, 0, RW_SEEK_END);
	SDL_RWseek(inner, 0, RW_SEEK_SET);
	if (size <= 0)
		return inner;

	// Music gets the large ring, speech the small one; a second stream of a kind (two
	// speeches overlapping for a moment) reads the disc directly as before.
	ReadAhead *chosen = nullptr;
	if (size >= 1024 * 1024) {
		chosen = &Buffers[0];
	} else {
		for (int i = 1; i < 3 && chosen == nullptr; i++) {
			if (!Buffers[i].inUse)
				chosen = &Buffers[i];
		}
	}
	if (chosen != nullptr && chosen->inUse && chosen->quit) {
		// Closed a moment ago (a track or video right after the last): Close does not wait for
		// its reader's drive read in flight, so wait here for the reader to let go. Without the
		// ring the stream read the drive from the audio thread, which a console cannot keep up
		// with: the whole track crackled (Brian, disc 17: the menu music and the credits).
		for (int waitedMs = 0; chosen->inUse && waitedMs < 3000; waitedMs += 2)
			thd_sleep(2);
	}
	if (chosen == nullptr || chosen->inUse || !Prepare(*chosen)) {
		std::printf("READAHEAD none for a stream of %d bytes (%s)\n", size, chosen == nullptr ? "both speech rings busy" : chosen->inUse ? "ring busy" : "no ring");
		return inner;
	}
	ReadAhead &ra = *chosen;
	SDL_RWops *wrapped = SDL_AllocRW();
	if (wrapped == nullptr)
		return inner;

	ra.inUse = true;
	ra.inner = inner;
	ra.quit = false;
	ra.abandoned = false;
	ra.head = 0;
	ra.count = 0;
	ra.readPos = 0;
	ra.fetchPos = 0;
	ra.fileSize = size;
	ra.pendingSeek = -1;
	ra.generation++;
	ra.localPos = 0;
	ra.localLen = 0;

	wrapped->seek = Seek;
	wrapped->read = Read;
	wrapped->write = Write;
	wrapped->close = Close;
	wrapped->hidden.unknown.data1 = &ra;

	RA_TRACE("RA t=%u %s open %d bytes\n", static_cast<unsigned>(timer_ms_gettime64()), ra.label, size);
	sem_signal(&ra.wake);

	// Wait here, in the thread that asked for the sound, until the first stretch is in: the
	// audio thread would otherwise sit on the empty ring while the drive seeks to the file,
	// and every sound that is playing would stop with it.
	const size_t enough = std::min<size_t>({ static_cast<size_t>(size), FirstFetch, ra.capacity });
	for (int waitedMs = 0; waitedMs < 3000; waitedMs += 5) {
		mutex_lock(&ra.stateMutex);
		const bool ready = ra.count >= enough || ra.fetchPos >= ra.fileSize;
		mutex_unlock(&ra.stateMutex);
		if (ready)
			break;
		thd_sleep(5);
	}
	return wrapped;
}

void AbandonReadAhead(bool music)
{
	for (int i = music ? 0 : 1; i < (music ? 1 : 3); i++) {
		if (Buffers[i].inUse)
			Buffers[i].abandoned = true;
	}
}

void InitStreamBuffers()
{
	for (ReadAhead &ra : Buffers) {
		Prepare(ra);
		NameWaitObject(&ra.stateMutex, ra.label);
		NameWaitObject(&ra.ioMutex, ra.label);
	}
}

size_t StreamReaderStackPeak()
{
	size_t peak = 0;
	for (const ReadAhead &ra : Buffers) {
		const kthread_t *thread = ra.thread;
		if (thread == nullptr || thread->stack == nullptr)
			continue;
		const auto *stack = static_cast<const uint8_t *>(thread->stack);
		size_t untouched = 0;
		while (untouched < thread->stack_size && stack[untouched] == 0xA5)
			untouched++;
		peak = std::max(peak, thread->stack_size - untouched);
	}
	return peak;
}

unsigned StreamBufferWaits()
{
	return Waits;
}

} // namespace dc
} // namespace devilution

#endif
