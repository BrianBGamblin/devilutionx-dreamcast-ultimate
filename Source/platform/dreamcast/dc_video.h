/**
 * @file dc_video.h
 * @brief Dreamcast-specific video conversion layer
 *
 * DevilutionX renders to an 8bpp paletted surface. Dreamcast SDL only
 * supports 16bpp (RGB565). This module provides:
 *
 * 1. Palette management: Converts 8-bit RGB palette entries to RGB565 LUT
 * 2. Frame conversion: Expands 8bpp pixels to 16bpp using the LUT
 *
 * Performance target: <5ms per frame at 640x480
 */

#ifndef DEVILUTIONX_DC_VIDEO_H
#define DEVILUTIONX_DC_VIDEO_H

#ifdef __DREAMCAST__

#include <SDL.h>
#include <cstddef>
#include <cstdint>

namespace devilution {
namespace dc {

/**
 * @brief Initialize the Dreamcast video conversion layer
 * @param width Screen width (typically 640)
 * @param height Screen height (typically 480)
 * @return true on success
 */
bool VideoInit(int width, int height);

/**
 * @brief Shutdown and free video resources
 */
void VideoShutdown();

/**
 * @brief Update the RGB565 palette lookup table
 *
 * Called when the game changes its palette. Converts each entry
 * from RGB888 to RGB565 format.
 *
 * @param palette SDL palette with 256 RGB entries
 */
void UpdatePalette(const SDL_Palette *palette);

/**
 * @brief Update a range of palette entries
 * @param colors Pointer to SDL_Color array
 * @param firstColor Starting index (0-255)
 * @param nColors Number of colors to update
 */
void UpdatePaletteRange(const SDL_Color *colors, int firstColor, int nColors);

/**
 * @brief Convert an 8bpp frame to 16bpp
 *
 * This is the hot path - called every frame.
 *
 * @param src 8bpp source surface (PalSurface)
 * @param dst 16bpp destination surface (video framebuffer)
 */
void ConvertAndUpload(const SDL_Surface *src, SDL_Surface *dst);

/**
 * @brief Convert RGB888 to RGB565
 * @param r Red component (0-255)
 * @param g Green component (0-255)
 * @param b Blue component (0-255)
 * @return Packed RGB565 value
 */
inline uint16_t RGB888toRGB565(uint8_t r, uint8_t g, uint8_t b)
{
	// RGB565: RRRRRGGGGGGBBBBB
	return static_cast<uint16_t>(
	    ((r & 0xF8) << 8) | // 5 bits red
	    ((g & 0xFC) << 3) | // 6 bits green
	    ((b & 0xF8) >> 3)); // 5 bits blue
}

/**
 * @brief Check if DC video layer is active
 */
bool IsInitialized();

/**
 * @brief Show an 8-bit 640x480 frame: palette-convert it straight into video memory
 *
 * Uses the palette tables kept by UpdatePaletteRange and the SH4 store queues; no intermediate
 * 16-bit buffer.
 *
 * @return false if the surface is not the expected format (caller falls back to SDL_Flip)
 */
bool PresentDirect(const SDL_Surface *src);

/**
 * For televisions that cut off part of the picture: squeeze the 480 rows into `rows` rows and
 * the 640 columns into `cols` columns (rows and columns are left out evenly) and move the
 * picture down by `shift` rows and right by `shiftX` columns. 480, 0, 640, 0 is the plain frame.
 */
void SetPictureFit(int rows, int shift, int cols, int shiftX);

/**
 * Takes the flicker out of one-line details on an interlaced (television) display by showing
 * each row mixed with the row below. 0 = off, 1 = the panel during play and every other
 * screen whole, 2 = everything (both a quarter of the lower row), 3 = as 1 but half and half
 * (no flicker left, thin strokes doubled). Does nothing on a progressive (VGA) display unless
 * `alsoOnVga` (for tests).
 */
void SetFlickerFilter(int mode, bool alsoOnVga = false);
/** How long the video chip took to draw its last picture, in milliseconds (0 without the chip). */
unsigned ChipRenderMs();
/** The same in microseconds. */
unsigned ChipRenderUs();
/**
 * The most spare list room (64-byte blocks) the chip took in one frame for screen squares whose
 * list ran past its own, and in *lost the times it ran out of room altogether or refused what it
 * was sent (strip halt, input error, input overflow: a console only), since the last call.
 */
unsigned ChipListRoom(unsigned *lost);
/** The same since start-up, for test runs (not reset). */
unsigned ChipListRoomSinceStart(unsigned *lost);
/** First row that mode 1 filters during play: the top of the main panel. */
extern int FilterFromRowInGame;
/**
 * First row that, during play, is fitted to a smaller picture by mixing neighbouring rows and
 * columns instead of leaving some out (text survives the first, not the second). The panel
 * below the view; other screens are fitted that way whole.
 */
extern int TextFromRowInGame;
/** Off while a video plays: its frames are all picture and need every millisecond. */
void SetTextCare(bool on);

/**
 * From here on the video chip (PowerVR) shows the frames: PresentDirect copies what changed of
 * the 8-bit picture into a texture of 256-colour pixels and the chip draws it as one rectangle
 * with the game's palette. The processor no longer converts pixels to colours, and a palette
 * change (a fade) costs 256 register writes instead of the whole screen again.
 * Call once, after the display mode is set and while the video-memory heap is empty: the
 * chip's start-up clears all of video memory and takes part of it, so the heap becomes a
 * block of the chip's texture memory. Also allocates the stream buffers (dc_stream_buffer.hpp).
 * @return false if the chip could not be started (the processor goes on showing the frames)
 */
bool StartVideoChip();
/** For test output. */
bool VideoChipRunning();
/**
 * The display's clock: refreshes counted so far, when the last one was (timer microseconds, 0:
 * none yet), how long one takes, and the count when the last frame was handed to the chip.
 */
void ChipDisplayClock(int *refresh, uint64_t *atUs, uint32_t *periodUs, int *lastFrameAt);

/**
 * The chip draws the dungeon floor (with the chip on, and unless switched off for a test).
 * The game then leaves the floor out of its frame: it fills the view with ChipKeyColour before
 * drawing (the chip shows its floor through those pixels), and for every floor triangle asks
 * for the texture slot of that tile in that light (ChipFloorSlot; needsPixels: draw the tile
 * into a 32x32 buffer of the key colour and hand it over with ChipFloorStore), then says
 * where it goes (ChipFloorAdd, top left corner on the 640x480 screen). A slot of -1: no room
 * this frame, draw the triangle the usual way.
 */
constexpr uint8_t ChipKeyColour = 255;
bool ChipFloorActive();
void SetChipFloorWanted(bool wanted);
/** A new game frame starts: forget the last frame's floor. */
/**
 * @param scale 2 with Zoom: the game draws the view at half size and enlarges it
 * @param offsetX where the enlarged view starts on the screen (an open left panel)
 * @param frameSurface the game's frame while the chip draws its tiles (for ChipDarkBox), else null
 */
void ChipFloorBegin(int scale = 1, int offsetX = 0, const void *frameSurface = nullptr);
/**
 * A half-transparent rectangle of a palette colour over the frame: the chip lays it over its
 * tiles. The game still blends its own frame's pixels, leaving ChipKeyColour as it is.
 * @param x,y on the 640x480 screen
 * @return false: that surface is not the frame, or the chip draws no tiles now (blend as usual)
 */
bool ChipDarkBox(const void *surface, int x, int y, int w, int h, uint8_t colour);
/** The level's tiles are gone, or a screen without a dungeon follows. */
void ChipFloorReset();
/** The light tables changed under the same tiles: every lit tile is made again when next needed. */
void ChipFloorForget();
int ChipFloorSlot(const uint8_t *src, const uint8_t *tbl, bool *needsPixels);
void ChipFloorStore(int slot, const uint8_t *pixels, int pitch);
/**
 * @param light its light level, with lighting by the chip (the slot then holds the tile at full light)
 * @return false: the chip has no room for it at that place on the screen, paint it as usual
 */
bool ChipFloorAdd(int slot, int x, int y, int light = 0, const uint8_t *corners = nullptr);
/**
 * Smooth lighting this frame (lit by the chip, and wanted): a floor piece's light given at its
 * corners (top left, top right, bottom left, bottom right; each the sum of the levels of the four
 * tiles meeting there) is shaded between them instead of one level for the whole piece.
 */
bool ChipSmoothLight();
/**
 * The floor's triangles on the chip's solid list as their own shapes (SubmitFloorSolid) rather
 * than as squares on the punch-through list. The texture (ChipFloorSlot) must be the one made for
 * it: the texels round the shape coloured like their neighbours.
 * @param right the right half of its tile (otherwise the left)
 * @return false: no room in the chip's lists there, hand it over the usual way (ChipFloorAdd)
 */
bool ChipFloorSolidAdd(int slot, int x, int y, bool right, int light = 0, const uint8_t *corners = nullptr);
bool ChipFloorSolidWanted();
/** Test switch (script `X 8192` turns it off). */
void SetChipFloorSolidWanted(bool wanted);
void SetChipSmoothLight(bool wanted);
/** Test switch (script `X 32768` turns it off): smooth lighting reaches the wall pieces too (ChipWallAdd). */
void SetChipSmoothWalls(bool wanted);
/**
 * Lighting by the chip, set for each frame of the dungeon: tiles and sprites are kept at full
 * light and the chip darkens each piece by a colour for its light level, worked out from the
 * palette and the light tables (Diablo's tables move each colour down its own ramp of the
 * palette: the chip's colour per level is the closest a multiplication comes to that).
 * @param tables the level's 16 light tables (LightTables), or null: lit through the tables as before
 */
void ChipSetLighting(const uint8_t *tables);
/** The light level (0-15) that table is, or -1: not a light table, or lighting by the chip is off. */
int ChipLightLevel(const uint8_t *table);
/**
 * Solid wall pieces the same way (same slots), each over the floor and over the pieces handed
 * over before it. The game must also put the piece's shape into its frame in ChipKeyColour:
 * what it painted there earlier (a monster further back) is behind this piece.
 */
bool ChipWallsActive();
void SetChipWallsWanted(bool wanted);
/** Test switch: the game's frame copied to the chip whole every frame. */
void SetChipWholeUpload(bool whole);
/** Test switch: each frame every tile texture the chip is to draw is read back and checked. */
void SetChipCheckTextures(bool check);
/** Test switch: the chip's tile store made small, so that many tiles are refused. */
void SetChipFewWays(bool few);
/** Test switch: a fitted picture placed as on disc 10 (whole pixels, no quarter-pixel nudge). */
void SetChipFitUnnudged(bool unnudged);
/** Test switch: pieces with no key colour on the chip's solid list (or all punch-through, as before). */
void SetChipSolidWanted(bool wanted);
/** Pieces on the chip's solid list in the frame being made. */
unsigned ChipSolidCount();
/** Test switch: the game's frame over the whole picture (or only where it holds more than the key colour). */
void SetChipWholeFrame(bool whole);
/** The chip's 32x32 screen squares the game's frame was drawn in, last frame (of 300). */
unsigned ChipFrameSquares();
/** Test (script `X 8`): pixels besides the key colour found in squares the frame was left out of, in all. */
unsigned ChipFrameSkipWrong();
/**
 * Fills the view with the key colour for a new frame, leaving out the 16x8 pieces the last frame
 * already had all key (known from copying it to the chip). The view's top left is the frame's.
 */
void ChipClearView(uint8_t *pixels, int pitch, int width, int height);
/**
 * Pause and death redden the view through `table` (colours below 32 kept when `keepCycling`).
 * @return true: the chip's tiles are in this frame and will be reddened by the chip; the caller
 * leaves the key colour as it is
 */
bool ChipRedBack(const uint8_t *table, bool keepCycling);
/** Test switch: videos the old way (doubled by the processor, the whole frame copied). */
void SetChipVideoWanted(bool wanted);
/**
 * With the chip on: a video frame of `width` x `height` palette pixels, shown `scale` times its
 * size in the middle of the picture (the chip does the enlarging).
 * @return false: not with the chip, or a size it cannot take; show it the usual way
 */
bool PresentVideoFrame(const uint8_t *pixels, int width, int height, int scale);
/**
 * Sprites by the chip (step 2): while the dungeon is drawn (the game sets this around its tiles and
 * what stands on them), a sprite drawn plainly or through a colour table becomes a piece of the
 * chip's instead of pixels in the frame. Its picture (the sprite through the table) is kept in a
 * 1024x1024 texture of 128x128 cells; it lies before or behind the walls in the order drawn.
 */
extern bool ChipSpritesNow;
/** Test switch (script `X 4096`): every object, item and monster in view drawn with its outline, as the one under the pointer is. */
extern bool TestOutlineAll;
/** Set by ChipSprite when it took a sprite over something already painted: the caller fills the sprite's shape in the frame with ChipKeyColour, then clears it. */
extern bool ChipSpriteStampKey;
/**
 * A sprite drawn through two colour tables at once (ClxDrawWithTypeTrn) comes with the two made
 * into one, at an address that names nothing; these name its picture instead (null otherwise).
 */
extern const uint8_t *ChipSpriteFirstTable;
extern const uint8_t *ChipSpriteSecondTable;
/**
 * @param out, position as for ClxDraw (bottom left of the sprite)
 * @param trn the colour table, or nullptr
 * @param blended at half strength over what lies behind it (ClxDrawBlended)
 * @return false: draw it the usual way (too large, no room in the texture or in the chip's lists)
 */
bool ChipSprite(int outX, int outY, int outW, int outH, int x, int y, const uint8_t *pixelData, size_t pixelDataSize, unsigned width, unsigned height, const uint8_t *trn, bool blended = false);
/**
 * Spell light: a soft pool of coloured light the chip adds over the floor and the walls behind,
 * centred on (x, y) of the frame (the view's own coordinates plus its place, as for ChipSprite).
 * @param radius half its width in pixels (it is half as tall: lying on the floor)
 * @param rgb its colour; @param strength 0-255
 * @return false: not now (no chip tiles in this frame, no room)
 */
bool ChipGlow(int x, int y, int radius, uint32_t rgb, int strength);
/** Test switch (script `X 512`): sprites painted by the processor, as before. */
void SetChipSpritesWanted(bool wanted);
bool ChipSpritesWanted();
/** Sprites on the chip in the frame being made, pictures made since the last call, sprites refused since the last call. */
void ChipSpriteStats(unsigned *shown, unsigned *made, unsigned *refused, unsigned why[5]);
/** For test output, since the start: pieces whose slot held another tile, textures found changed, frames that found dithering on. */
void ChipCheckStats(unsigned *slotChanged, unsigned *textureChanged, unsigned *ditherFound);
/**
 * @param seeThrough at half strength over what lies behind it (and then nothing is keyed out of the frame)
 * @param shade smooth lighting: its light in quarters of a level (0-60), so that a wall does not
 * step a whole level at once as the light moves; -1: its level
 */
bool ChipWallAdd(int slot, int x, int y, bool seeThrough, int light = 0, int shade = -1);
/** Wall pieces in this frame; pieces refused for want of room at their place since the last call. */
void ChipWallStats(unsigned *walls, unsigned *binRefused);

/**
 * Which 32x32 squares of the screen the processor has painted into since the frame's view was
 * filled with the key colour (one row of bits per 32 screen rows). A wall piece handed to the
 * chip keys its shape out of the frame only where something was painted; elsewhere the key
 * colour is still there and there is nothing to do. Everything that paints into the view while
 * the tiles are being drawn must mark its box: sprites, outlines, tiles the processor paints.
 */
/** 16x8 pieces of the frame copied to the chip, and left out as unchanged key colour, since the last call. */
void ChipUploadStats(unsigned *copied, unsigned *skipped, unsigned *unlooked, unsigned *missed);
/** Pieces not copied since the last call because they held the same pixels as last time. */
unsigned ChipUnchangedTaken();

extern bool ChipMarkOn;
/**
 * The view is being marked until the frame goes to the chip (ChipClearView started it): not only
 * while the tiles are drawn, everything painted into the view afterwards must mark its box too,
 * or the copy to the chip leaves it out (a test run with `X 8` prints MARKMISS for each such place).
 */
bool ChipViewMarking();
/** A test script runs: the chip's own checks on (SLOTCHANGED, which costs a walk over every piece every frame). */
void SetChipTestRun();
extern uint32_t ChipTouched[15];
/** This frame's wall pieces that the processor painted: in full darkness, half see-through; pieces keyed out of the frame; see-through pieces by the chip. */
extern unsigned ChipWallCounts[4];

/** @param x0,y0,x1,y1 the box on the 640x480 screen, corners included */
inline void ChipMarkTouched(int x0, int y0, int x1, int y1)
{
	if (x1 < 0 || y1 < 0 || x0 >= 640 || y0 >= 480)
		return;
	const unsigned col0 = x0 < 0 ? 0U : static_cast<unsigned>(x0) >> 5;
	const unsigned col1 = x1 >= 640 ? 19U : static_cast<unsigned>(x1) >> 5;
	const uint32_t mask = ((2U << col1) - 1) & ~((1U << col0) - 1);
	const int row1 = y1 >= 480 ? 14 : y1 >> 5;
	for (int row = y0 < 0 ? 0 : y0 >> 5; row <= row1; row++)
		ChipTouched[row] |= mask;
}

inline bool ChipIsTouched(int x0, int y0, int x1, int y1)
{
	if (x1 < 0 || y1 < 0 || x0 >= 640 || y0 >= 480)
		return false;
	const unsigned col0 = x0 < 0 ? 0U : static_cast<unsigned>(x0) >> 5;
	const unsigned col1 = x1 >= 640 ? 19U : static_cast<unsigned>(x1) >> 5;
	const uint32_t mask = ((2U << col1) - 1) & ~((1U << col0) - 1);
	const int row1 = y1 >= 480 ? 14 : y1 >> 5;
	uint32_t any = 0;
	for (int row = y0 < 0 ? 0 : y0 >> 5; row <= row1; row++)
		any |= ChipTouched[row] & mask;
	return any != 0;
}
/** For test output: triangles in the current frame; tiles made and triangles refused since the last call. */
void ChipFloorStats(unsigned *quads, unsigned *uploads, unsigned *refused);
/** For test output: pixels of the key colour in a frame (should be none while the game draws everything). */
unsigned CountKeyPixels(const SDL_Surface *src);

/** Something else wrote to the screen (a report): every row is converted again. */
void InvalidateScreen();

/**
 * The next PresentDirect converts only the rows marked with MarkRowsForPresent after this call
 * (rows top up to, not including, bottom). Without it a present converts the whole screen.
 */
void BeginPartialPresent();
void MarkRowsForPresent(int top, int bottom);
/** The same for a rectangle (left and top inside, right and bottom outside). */
void MarkRectForPresent(int left, int top, int right, int bottom);

/**
 * How many display refreshes each frame stays on screen at least: 1 (up to 60 frames a second)
 * or 2 (a steady 30, for when 60 cannot be held and an even pace feels better than a varying one).
 * Only with page flipping.
 */
extern volatile int MinRefreshesPerFrame;

/** Microseconds the last PresentDirect spent converting the frame, and waiting for the display. */
extern uint32_t LastConvertUs;
extern uint32_t LastWaitUs;
/** 16-pixel blocks of text rows the last PresentDirect fitted with care (a narrowed picture only). */
extern uint32_t LastTextBlocks;

/** Frames shown since power-on (the `f` script command measures frame rate with it). */
extern uint32_t FramesPresented;

} // namespace dc
} // namespace devilution

#endif // __DREAMCAST__
#endif // DEVILUTIONX_DC_VIDEO_H
