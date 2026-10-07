/**
 * @file dc_diag.cpp
 * @brief Power-on checks and on-screen reports for running on a real console, where there is no log to read
 */

#ifdef __DREAMCAST__

#include "dc_diag.hpp"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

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

/** Writes a block through the cached range, empties the cache, reads it back both ways. */
bool TestBlock(size_t offset, uint32_t seed)
{
	auto *cached = reinterpret_cast<volatile uint32_t *>(HeapCached + offset);
	const auto *uncached = reinterpret_cast<const volatile uint32_t *>(HeapUncached + offset);
	const size_t words = TestBytes / 4;
	for (size_t i = 0; i < words; i++)
		cached[i] = Pattern(i, seed);
	dcache_purge_range(HeapCached + offset, TestBytes);
	for (size_t i = 0; i < words; i++) {
		if (uncached[i] != Pattern(i, seed))
			return false;
	}
	for (size_t i = 0; i < words; i++) {
		if (cached[i] != Pattern(i, seed))
			return false;
	}
	// bytes too: the heap is used for byte streams
	const auto *bytes = reinterpret_cast<const volatile uint8_t *>(HeapCached + offset);
	for (size_t i = 0; i < 64; i++) {
		const uint32_t word = Pattern(i / 4, seed);
		if (bytes[i] != static_cast<uint8_t>(word >> (8 * (i % 4))))
			return false;
	}
	return true;
}

/** KB per millisecond for summing a block of memory byte by byte, the way sprite data is read. */
uint32_t ReadSpeed(const volatile uint8_t *memory)
{
	dcache_purge_range(reinterpret_cast<uintptr_t>(memory), SpeedBytes);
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

VideoMemoryTest LastVideoMemoryTest;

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
	result.ok = TestBlock(0, 0x13572468) && TestBlock(HeapSize / 2, 0x2468ace0) && TestBlock(HeapSize - TestBytes, 0xfdb97531);
	result.videoKbPerMs = ReadSpeed(reinterpret_cast<const volatile uint8_t *>(HeapCached));
	if (void *block = std::malloc(SpeedBytes); block != nullptr) {
		result.mainKbPerMs = ReadSpeed(static_cast<const volatile uint8_t *>(block));
		std::free(block);
	}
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
	ScreenReportLine("Video memory as extra RAM: %s", test.ok ? "test passed" : "TEST FAILED");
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
		// wait for A to be released first, then pressed (at most 60 s)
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
	} else {
		thd_sleep(6000);
	}
}

} // namespace dc
} // namespace devilution

#endif
