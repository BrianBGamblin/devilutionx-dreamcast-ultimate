/**
 * @file dc_perf.cpp
 * @brief On-screen performance meter: where each frame's time goes, and how much memory is left
 */

#ifdef __DREAMCAST__

#include "dc_perf.hpp"

#include <cstdio>
#include <malloc.h>
#include <unistd.h>

#include <arch/timer.h>

#include "dc_vram_heap.hpp"
#include "engine/palette.h"
#include "engine/point.hpp"
#include "engine/render/primitive_render.hpp"
#include "engine/render/text_render.hpp"

namespace devilution {
namespace dc {

namespace {

constexpr size_t NumSections = static_cast<size_t>(PerfSection::Count);
constexpr int FramesPerUpdate = 30;
constexpr int PixelsPerMs = 10;
constexpr int MaxBarPixels = 400;
constexpr int Left = 8;
constexpr int Top = 30;
constexpr int LabelWidth = 104;
constexpr int RowHeight = 13;
/** Top of main RAM, less the kernel's own stack there. */
constexpr uintptr_t HeapLimit = 0x8d000000 - 64 * 1024;

bool Enabled = false;
uint64_t Sum[NumSections];
uint32_t Shown[NumSections + 1]; // microseconds per frame; the last one is the whole frame
int Frames = 0;
uint64_t PeriodStart = 0;

const char *const Labels[NumSections + 1] = { "logic", "draw", "show", "wait", "frame" };
const uint8_t Colors[NumSections + 1] = { PAL8_BLUE + 2, PAL8_YELLOW + 2, PAL8_ORANGE + 2, PAL16_GRAY + 6, PAL8_RED + 2 };

} // namespace

uint64_t PerfNowUs()
{
	return timer_us_gettime64();
}

void PerfAdd(PerfSection section, uint64_t microseconds)
{
	Sum[static_cast<size_t>(section)] += microseconds;
}

void PerfFrameDone()
{
	if (++Frames < FramesPerUpdate)
		return;
	const uint64_t now = PerfNowUs();
	for (size_t i = 0; i < NumSections; i++) {
		Shown[i] = static_cast<uint32_t>(Sum[i] / FramesPerUpdate);
		Sum[i] = 0;
	}
	Shown[NumSections] = PeriodStart != 0 ? static_cast<uint32_t>((now - PeriodStart) / FramesPerUpdate) : 0;
	PeriodStart = now;
	Frames = 0;
}

void PerfCycleMode()
{
	Enabled = !Enabled;
}

void DrawPerfMeter(const Surface &out)
{
	if (!Enabled)
		return;
	char text[64];
	for (size_t i = 0; i <= NumSections; i++) {
		const int y = Top + static_cast<int>(i) * RowHeight;
		const uint32_t us = Shown[i];
		int length = static_cast<int>(us * PixelsPerMs / 1000);
		if (length > MaxBarPixels)
			length = MaxBarPixels;
		FillRect(out, Left + LabelWidth, y + 2, MaxBarPixels, RowHeight - 4, 0);
		if (length > 0)
			FillRect(out, Left + LabelWidth, y + 2, length, RowHeight - 4, Colors[i]);
		std::snprintf(text, sizeof(text), "%s %u.%u", Labels[i], static_cast<unsigned>(us / 1000), static_cast<unsigned>(us % 1000 / 100));
		DrawString(out, text, Point { Left, y }, { .flags = UiFlags::ColorWhite });
	}
	// 60 and 30 frames a second
	const int rows = static_cast<int>(NumSections + 1) * RowHeight;
	FillRect(out, Left + LabelWidth + 167, Top, 1, rows, PAL16_GRAY + 2);
	FillRect(out, Left + LabelWidth + 333, Top, 1, rows, PAL16_GRAY + 2);

	const struct mallinfo mi = mallinfo();
	const auto heapTop = reinterpret_cast<uintptr_t>(sbrk(0));
	const unsigned spareKb = static_cast<unsigned>(((heapTop < HeapLimit ? HeapLimit - heapTop : 0) + static_cast<uintptr_t>(mi.fordblks)) / 1024);
	const unsigned usedKb = static_cast<unsigned>(mi.uordblks) / 1024;
	const VramHeapStats vram = GetVramHeapStats();
	std::snprintf(text, sizeof(text), "ram %u.%u used %u.%u spare  vram %u.%u of %u.%u MB",
	    usedKb / 1024, usedKb % 1024 * 10 / 1024, spareKb / 1024, spareKb % 1024 * 10 / 1024,
	    static_cast<unsigned>(vram.used / 1048576), static_cast<unsigned>(vram.used % 1048576 * 10 / 1048576),
	    static_cast<unsigned>((vram.used + vram.free) / 1048576), static_cast<unsigned>((vram.used + vram.free) % 1048576 * 10 / 1048576));
	DrawString(out, text, Point { Left, Top + rows + 2 }, { .flags = UiFlags::ColorWhite });
}

} // namespace dc
} // namespace devilution

#endif
