/**
 * @file dc_perf.hpp
 * @brief On-screen performance meter: where each frame's time goes, and how much memory is left
 *
 * Start + L (the "Performance meter" pad action) switches it on and off. One bar per part of a
 * frame, 10 pixels per millisecond, averaged over half a second, with marks at 16.7 ms (60 frames
 * a second) and 33.3 ms (30):
 *   logic  the game's rules, 20 times a second
 *   draw   drawing the 8-bit picture
 *   show   converting it to the display's 16-bit format
 *   wait   waiting for the display (only when the game is ahead of it)
 *   frame  the whole frame, i.e. 1000 / frames per second
 * and a line with main memory in use and to spare, and video memory in use.
 * It exists for real consoles: an emulator's timing says little about these numbers.
 */
#pragma once

#ifdef __DREAMCAST__

#include <cstdint>

#include "engine/surface.hpp"

namespace devilution {
namespace dc {

enum class PerfSection : uint8_t {
	Logic,
	Draw,
	Show,
	Wait,
	Count,
};

/** Microseconds since power-on. */
uint64_t PerfNowUs();

void PerfAdd(PerfSection section, uint64_t microseconds);

/** Call when a frame has been presented. */
void PerfFrameDone();

void PerfCycleMode();

/** What a frame costs to make (logic, drawing, converting; not the wait for the display), in
 *  microseconds, averaged over the last few frames. */
uint32_t PerfWorkUs();
/**
 * The work is measured afresh: for the next half second PerfWorkUs gives 0 (not known yet).
 * At a level's start (its first frames make its tiles and cost several times a usual one) and
 * when the meter is switched (it costs a few milliseconds itself). Frame pacing starts again at
 * 60 then: without this, one dear frame held it at 30 until frames cost under 14 ms, which a
 * town at 15 never does (Brian, disc 13: 60 in town the first time, 30 the second).
 */
void PerfRestartWork();
/** Frames of the game itself drawn so far (menus, loading screens and videos do not count). */
uint32_t PerfGameFrames();

/** The meter's figures, microseconds a frame over the last half second: 0 logic, 1 draw, 2 show, 3 wait, 4 the whole frame. */
uint32_t PerfShownUs(int section);

/** The last video played: frames decoded, frames drawn, time taken (storm_svid.cpp fills these). */
extern unsigned VideoFramesDecoded;
extern unsigned VideoFramesDrawn;
extern unsigned VideoMs;
/** Of that: microseconds decoding (the next frame and its sound) and showing (doubling + present). */
extern uint64_t VideoDecodeUs;
extern uint64_t VideoShowUs;
/** Microseconds the sound thread used while videos played (making their sound ready for the chip). */
extern uint64_t VideoSoundUs;
/** Microseconds frames came later than their time, all frames together (the wait overslept, or the work took too long). */
extern uint64_t VideoLateUs;
/** Test aid (script `n 524288`): every decoded video frame folded into one number. */
extern bool VideoChecksumWanted;
extern uint32_t VideoChecksum;

/** Parts of drawing a frame, timed each on its own (a part inside another is not counted twice). */
enum class DrawPart : uint8_t {
	Clear,
	Floor,
	Cells,
	Monsters,
	Players,
	Items,
	Missiles,
	Objects,
	ViewRest,
	/** Of the cells: wall pieces the processor paints (the chip had no room), key fills behind chip walls, lit tiles made for the chip. */
	WallPaint,
	WallKey,
	TileMake,
	Panel,
	Blit,
	/** RenderPresent: the frame to the chip (or converted), and the wait for the display. */
	Present,
	/** Of the present, with the chip: the frame copied into the chip's texture. */
	Upload,
	Count,
};

/** Times a part of drawing from here to the end of the scope (script `m` prints the sums). */
/** Parts are timed only while the meter shows or a test script runs (PerfTimePartsForScript): each timer costs. */
extern bool PartsTimed;
void PerfTimePartsForScript();

class DrawPartTimer {
public:
	explicit DrawPartTimer(DrawPart part);
	~DrawPartTimer();
	DrawPartTimer(const DrawPartTimer &) = delete;
	DrawPartTimer &operator=(const DrawPartTimer &) = delete;

private:
	DrawPart part_;
	DrawPart outer_;
	bool hasOuter_;
	bool active_;
};

/** Microseconds a frame each part took since the last call, and the frames counted; then starts again. */
void DrawPartsTaken(uint32_t usPerFrame[static_cast<size_t>(DrawPart::Count)], uint32_t *frames);

/** Shows or hides the meter (the Performance Meter setting). */
void PerfSetShown(bool shown);

/** Draws the meter if it is switched on. */
void DrawPerfMeter(const Surface &out);

} // namespace dc
} // namespace devilution

#endif
