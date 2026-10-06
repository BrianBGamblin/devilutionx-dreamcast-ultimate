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
};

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

} // namespace dc
} // namespace devilution

#endif
