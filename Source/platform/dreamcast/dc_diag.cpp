/**
 * @file dc_diag.cpp
 * @brief Power-on checks and on-screen reports for running on a real console, where there is no log to read
 */

#ifdef __DREAMCAST__

#include "dc_diag.hpp"
#include "dc_vram_heap.hpp"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <arch/cache.h>
#include <arch/timer.h>
#include <dc/biosfont.h>
#include <dc/maple.h>
#include <dc/maple/controller.h>
#include <dc/pvr.h>
#include <dc/video.h>
#include <dc/vmufs.h>
#include <kos/thread.h>

#include "dc_init.hpp"
#include "dc_perf.hpp"
#include "dc_video.h"

extern "C" void *SDL_DC_AudioThread(void);

namespace devilution {
namespace dc {

namespace {

// The video-memory heap of dc_vram_heap.cpp, through the cached and the uncached address range.
constexpr uintptr_t HeapCached = 0x85260000;
constexpr uintptr_t HeapUncached = 0xa5260000;
constexpr size_t HeapSize = 0x780000 - 0x260000;
constexpr size_t TestBytes = 64 * 1024; // four times the data cache, so the test cannot pass from cache alone
constexpr size_t SpeedBytes = 256 * 1024;

int ReportLine = 0;

uint32_t Pattern(uint32_t index, uint32_t seed)
{
	return (index * 2654435761U) ^ seed;
}

/**
 * Writes cached data back and drops it from the cache. KOS's dcache_purge_range hands anything
 * over 39 KB to dcache_purge_all, which on a console neither writes back nor invalidates a line
 * whose tag is not zero: the first version of this test compared against data that was still
 * sitting in the cache, and failed on every real console. (An emulator has no cache.)
 */
void Purge(uintptr_t address, size_t size)
{
	constexpr size_t Step = 8 * 1024;
	for (size_t done = 0; done < size; done += Step)
		dcache_purge_range(address + done, size - done < Step ? size - done : Step);
}

struct Mismatch {
	uint32_t address;
	uint32_t expected;
	uint32_t got;
};

template <typename T>
bool Compare(const volatile T *memory, size_t count, uint32_t seed, Mismatch &mismatch, size_t firstInLine = 0)
{
	constexpr size_t PerLine = 32 / sizeof(T);
	for (size_t line = 0; line < count; line += PerLine) {
		// `firstInLine` picks which part of a cache line is touched first: a line is fetched
		// starting at the address that missed and wrapping round, not from its beginning.
		for (size_t k = 0; k < PerLine; k++) {
			const size_t i = line + (k + firstInLine) % PerLine;
			const T expected = static_cast<T>(Pattern(i, seed));
			const T got = memory[i];
			if (got != expected) {
				mismatch = { static_cast<uint32_t>(reinterpret_cast<uintptr_t>(memory + i)), expected, got };
				return false;
			}
		}
	}
	return true;
}

template <typename T>
void Fill(volatile T *memory, size_t count, uint32_t seed)
{
	for (size_t i = 0; i < count; i++)
		memory[i] = static_cast<T>(Pattern(i, seed));
}

/**
 * One block of the heap, every way the game uses it. Returns 0, or the number of the step that
 * read back something else:
 *  1 written and read around the cache (the plain bus: if this fails nothing can work)
 *  2 written around the cache, read through it (cache line fetches from video memory)
 *  3 the same, each line entered in its middle (fetch order within a line)
 *  4 written through the cache, written back, read around it (cache line write-back)
 *  5 the same block read through the cache again
 *  6 bytes written through the cache
 *  7 16-bit words written through the cache
 *  8 a memcpy from main RAM at an odd offset, as a file read does
 */
int TestBlock(size_t offset, uint32_t seed, Mismatch &mismatch)
{
	const uintptr_t cachedAddress = HeapCached + offset;
	const uintptr_t uncachedAddress = HeapUncached + offset;
	auto *cached = reinterpret_cast<volatile uint32_t *>(cachedAddress);
	auto *uncached = reinterpret_cast<volatile uint32_t *>(uncachedAddress);
	const size_t words = TestBytes / 4;

	Purge(cachedAddress, TestBytes);
	Fill(uncached, words, seed);
	if (!Compare(uncached, words, seed, mismatch))
		return 1;
	if (!Compare(cached, words, seed, mismatch))
		return 2;
	Purge(cachedAddress, TestBytes);
	if (!Compare(cached, words, seed, mismatch, 5))
		return 3;

	Purge(cachedAddress, TestBytes);
	Fill(cached, words, seed + 1);
	Purge(cachedAddress, TestBytes);
	if (!Compare(uncached, words, seed + 1, mismatch))
		return 4;
	if (!Compare(cached, words, seed + 1, mismatch))
		return 5;

	Purge(cachedAddress, TestBytes);
	Fill(reinterpret_cast<volatile uint8_t *>(cachedAddress), TestBytes, seed + 2);
	Purge(cachedAddress, TestBytes);
	if (!Compare(reinterpret_cast<const volatile uint8_t *>(uncachedAddress), TestBytes, seed + 2, mismatch))
		return 6;

	Fill(reinterpret_cast<volatile uint16_t *>(cachedAddress), TestBytes / 2, seed + 3);
	Purge(cachedAddress, TestBytes);
	if (!Compare(reinterpret_cast<const volatile uint16_t *>(uncachedAddress), TestBytes / 2, seed + 3, mismatch))
		return 7;

	static uint8_t source[4096 + 8];
	for (size_t i = 0; i < 4096; i++)
		source[3 + i] = static_cast<uint8_t>(Pattern(i, seed + 4));
	std::memcpy(reinterpret_cast<void *>(cachedAddress + 5), source + 3, 4096);
	Purge(cachedAddress, 8192);
	if (!Compare(reinterpret_cast<const volatile uint8_t *>(uncachedAddress + 5), 4096, seed + 4, mismatch))
		return 8;
	Purge(cachedAddress, 8192);
	if (!Compare(reinterpret_cast<const volatile uint8_t *>(cachedAddress + 5), 4096, seed + 4, mismatch, 9))
		return 8;
	return 0;
}

/** KB per millisecond for summing a block of memory byte by byte, the way sprite data is read. */
uint32_t ReadSpeed(const volatile uint8_t *memory)
{
	Purge(reinterpret_cast<uintptr_t>(memory), SpeedBytes);
	const uint64_t start = timer_us_gettime64();
	uint32_t sum = 0;
	for (size_t i = 0; i < SpeedBytes; i++)
		sum += memory[i];
	const uint64_t elapsed = timer_us_gettime64() - start;
	(void)sum;
	return elapsed > 0 ? static_cast<uint32_t>(SpeedBytes * 1000ULL / 1024 / elapsed) : 0;
}

uint16_t *ScreenAt(int x, int y)
{
	// frame buffer 0, where the console starts up
	return reinterpret_cast<uint16_t *>(0xa5000000) + y * 640 + x;
}

} // namespace

namespace {
/** Waits for A to be released, then pressed (at most 60 s). */
void WaitForA()
{
	bool released = false;
	for (int i = 0; i < 1200; i++) {
		thd_sleep(50);
		maple_device_t *pad = maple_enum_type(0, MAPLE_FUNC_CONTROLLER);
		const auto *state = pad != nullptr ? static_cast<const cont_state_t *>(maple_dev_status(pad)) : nullptr;
		if (state == nullptr)
			continue;
		const bool down = (state->buttons & CONT_A) != 0;
		if (!down)
			released = true;
		else if (released)
			break;
	}
}
} // namespace

VideoMemoryTest LastVideoMemoryTest;
int TestFailVideoMemoryStep = 0;

void ScreenReportBegin()
{
	PVR_SET(PVR_FB_ADDR, 0);
	if ((vid_mode->flags & VID_INTERLACE) != 0)
		PVR_SET(PVR_FB_IL_ADDR, 640 * 2);
	auto *screen = reinterpret_cast<uint16_t *>(0xa5000000);
	for (size_t i = 0; i < 640 * 480; i++)
		screen[i] = 0;
	ReportLine = 0;
}

void ScreenReportLine(const char *format, ...)
{
	char text[52]; // 50 characters of 12 pixels fit the 640-pixel screen with margins
	va_list args;
	va_start(args, format);
	vsnprintf(text, sizeof(text), format, args);
	va_end(args);
	printf("SCREEN %s\n", text);
	if (ReportLine < 17)
		bfont_draw_str(ScreenAt(20, 32 + ReportLine * 26), 640, true, text);
	ReportLine++;
}

VideoMemoryTest TestVideoMemory()
{
	VideoMemoryTest result {};
	const size_t offsets[] = { 0, HeapSize / 2, HeapSize - TestBytes };
	const uint32_t seeds[] = { 0x13572468, 0x2468ace0, 0xfdb97531 };
	result.ok = true;
	for (size_t i = 0; i < 3 && result.ok; i++) {
		Mismatch mismatch {};
		const int step = TestBlock(offsets[i], seeds[i], mismatch);
		if (step != 0) {
			result.ok = false;
			result.failedStep = step;
			result.failedAddress = mismatch.address;
			result.expected = mismatch.expected;
			result.got = mismatch.got;
		}
	}
	if (TestFailVideoMemoryStep != 0) {
		result.ok = false;
		result.failedStep = TestFailVideoMemoryStep;
	}
	result.videoKbPerMs = ReadSpeed(reinterpret_cast<const volatile uint8_t *>(HeapCached));
	if (void *block = std::malloc(SpeedBytes); block != nullptr) {
		result.mainKbPerMs = ReadSpeed(static_cast<const volatile uint8_t *>(block));
		std::free(block);
	}
	if (!result.ok)
		printf("VRAMTEST step %d failed at %08lx: expected %08lx, got %08lx\n", result.failedStep, static_cast<unsigned long>(result.failedAddress),
		    static_cast<unsigned long>(result.expected), static_cast<unsigned long>(result.got));
	printf("VRAMTEST %s, read speed %u KB/ms in video memory, %u KB/ms in main RAM\n", result.ok ? "ok" : "FAILED",
	    static_cast<unsigned>(result.videoKbPerMs), static_cast<unsigned>(result.mainKbPerMs));
	LastVideoMemoryTest = result;
	return result;
}

void ShowStartupReport(const VideoMemoryTest &test, bool wait)
{
	ScreenReportBegin();
	ScreenReportLine("Diablo for Dreamcast - hardware report");
	ScreenReportLine(" ");
	if (test.ok) {
		ScreenReportLine("Video memory as extra RAM: test passed");
	} else {
		ScreenReportLine("Video memory as extra RAM: FAILED step %d", test.failedStep);
		ScreenReportLine("  at %08lx want %08lx got %08lx", static_cast<unsigned long>(test.failedAddress),
		    static_cast<unsigned long>(test.expected), static_cast<unsigned long>(test.got));
	}
	ScreenReportLine("  read speed, video memory: %u KB/ms", static_cast<unsigned>(test.videoKbPerMs));
	ScreenReportLine("  read speed, main memory:  %u KB/ms", static_cast<unsigned>(test.mainKbPerMs));
	ScreenReportLine("Heap in video memory: %s", DisableVramHeap ? "OFF" : "on");
	ScreenReportLine("Page flipping:        %s", DisablePageFlip ? "OFF" : "on");
	ScreenReportLine("Display: %s", (vid_mode->flags & VID_INTERLACE) != 0 ? "interlaced (TV cable)" : "progressive (VGA)");
	if (maple_device_t *card = maple_enum_type(0, MAPLE_FUNC_MEMCARD); card != nullptr)
		ScreenReportLine("Memory card: %d of 200 blocks free", vmufs_free_blocks(card));
	else
		ScreenReportLine("Memory card: none in controller A");
	ScreenReportLine(" ");
	ScreenReportLine("At start-up hold: X = no video-memory heap");
	ScreenReportLine("  Y = no page flipping, B = this report");
	ScreenReportLine("  L+R+Start = default Dreamcast settings");
	if (wait) {
		ScreenReportLine(" ");
		ScreenReportLine("Press A to continue");
		WaitForA();
	} else {
		thd_sleep(6000);
	}
}

namespace {

// Program addresses are counted in buckets of 64 bytes over the first 3 MB of the program.
constexpr uintptr_t CodeBase = 0x8c010000;
constexpr size_t BucketShift = 6;
constexpr size_t NumBuckets = (3 * 1024 * 1024) >> BucketShift;
constexpr int NumSampled = 2; // the game thread and the sound thread
constexpr int MaxRanges = 40;

struct SampledThread {
	kthread_t *thread;
	uint16_t *buckets;
	uint32_t inProgram;
	uint32_t elsewhere; // runnable, but outside the program: the console's own code (disc, card)
	uint32_t waiting;
	uint64_t cpuAtStart;
	uint64_t cpuUsed;
};

struct HotRange {
	uint32_t address;
	uint32_t length;
	uint32_t samples;
};

SampledThread Sampled[NumSampled];
volatile int SpeedState = 0; // 0 idle, 1 measuring, 2 result ready
uint32_t SpeedDurationMs = 0;
uint64_t SpeedElapsedUs = 0;
kthread_t *SamplerSelf = nullptr;

void *SamplerThread(void *)
{
	const uint64_t start = timer_us_gettime64();
	const uint64_t end = start + static_cast<uint64_t>(SpeedDurationMs) * 1000;
	while (timer_us_gettime64() < end) {
		for (SampledThread &sampled : Sampled) {
			if (sampled.thread == nullptr || sampled.buckets == nullptr)
				continue;
			if (sampled.thread->state != STATE_READY) {
				sampled.waiting++;
				continue;
			}
			const uintptr_t pc = sampled.thread->context.pc;
			const size_t bucket = (pc - CodeBase) >> BucketShift;
			if (pc >= CodeBase && bucket < NumBuckets) {
				if (sampled.buckets[bucket] != 0xFFFF)
					sampled.buckets[bucket]++;
				sampled.inProgram++;
			} else {
				sampled.elsewhere++;
			}
		}
		thd_sleep(2);
	}
	SpeedElapsedUs = timer_us_gettime64() - start;
	for (SampledThread &sampled : Sampled) {
		if (sampled.thread != nullptr)
			sampled.cpuUsed = thd_get_cpu_time(sampled.thread) - sampled.cpuAtStart;
	}
	SpeedState = 2;
	return nullptr;
}

/** The busiest stretches of the program: runs of neighbouring buckets that each hold a share. */
int FindHotRanges(const SampledThread &sampled, HotRange *ranges)
{
	int count = 0;
	const uint32_t floor = sampled.inProgram / 1500 + 1;
	size_t i = 0;
	while (i < NumBuckets) {
		if (sampled.buckets[i] < floor) {
			i++;
			continue;
		}
		HotRange range { static_cast<uint32_t>(CodeBase + (i << BucketShift)), 0, 0 };
		size_t end = i;
		// a run may step over one quiet bucket
		while (end < NumBuckets && (sampled.buckets[end] >= floor || (end + 1 < NumBuckets && sampled.buckets[end + 1] >= floor))) {
			range.samples += sampled.buckets[end];
			end++;
		}
		range.length = static_cast<uint32_t>((end - i) << BucketShift);
		i = end;
		// keep the list sorted, largest first
		int at = count < MaxRanges ? count : MaxRanges - 1;
		if (count == MaxRanges && ranges[at].samples >= range.samples)
			continue;
		while (at > 0 && ranges[at - 1].samples < range.samples) {
			ranges[at] = ranges[at - 1];
			at--;
		}
		ranges[at] = range;
		if (count < MaxRanges)
			count++;
	}
	return count;
}

unsigned Share(uint64_t part, uint64_t whole)
{
	return whole != 0 ? static_cast<unsigned>(part * 100 / whole) : 0;
}

/**
 * While the report measures, the floor goes to the chip one way, then the other, two seconds each
 * (as its own shapes on the solid list, or as squares on the punch-through list), and the chip's
 * time and the game's work per frame are added up for each: what the change does on a console,
 * which an emulator cannot tell.
 */
constexpr uint32_t AbFramesEach = 120;
constexpr uint32_t AbFramesSettle = 10;
uint64_t AbChipUs[2];
uint64_t AbWorkUs[2];
uint32_t AbFrames[2];
uint32_t AbFrame = 0;

} // namespace

void SpeedReportFrame()
{
	if (SpeedState != 1 || !VideoChipRunning())
		return;
	const int way = static_cast<int>((AbFrame / AbFramesEach) & 1);
	if (AbFrame % AbFramesEach == 0)
		SetChipFloorSolidWanted(way == 0);
	// (the chip's time is a frame or two behind, and the work an average: let both settle first)
	if (AbFrame % AbFramesEach >= AbFramesSettle) {
		AbChipUs[way] += ChipRenderUs();
		AbWorkUs[way] += PerfWorkUs();
		AbFrames[way]++;
	}
	AbFrame++;
}

void SpeedReportStart(uint32_t ms)
{
	if (SpeedState != 0)
		return;
	Sampled[0] = {};
	Sampled[1] = {};
	Sampled[0].thread = thd_get_current();
	Sampled[1].thread = static_cast<kthread_t *>(SDL_DC_AudioThread());
	for (SampledThread &sampled : Sampled) {
		if (sampled.thread == nullptr)
			continue;
		sampled.buckets = static_cast<uint16_t *>(std::calloc(NumBuckets, sizeof(uint16_t)));
		sampled.cpuAtStart = thd_get_cpu_time(sampled.thread);
	}
	if (Sampled[0].buckets == nullptr)
		return; // no memory to spare for it right now
	SpeedDurationMs = ms;
	std::memset(AbChipUs, 0, sizeof(AbChipUs));
	std::memset(AbWorkUs, 0, sizeof(AbWorkUs));
	std::memset(AbFrames, 0, sizeof(AbFrames));
	AbFrame = 0;
	SpeedState = 1;
	kthread_attr_t attr {};
	attr.stack_size = 16 * 1024;
	// ahead of everything it measures, so a sample is taken wherever they happen to be
	attr.prio = PRIO_DEFAULT - 4;
	attr.label = "speedreport";
	attr.create_detached = true;
	if (thd_create_ex(&attr, SamplerThread, nullptr) == nullptr)
		SpeedState = 0;
	printf("SPEEDREPORT measuring for %u ms\n", static_cast<unsigned>(ms));
}

bool SpeedReportRunning()
{
	return SpeedState == 1;
}

bool SpeedReportReady()
{
	return SpeedState == 2;
}

void SpeedReportShow(bool wait)
{
	if (SpeedState != 2)
		return;
	static HotRange ranges[NumSampled][MaxRanges];
	int counts[NumSampled] = {};
	for (int t = 0; t < NumSampled; t++) {
		if (Sampled[t].buckets != nullptr)
			counts[t] = FindHotRanges(Sampled[t], ranges[t]);
	}
	const uint64_t elapsedNs = SpeedElapsedUs * 1000;
	const unsigned gameShare = Share(Sampled[0].cpuUsed, elapsedNs);
	const unsigned soundShare = Share(Sampled[1].cpuUsed, elapsedNs);
	const uint32_t gameSamples = Sampled[0].inProgram + Sampled[0].elsewhere + Sampled[0].waiting;

	// everything to the log (40 places a thread); the screen has room for fewer
	for (int t = 0; t < NumSampled; t++) {
		printf("SPEEDREPORT thread %d: cpu %u%%, samples in program %u, elsewhere %u, waiting %u\n", t, t == 0 ? gameShare : soundShare,
		    static_cast<unsigned>(Sampled[t].inProgram), static_cast<unsigned>(Sampled[t].elsewhere), static_cast<unsigned>(Sampled[t].waiting));
		for (int i = 0; i < counts[t]; i++) {
			printf("SPEEDREPORT %d %08lx +%04lx %u\n", t, static_cast<unsigned long>(ranges[t][i].address),
			    static_cast<unsigned long>(ranges[t][i].length), static_cast<unsigned>(ranges[t][i].samples));
		}
	}

	SetChipFloorSolidWanted(true);
	const auto tenthsMs = [](uint64_t us, uint32_t frames) { return frames != 0 ? static_cast<unsigned>(us / frames / 100) : 0U; };
	unsigned chipTenths[2];
	unsigned workTenths[2];
	for (int way = 0; way < 2; way++) {
		chipTenths[way] = tenthsMs(AbChipUs[way], AbFrames[way]);
		workTenths[way] = tenthsMs(AbWorkUs[way], AbFrames[way]);
	}
	printf("SPEEDREPORT chip floor solid %u.%u ms, squares %u.%u ms; work %u.%u / %u.%u ms; frames %u / %u\n", chipTenths[0] / 10, chipTenths[0] % 10,
	    chipTenths[1] / 10, chipTenths[1] % 10, workTenths[0] / 10, workTenths[0] % 10, workTenths[1] / 10, workTenths[1] % 10,
	    static_cast<unsigned>(AbFrames[0]), static_cast<unsigned>(AbFrames[1]));

	ScreenReportBegin();
	ScreenReportLine("Speed report  game %u%% sound %u%% rest %u%%", gameShare, soundShare, 100 - (gameShare + soundShare > 100 ? 100 : gameShare + soundShare));
	if (AbFrames[0] != 0 && AbFrames[1] != 0) {
		ScreenReportLine("chip: floor solid %u.%u ms, as squares %u.%u ms", chipTenths[0] / 10, chipTenths[0] % 10, chipTenths[1] / 10, chipTenths[1] % 10);
		ScreenReportLine("work: floor solid %u.%u ms, as squares %u.%u ms", workTenths[0] / 10, workTenths[0] % 10, workTenths[1] / 10, workTenths[1] % 10);
	}
	ScreenReportLine("game: waiting %u%%  console code %u%%", Share(Sampled[0].waiting, gameSamples), Share(Sampled[0].elsewhere, gameSamples));
	const auto twoColumns = [](const HotRange *list, int count, int rows, uint32_t total, char mark) {
		for (int row = 0; row < rows; row++) {
			char cell[2][24] = { "", "" };
			for (int column = 0; column < 2; column++) {
				const int i = row + column * rows;
				if (i >= count)
					continue;
				const unsigned tenths = total != 0 ? static_cast<unsigned>(static_cast<uint64_t>(list[i].samples) * 1000 / total) : 0;
				snprintf(cell[column], sizeof(cell[column]), "%c%06lx+%04lx %2u.%u", mark, static_cast<unsigned long>(list[i].address & 0xFFFFFF),
				    static_cast<unsigned long>(list[i].length), tenths / 10, tenths % 10);
			}
			if (cell[0][0] != 0)
				ScreenReportLine("%-19s  %s", cell[0], cell[1]);
		}
	};
	twoColumns(ranges[0], counts[0], 10, Sampled[0].inProgram, 'g');
	twoColumns(ranges[1], counts[1], 2, Sampled[1].inProgram, 's');
	if (wait) {
		ScreenReportLine("Photograph this, then press A");
		WaitForA();
	} else {
		thd_sleep(3000);
	}
	for (SampledThread &sampled : Sampled) {
		std::free(sampled.buckets);
		sampled.buckets = nullptr;
	}
	SpeedState = 0;
}

} // namespace dc
} // namespace devilution

extern "C" void __real_vid_empty(void);
/** KOS clears all of video memory in pvr_init and pvr_shutdown: say so, with what the heap held. */
extern "C" void __wrap_vid_empty(void)
{
	std::printf("VID_EMPTY all of video memory cleared, heap in use %u bytes\n", static_cast<unsigned>(devilution::dc::GetVramHeapStats().used));
	__real_vid_empty();
}

#endif
