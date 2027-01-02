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
/**
 * How evenly the game's motion reaches the screen. A frame shows the game as it stood at some
 * moment (PaceDrawn) and goes up at some display refresh (PaceShown); from one frame to the next
 * the two should advance by the same time. Where they do not, what moves on screen jerks.
 */
/**
 * The clock reading (as SDL_GetTicks) a frame about to be drawn should show the game at. Not
 * simply now: frames reach the screen only at its refreshes, so the moments the game is drawn at
 * (now, now + 29 ms, + 29, + 42...) are not the moments it is seen at (every 33.4 ms), and what
 * moves on screen went by fits and starts. This is the refresh the frame will be seen at, less
 * the usual time from here to there: it advances by whole refreshes, as the display does.
 */
uint32_t PaceFrameMs();
/** What PaceFrameMs last gave. */
uint32_t PaceFrameMsLast();
/** The frame is drawn and about to be handed to the chip. */
void PaceReady(uint64_t nowUs);
/** Test rig: PaceFrameMs gives the plain clock (as every version to 1.5.1 did). */
void PaceSetPlainClock(bool plain);
void PaceDrawn(uint32_t gameMs);
void PaceShown(int refresh);
/** Prints the figures since the last call (EVEN ...) and starts afresh. */
void PacePrint();
/** Test rig: every game frame costs this much more work (a slower scene, or the console). */
void PaceSetExtraWork(uint32_t us);
void PaceExtraWork();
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
