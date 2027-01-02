/**
 * @file dc_perf.cpp
 * @brief On-screen performance meter: where each frame's time goes, and how much memory is left
 */

#ifdef __DREAMCAST__

#include "dc_perf.hpp"
#include "dc_video.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <malloc.h>
#include <unistd.h>

#include <SDL.h>
#include <arch/timer.h>
#include <dc/perfctr.h>

#include "dc_aica_voices.hpp"
#include "dc_stream_buffer.hpp"
#include "effects.h"
#include "dc_vram_heap.hpp"
#include "engine/palette.h"
#include "engine/point.hpp"
#include "engine/render/primitive_render.hpp"
#include "engine/render/text_render.hpp"
#include "engine/surface.hpp"

extern "C" unsigned int SDL_DC_AudioLateBuffers(unsigned int *worst_gap_ms);
extern "C" unsigned long long SDL_DC_AudioCpuTime(void);

namespace devilution {
namespace dc {

unsigned VideoFramesDecoded = 0;
unsigned VideoFramesDrawn = 0;
unsigned VideoMs = 0;
uint64_t VideoDecodeUs = 0;
uint64_t VideoShowUs = 0;
uint64_t VideoSoundUs = 0;
uint64_t VideoLateUs = 0;
bool VideoChecksumWanted = false;
uint32_t VideoChecksum = 2166136261U;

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
/** The meter's numbers changed since it was last drawn into its cache (DrawPerfMeter). */
bool MeterStale = true;
constexpr int ScreenWidthForMeter = 640;
uint64_t Sum[NumSections];
uint32_t Shown[NumSections + 1]; // microseconds per frame; the last one is the whole frame
int Frames = 0;
uint64_t PeriodStart = 0;
uint32_t WorkThisFrame = 0;
uint32_t GameFrames = 0;
uint32_t WorkAverage = 0;
/** Frames still to go before the work is counted again (PerfRestartWork). */
uint32_t WorkSettle = 0;
uint64_t SoundCpuAtStart = 0;
unsigned SoundShare = 0; // percent of the processor the sound thread used in the last period

const char *const Labels[NumSections + 1] = { "logic", "draw", "show", "wait", "frame" };
const uint8_t Colors[NumSections + 1] = { PAL8_BLUE + 2, PAL8_YELLOW + 2, PAL8_ORANGE + 2, PAL16_GRAY + 6, PAL8_RED + 2 };

} // namespace

uint64_t PerfNowUs()
{
	return timer_us_gettime64();
}

namespace {
uint64_t PartSum[static_cast<size_t>(DrawPart::Count)];
/** The same sums for the meter, and its half-second averages (microseconds a frame). */
uint64_t PartMeterSum[static_cast<size_t>(DrawPart::Count)];
uint32_t PartShown[static_cast<size_t>(DrawPart::Count)];
uint32_t PartFrames = 0;
/** The innermost part being timed, and since when (the outer parts are paused meanwhile). */
bool PartRunning = false;
DrawPart PartNow = DrawPart::Clear;
uint64_t PartSince = 0;
/**
 * Cycles the processor stood still waiting for memory (its second performance counter, which
 * KOS leaves free: PIPELINE_FREEZE_BY_DCACHE_MISS), by part, for the meter's fourth line. On the
 * console the parts that walk big tables (the cells) took three times what the emulator shows
 * while everything else took under twice: memory waits, which the emulator does not have (it
 * shows 0 here).
 */
uint64_t PartStallMeterSum[static_cast<size_t>(DrawPart::Count)];
uint32_t PartStallShown[static_cast<size_t>(DrawPart::Count)];
uint64_t StallSince = 0;
uint64_t StallAtPeriodStart = 0;
uint32_t FrameStallShown = 0;
bool StallCounting = false;

uint64_t StallNow()
{
	if (!StallCounting) {
		StallCounting = true;
		perf_cntr_clear(PRFC1);
		perf_cntr_start(PRFC1, PMCR_PIPELINE_FREEZE_BY_DCACHE_MISS_MODE, PMCR_COUNT_CPU_CYCLES);
	}
	return perf_cntr_count(PRFC1);
}
} // namespace

bool PartsTimed = false;
namespace {
bool PartsForScript = false;
} // namespace

void PerfTimePartsForScript()
{
	PartsForScript = true;
	PartsTimed = true;
}

DrawPartTimer::DrawPartTimer(DrawPart part)
    : part_(part)
    , outer_(PartNow)
    , hasOuter_(PartRunning)
    , active_(PartsTimed)
{
	if (!active_)
		return;
	const uint64_t now = timer_us_gettime64();
	const uint64_t stall = StallNow();
	if (PartRunning) {
		PartSum[static_cast<size_t>(PartNow)] += now - PartSince;
		PartMeterSum[static_cast<size_t>(PartNow)] += now - PartSince;
		PartStallMeterSum[static_cast<size_t>(PartNow)] += stall - StallSince;
	}
	PartRunning = true;
	PartNow = part;
	PartSince = now;
	StallSince = stall;
}

DrawPartTimer::~DrawPartTimer()
{
	if (!active_)
		return;
	const uint64_t now = timer_us_gettime64();
	const uint64_t stall = StallNow();
	PartSum[static_cast<size_t>(part_)] += now - PartSince;
	PartMeterSum[static_cast<size_t>(part_)] += now - PartSince;
	PartStallMeterSum[static_cast<size_t>(part_)] += stall - StallSince;
	PartRunning = hasOuter_;
	PartNow = outer_;
	PartSince = now;
	StallSince = stall;
}

void DrawPartsTaken(uint32_t usPerFrame[static_cast<size_t>(DrawPart::Count)], uint32_t *frames)
{
	*frames = PartFrames;
	for (size_t i = 0; i < static_cast<size_t>(DrawPart::Count); i++) {
		usPerFrame[i] = PartFrames != 0 ? static_cast<uint32_t>(PartSum[i] / PartFrames) : 0;
		PartSum[i] = 0;
	}
	PartFrames = 0;
}

void PerfAdd(PerfSection section, uint64_t microseconds)
{
	Sum[static_cast<size_t>(section)] += microseconds;
	if (section != PerfSection::Wait)
		WorkThisFrame += static_cast<uint32_t>(microseconds);
}

uint32_t PerfWorkUs()
{
	return WorkAverage;
}

uint32_t PerfGameFrames()
{
	return GameFrames;
}

void PerfFrameDone()
{
	GameFrames++;
	PartFrames++;
	// the work of a frame (everything but waiting for the display), averaged over a few frames
	if (WorkSettle != 0) {
		WorkSettle--;
		WorkAverage = 0;
	} else {
		WorkAverage = WorkAverage == 0 ? WorkThisFrame : (WorkAverage * 7 + WorkThisFrame) / 8;
	}
	WorkThisFrame = 0;
	if (++Frames < FramesPerUpdate)
		return;
	const uint64_t now = PerfNowUs();
	for (size_t i = 0; i < NumSections; i++) {
		Shown[i] = static_cast<uint32_t>(Sum[i] / FramesPerUpdate);
		Sum[i] = 0;
	}
	for (size_t i = 0; i < static_cast<size_t>(DrawPart::Count); i++) {
		PartShown[i] = static_cast<uint32_t>(PartMeterSum[i] / FramesPerUpdate);
		PartMeterSum[i] = 0;
		PartStallShown[i] = static_cast<uint32_t>(PartStallMeterSum[i] / FramesPerUpdate);
		PartStallMeterSum[i] = 0;
	}
	{
		const uint64_t stall = StallNow();
		FrameStallShown = static_cast<uint32_t>((stall - StallAtPeriodStart) / FramesPerUpdate);
		StallAtPeriodStart = stall;
	}
	Shown[NumSections] = PeriodStart != 0 ? static_cast<uint32_t>((now - PeriodStart) / FramesPerUpdate) : 0;
	const uint64_t soundCpu = SDL_DC_AudioCpuTime();
	if (PeriodStart != 0 && now > PeriodStart)
		SoundShare = static_cast<unsigned>((soundCpu - SoundCpuAtStart) / 10 / (now - PeriodStart));
	SoundCpuAtStart = soundCpu;
	PeriodStart = now;
	Frames = 0;
	MeterStale = true;
}

namespace {
uint32_t PaceGameMs = 0;
bool PaceHasDrawn = false;
int PaceLastRefresh = 0;
uint32_t PaceLastGameMs = 0;
bool PaceHasLast = false;
uint32_t PaceFrames = 0;
uint32_t PaceHeld[5]; // frames that stayed up 1, 2, 3, 4 and 5 or more refreshes
uint64_t PaceOffSum = 0;
uint32_t PaceOffWorst = 0;
uint32_t PaceOffOver8 = 0;
uint32_t PaceExtraUs = 0;
uint8_t PaceTrace[48][2]; // the last frames: refreshes held, game milliseconds
uint32_t PaceTraceAt = 0;
} // namespace

namespace {
bool PacePlainClock = false;
uint32_t PaceMsLast = 0;
uint64_t PaceDrawStartUs = 0;
/** From PaceFrameMs to the frame being ready for the chip, and from PaceFrameMs to the refresh it is seen at: the usual figures. */
uint32_t PaceDrawUs = 0;
int32_t PaceLeadUs = 0;
} // namespace

void PaceSetPlainClock(bool plain)
{
	PacePlainClock = plain;
}

uint32_t PaceFrameMsLast()
{
	return PaceMsLast;
}

void PaceReady(uint64_t nowUs)
{
	if (PaceDrawStartUs == 0)
		return;
	const uint64_t took = nowUs - PaceDrawStartUs;
	PaceDrawStartUs = 0;
	if (took < 200000)
		PaceDrawUs = PaceDrawUs == 0 ? static_cast<uint32_t>(took) : (PaceDrawUs * 3 + static_cast<uint32_t>(took)) / 4;
}

uint32_t PaceFrameMs()
{
	const uint32_t nowMs = SDL_GetTicks();
	PaceMsLast = nowMs;
	if (PacePlainClock || !VideoChipRunning())
		return nowMs;
	static uint64_t lastCallUs = 0;
	const uint64_t now = timer_us_gettime64();
	// (after a loading screen or a menu nothing of before holds)
	if (now - lastCallUs > 250000) {
		PaceLeadUs = 0;
		PaceDrawUs = 0;
	}
	lastCallUs = now;
	PaceDrawStartUs = now;
	int refresh;
	uint64_t refreshAt;
	uint32_t period;
	int lastFrameAt;
	ChipDisplayClock(&refresh, &refreshAt, &period, &lastFrameAt);
	if (refreshAt == 0 || now < refreshAt || PaceDrawUs == 0)
		return nowMs;
	// The refresh count when this frame is handed over: the count when it is ready, or later if
	// frames are being held; it is on screen from the refresh after that.
	const int atReady = refresh + static_cast<int>((now + PaceDrawUs - refreshAt) / period);
	const int handed = std::max(atReady, lastFrameAt + MinRefreshesPerFrame);
	const int32_t lead = static_cast<int32_t>(refreshAt + static_cast<uint64_t>(handed + 1 - refresh) * period - now);
	PaceLeadUs = PaceLeadUs == 0 ? lead : PaceLeadUs + (lead - PaceLeadUs) / 32;
	const int32_t ahead = std::clamp<int32_t>(lead - PaceLeadUs, -static_cast<int32_t>(period), static_cast<int32_t>(period));
	PaceMsLast = nowMs + static_cast<uint32_t>((ahead + (ahead >= 0 ? 500 : -500)) / 1000);
	return PaceMsLast;
}

void PaceDrawn(uint32_t gameMs)
{
	PaceGameMs = gameMs;
	PaceHasDrawn = true;
}

void PaceShown(int refresh)
{
	if (!PaceHasDrawn)
		return;
	PaceHasDrawn = false;
	if (PaceHasLast) {
		const int held = refresh - PaceLastRefresh;
		// (a long gap is a loading screen or a menu, not the game's motion)
		if (held >= 1 && held < 30) {
			PaceFrames++;
			PaceTrace[PaceTraceAt % 48][0] = static_cast<uint8_t>(held);
			PaceTrace[PaceTraceAt++ % 48][1] = static_cast<uint8_t>(std::min<uint32_t>(PaceGameMs - PaceLastGameMs, 255));
			PaceHeld[std::min(held, 5) - 1]++;
			const int displayUs = held * 16683;
			const int gameUs = static_cast<int>(PaceGameMs - PaceLastGameMs) * 1000;
			const uint32_t off = static_cast<uint32_t>(displayUs > gameUs ? displayUs - gameUs : gameUs - displayUs);
			PaceOffSum += off;
			PaceOffWorst = std::max(PaceOffWorst, off);
			if (off > 8000)
				PaceOffOver8++;
		}
	}
	PaceHasLast = true;
	PaceLastRefresh = refresh;
	PaceLastGameMs = PaceGameMs;
}

void PacePrint()
{
	const uint32_t n = std::max<uint32_t>(PaceFrames, 1);
	std::printf("EVEN frames %u held 1:%u 2:%u 3:%u 4:%u 5+:%u; motion off by %u us a frame, worst %u us, over 8 ms in %u; extra work %u us\n", static_cast<unsigned>(PaceFrames),
	    static_cast<unsigned>(PaceHeld[0]), static_cast<unsigned>(PaceHeld[1]), static_cast<unsigned>(PaceHeld[2]), static_cast<unsigned>(PaceHeld[3]), static_cast<unsigned>(PaceHeld[4]),
	    static_cast<unsigned>(PaceOffSum / n), static_cast<unsigned>(PaceOffWorst), static_cast<unsigned>(PaceOffOver8), static_cast<unsigned>(PaceExtraUs));
	std::printf("EVENTRACE");
	for (uint32_t i = 0; i < 48; i++)
		std::printf(" %u/%u", PaceTrace[(PaceTraceAt + i) % 48][0], PaceTrace[(PaceTraceAt + i) % 48][1]);
	std::printf("\n");
	PaceFrames = 0;
	std::memset(PaceHeld, 0, sizeof(PaceHeld));
	PaceOffSum = 0;
	PaceOffWorst = 0;
	PaceOffOver8 = 0;
}

void PaceSetExtraWork(uint32_t us)
{
	PaceExtraUs = us;
}

void PaceExtraWork()
{
	if (PaceExtraUs == 0)
		return;
	const uint64_t until = timer_us_gettime64() + PaceExtraUs;
	while (timer_us_gettime64() < until) {
	}
}

uint32_t PerfShownUs(int section)
{
	return section >= 0 && section <= static_cast<int>(NumSections) ? Shown[section] : 0;
}

void PerfRestartWork()
{
	WorkSettle = 30;
	WorkAverage = 0;
}

void PerfCycleMode()
{
	PerfRestartWork();
	Enabled = !Enabled;
	PartsTimed = Enabled || PartsForScript;
	MeterStale = true;
}

void PerfSetShown(bool shown)
{
	if (shown != Enabled)
		PerfRestartWork();
	Enabled = shown;
	PartsTimed = Enabled || PartsForScript;
	MeterStale = true;
}

namespace {
/** Draws the meter (its text one glyph at a time: about 2 ms a frame in the emulator, so it is drawn into MeterCache only when its numbers change). */
void RenderMeter(const Surface &out)
{
	char text[96];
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
	// (with the chip: how long the chip itself took to draw the last picture)
	char chip[20] = "";
	if (VideoChipRunning())
		std::snprintf(chip, sizeof(chip), "  chip %u ms", ChipRenderMs());
	std::snprintf(text, sizeof(text), "ram %u.%u used %u.%u spare  vram %u.%u of %u.%u MB%s",
	    usedKb / 1024, usedKb % 1024 * 10 / 1024, spareKb / 1024, spareKb % 1024 * 10 / 1024,
	    static_cast<unsigned>(vram.used / 1048576), static_cast<unsigned>(vram.used % 1048576 * 10 / 1048576),
	    static_cast<unsigned>((vram.used + vram.free) / 1048576), static_cast<unsigned>((vram.used + vram.free) % 1048576 * 10 / 1048576),
	    chip);
	DrawString(out, text, Point { Left, Top + rows + 2 }, { .flags = UiFlags::ColorWhite });

	// Sound: buffers handed to the sound chip too late (each one is heard), the longest gap
	// between two since the last look, and how often a stream ran out of read-ahead.
	// Video: frames decoded and drawn in the last video, and how long a frame took.
	static unsigned worstGapMs = 0;
	static uint32_t lastGapLook = 0;
	unsigned gap = 0;
	const unsigned late = SDL_DC_AudioLateBuffers(&gap);
	if (gap > worstGapMs)
		worstGapMs = gap;
	std::snprintf(text, sizeof(text), "sound %u%% late %u gap %u ms dry %u  video %u/%u %u ms", SoundShare, late, worstGapMs, StreamBufferWaits(),
	    VideoFramesDrawn, VideoFramesDecoded, VideoFramesDecoded != 0 ? VideoMs / VideoFramesDecoded : 0);
	DrawString(out, text, Point { Left, Top + rows + 2 + RowHeight }, { .flags = UiFlags::ColorWhite });
	// Where the drawing goes, tenths of a millisecond a frame: clearing, floor and walls handed to
	// the chip (walls the processor still paints, key fills), monsters and the rest of the
	// sprites, the panel and the rest, and handing the frame to the chip (its wait included).
	const auto ms10 = [](DrawPart part) { return static_cast<unsigned>(PartShown[static_cast<size_t>(part)] / 100); };
	const unsigned sprites = ms10(DrawPart::Monsters) + ms10(DrawPart::Players) + ms10(DrawPart::Items) + ms10(DrawPart::Missiles) + ms10(DrawPart::Objects);
	// (with the chip: the spare list room its busiest frame took in the last few seconds, and the
	// times since start-up it had none left)
	static unsigned worstRoom = 0;
	static unsigned roomLost = 0;
	char room[24] = "";
	if (VideoChipRunning()) {
		unsigned lost;
		const unsigned blocks = ChipListRoom(&lost);
		roomLost += lost;
		if (blocks > worstRoom)
			worstRoom = blocks;
		std::snprintf(room, sizeof(room), " ovf %u/%u", worstRoom, roomLost);
	}
	std::snprintf(text, sizeof(text), "clr %u flr %u wall %u (%u %u) spr %u pnl %u pres %u up %u%s",
	    ms10(DrawPart::Clear), ms10(DrawPart::Floor), ms10(DrawPart::Cells) + ms10(DrawPart::WallPaint) + ms10(DrawPart::WallKey) + ms10(DrawPart::TileMake),
	    ms10(DrawPart::WallPaint), ms10(DrawPart::WallKey), sprites, ms10(DrawPart::ViewRest) + ms10(DrawPart::Panel) + ms10(DrawPart::Blit), ms10(DrawPart::Present), ms10(DrawPart::Upload), room);
	DrawString(out, text, Point { Left, Top + rows + 2 + RowHeight * 2 }, { .flags = UiFlags::ColorWhite });
	// Memory waits, tenths of a millisecond a frame (200,000 cycles a millisecond): the cells, the
	// sprites, the frame copied to the chip, everything else drawn, and the whole frame.
	const auto stall10 = [](DrawPart part) { return PartStallShown[static_cast<size_t>(part)] / 20000; };
	const unsigned spriteStall = stall10(DrawPart::Monsters) + stall10(DrawPart::Players) + stall10(DrawPart::Items) + stall10(DrawPart::Missiles) + stall10(DrawPart::Objects);
	unsigned otherStall = 0;
	for (const DrawPart part : { DrawPart::Clear, DrawPart::Floor, DrawPart::ViewRest, DrawPart::Panel, DrawPart::Blit, DrawPart::Present })
		otherStall += stall10(part);
	std::snprintf(text, sizeof(text), "mem wait: wall %u spr %u up %u other %u frame %u",
	    stall10(DrawPart::Cells) + stall10(DrawPart::WallPaint) + stall10(DrawPart::WallKey) + stall10(DrawPart::TileMake), spriteStall, stall10(DrawPart::Upload),
	    otherStall, FrameStallShown / 20000);
	DrawString(out, text, Point { Left, Top + rows + 2 + RowHeight * 3 }, { .flags = UiFlags::ColorWhite });
	// Effects since start-up: asked for, started at once, not started for still playing, sent to
	// be loaded (late ones not played), and the chip's voices taken from a sound still playing.
	unsigned asked, started, busy, loads, lateFx;
	DcSfxCounts(&asked, &started, &busy, &loads, &lateFx);
	unsigned voicesBusy, plays, stolen, loaded, refused, soundKb, soundFreeKb;
	ChipVoicesStats(&voicesBusy, &plays, &stolen, &loaded, &refused, &soundKb, &soundFreeKb);
	std::snprintf(text, sizeof(text), "fx asked %u now %u busy %u load %u late %u  chip %u stolen %u",
	    asked, started, busy, loads, lateFx, plays, stolen);
	DrawString(out, text, Point { Left, Top + rows + 2 + RowHeight * 4 }, { .flags = UiFlags::ColorWhite });
	if (SDL_GetTicks() - lastGapLook > 5000) {
		lastGapLook = SDL_GetTicks();
		worstGapMs = 0;
		worstRoom = 0;
	}
}

/** The screen's top rows with the meter in them, the key colour where it draws nothing. */
constexpr int MeterRows = Top + static_cast<int>(NumSections + 1) * RowHeight + 2 + 5 * RowHeight + 4;
OwnedSurface *MeterCache = nullptr;
/** Per row of the cache: the first and last column the meter draws in (first > last: none). */
/**
 * The meter's pixels as a list of the frame's words they lie in (a word: 4 pixels of a row), each
 * with its value; whole words copied as they are, words with the key colour in them pixel by pixel.
 * Checking the whole area every frame instead, mostly key colour, took 2 ms (emulator).
 */
constexpr int MaxMeterWords = 12000;
uint16_t *MeterWordAt = nullptr;
uint32_t *MeterWord = nullptr;
/** Of the words with key colour in them: the pixels that are the meter's (0xFF each), and those pixels' colours. */
uint32_t *MeterMask = nullptr;
int MeterWholeWords = 0;
int MeterWords = 0;
int MeterLeft = 0;
int MeterRight = -1;
} // namespace

void DrawPerfMeter(const Surface &out)
{
	if (!Enabled)
		return;
	if (out.w() < ScreenWidthForMeter || out.h() < MeterRows || out.pitch() != ScreenWidthForMeter) {
		RenderMeter(out);
		return;
	}
	if (MeterCache == nullptr) {
		MeterCache = new OwnedSurface(ScreenWidthForMeter, MeterRows);
		MeterWordAt = new uint16_t[MaxMeterWords];
		MeterWord = new uint32_t[MaxMeterWords];
		MeterMask = new uint32_t[MaxMeterWords];
	}
	if (MeterStale) {
		MeterStale = false;
		for (int y = 0; y < MeterRows; y++)
			std::memset(MeterCache->at(0, y), ChipKeyColour, ScreenWidthForMeter);
		// (drawn into its own buffer: nothing of the view to mark)
		const bool marking = ChipMarkOn;
		ChipMarkOn = false;
		RenderMeter(*MeterCache);
		ChipMarkOn = marking;
		// whole words first, then the ones with some key colour in them
		MeterWords = 0;
		MeterLeft = ScreenWidthForMeter;
		MeterRight = -1;
		for (int pass = 0; pass < 2; pass++) {
			for (int y = 0; y < MeterRows; y++) {
				const auto *row = reinterpret_cast<const uint32_t *>(MeterCache->at(0, y));
				for (int i = 0; i < ScreenWidthForMeter / 4 && MeterWords < MaxMeterWords; i++) {
					const uint32_t w = row[i];
					if (w == 0xFFFFFFFFU)
						continue;
					const uint32_t inverted = ~w;
					const bool whole = ((inverted - 0x01010101U) & ~inverted & 0x80808080U) == 0;
					if (whole != (pass == 0))
						continue;
					uint32_t mask = 0;
					for (int k = 0; k < 4; k++) {
						if (((w >> (8 * k)) & 0xFF) != ChipKeyColour)
							mask |= 0xFFU << (8 * k);
					}
					MeterWordAt[MeterWords] = static_cast<uint16_t>(y * (ScreenWidthForMeter / 4) + i);
					MeterMask[MeterWords] = mask;
					MeterWord[MeterWords++] = w & mask;
					MeterLeft = std::min(MeterLeft, i * 4);
					MeterRight = std::max(MeterRight, i * 4 + 3);
				}
			}
			if (pass == 0)
				MeterWholeWords = MeterWords;
		}
	}
	auto *to = reinterpret_cast<uint32_t *>(out.at(0, 0));
	for (int n = 0; n < MeterWholeWords; n++)
		to[MeterWordAt[n]] = MeterWord[n];
	for (int n = MeterWholeWords; n < MeterWords; n++) {
		uint32_t &word = to[MeterWordAt[n]];
		word = (word & ~MeterMask[n]) | MeterWord[n];
	}
	if (ChipMarkOn && MeterRight >= MeterLeft)
		ChipMarkTouched(out.region.x + MeterLeft, out.region.y, out.region.x + MeterRight, out.region.y + MeterRows - 1);
}

} // namespace dc
} // namespace devilution

#endif
