/**
 * @file dc_diag.hpp
 * @brief Power-on checks and on-screen reports for running on a real console, where there is no log to read
 */
#pragma once

#ifdef __DREAMCAST__

#include <cstdint>

namespace devilution {
namespace dc {

struct VideoMemoryTest {
	/** Patterns written to the video-memory heap read back intact, through the cache and around it. */
	bool ok;
	/** Sequential byte reads, in KB per millisecond, starting from an empty cache. */
	uint32_t videoKbPerMs;
	uint32_t mainKbPerMs;
	/** Which step of the test read back something else (see TestBlock), where, and what. */
	int failedStep;
	uint32_t failedAddress;
	uint32_t expected;
	uint32_t got;
};
/** Test hook: report this step as failed although the memory is fine (the fallback path). */
extern int TestFailVideoMemoryStep;

/** Run before anything is allocated in video memory: it overwrites parts of the heap. */
VideoMemoryTest TestVideoMemory();
extern VideoMemoryTest LastVideoMemoryTest;

/**
 * Text straight onto the visible screen with the console's built-in font. For start-up, before
 * the game owns the display, and for fatal errors.
 */
void ScreenReportBegin();
void ScreenReportLine(const char *format, ...);

/** The start-up hardware report. @param wait keep it up until A is pressed (else 6 seconds) */
void ShowStartupReport(const VideoMemoryTest &test, bool wait);

/**
 * The speed report: for `ms` milliseconds, notes every 2 ms where the game thread and the sound
 * thread are in the program, then shows the busiest places as addresses (tools/addr.py and the
 * linker map name them) with their share of the samples, and how the processor's time was
 * divided between the threads. For a real console: an emulator's timing says little.
 * Start it from the game thread.
 */
void SpeedReportStart(uint32_t ms);
/** Called once a frame: while the report measures, it compares the chip's two ways of drawing the floor. */
void SpeedReportFrame();
bool SpeedReportRunning();
bool SpeedReportReady();
/** Shows the result on screen and prints it. @param wait keep it up until A is pressed (else 3 s) */
void SpeedReportShow(bool wait);

} // namespace dc
} // namespace devilution

#endif
