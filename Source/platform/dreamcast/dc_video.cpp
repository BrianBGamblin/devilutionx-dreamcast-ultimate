/**
 * @file dc_video.cpp
 * @brief Dreamcast video conversion implementation
 *
 * The "Inner Loop" - this code runs 307,200 times per frame (640x480).
 * Every cycle counts!
 *
 * Optimization techniques used:
 * 1. Palette LUT fits in L1 cache (512 bytes for 256 RGB565 entries)
 * 2. Process 16 pixels at a time for throughput
 */

#ifdef __DREAMCAST__

#include "dc_video.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <kos.h>

#include "dc_init.hpp"
#include "dc_perf.hpp"
#include "dc_stream_buffer.hpp"
#include "dc_vram_heap.hpp"

namespace devilution {
namespace dc {

namespace {

// RGB565 palette lookup table (256 entries x 2 bytes = 512 bytes)
// Aligned to 32 bytes for cache efficiency
alignas(32) uint16_t palette565[256];
// 32-bit word lookup tables used by the packed conversion path.
alignas(32) uint32_t palette565FirstWord[256];
alignas(32) uint32_t palette565SecondWord[256];
// The same colours as the chip takes them (8 bits each, the top byte = solid).
alignas(32) uint32_t paletteArgb[256];

bool initialized = false;

// Three frame buffers in video memory: one on screen, one finished and waiting for the vertical
// blank, one free to receive the next frame. The blank interrupt switches the display to the
// waiting buffer, so nothing tears. The game only waits when it finishes a second frame before
// the first was shown, i.e. when it runs faster than the display: that is the frame rate cap.
// (With two buffers the game stalled whenever the waiting frame had not been shown yet:
// level 1 fell from 56 to 50 fps.)
constexpr int ScreenRows = 480;
constexpr uint32_t FrameBufferBytes = 640 * ScreenRows * 2;
constexpr int NumFrameBuffers = 3;

// What each buffer still has to receive: per row of the frame, a range of 16-pixel blocks
// [first, end); first >= end means the row is up to date. The game marks what it redrew (the
// play area every frame, parts of the bottom panel only when they change, and of those only
// the columns: a life orb is a seventh of the rows it sits in); everything else that presents
// a frame - menus, loading screens, fades - marks nothing and gets the whole screen. A change
// has to reach every buffer, so each keeps its own list.
bool PartialPresent = false;
bool PaletteChanged = true;
/** Counts palette changes (the chip's light colours are worked out again after one). */
uint32_t PaletteVersion = 0;

/**
 * The pieces' vertices go to the chip through the store queues directly, as KOS's direct
 * rendering does (headers still through pvr_prim): through pvr_prim, a call and a copy loop each,
 * handing a frame's pieces over took about a millisecond more (emulator).
 */
pvr_dr_state_t Dr;

/** One 32-byte block (a vertex, or half of a sprite piece) to the chip. */
inline void Send(const void *data)
{
	auto *to = reinterpret_cast<uint32_t *>(pvr_dr_target(Dr));
	const auto *from = static_cast<const uint32_t *>(data);
	to[0] = from[0];
	to[1] = from[1];
	to[2] = from[2];
	to[3] = from[3];
	to[4] = from[4];
	to[5] = from[5];
	to[6] = from[6];
	to[7] = from[7];
	pvr_dr_commit(to);
}
constexpr int RowBlocks = 40;
uint8_t RowFirst[NumFrameBuffers][ScreenRows];
uint8_t RowEnd[NumFrameBuffers][ScreenRows];

void MarkEverything()
{
	std::memset(RowFirst, 0, sizeof(RowFirst));
	std::memset(RowEnd, RowBlocks, sizeof(RowEnd));
}

/** Buffer on screen. */
volatile int FrontBuffer = 0;
/** Buffer holding a finished frame that waits for the vertical blank, or -1. */
volatile int PendingBuffer = -1;
bool FlipHandlerInstalled = false;

void ShowFrameBuffer(int buffer)
{
	const uint32_t base = static_cast<uint32_t>(buffer) * FrameBufferBytes;
	PVR_SET(PVR_FB_ADDR, base);
	// interlaced modes read the odd field one line further down
	if ((vid_mode->flags & VID_INTERLACE) != 0)
		PVR_SET(PVR_FB_IL_ADDR, base + 640 * 2);
}

/** Display refreshes since the picture last changed. */
volatile int RefreshesSinceFlip = 0;

volatile int ChipRefreshes = 0;
volatile uint64_t ChipRefreshAtUs = 0;
volatile uint32_t ChipRefreshPeriodUs = 16683;

void VblankFlip(uint32_t, void *)
{
	ChipRefreshes = ChipRefreshes + 1;
	{
		const uint64_t now = timer_us_gettime64();
		const uint64_t since = now - ChipRefreshAtUs;
		// (60 or 50 a second: measured, not assumed)
		if (since > 12000 && since < 24000)
			ChipRefreshPeriodUs = (ChipRefreshPeriodUs * 15 + static_cast<uint32_t>(since)) / 16;
		ChipRefreshAtUs = now;
	}
	genwait_wake_all(const_cast<int *>(&ChipRefreshes));
	if (RefreshesSinceFlip < 100)
		RefreshesSinceFlip = RefreshesSinceFlip + 1;
	if (PendingBuffer < 0 || RefreshesSinceFlip < MinRefreshesPerFrame)
		return;
	RefreshesSinceFlip = 0;
	FrontBuffer = PendingBuffer;
	ShowFrameBuffer(FrontBuffer);
	PendingBuffer = -1;
	genwait_wake_all(const_cast<int *>(&PendingBuffer));
}

inline void UpdatePaletteEntry(int index, uint16_t rgb565)
{
	if (palette565[index] != rgb565)
		PaletteChanged = true;
	palette565[index] = rgb565;
#if SDL_BYTEORDER == SDL_LIL_ENDIAN
	palette565FirstWord[index] = rgb565;
	palette565SecondWord[index] = static_cast<uint32_t>(rgb565) << 16;
#else
	palette565FirstWord[index] = static_cast<uint32_t>(rgb565) << 16;
	palette565SecondWord[index] = rgb565;
#endif
}

/**
 * @brief Convert 16 pixels from 8bpp to 16bpp
 *
 * This is the innermost loop - fully unrolled for speed.
 */
inline void Convert16PixelsScalar(const uint8_t *src, uint16_t *dst)
{
	dst[0] = palette565[src[0]];
	dst[1] = palette565[src[1]];
	dst[2] = palette565[src[2]];
	dst[3] = palette565[src[3]];
	dst[4] = palette565[src[4]];
	dst[5] = palette565[src[5]];
	dst[6] = palette565[src[6]];
	dst[7] = palette565[src[7]];
	dst[8] = palette565[src[8]];
	dst[9] = palette565[src[9]];
	dst[10] = palette565[src[10]];
	dst[11] = palette565[src[11]];
	dst[12] = palette565[src[12]];
	dst[13] = palette565[src[13]];
	dst[14] = palette565[src[14]];
	dst[15] = palette565[src[15]];
}

/**
 * @brief Convert 16 pixels using packed 32-bit writes (2 pixels per store)
 *
 * SH4 is efficient at aligned 32-bit loads/stores, so this path halves
 * the number of destination stores compared to scalar 16-bit writes.
 */
inline void Convert16PixelsPacked(const uint8_t *src, uint16_t *dst)
{
#if defined(__SH4__) || defined(__sh__)
	// Pull upcoming source bytes into cache early on SH4.
	__builtin_prefetch(src + 32, 0, 3);
	__builtin_prefetch(src + 64, 0, 3);
#endif
	uint32_t *dst32 = reinterpret_cast<uint32_t *>(dst);
	dst32[0] = palette565FirstWord[src[0]] | palette565SecondWord[src[1]];
	dst32[1] = palette565FirstWord[src[2]] | palette565SecondWord[src[3]];
	dst32[2] = palette565FirstWord[src[4]] | palette565SecondWord[src[5]];
	dst32[3] = palette565FirstWord[src[6]] | palette565SecondWord[src[7]];
	dst32[4] = palette565FirstWord[src[8]] | palette565SecondWord[src[9]];
	dst32[5] = palette565FirstWord[src[10]] | palette565SecondWord[src[11]];
	dst32[6] = palette565FirstWord[src[12]] | palette565SecondWord[src[13]];
	dst32[7] = palette565FirstWord[src[14]] | palette565SecondWord[src[15]];
}

void ConvertFrame(const uint8_t *src, uint16_t *dst, int width, int height, int srcPitch, int dstPitch)
{
	for (int y = 0; y < height; y++) {
		const uint8_t *srcRow = src + y * srcPitch;
		uint16_t *dstRow = reinterpret_cast<uint16_t *>(reinterpret_cast<uint8_t *>(dst) + y * dstPitch);
		const bool canUsePackedPath = (reinterpret_cast<uintptr_t>(dstRow) & (alignof(uint32_t) - 1)) == 0;

		int x = 0;
		if (canUsePackedPath) {
			for (; x + 16 <= width; x += 16) {
				Convert16PixelsPacked(srcRow + x, dstRow + x);
			}
		} else {
			for (; x + 16 <= width; x += 16) {
				Convert16PixelsScalar(srcRow + x, dstRow + x);
			}
		}

		for (; x < width; x++) {
			dstRow[x] = palette565[srcRow[x]];
		}
	}
}

} // anonymous namespace

bool VideoInit([[maybe_unused]] int width, [[maybe_unused]] int height)
{
	for (int i = 0; i < 256; i++) {
		UpdatePaletteEntry(i, RGB888toRGB565(i, i, i));
	}

	initialized = true;
	return true;
}

void VideoShutdown()
{
	initialized = false;
}

void UpdatePalette(const SDL_Palette *palette)
{
	if (!palette || !palette->colors)
		return;

	UpdatePaletteRange(palette->colors, 0, palette->ncolors);
}

void UpdatePaletteRange(const SDL_Color *colors, int firstColor, int nColors)
{
	if (!colors)
		return;

	if (firstColor + nColors > 256)
		nColors = 256 - firstColor;

	for (int i = 0; i < nColors; i++) {
		const SDL_Color &c = colors[i];
		UpdatePaletteEntry(firstColor + i, RGB888toRGB565(c.r, c.g, c.b));
		const uint32_t argb = 0xFF000000 | (static_cast<uint32_t>(c.r) << 16) | (static_cast<uint32_t>(c.g) << 8) | c.b;
		if (paletteArgb[firstColor + i] != argb) {
			PaletteChanged = true;
			PaletteVersion++;
		}
		paletteArgb[firstColor + i] = argb;
	}
}

void ConvertAndUpload(const SDL_Surface *src, SDL_Surface *dst)
{
	if (!initialized || !src || !dst)
		return;

	const uint8_t *srcPixels = static_cast<const uint8_t *>(src->pixels);
	uint16_t *dstPixels = static_cast<uint16_t *>(dst->pixels);

	if (!srcPixels || !dstPixels)
		return;

	const int width = src->w < dst->w ? src->w : dst->w;
	const int height = src->h < dst->h ? src->h : dst->h;

	ConvertFrame(srcPixels, dstPixels, width, height, src->pitch, dst->pitch);
}

bool IsInitialized()
{
	return initialized;
}

uint32_t FramesPresented = 0;
volatile int MinRefreshesPerFrame = 1;
uint32_t LastConvertUs = 0;
uint32_t LastWaitUs = 0;
uint32_t LastTextBlocks = 0;
int FilterFromRowInGame = 336;
int TextFromRowInGame = 352;

void BeginPartialPresent()
{
	PartialPresent = true;
}

void MarkRectForPresent(int left, int top, int right, int bottom)
{
	if (top < 0)
		top = 0;
	if (bottom > ScreenRows)
		bottom = ScreenRows;
	if (left < 0)
		left = 0;
	if (right > 640)
		right = 640;
	if (top >= bottom || left >= right)
		return;
	const auto first = static_cast<uint8_t>(left / 16);
	const auto end = static_cast<uint8_t>((right + 15) / 16);
	for (int buffer = 0; buffer < NumFrameBuffers; buffer++) {
		for (int y = top; y < bottom; y++) {
			if (first < RowFirst[buffer][y])
				RowFirst[buffer][y] = first;
			if (end > RowEnd[buffer][y])
				RowEnd[buffer][y] = end;
		}
	}
}

void MarkRowsForPresent(int top, int bottom)
{
	MarkRectForPresent(0, top, 640, bottom);
}

namespace {
constexpr int ScreenCols = 640;
constexpr int Pairs = ScreenCols / 2;
/** Two 5-6-5 pixels with the lowest bit of each colour cleared: halves of them add without carry. */
constexpr uint32_t HalfMask = 0xF7DEF7DE;

int FitRows = ScreenRows;
int FitShift = 0;
int FitCols = ScreenCols;
int FitShiftX = 0;
int FlickerFilter = 0;
bool FlickerFilterOnVga = false;
bool TextCare = true;
/** Buffers whose rows outside the picture still have to be blacked out. */
bool BorderDirty[NumFrameBuffers];

// The narrowed or moved picture, in stretches of 8 screen pixels (half a store-queue block):
// each shows 8 neighbouring source columns starting at HalfBase, or black (-1). Between two
// stretches a source column or two is left out. The first version left columns out one at a
// time anywhere, through a table look-up per pixel: on a console that doubled the time of
// the whole convert step (7.8 -> 16 ms). This costs what the plain row costs.
int16_t HalfBase[80];

// The rows that hold text (the panel in play, every row of the other screens) are not shown
// that way: a letter that loses a column of its strokes, or a row, is a damaged letter, and the
// small print of the panel was hard to read on a narrowed picture. There every screen pixel is
// a mix of the two source columns it falls between (in quarters), and of two rows likewise.
// Slower by a few times, on rows that are redrawn seldom.
/** Per screen column: the left one of its two source columns (-1: outside the picture), and the quarters of the right one. */
int16_t ColSrc[ScreenCols];
uint8_t ColQuarters[ScreenCols];
int PictureLeft = 0;
int PictureCols = ScreenCols;
/**
 * Screen blocks that, in play, show nothing but the panel's two orbs and the figures under
 * them (source columns 96-184 and 464-552): no text there, and the orbs are redrawn all the
 * time in a fight. They are fitted the fast way.
 */
bool OrbBlock[40];

void BuildColumnMap()
{
	// (the left edge on a multiple of 8, so that every stretch is wholly in or out)
	const int left = ((ScreenCols - FitCols) / 2 + FitShiftX) & ~7;
	const int cols = FitCols & ~7;
	PictureLeft = left;
	PictureCols = cols;
	for (int half = 0; half < 80; half++) {
		const int inPicture = half * 8 - left;
		HalfBase[half] = inPicture < 0 || inPicture + 8 > cols ? -1 : static_cast<int16_t>(inPicture * ScreenCols / cols);
	}
	for (int block = 0; block < 40; block++) {
		const auto inOrbBand = [](int column) {
			return (column >= 96 && column + 8 <= 184) || (column >= 464 && column + 8 <= 552);
		};
		OrbBlock[block] = inOrbBand(HalfBase[block * 2]) && inOrbBand(HalfBase[block * 2 + 1]);
	}
	for (int x = 0; x < ScreenCols; x++) {
		const int inPicture = x - left;
		if (inPicture < 0 || inPicture >= cols) {
			ColSrc[x] = -1;
			ColQuarters[x] = 0;
			continue;
		}
		const int position = inPicture * ScreenCols * 4 / cols;
		int column = position >> 2;
		int quarters = position & 3;
		if (column >= ScreenCols - 1) {
			column = ScreenCols - 1;
			quarters = 0;
		}
		ColSrc[x] = static_cast<int16_t>(column);
		ColQuarters[x] = static_cast<uint8_t>(quarters);
	}
}

/** `quarters` (1 to 3) of b and the rest of a; for two packed pixels as for one. */
inline uint32_t Mix(uint32_t a, uint32_t b, int quarters)
{
	const uint32_t mean = ((a & HalfMask) >> 1) + ((b & HalfMask) >> 1);
	if (quarters == 2)
		return mean;
	const uint32_t nearer = quarters == 1 ? a : b;
	return ((nearer & HalfMask) >> 1) + ((mean & HalfMask) >> 1);
}

alignas(32) uint16_t LineA[ScreenCols];
alignas(32) uint16_t LineB[ScreenCols];

/** A prepared line: which source row it holds and which screen columns of it are built. */
struct PreparedLine {
	uint16_t *pixels;
	int row;
	int from;
	int to;
};

/** Screen columns [from, to) of a narrowed row, every pixel mixed from its two source columns. */
void BuildLine(uint16_t *line, const uint8_t *s, int from, int to)
{
	for (int x = from; x < to; x++) {
		const int column = ColSrc[x];
		if (column < 0) {
			line[x] = 0;
			continue;
		}
		const uint32_t a = palette565[s[column]];
		const int quarters = ColQuarters[x];
		line[x] = static_cast<uint16_t>(quarters == 0 ? a : Mix(a, palette565[s[column + 1]], quarters));
	}
}

/** Makes sure `line` holds screen columns [from, to) of source row `row` (pixels at `s`). */
void PrepareLine(PreparedLine &line, const uint8_t *s, int row, int from, int to)
{
	if (line.row != row) {
		line.row = row;
		line.from = from;
		line.to = to;
		BuildLine(line.pixels, s, from, to);
		return;
	}
	if (from < line.from) {
		BuildLine(line.pixels, s, from, line.from);
		line.from = from;
	}
	if (to > line.to) {
		BuildLine(line.pixels, s, line.to, to);
		line.to = to;
	}
}

// One screen row is 640 pixels: 40 store-queue blocks of 8 words, each word two 16-bit pixels.

inline void RowBlack(uint32_t *sq)
{
	for (int block = 40; block > 0; block--) {
		sq[0] = sq[1] = sq[2] = sq[3] = sq[4] = sq[5] = sq[6] = sq[7] = 0;
		sq_flush(sq);
		sq += 8;
	}
}

inline void BlocksPlain(uint32_t *sq, const uint8_t *s, int blocks)
{
	const uint32_t *const first = palette565FirstWord;
	const uint32_t *const second = palette565SecondWord;
	for (; blocks > 0; blocks--) {
		__builtin_prefetch(s + 32);
		sq[0] = first[s[0]] | second[s[1]];
		sq[1] = first[s[2]] | second[s[3]];
		sq[2] = first[s[4]] | second[s[5]];
		sq[3] = first[s[6]] | second[s[7]];
		sq[4] = first[s[8]] | second[s[9]];
		sq[5] = first[s[10]] | second[s[11]];
		sq[6] = first[s[12]] | second[s[13]];
		sq[7] = first[s[14]] | second[s[15]];
		sq_flush(sq);
		sq += 8;
		s += 16;
	}
}

/**
 * A row mixed with the one below it (`t`; `quarters` of it, 1 to 3). Half and half takes the
 * flicker out of one-line details on an interlaced display but doubles every thin stroke; a
 * quarter of the lower row leaves the stroke where it is and still halves the flicker.
 */
inline void BlocksBlend(uint32_t *sq, const uint8_t *s, const uint8_t *t, int blocks, int quarters)
{
	const uint32_t *const first = palette565FirstWord;
	const uint32_t *const second = palette565SecondWord;
	for (; blocks > 0; blocks--) {
		__builtin_prefetch(s + 32);
		__builtin_prefetch(t + 32);
		for (int i = 0; i < 8; i++) {
			const uint32_t a = first[s[2 * i]] | second[s[2 * i + 1]];
			const uint32_t b = first[t[2 * i]] | second[t[2 * i + 1]];
			sq[i] = Mix(a, b, quarters);
		}
		sq_flush(sq);
		sq += 8;
		s += 16;
		t += 16;
	}
}

/** Blocks [from, to) of a row out of one prepared line, or two mixed. */
inline void BlocksFromLines(uint32_t *sq, const uint16_t *a, const uint16_t *b, int from, int to, int quarters)
{
	sq += from * 8;
	const auto *upper = reinterpret_cast<const uint32_t *>(a + from * 16);
	const auto *lower = reinterpret_cast<const uint32_t *>(b + from * 16);
	for (int block = from; block < to; block++) {
		if (quarters == 0) {
			for (int i = 0; i < 8; i++)
				sq[i] = upper[i];
		} else {
			for (int i = 0; i < 8; i++)
				sq[i] = Mix(upper[i], lower[i], quarters);
		}
		sq_flush(sq);
		sq += 8;
		upper += 8;
		lower += 8;
	}
}

/** Four pixel pairs from 8 source columns at `from`, or black. */
inline void HalfPlain(uint32_t *out, const uint8_t *s, int from)
{
	if (from < 0) {
		out[0] = out[1] = out[2] = out[3] = 0;
		return;
	}
	const uint32_t *const first = palette565FirstWord;
	const uint32_t *const second = palette565SecondWord;
	const uint8_t *const p = s + from;
	out[0] = first[p[0]] | second[p[1]];
	out[1] = first[p[2]] | second[p[3]];
	out[2] = first[p[4]] | second[p[5]];
	out[3] = first[p[6]] | second[p[7]];
}

inline void HalfBlend(uint32_t *out, const uint8_t *s, const uint8_t *t, int from)
{
	if (from < 0) {
		out[0] = out[1] = out[2] = out[3] = 0;
		return;
	}
	const uint32_t *const first = palette565FirstWord;
	const uint32_t *const second = palette565SecondWord;
	const uint8_t *const p = s + from;
	const uint8_t *const q = t + from;
	for (int i = 0; i < 4; i++) {
		const uint32_t upper = first[p[2 * i]] | second[p[2 * i + 1]];
		const uint32_t lower = first[q[2 * i]] | second[q[2 * i + 1]];
		out[i] = ((upper & HalfMask) >> 1) + ((lower & HalfMask) >> 1);
	}
}

/** A row of the narrowed or moved picture. */
void RowMapped(uint32_t *sq, const uint8_t *s)
{
	const uint32_t *const first = palette565FirstWord;
	const uint32_t *const second = palette565SecondWord;
	const int16_t *base = HalfBase;
	for (int block = 40; block > 0; block--) {
		const int a = base[0];
		const int b = base[1];
		if (__builtin_expect((a | b) >= 0, 1)) {
			const uint8_t *p = s + a;
			__builtin_prefetch(p + 32);
			sq[0] = first[p[0]] | second[p[1]];
			sq[1] = first[p[2]] | second[p[3]];
			sq[2] = first[p[4]] | second[p[5]];
			sq[3] = first[p[6]] | second[p[7]];
			p = s + b;
			sq[4] = first[p[0]] | second[p[1]];
			sq[5] = first[p[2]] | second[p[3]];
			sq[6] = first[p[4]] | second[p[5]];
			sq[7] = first[p[6]] | second[p[7]];
		} else {
			HalfPlain(sq, s, a);
			HalfPlain(sq + 4, s, b);
		}
		sq_flush(sq);
		sq += 8;
		base += 2;
	}
}

/** The same, each row blended with the one below (`t`). */
void RowMappedBlend(uint32_t *sq, const uint8_t *s, const uint8_t *t)
{
	const int16_t *base = HalfBase;
	for (int block = 40; block > 0; block--) {
		HalfBlend(sq, s, t, base[0]);
		HalfBlend(sq + 4, s, t, base[1]);
		sq_flush(sq);
		sq += 8;
		base += 2;
	}
}

// ---- The video chip shows the frame (StartVideoChip) ----
bool ChipOn = false;
bool ChipKeyOpen = false;
// Two textures, used in turn: the chip may still be drawing the last frame from the other one.
constexpr int NumChipTextures = 2;
constexpr int ChipTextureWidth = 1024;
constexpr int ChipTextureHeight = 512;
/**
 * What of such a texture the 640x480 picture reaches in the chip's pixel order: the first 512x512
 * square and, of the second, 128 columns by 480 rows (below 2^17). The rest is not allocated.
 */
constexpr size_t ChipTextureBytes = 512 * 512 + 128 * 1024;
pvr_ptr_t ChipTexture[NumChipTextures];
int ChipTarget = 0;
/** Bit i of the index at bit 2i. */
uint32_t SpreadBits[128];
/** ChipRefreshes (display refreshes, counted by the blank interrupt) when the last frame was handed over. */
int ChipLastFrameAt = 0;

/** Four texels (x,y) (x,y+1) (x+1,y) (x+1,y+1) from two rows' pixels x and x+1. */
inline uint32_t PackTexels(uint32_t upper, uint32_t lower)
{
	return (upper & 0xFF) | ((lower & 0xFF) << 8) | ((upper & 0xFF00) << 8) | ((lower & 0xFF00) << 16);
}

/**
 * Copies the marked parts of the frame into a texture. A texture of palette indices has to be
 * stored in the chip's own pixel order ("twiddled": the bits of x and y interleaved), in which
 * 4 columns by 8 rows are 32 bytes in a row: one store queue block, built from eight words of
 * the picture. The 640 columns lie in the first 512x512 square and 128 columns of the second.
 */
/**
 * Per texture, per 8 rows, a bit per 16 columns: that piece of the texture is all key colour.
 * With the chip drawing the tiles most of the view is key colour frame after frame, and a
 * piece that is all key in the frame and already all key in the texture is not copied again.
 */
uint64_t ChipKeyPieces[NumChipTextures][ScreenRows / 8];
/**
 * Per texture, per 16x8 piece: a hash of what was last copied there. A piece painted into again
 * with the same pixels (the meter's text, labels, anything standing still) is not copied again:
 * on a console the copy into video memory took several times what the emulator shows (the meter
 * alone some 4-6 ms a frame: Brian's disc 13 videos). Not trusted after the textures were written
 * some other way (videos) or on a frame copied whole.
 */
uint32_t ChipPieceHash[NumChipTextures][ScreenRows / 8][ScreenCols / 16];
bool ChipPieceHashValid[NumChipTextures] = {};
unsigned ChipPiecesUnchanged = 0;
/** Test switch (script `W 4`): every frame copied whole, nothing left out. */
bool ChipWholeEveryFrame = false;
/** Test switch (script `X 32`): videos doubled by the processor and copied whole, as before. */
bool DisableChipVideo = false;
unsigned ChipPiecesCopied = 0;
unsigned ChipPiecesSkipped = 0;

/** Test switch (script `X 8`): each frame, every slot's texture read back and checked, and what is left out checked to be key colour. */
bool ChipCheckTextures = false;
/** The view's rows the marks of ChipTouched cover this frame (ChipClearView), 0: none. */
int ChipMarkedRows = 0;
/** Pieces left out unlooked at (ChipTouched) since the last call of ChipUploadStats; with ChipCheckTextures, ones found holding more than the key colour since the start. */
unsigned ChipPiecesUnlooked = 0;
unsigned MarkMissed = 0;

/** @param markedRows the frame's rows (from the top) where a piece's mark says whether it was painted into */
void ChipUpload(const uint8_t *pixels, pvr_ptr_t texture, const uint8_t *rowFirst, const uint8_t *rowEnd, uint64_t *keyPieces, bool whole, int markedRows,
    uint32_t (*hashes)[ScreenCols / 16], bool hashesValid)
{
	constexpr uint32_t KeyWord = ChipKeyColour * 0x01010101U;
	uint32_t *const base = sq_lock(texture);
	for (int group = 0; group < ScreenRows / 8; group++) {
		int first = RowBlocks;
		int end = 0;
		for (int row = group * 8; row < group * 8 + 8; row++) {
			if (rowFirst[row] < first)
				first = rowFirst[row];
			if (rowEnd[row] > end)
				end = rowEnd[row];
		}
		if (first >= end)
			continue;
		const auto *r = reinterpret_cast<const uint32_t *>(pixels + group * 8 * ScreenCols) + first * 4;
		const uint32_t rowBits = SpreadBits[group] << 6;
		for (int block = first * 4; block < end * 4; block++, r++) {
			if ((block & 7) == 0) {
				// (the frame's rows two pieces on asked for from memory now: most pieces are only
				// looked at, and the console waits on memory far longer than the looking takes)
				for (int row = 0; row < 8; row++)
					__builtin_prefetch(r + 16 + row * (ScreenCols / 4));
			}
			if ((block & 3) == 0) {
				const uint64_t bit = uint64_t { 1 } << (block >> 2);
				// Not painted into since the view was filled with the key colour (ChipTouched, which
				// everything drawing into the view marks), and all key in the texture already: not
				// even looked at. Most of the view, most frames.
				if (group * 8 + 8 <= markedRows && (keyPieces[group] & bit) != 0 && !whole
				    && ((ChipTouched[group >> 2] >> (block >> 3)) & 1) == 0) {
					if (ChipCheckTextures) {
						// (test: such a piece must be all key colour)
						for (int row = 0; row < 8; row++) {
							for (int k = 0; k < 4; k++) {
								if (r[row * (ScreenCols / 4) + k] == KeyWord)
									continue;
								MarkMissed++;
								// (one line a frame, its first place: enough to tell what drew there)
								static uint32_t lastFrame = ~0U;
								static int lines = 0;
								if (lastFrame != FramesPresented && lines < 60) {
									lastFrame = FramesPresented;
									lines++;
									std::printf("MARKMISS frame %u at %d,%d\n", static_cast<unsigned>(FramesPresented), (block + k) * 4, group * 8 + row);
								}
							}
						}
					}
					ChipPiecesUnlooked++;
					block += 3;
					r += 3;
					continue;
				}
				// a new piece of 16 columns: all key colour, in the frame and in the texture?
				uint32_t same = KeyWord;
				uint32_t hash = 2166136261U;
				for (int row = 0; row < 8; row++) {
					const uint32_t *w = r + row * (ScreenCols / 4);
					same &= w[0] & w[1] & w[2] & w[3];
					hash = (hash ^ w[0]) * 16777619U;
					hash = (hash ^ w[1]) * 16777619U;
					hash = (hash ^ w[2]) * 16777619U;
					hash = (hash ^ w[3]) * 16777619U;
				}
				if (same == KeyWord) {
					if ((keyPieces[group] & bit) != 0 && !whole) {
						ChipPiecesSkipped++;
						block += 3;
						r += 3;
						continue;
					}
					keyPieces[group] |= bit;
				} else {
					keyPieces[group] &= ~bit;
				}
				// the same pixels as were copied there last time: nothing to do
				uint32_t &held = hashes[group][block >> 2];
				if (hashesValid && !whole && held == hash) {
					ChipPiecesUnchanged++;
					block += 3;
					r += 3;
					continue;
				}
				held = hash;
				ChipPiecesCopied++;
			}
			const uint32_t offset = static_cast<uint32_t>(block >> 7) * (512 * 512) + (rowBits | (SpreadBits[block & 127] << 5));
			uint32_t *const sq = base + offset / 4;
			const uint32_t r0 = r[0], r1 = r[160], r2 = r[320], r3 = r[480];
			const uint32_t r4 = r[640], r5 = r[800], r6 = r[960], r7 = r[1120];
			sq[0] = PackTexels(r0, r1);
			sq[1] = PackTexels(r2, r3);
			sq[2] = PackTexels(r0 >> 16, r1 >> 16);
			sq[3] = PackTexels(r2 >> 16, r3 >> 16);
			sq[4] = PackTexels(r4, r5);
			sq[5] = PackTexels(r6, r7);
			sq[6] = PackTexels(r4 >> 16, r5 >> 16);
			sq[7] = PackTexels(r6 >> 16, r7 >> 16);
			sq_flush(sq);
		}
	}
	sq_unlock();
}

// ---- The chip draws the dungeon's tiles (step 2 of the chip renderer) ----
// The game hands over each floor triangle and each solid wall piece instead of painting it:
// where it goes on screen and which lit tile it is. Lit tiles (a tile's pixels through one light
// table, exactly what the processor would have painted, the key colour around its shape) are
// kept as 32x32 textures in one 1024x1024 texture, 1024 at a time, made when first needed (a
// fight in a lit room with see-through walls shows about 600 different ones; with 512 slots some
// fifty floor triangles a frame went back to the processor and lay over the see-through walls). The
// game's own frame, with the key colour wherever it left tiles out, is drawn over them with the
// key see-through. Wall pieces lie over the floor and over each other in the order the game
// handed them over (a depth that rises with each).
constexpr int FloorAtlasWidth = 1024;
constexpr int FloorAtlasHeight = 1024;
constexpr int FloorSlots = 1024;
constexpr int FloorWays = 16;
constexpr int MaxFloorQuads = 1500;
/**
 * The chip sorts what it draws into 32x32 screen squares, a list for each (PVR_BINSIZE_32 holds
 * 31 pieces), going on into a second one from the spare room when it is full
 * (opb_overflow_count 1: room for one more list of each kind for every square of the screen). A
 * square that already holds this many of our pieces takes no more; the processor paints the
 * rest, and every sprite in front of that has to be painted too. At 28 (one list, no spare room)
 * a fight refused some 14 wall pieces a frame and so some 6-8 sprites.
 */
constexpr int BinLimit = 56;
/** The same for the list of see-through pieces (PVR_BINSIZE_16, 15 to a list). */
constexpr int BinLimitSeeThrough = 26;
/** The same for the list of solid pieces (PVR_BINSIZE_16). */
constexpr int BinLimitSolid = 26;
/** In FloorQuad::slot: a see-through piece. */
constexpr uint16_t SeeThroughFlag = 0x8000;
/**
 * In FloorQuad::slot: a piece with no key colour in it, on the chip's list of solid polygons. The
 * chip works out first which solid piece is in front at each pixel and colours only that one;
 * every piece on the punch-through list (the key colour see-through) is coloured to learn where
 * it is see-through, layer after layer.
 */
constexpr uint16_t SolidFlag = 0x4000;
constexpr uint16_t SlotMask = 0x03FF;
/**
 * In FloorQuad::slot, with SolidFlag on a floor piece (order 0): a floor triangle on the chip's
 * solid list, drawn as its own shape (SubmitFloorSolid); this one: the right half of its tile.
 */
constexpr uint16_t RightTriangleFlag = 0x2000;
enum class PieceList : uint8_t {
	Solid,
	PunchThrough,
	SeeThrough,
};
constexpr int BinCols = ScreenCols / 32;
constexpr int BinRows = ScreenRows / 32;
struct FloorSlot {
	const uint8_t *src;
	const uint8_t *tbl;
	uint32_t usedInFrame;
	/** No key colour in the stored texture (ChipFloorStore). */
	bool solid;
};
struct FloorQuad {
	int16_t x;
	int16_t y;
	uint16_t slot;
	/** 0: floor. Wall pieces count up from 1 in the order they were handed over. */
	uint16_t order;
	/** Its light level, with lighting by the chip (0, full light, otherwise). */
	uint8_t light;
	/**
	 * Smooth lighting (a floor piece): the light at its corners (top left, top right, bottom left,
	 * bottom right), each the sum of the levels of the four tiles meeting there (0-60); NoCorners
	 * when it is lit flat.
	 */
	uint8_t corners[4];
	/**
	 * Its light in quarters of a level (0-60), which a flat piece is lit by: four times `light`, or
	 * with smooth lighting a wall piece's own (ChipWallAdd).
	 */
	uint8_t shade;
};
constexpr uint8_t NoCorners = 0xFF;
/**
 * Test runs: what each piece's slot held when it was handed over, checked before the chip draws
 * it (SLOTCHANGED). Not kept otherwise: the check walked every piece every frame.
 */
bool ChipTestRun = false;
const uint8_t *QuadHeldSrc[MaxFloorQuads];
const uint8_t *QuadHeldTbl[MaxFloorQuads];
/**
 * Lighting by the chip: the tiles' and sprites' textures are kept at full light, and the chip
 * lights them. Diablo's light tables move each colour down its own ramp of the palette, off its
 * end into black: no multiplication does that (darkened by one colour per level alone, the
 * shadows kept a grey trace of every texture and the bright mortar went dull: flat and murky
 * next to the game's own). So the chip's four palettes hold the palette through four of the
 * tables exactly (levels 0, 4, 8, 12), and a piece in between takes the one at or above its
 * light and is darkened from there by a colour, the one that multiplied with that palette comes
 * closest to the level's own table (least squares, per red, green, blue, weighted by how often
 * each colour occurs in the level's tiles). Pause and death redden through a table after the
 * light: palettes 1-3 then hold levels 0, 5 and 10 reddened (palette 0 stays the game's frame's).
 */
const uint8_t *LightTablesNow = nullptr;
/** The colour of each level from the palette it takes, as usual and while reddened. */
uint32_t LightRgb[16];
uint32_t LightRgbRed[16];
const uint8_t *LightRgbTables = nullptr;
uint32_t LightRgbPalette = 0;
bool LightRgbStale = true;
/** Counts the times the colours (and so the palettes) were worked out. */
uint32_t LightComputed = 0;
/**
 * How often each colour occurs in the level's tiles (counted as they are stored). Tiles are drawn
 * mostly in the darker half of each ramp, which the tables push into black long before the rest.
 */
uint32_t ColourUse[256];
uint32_t TilesCounted = 0;
uint32_t LightRgbTiles = 0;

/** The level whose table palette `bank` holds. */
int BankLevel(int bank, bool red)
{
	return red ? (bank - 1) * 5 : bank * 4;
}

/** The palette a piece of that light level takes. */
int BankOf(int level, bool red)
{
	return red ? 1 + (level < 5 ? 0 : (level < 10 ? 1 : 2)) : level >> 2;
}

/** The colour that, multiplied with the palette through table `from`, comes closest to the palette through table `to`. */
/** The same as FitLight, as three gains from 0 to 1. */
void FitLightGains(const uint8_t *from, const uint8_t *to, float gains[3])
{
	float fromFrom[3] = {};
	float fromTo[3] = {};
	for (int c = 1; c < 255; c++) {
		const float weight = static_cast<float>(ColourUse[c]) + 1.0f;
		const uint32_t a = paletteArgb[from[c]];
		const uint32_t b = paletteArgb[to[c]];
		for (int ch = 0; ch < 3; ch++) {
			const float f = static_cast<float>((a >> (16 - 8 * ch)) & 0xFF);
			fromFrom[ch] += weight * f * f;
			fromTo[ch] += weight * f * static_cast<float>((b >> (16 - 8 * ch)) & 0xFF);
		}
	}
	for (int ch = 0; ch < 3; ch++)
		gains[ch] = fromFrom[ch] > 0.0f ? std::clamp(fromTo[ch] / fromFrom[ch], 0.0f, 1.0f) : 0.0f;
}

/** Smooth lighting: each level as seen from each of the four palettes (red, green, blue gains). */
float SmoothGain[4][16][3];
/** The same as vertex colours, for each corner's light (the sum of four levels, 0-60), worked out with them. */
uint32_t SmoothArgb[4][61];

uint32_t FitLight(const uint8_t *from, const uint8_t *to)
{
	float fromFrom[3] = {};
	float fromTo[3] = {};
	for (int c = 1; c < 255; c++) {
		const float weight = static_cast<float>(ColourUse[c]) + 1.0f;
		const uint32_t a = paletteArgb[from[c]];
		const uint32_t b = paletteArgb[to[c]];
		for (int ch = 0; ch < 3; ch++) {
			const float f = static_cast<float>((a >> (16 - 8 * ch)) & 0xFF);
			fromFrom[ch] += weight * f * f;
			fromTo[ch] += weight * f * static_cast<float>((b >> (16 - 8 * ch)) & 0xFF);
		}
	}
	uint32_t rgb = 0;
	for (int ch = 0; ch < 3; ch++) {
		const float gain = fromFrom[ch] > 0.0f ? std::clamp(fromTo[ch] / fromFrom[ch], 0.0f, 1.0f) : 0.0f;
		rgb |= static_cast<uint32_t>(gain * 255.0f + 0.5f) << (16 - 8 * ch);
	}
	return rgb;
}

void UpdateLightRgb()
{
	// (again after every 64 new tiles: most come at the start of a level)
	// (a palette change alone - the caves' lava cycling - at most every 32 frames: the colours
	// hardly move, and working them out costs about a millisecond)
	// (called once a frame)
	static uint32_t calls = 0;
	static uint32_t computedAt = 0;
	calls++;
	const bool paletteMoved = LightRgbPalette != PaletteVersion && calls - computedAt >= 32;
	if (!LightRgbStale && LightRgbTables == LightTablesNow && !paletteMoved && (TilesCounted >> 6) == (LightRgbTiles >> 6))
		return;
	computedAt = calls;
	LightRgbStale = false;
	LightRgbTables = LightTablesNow;
	LightRgbPalette = PaletteVersion;
	LightRgbTiles = TilesCounted;
	LightComputed++;
	for (int level = 0; level < 16; level++) {
		const uint8_t *table = LightTablesNow + level * 256;
		LightRgb[level] = FitLight(LightTablesNow + BankLevel(BankOf(level, false), false) * 256, table);
		LightRgbRed[level] = FitLight(LightTablesNow + BankLevel(BankOf(level, true), true) * 256, table);
		for (int bank = 0; bank < 4; bank++) {
			if (level >= BankLevel(bank, false))
				FitLightGains(LightTablesNow + BankLevel(bank, false) * 256, table, SmoothGain[bank][level]);
			else
				SmoothGain[bank][level][0] = SmoothGain[bank][level][1] = SmoothGain[bank][level][2] = 1.0f;
		}
	}
	// a corner's light between two whole levels, as a vertex colour (looked up per corner: worked
	// out per corner, it cost 1.7 ms a frame in the emulator)
	for (int bank = 0; bank < 4; bank++) {
		for (int quarters = 0; quarters <= 60; quarters++) {
			const int level = std::min(quarters / 4, 15);
			const float part = static_cast<float>(quarters - level * 4) * 0.25f;
			const float *below = SmoothGain[bank][level];
			const float *above = SmoothGain[bank][std::min(level + 1, 15)];
			uint32_t argb = 0xFF000000;
			for (int ch = 0; ch < 3; ch++) {
				const float gain = below[ch] + (above[ch] - below[ch]) * part;
				argb |= static_cast<uint32_t>(std::clamp(gain, 0.0f, 1.0f) * 255.0f + 0.5f) << (16 - 8 * ch);
			}
			SmoothArgb[bank][quarters] = argb;
		}
	}
	static int printed = 0;
	if (printed++ < 8) {
		std::printf("LIGHTRGB");
		for (const uint32_t rgb : LightRgb)
			std::printf(" %06x", static_cast<unsigned>(rgb));
		std::printf("\n");
	}
}
/** Pieces whose slot held another tile by the time the chip was handed them (each frame). */
unsigned SlotChanged = 0;
uint32_t SlotHash[1024];
unsigned TextureChanged = 0;
/** Frames that found the chip's dithering turned on again (ChipPresent). */
unsigned DitherFound = 0;

uint32_t HashTexels(const uint32_t *words)
{
	uint32_t h = 2166136261U;
	for (int i = 0; i < 256; i++)
		h = (h ^ words[i]) * 16777619U;
	return h;
}
pvr_ptr_t FloorAtlas = nullptr;
FloorSlot FloorCache[FloorSlots];
/**
 * Each slot's tile, apart from the rest: looking a tile up reads a set's 16 of these (64 bytes,
 * two of the processor's cache lines) instead of 16 whole slots (256 bytes, eight lines).
 */
const uint8_t *SlotSrc[FloorSlots];
uint8_t FloorVictim[FloorSlots / FloorWays];
/** Test switch (script `W 16`): only 4 ways of each set used, so that tiles are often refused. */
int WaysUsed = FloorWays;
/**
 * What the chip draws at its own size lies a quarter of a pixel up and to the left of where it
 * belongs. Each screen pixel then takes its colour from a quarter (or three quarters) of the way
 * into its texel, whether the chip measures from a pixel's corner or its middle; placed exactly,
 * a pixel measured from the corner sits on the line between two texels and a real console may
 * pick either (grain in whatever moves, thin lines doubled or lost: Brian, disc 8). The same
 * pixels are covered either way.
 */
constexpr float ChipNudge = 0.25f;
/** Test switch (script `X 64`): a fitted picture placed as on disc 10, on whole pixels without the nudge. */
bool FitUnnudged = false;
/** A fitted picture's tiles: whole pixels, and this little up and left (see SubmitFloor). */
constexpr float FitNudge = 0.125f;
FloorQuad FloorQuads[MaxFloorQuads];
int NumFloorQuads = 0;
uint32_t FloorFrame = 1;
/** A lit tile's texture is left alone for this many frames after the last one that showed it. */
constexpr uint32_t FramesKept = 2;
bool FloorWanted = true;
pvr_sprite_hdr_t FloorHeader;
pvr_sprite_hdr_t SolidHeader;
int NumSolidQuads = 0;
unsigned SolidQuadsShown = 0;
/** Test switch (script `X 128` turns it off): pieces with no key colour on the solid list. */
bool SolidWanted = true;

// ---- Sprites by the chip (ChipSprite) ----
constexpr int SpriteAtlasSize = 1024;
constexpr int SpriteCell = 128;
/**
 * A picture takes a quarter of a 128x128 cell (to 62x62), its left or right half (to 62x126) or
 * all of it: in the chip's pixel order each of those is one run of the texture (4, 8 or 16 KB).
 * A monster's frame trimmed to its drawn pixels is 2,900 pixels on average, half of them fit a
 * quarter and nine in ten a half: with whole cells only 64 pictures were kept, too few for a
 * fight (3-5 made again every frame).
 */
constexpr int SpriteQuarter = 64;
constexpr int SpriteQuarters = (SpriteAtlasSize / SpriteQuarter) * (SpriteAtlasSize / SpriteQuarter);
/** A sprite lies a texel in from its cell's edges: a squeezed picture may sample past its edge. */
constexpr int SpriteMax = SpriteCell - 2;
constexpr int SpriteMaxSmall = SpriteQuarter - 2;
constexpr int MaxSpriteQuads = 160;
/** A kept picture, by the first quarter it takes (cell * 4 + 0 top left, 1 bottom left, 2 top right, 3 bottom right). */
struct SpriteCellEntry {
	const uint8_t *pixels;
	const uint8_t *trn;
	const uint8_t *second;
	uint16_t width;
	uint16_t height;
	uint32_t usedInFrame;
	/** The box round its drawn pixels in the picture (rows from the top): only that goes in the cell. */
	uint16_t boxX;
	uint16_t boxY;
	uint16_t boxW;
	uint16_t boxH;
	/** Quarters it takes: 1, 2 (a half) or 4 (the cell). */
	uint8_t span;
	/** 0: the whole picture; 1 its top, 2 its bottom (a picture taller than a cell, ChipSprite). */
	uint8_t part;
};
/** Sprites found too large for a cell even trimmed to their drawn pixels (by the picture's address), so they are not looked at again every frame. */
constexpr int TooLargeKept = 64;
const uint8_t *TooLarge[TooLargeKept];
struct SpriteQuad {
	/** Top left and size on the 640x480 frame (with Zoom: twice the texture's). */
	int16_t x;
	int16_t y;
	int16_t w;
	int16_t h;
	/** The picture's size in its cell. */
	uint8_t texW;
	uint8_t texH;
	uint8_t cell;
	/** Drawn at half strength over what lies behind it (the chip's list of blended polygons). */
	bool blended;
	uint16_t order;
	/** Its light level, with lighting by the chip (0 otherwise). */
	uint8_t light;
};
pvr_ptr_t SpriteAtlas = nullptr;
SpriteCellEntry SpriteCache[SpriteQuarters];
/** For each quarter, the picture in it (its first quarter), or -1. */
int16_t QuarterOwner[SpriteQuarters];
/** Pictures by their key: first of each bucket, and the next one in it. */
constexpr int SpriteBuckets = 256;
int16_t SpriteBucket[SpriteBuckets];
int16_t SpriteNext[SpriteQuarters];
/** Where the search for room for a new picture goes on from. */
int SpriteHand = 0;

unsigned SpriteBucketOf(const uint8_t *pixels, const uint8_t *trn)
{
	const auto key = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pixels)) ^ (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(trn)) * 31U);
	return (key * 2654435761U) >> 24;
}

void SpriteCacheClear()
{
	for (SpriteCellEntry &entry : SpriteCache)
		entry.pixels = nullptr;
	std::fill(std::begin(QuarterOwner), std::end(QuarterOwner), static_cast<int16_t>(-1));
	std::fill(std::begin(SpriteBucket), std::end(SpriteBucket), static_cast<int16_t>(-1));
}

/** Where a picture's first quarter lies in the texture, in texels. */
void QuarterOrigin(int k, int &x, int &y)
{
	const int cell = k >> 2;
	x = (cell % (SpriteAtlasSize / SpriteCell)) * SpriteCell + ((k & 2) != 0 ? SpriteQuarter : 0);
	y = (cell / (SpriteAtlasSize / SpriteCell)) * SpriteCell + ((k & 1) != 0 ? SpriteQuarter : 0);
}

void SpriteForget(int k)
{
	SpriteCellEntry &entry = SpriteCache[k];
	int16_t *link = &SpriteBucket[SpriteBucketOf(entry.pixels, entry.trn)];
	while (*link >= 0 && *link != k)
		link = &SpriteNext[*link];
	if (*link == k)
		*link = SpriteNext[k];
	for (int q = k; q < k + entry.span; q++)
		QuarterOwner[q] = -1;
	entry.pixels = nullptr;
}

/**
 * Room for a picture of `span` quarters that no frame still waiting shows: free quarters first,
 * then ones whose pictures are old enough to be replaced. -1: none.
 */
int SpriteRoom(int span)
{
	// free quarters, or else the place whose newest picture was last shown longest ago
	int best = -1;
	uint32_t bestUsed = 0;
	for (int tries = 0; tries < SpriteQuarters / span; tries++) {
		const int at = (SpriteHand + tries * span) % SpriteQuarters & ~(span - 1);
		uint32_t newest = 0;
		bool ok = true;
		for (int q = at; q < at + span && ok; q++) {
			const int owner = QuarterOwner[q];
			if (owner < 0)
				continue;
			const uint32_t used = SpriteCache[owner].usedInFrame;
			ok = used + FramesKept < FloorFrame;
			newest = std::max(newest, used + 1);
		}
		if (!ok)
			continue;
		if (best < 0 || newest < bestUsed) {
			best = at;
			bestUsed = newest;
			if (newest == 0)
				break; // all free
		}
	}
	if (best < 0)
		return -1;
	for (int q = best; q < best + span; q++) {
		if (QuarterOwner[q] >= 0)
			SpriteForget(QuarterOwner[q]);
	}
	SpriteHand = (best + span) % SpriteQuarters;
	return best;
}
SpriteQuad SpriteQuads[MaxSpriteQuads];
int NumSpriteQuads = 0;
int NumBlendedSprites = 0;
bool SpritesWanted = true;
unsigned SpritesMade = 0;
unsigned SpritesRefused = 0;
/** Sprites left to the processor since the last line: too large or no quad left, over something painted, a square's list full, no cell. */
unsigned SpritesRefusedWhy[4];
/** Sprites the chip took over something the processor had painted (the key colour filled in their shape), since the last line. */
unsigned SpritesStamped = 0;
/**
 * Polygons with full-precision texture coordinates, not the tiles' sprites: those pack them in
 * 16 bits, which across most of a 1024-texel texture lands only every 2 or 4 texels (exact for the
 * tiles' 32-texel cells, not for a sprite's own size a texel in from its cell's edge).
 */
pvr_poly_hdr_t SpriteHeader;
pvr_poly_hdr_t SpriteHeaderRed;
/** The same at half strength (a wall's arch the hero is behind), on the list of blended polygons. */
pvr_poly_hdr_t SpriteHeaderBlend;
pvr_poly_hdr_t SpriteHeaderBlendRed;
/** A cell's picture in the chip's pixel order, made here and copied at once. */
alignas(32) uint8_t SpriteScratch[SpriteCell * SpriteCell];

/**
 * Lit by the chip, each kept picture's colour for each light level, fitted to the picture's own
 * colours (as LightRgb is to the level's tiles, see FitLight). The tables darken some ramps much
 * faster than the tiles' greys: a barrel's oranges three levels past their palette came out two
 * thirds too bright with the tiles' colour (emulator, cathedral; the hero behind a see-through
 * wall in the crypt the same). The picture's most used colours are noted when it is made; a
 * level's colour is fitted when first drawn, and again after LightRgb was (the palette moved: a
 * door first made while the level faded in had kept the faded palette's black).
 */
constexpr int SpriteFitColours = 24;
struct SpriteFit {
	uint8_t colour[SpriteFitColours];
	uint16_t count[SpriteFitColours];
	uint8_t numColours;
	/** Of the levels, those fitted since LightRgb was worked out the time `computed` counts. */
	uint16_t levelsDone;
	uint32_t computed;
	uint32_t rgb[16];
};
SpriteFit SpriteFits[SpriteQuarters];

/** Notes the most used colours of the picture just made in SpriteScratch, `span` quarters of it. */
void NoteSpriteColours(int cell, int span)
{
	SpriteFit &fit = SpriteFits[cell];
	uint16_t count[256] = {};
	const size_t texels = static_cast<size_t>(span) * SpriteQuarter * SpriteQuarter;
	for (size_t i = 0; i < texels; i++)
		count[SpriteScratch[i]]++;
	// (black and the key colour left out: black stays black, the key is not drawn)
	int n = 0;
	for (int c = 1; c < 255; c++) {
		if (count[c] == 0)
			continue;
		int at = n < SpriteFitColours ? n : SpriteFitColours - 1;
		if (n == SpriteFitColours && fit.count[at] >= count[c])
			continue;
		while (at > 0 && fit.count[at - 1] < count[c]) {
			fit.colour[at] = fit.colour[at - 1];
			fit.count[at] = fit.count[at - 1];
			at--;
		}
		fit.colour[at] = static_cast<uint8_t>(c);
		fit.count[at] = count[c];
		if (n < SpriteFitColours)
			n++;
	}
	fit.numColours = static_cast<uint8_t>(n);
	fit.levelsDone = 0;
}

/** The colour a kept picture is drawn with at that light level (see SpriteFit). */
uint32_t SpriteLightRgb(int cell, int level)
{
	SpriteFit &fit = SpriteFits[cell];
	if (fit.numColours == 0 || LightTablesNow == nullptr)
		return LightRgb[level];
	if (fit.computed != LightComputed) {
		fit.computed = LightComputed;
		fit.levelsDone = 0;
	}
	if ((fit.levelsDone >> level & 1) == 0) {
		const uint8_t *from = LightTablesNow + BankLevel(BankOf(level, false), false) * 256;
		const uint8_t *to = LightTablesNow + level * 256;
		float fromFrom[3] = {};
		float fromTo[3] = {};
		for (int i = 0; i < fit.numColours; i++) {
			const uint8_t c = fit.colour[i];
			const float weight = static_cast<float>(fit.count[i]);
			const uint32_t a = paletteArgb[from[c]];
			const uint32_t b = paletteArgb[to[c]];
			for (int ch = 0; ch < 3; ch++) {
				const float f = static_cast<float>((a >> (16 - 8 * ch)) & 0xFF);
				fromFrom[ch] += weight * f * f;
				fromTo[ch] += weight * f * static_cast<float>((b >> (16 - 8 * ch)) & 0xFF);
			}
		}
		// (a palette with nothing lit in these colours, as while fading in: the tiles' colour)
		uint32_t rgb = LightRgb[level];
		if (fromFrom[0] > 0.0f || fromFrom[1] > 0.0f || fromFrom[2] > 0.0f) {
			rgb = 0;
			for (int ch = 0; ch < 3; ch++) {
				const float gain = fromFrom[ch] > 0.0f ? std::clamp(fromTo[ch] / fromFrom[ch], 0.0f, 1.0f) : 0.0f;
				rgb |= static_cast<uint32_t>(gain * 255.0f + 0.5f) << (16 - 8 * ch);
			}
		}
		fit.rgb[level] = rgb;
		fit.levelsDone |= static_cast<uint16_t>(1U << level);
	}
	return fit.rgb[level];
}
/** Test switch (script `X 256`): the game's frame drawn over the whole picture, as before. */
bool ChipWholeFrame = false;
/** The chip's screen squares the game's frame was drawn in, last frame (of 300). */
int FrameSquaresDrawn = 0;
/** Test (with ChipCheckTextures): pixels besides the key colour in squares the frame was left out of. */
unsigned FrameSkipWrong = 0;
/**
 * Pause and death: the game reddens its view through a table (RedBack), the key colour left alone;
 * the chip's tiles are drawn from a second palette, the first through that table (set per frame).
 */
const uint8_t *RedTable = nullptr;
bool RedKeepCycling = false;
bool RedNow = false;
pvr_sprite_hdr_t FloorHeaderRed;
pvr_sprite_hdr_t SolidHeaderRed;
pvr_sprite_hdr_t SeeThroughHeaderRed;
/** Where each pixel of a 32x32 tile goes in the chip's pixel order. */
uint16_t TileTwiddle[32 * 32];
alignas(32) uint8_t TileScratch[32 * 32];
unsigned FloorUploads = 0;
unsigned FloorRefused = 0;
bool WallsWanted = true;
unsigned WallOrder = 0;
unsigned BinRefused = 0;
/** Pieces in each screen square's list: [0] punch-through, [1] blended, [2] solid. */
uint8_t BinCount[3][BinRows][BinCols];
int NumSeeThroughQuads = 0;
pvr_sprite_hdr_t SeeThroughHeader;
/** With Zoom the game draws the view at half size and enlarges it: tiles are 64x64 on the screen. */
int TileSize = 32;
int TileOffsetX = 0;
/**
 * The dark boxes the game lays behind text: it darkens its own frame, which leaves the key
 * colour as it is, and the chip darkens its tiles there (a blended rectangle between the tiles
 * and the frame).
 */
constexpr int MaxDarkBoxes = 48;
/** The list of blended pieces has room for a box or two on top of a full square of wall pieces. */
constexpr int BinLimitBoxes = 27;
struct DarkBox {
	int16_t x;
	int16_t y;
	int16_t w;
	int16_t h;
	uint32_t argb;
};
DarkBox DarkBoxes[MaxDarkBoxes];
int NumDarkBoxes = 0;
pvr_poly_hdr_t DarkBoxHeader;
const void *BoxSurface = nullptr;

/**
 * Spell light: a soft pool of coloured light the chip adds under a burning or crackling missile,
 * lighting the floor and the walls behind it (a wall in front of the missile hides it, by depth).
 * One quad each, a 64x64 texture of light fading from the middle (ARGB4444), coloured per spell.
 */
/**
 * Each pool is a large blended area the chip has to colour; a fire wall or a storm of fireballs
 * makes dozens of missiles, so pools of one colour close together become one, and a frame has
 * at most this many.
 */
constexpr int MaxGlows = 8;
struct Glow {
	int16_t x;
	int16_t y;
	int16_t w;
	int16_t h;
	uint32_t argb;
	uint16_t order;
};
Glow Glows[MaxGlows];
int NumGlows = 0;
pvr_ptr_t GlowTexture = nullptr;
pvr_poly_hdr_t GlowHeader;

void SubmitGlows()
{
	if (NumGlows == 0)
		return;
	pvr_prim(&GlowHeader, sizeof(GlowHeader));
	const float scaleX = static_cast<float>(PictureCols) / ScreenCols;
	const float scaleY = static_cast<float>(FitRows) / ScreenRows;
	const float left = static_cast<float>(PictureLeft);
	const float top = static_cast<float>((ScreenRows - FitRows) / 2 + FitShift);
	pvr_vertex_t vertex {};
	for (int i = 0; i < NumGlows; i++) {
		const Glow &glow = Glows[i];
		const float x0 = left + static_cast<float>(glow.x) * scaleX;
		const float y0 = top + static_cast<float>(glow.y) * scaleY;
		const float x1 = left + static_cast<float>(glow.x + glow.w) * scaleX;
		const float y1 = top + static_cast<float>(glow.y + glow.h) * scaleY;
		vertex.z = 1.0f + static_cast<float>(glow.order) * (1.0f / 4096);
		vertex.argb = glow.argb;
		vertex.flags = PVR_CMD_VERTEX;
		vertex.x = x0;
		vertex.y = y0;
		vertex.u = 0.0f;
		vertex.v = 0.0f;
		Send(&vertex);
		vertex.x = x1;
		vertex.u = 1.0f;
		Send(&vertex);
		vertex.x = x0;
		vertex.y = y1;
		vertex.u = 0.0f;
		vertex.v = 1.0f;
		Send(&vertex);
		vertex.x = x1;
		vertex.u = 1.0f;
		vertex.flags = PVR_CMD_VERTEX_EOL;
		Send(&vertex);
	}
}

void SubmitDarkBoxes()
{
	if (NumDarkBoxes == 0)
		return;
	pvr_prim(&DarkBoxHeader, sizeof(DarkBoxHeader));
	const float scaleX = static_cast<float>(PictureCols) / ScreenCols;
	const float scaleY = static_cast<float>(FitRows) / ScreenRows;
	const float left = static_cast<float>(PictureLeft);
	const float top = static_cast<float>((ScreenRows - FitRows) / 2 + FitShift);
	pvr_vertex_t vertex {};
	vertex.z = 1.9f; // over every tile, behind the frame
	for (int i = 0; i < NumDarkBoxes; i++) {
		const DarkBox &box = DarkBoxes[i];
		const float x0 = left + static_cast<float>(box.x) * scaleX;
		const float y0 = top + static_cast<float>(box.y) * scaleY;
		const float x1 = left + static_cast<float>(box.x + box.w) * scaleX;
		const float y1 = top + static_cast<float>(box.y + box.h) * scaleY;
		vertex.argb = box.argb;
		vertex.flags = PVR_CMD_VERTEX;
		vertex.x = x0;
		vertex.y = y0;
		Send(&vertex);
		vertex.x = x1;
		Send(&vertex);
		vertex.x = x0;
		vertex.y = y1;
		Send(&vertex);
		vertex.x = x1;
		vertex.flags = PVR_CMD_VERTEX_EOL;
		Send(&vertex);
	}
}

PieceList ListOf(uint16_t slot)
{
	if ((slot & SeeThroughFlag) != 0)
		return PieceList::SeeThrough;
	return (slot & SolidFlag) != 0 ? PieceList::Solid : PieceList::PunchThrough;
}

/**
 * Where a piece's pixel columns and rows lie on the screen, worked out once per picture fit (the
 * same sums AddTileQuad and SubmitFloor did for every piece: four divisions and four roundings each,
 * slow on the console's processor). Indexed by the frame's column or row plus LutFrom.
 */
constexpr int LutFrom = 64;
constexpr int LutCols = LutFrom + ScreenCols + 64 + 1;
constexpr int LutRows = LutFrom + ScreenRows + 64 + 1;
struct FitLut {
	int pictureLeft = -1;
	int pictureCols = -1;
	int fitRows = -1;
	int fitShift = -1;
	bool unnudged = false;
	/** The screen squares' sums (AddTileQuad): first pixel column, and end column rounded up. */
	int16_t binX0[LutCols];
	int16_t binX1[LutCols];
	int16_t binY0[LutRows];
	int16_t binY1[LutRows];
	/** The chip's coordinates (SubmitFloor), placed and nudged. */
	float placeX[LutCols];
	float placeY[LutRows];
	/** The same half a row lower (the corners of the floor's triangles, SubmitFloorSolid). */
	float placeYHalf[LutRows];
};
FitLut Lut;

void UpdateFitLut()
{
	if (Lut.pictureLeft == PictureLeft && Lut.pictureCols == PictureCols && Lut.fitRows == FitRows && Lut.fitShift == FitShift && Lut.unnudged == FitUnnudged)
		return;
	Lut.pictureLeft = PictureLeft;
	Lut.pictureCols = PictureCols;
	Lut.fitRows = FitRows;
	Lut.fitShift = FitShift;
	Lut.unnudged = FitUnnudged;
	const int topRow = (ScreenRows - FitRows) / 2 + FitShift;
	for (int i = 0; i < LutCols; i++) {
		const int x = i - LutFrom;
		Lut.binX0[i] = static_cast<int16_t>(PictureLeft + x * PictureCols / ScreenCols);
		Lut.binX1[i] = static_cast<int16_t>(PictureLeft + (x * PictureCols + ScreenCols - 1) / ScreenCols);
	}
	for (int i = 0; i < LutRows; i++) {
		const int y = i - LutFrom;
		Lut.binY0[i] = static_cast<int16_t>(topRow + y * FitRows / ScreenRows);
		Lut.binY1[i] = static_cast<int16_t>(topRow + (y * FitRows + ScreenRows - 1) / ScreenRows);
	}
	// (see SubmitFloor)
	const float scaleX = static_cast<float>(PictureCols) / ScreenCols;
	const float scaleY = static_cast<float>(FitRows) / ScreenRows;
	const float left = static_cast<float>(PictureLeft);
	const float top = static_cast<float>(topRow);
	const bool fitted = scaleX != 1.0f || scaleY != 1.0f;
	const float nudge = !fitted ? ChipNudge : (FitUnnudged ? 0.0f : FitNudge);
	const auto place = [fitted](float at) { return fitted ? std::floor(at + 0.5f) : at; };
	for (int i = 0; i < LutCols; i++)
		Lut.placeX[i] = place(left + static_cast<float>(i - LutFrom) * scaleX) - nudge;
	for (int i = 0; i < LutRows; i++) {
		Lut.placeY[i] = place(top + static_cast<float>(i - LutFrom) * scaleY) - nudge;
		Lut.placeYHalf[i] = place(top + (static_cast<float>(i - LutFrom) + 0.5f) * scaleY) - nudge;
	}
}

/** @param list the pieces that go on that list of the chip's */
void SubmitFloor(PieceList list)
{
	if (NumFloorQuads == 0)
		return;
	const pvr_sprite_hdr_t &header = list == PieceList::SeeThrough ? (RedNow ? SeeThroughHeaderRed : SeeThroughHeader)
	    : list == PieceList::Solid                                 ? (RedNow ? SolidHeaderRed : SolidHeader)
	                                                               : (RedNow ? FloorHeaderRed : FloorHeader);
	// Lit by the chip: the header carries the colour of a light level, so the pieces go level by
	// level (the see-through ones in their order, which their mixing depends on: a header wherever
	// the level changes; the others lie by depth, in any order). A level here is a piece's shade,
	// in quarters of a light level: a wall piece under smooth lighting lies between two levels.
	const bool lit = LightTablesNow != nullptr;
	static uint16_t byLight[MaxFloorQuads];
	int count = 0;
	if (lit) {
		if (list == PieceList::SeeThrough) {
			for (int i = 0; i < NumFloorQuads; i++) {
				if (ListOf(FloorQuads[i].slot) == list)
					byLight[count++] = static_cast<uint16_t>(i);
			}
		} else {
			int start[62] = {};
			for (int i = 0; i < NumFloorQuads; i++) {
				if (ListOf(FloorQuads[i].slot) == list)
					start[FloorQuads[i].shade + 1]++;
			}
			for (int shade = 0; shade <= 60; shade++)
				start[shade + 1] += start[shade];
			count = start[61];
			for (int i = 0; i < NumFloorQuads; i++) {
				if (ListOf(FloorQuads[i].slot) == list)
					byLight[start[FloorQuads[i].shade]++] = static_cast<uint16_t>(i);
			}
		}
		if (count == 0)
			return;
	} else {
		pvr_prim(const_cast<pvr_sprite_hdr_t *>(&header), sizeof(header));
	}
	int headerLight = -1;
	// A squeezed or narrowed picture puts tile edges between screen pixels, and a pixel just
	// inside an edge then takes its colour from the very edge of the tile's texture; a real
	// console may round that into the tile stored next to it in the atlas: one-line streaks of
	// some other tile's light, a frame at a time, most seen in the dark (Brian's PVM video,
	// disc 9, Picture Height below 480; the emulator's exact sums never did it). There the edges
	// go to whole pixels, and then an eighth of a pixel up and left (FitNudge): on whole pixels
	// alone a chip that measures from a pixel's corner samples a tile's first row and column
	// exactly on the line to its neighbour in the atlas (a little was left on disc 10). A quarter,
	// as at the picture's own size, changed which texel rows the squeezed tiles leave out enough
	// to make them shimmer while walking (emulator, same walk: 2-6 times the one-frame pixels);
	// an eighth was about even with disc 10 there.
	// (the sums themselves: UpdateFitLut)
	UpdateFitLut();
	pvr_sprite_txr_t quad {};
	quad.flags = PVR_CMD_VERTEX_EOL;
	for (int n = 0; n < (lit ? count : NumFloorQuads); n++) {
		FloorQuad q = FloorQuads[lit ? byLight[n] : n];
		if (!lit && ListOf(q.slot) != list)
			continue;
		// (a floor triangle as its own shape: SubmitFloorSolid)
		if (q.order == 0 && (q.slot & SolidFlag) != 0)
			continue;
		// (smoothly lit pieces go as polygons of their own: SubmitSmoothFloor)
		if (q.corners[0] != NoCorners && !RedNow)
			continue;
		// (reddened, for pause and death: by whole levels, as LightRgbRed is worked out)
		const int light = RedNow ? q.light : q.shade;
		if (lit && light != headerLight) {
			headerLight = light;
			pvr_sprite_hdr_t levelHeader = header;
			const int bank = BankOf(RedNow ? light : std::min(light / 4, 15), RedNow);
			levelHeader.mode3 = (header.mode3 & ~PVR_TXRFMT_8BPP_PAL(3)) | PVR_TXRFMT_8BPP_PAL(bank);
			// (a whole level's SmoothArgb is its LightRgb: the same fit, rounded the same way)
			levelHeader.argb = (header.argb & 0xFF000000) | ((RedNow ? LightRgbRed[light] : SmoothArgb[bank][light]) & 0x00FFFFFF);
			pvr_prim(&levelHeader, sizeof(levelHeader));
		}
		q.slot &= SlotMask;
		quad.az = quad.bz = quad.cz = 1.0f + static_cast<float>(q.order) * (1.0f / 4096);
		const float x0 = Lut.placeX[q.x + LutFrom];
		const float y0 = Lut.placeY[q.y + LutFrom];
		const float x1 = Lut.placeX[q.x + TileSize + LutFrom];
		const float y1 = Lut.placeY[q.y + TileSize + LutFrom];
		if (ChipCheckTextures) {
			// (test: the tables give what the sums give)
			const float scaleX = static_cast<float>(PictureCols) / ScreenCols;
			const float scaleY = static_cast<float>(FitRows) / ScreenRows;
			const float left = static_cast<float>(PictureLeft);
			const float top = static_cast<float>((ScreenRows - FitRows) / 2 + FitShift);
			const bool fitted = scaleX != 1.0f || scaleY != 1.0f;
			const float nudge = !fitted ? ChipNudge : (FitUnnudged ? 0.0f : FitNudge);
			const auto place = [fitted](float at) { return fitted ? std::floor(at + 0.5f) : at; };
			FrameSkipWrong += x0 != place(left + static_cast<float>(q.x) * scaleX) - nudge ? 1 : 0;
			FrameSkipWrong += y0 != place(top + static_cast<float>(q.y) * scaleY) - nudge ? 1 : 0;
			FrameSkipWrong += x1 != place(left + static_cast<float>(q.x + TileSize) * scaleX) - nudge ? 1 : 0;
			FrameSkipWrong += y1 != place(top + static_cast<float>(q.y + TileSize) * scaleY) - nudge ? 1 : 0;
		}
		const float u0 = static_cast<float>((q.slot & 31) * 32) / FloorAtlasWidth;
		const float v0 = static_cast<float>((q.slot >> 5) * 32) / FloorAtlasHeight;
		const float u1 = u0 + 32.0f / FloorAtlasWidth;
		const float v1 = v0 + 32.0f / FloorAtlasHeight;
		quad.ax = x0;
		quad.ay = y0;
		quad.bx = x1;
		quad.by = y0;
		quad.cx = x1;
		quad.cy = y1;
		quad.dx = x0;
		quad.dy = y1;
		quad.auv = PVR_PACK_16BIT_UV(u0, v0);
		quad.buv = PVR_PACK_16BIT_UV(u1, v0);
		quad.cuv = PVR_PACK_16BIT_UV(u1, v1);
		Send(&quad);
		Send(reinterpret_cast<const uint8_t *>(&quad) + 32);
	}
}

/**
 * Smooth lighting: floor pieces as polygons whose corners carry the light where four tiles meet,
 * the chip shading between them (a sprite piece takes one colour for the whole of it). Each takes
 * the palette of its brightest corner's light (the game's own table for that level, exactly) and
 * is darkened from there toward each corner by the colour fitted for that level.
 */
pvr_poly_hdr_t FloorPolyHeader;
bool SmoothWanted = true;
/** Test switch (script `X 32768`): with smooth lighting, wall pieces still lit by their tile's whole level. */
bool SmoothWallsOff = false;
int NumSmoothQuads = 0;
/** Polygons take half again the chip's memory of a sprite piece: beyond this many a frame, flat. */
constexpr int MaxSmoothQuads = 700;

void SubmitSmoothFloor()
{
	if (NumSmoothQuads == 0 || RedNow || LightTablesNow == nullptr)
		return;
	UpdateFitLut();
	// by palette: a header each
	static uint16_t byBank[MaxFloorQuads];
	int start[5] = {};
	const auto bankOf = [](const FloorQuad &q) {
		const int brightest = std::min(std::min(q.corners[0], q.corners[1]), std::min(q.corners[2], q.corners[3])) / 4;
		return BankOf(brightest, false);
	};
	// (a floor triangle as its own shape is SubmitFloorSolid's)
	const auto mine = [](const FloorQuad &q) { return q.corners[0] != NoCorners && (q.order != 0 || (q.slot & SolidFlag) == 0); };
	for (int i = 0; i < NumFloorQuads; i++) {
		if (mine(FloorQuads[i]))
			start[bankOf(FloorQuads[i]) + 1]++;
	}
	for (int bank = 0; bank < 4; bank++)
		start[bank + 1] += start[bank];
	const int count = start[4];
	for (int i = 0; i < NumFloorQuads; i++) {
		if (mine(FloorQuads[i]))
			byBank[start[bankOf(FloorQuads[i])]++] = static_cast<uint16_t>(i);
	}
	int headerBank = -1;
	// (the vertices written straight into the store queues, as KOS's direct rendering does: through
	// pvr_prim, one call a vertex, the polygons cost about a millisecond a frame more than sprites)
	for (int n = 0; n < count; n++) {
		const FloorQuad &q = FloorQuads[byBank[n]];
		const int bank = bankOf(q);
		if (bank != headerBank) {
			headerBank = bank;
			pvr_poly_hdr_t header = FloorPolyHeader;
			header.mode3 = (header.mode3 & ~PVR_TXRFMT_8BPP_PAL(3)) | PVR_TXRFMT_8BPP_PAL(bank);
			pvr_prim(&header, sizeof(header));
		}
		const int slot = q.slot & SlotMask;
		const float x0 = Lut.placeX[q.x + LutFrom];
		const float y0 = Lut.placeY[q.y + LutFrom];
		const float x1 = Lut.placeX[q.x + TileSize + LutFrom];
		const float y1 = Lut.placeY[q.y + TileSize + LutFrom];
		const float u0 = static_cast<float>((slot & 31) * 32) / FloorAtlasWidth;
		const float v0 = static_cast<float>((slot >> 5) * 32) / FloorAtlasHeight;
		const float u1 = u0 + 32.0f / FloorAtlasWidth;
		const float v1 = v0 + 32.0f / FloorAtlasHeight;
		const float xs[4] = { x0, x1, x0, x1 };
		const float ys[4] = { y0, y0, y1, y1 };
		const float us[4] = { u0, u1, u0, u1 };
		const float vs[4] = { v0, v0, v1, v1 };
		const uint32_t *colours = SmoothArgb[bank];
		for (int k = 0; k < 4; k++) {
			pvr_vertex_t *vertex = pvr_dr_target(Dr);
			vertex->flags = k == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
			vertex->x = xs[k];
			vertex->y = ys[k];
			vertex->z = 1.0f;
			vertex->u = us[k];
			vertex->v = vs[k];
			vertex->argb = colours[std::min<int>(q.corners[k], 60)];
			vertex->oargb = 0;
			pvr_dr_commit(vertex);
		}
	}
}

/**
 * The floor on the chip's solid list: each triangle of a tile as its own shape, so that the chip
 * colours each floor pixel once, after working out what lies in front of it, instead of colouring
 * the whole 32x32 square of every piece to learn where it is see-through (the punch-through list).
 * The shape (in the piece's square, as RenderTileFrame paints a left triangle: rows 1-31, two
 * pixels wider a row to the middle) runs from the top corner (32, 0.5) to the side corner
 * (0, 16.5) and down to (32, 32.5); its texture is the square as before (the same texel for the
 * same pixel, wherever the chip measures a pixel from), with the texels round the shape coloured
 * like their neighbours (a squeezed picture's pixels next to an edge read them). The last half
 * row of the bottom corner lies past the square's texture: cut off there, as the square cut it
 * off before (no pixel's middle lies in it at the picture's own size).
 */
pvr_poly_hdr_t FloorSolidHeader;
bool FloorSolidWanted = true;
int NumFloorSolid = 0;

void SubmitFloorSolid()
{
	if (NumFloorSolid == 0)
		return;
	UpdateFitLut();
	const bool lit = LightTablesNow != nullptr;
	const bool smooth = lit && !RedNow;
	// a palette (header) each: the light level's (flat or reddened) or the brightest corner's
	const auto bankOf = [smooth, lit](const FloorQuad &q) {
		if (!lit)
			return 0;
		if (smooth && q.corners[0] != NoCorners) {
			const int brightest = std::min(std::min(q.corners[0], q.corners[1]), std::min(q.corners[2], q.corners[3])) / 4;
			return BankOf(brightest, false);
		}
		return BankOf(q.light, RedNow);
	};
	static uint16_t byBank[MaxFloorQuads];
	int start[5] = {};
	const auto mine = [](const FloorQuad &q) { return q.order == 0 && (q.slot & SolidFlag) != 0; };
	for (int i = 0; i < NumFloorQuads; i++) {
		if (mine(FloorQuads[i]))
			start[bankOf(FloorQuads[i]) + 1]++;
	}
	for (int bank = 0; bank < 4; bank++)
		start[bank + 1] += start[bank];
	const int count = start[4];
	for (int i = 0; i < NumFloorQuads; i++) {
		if (mine(FloorQuads[i]))
			byBank[start[bankOf(FloorQuads[i])]++] = static_cast<uint16_t>(i);
	}
	int headerBank = -1;
	for (int n = 0; n < count; n++) {
		const FloorQuad &q = FloorQuads[byBank[n]];
		const int bank = bankOf(q);
		if (bank != headerBank) {
			headerBank = bank;
			pvr_poly_hdr_t header = FloorSolidHeader;
			header.mode3 = (header.mode3 & ~PVR_TXRFMT_8BPP_PAL(3)) | PVR_TXRFMT_8BPP_PAL(bank);
			pvr_prim(&header, sizeof(header));
		}
		const int slot = q.slot & SlotMask;
		const bool right = (q.slot & RightTriangleFlag) != 0;
		// corners in the square, as a strip: top, side, then the two ends of the cut-off bottom
		// (the far one first, so that the two triangles are top-side-far and side-far-near)
		const int topX = right ? 0 : 32;
		const int sideX = right ? 32 : 0;
		const int endX = right ? 1 : 31;
		const int xs[4] = { topX, sideX, topX, endX };
		// (in the frame a texel is TileSize / 32 pixels: two with Zoom; the corners were once
		// placed a texel to a pixel there too, and the floor came out as a black grid)
		const int scale = TileSize / 32;
		const auto frameY = [&q, scale](int twiceV) {
			const int twice = twiceV * scale;
			return (twice & 1) != 0 ? Lut.placeYHalf[q.y + twice / 2 + LutFrom] : Lut.placeY[q.y + twice / 2 + LutFrom];
		};
		const float xsFrame[4] = { Lut.placeX[q.x + topX * scale + LutFrom], Lut.placeX[q.x + sideX * scale + LutFrom], Lut.placeX[q.x + topX * scale + LutFrom], Lut.placeX[q.x + endX * scale + LutFrom] };
		const float ysFrame[4] = { frameY(1), frameY(33), frameY(64), frameY(64) };
		const float vs[4] = { 0.5f, 16.5f, 32.0f, 32.0f };
		// the light at each: the tile's corners (FloorQuad::corners: top left, top right, bottom
		// left, bottom right of the square, see DrawFloorTile)
		uint32_t argb[4];
		if (!lit) {
			argb[0] = argb[1] = argb[2] = argb[3] = 0xFFFFFFFF;
		} else if (smooth && q.corners[0] != NoCorners) {
			const uint32_t *colours = SmoothArgb[bank];
			const int top = right ? q.corners[0] : q.corners[1];
			const int side = right ? q.corners[1] : q.corners[0];
			const int bottom = right ? q.corners[2] : q.corners[3];
			argb[0] = colours[std::min(top, 60)];
			argb[1] = colours[std::min(side, 60)];
			argb[2] = argb[3] = colours[std::min(bottom, 60)];
		} else {
			argb[0] = argb[1] = argb[2] = argb[3] = 0xFF000000 | (RedNow ? LightRgbRed : LightRgb)[q.light];
		}
		const float u0 = static_cast<float>((slot & 31) * 32);
		const float v0 = static_cast<float>((slot >> 5) * 32);
		for (int k = 0; k < 4; k++) {
			pvr_vertex_t *vertex = pvr_dr_target(Dr);
			vertex->flags = k == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
			vertex->x = xsFrame[k];
			vertex->y = ysFrame[k];
			vertex->z = 1.0f;
			vertex->u = (u0 + static_cast<float>(xs[k])) / FloorAtlasWidth;
			vertex->v = (v0 + vs[k]) / FloorAtlasHeight;
			vertex->argb = argb[k];
			vertex->oargb = 0;
			pvr_dr_commit(vertex);
		}
	}
}

/**
 * The sprites on the chip, on the punch-through list after the tiles (they lie among them by depth);
 * the blended ones on the list of blended polygons.
 */
void SubmitSprites(bool blended)
{
	if ((blended ? NumBlendedSprites : NumSpriteQuads - NumBlendedSprites) == 0)
		return;
	const pvr_poly_hdr_t &header = blended ? (RedNow ? SpriteHeaderBlendRed : SpriteHeaderBlend) : (RedNow ? SpriteHeaderRed : SpriteHeader);
	// (lit by the chip: a header for each change of palette, see SubmitFloor)
	const bool lit = LightTablesNow != nullptr;
	if (!lit)
		pvr_prim(const_cast<pvr_poly_hdr_t *>(&header), sizeof(header));
	int headerBank = -1;
	// placed as the tiles are (SubmitFloor)
	const float scaleX = static_cast<float>(PictureCols) / ScreenCols;
	const float scaleY = static_cast<float>(FitRows) / ScreenRows;
	const float left = static_cast<float>(PictureLeft);
	const float top = static_cast<float>((ScreenRows - FitRows) / 2 + FitShift);
	const bool fitted = scaleX != 1.0f || scaleY != 1.0f;
	const float nudge = !fitted ? ChipNudge : (FitUnnudged ? 0.0f : FitNudge);
	const auto place = [fitted](float at) { return fitted ? std::floor(at + 0.5f) : at; };
	pvr_vertex_t vertex {};
	const uint32_t alpha = blended ? 0x80000000 : 0xFF000000;
	for (int i = 0; i < NumSpriteQuads; i++) {
		const SpriteQuad &q = SpriteQuads[i];
		if (q.blended != blended)
			continue;
		if (lit && BankOf(q.light, RedNow) != headerBank) {
			headerBank = BankOf(q.light, RedNow);
			pvr_poly_hdr_t bankHeader = header;
			bankHeader.mode3 = (header.mode3 & ~PVR_TXRFMT_8BPP_PAL(3)) | PVR_TXRFMT_8BPP_PAL(headerBank);
			pvr_prim(&bankHeader, sizeof(bankHeader));
		}
		uint32_t rgb = 0x00FFFFFF;
		if (lit)
			rgb = RedNow ? LightRgbRed[q.light] : SpriteLightRgb(q.cell, q.light);
		vertex.argb = alpha | rgb;
		vertex.z = 1.0f + static_cast<float>(q.order) * (1.0f / 4096);
		const float x0 = place(left + static_cast<float>(q.x) * scaleX) - nudge;
		const float y0 = place(top + static_cast<float>(q.y) * scaleY) - nudge;
		const float x1 = place(left + static_cast<float>(q.x + q.w) * scaleX) - nudge;
		const float y1 = place(top + static_cast<float>(q.y + q.h) * scaleY) - nudge;
		int originX, originY;
		QuarterOrigin(q.cell, originX, originY);
		const float u0 = static_cast<float>(originX + 1) / SpriteAtlasSize;
		const float v0 = static_cast<float>(originY + 1) / SpriteAtlasSize;
		const float u1 = u0 + static_cast<float>(q.texW) / SpriteAtlasSize;
		const float v1 = v0 + static_cast<float>(q.texH) / SpriteAtlasSize;
		vertex.flags = PVR_CMD_VERTEX;
		vertex.x = x0;
		vertex.y = y0;
		vertex.u = u0;
		vertex.v = v0;
		Send(&vertex);
		vertex.x = x1;
		vertex.u = u1;
		Send(&vertex);
		vertex.x = x0;
		vertex.y = y1;
		vertex.u = u0;
		vertex.v = v1;
		Send(&vertex);
		vertex.x = x1;
		vertex.u = u1;
		vertex.flags = PVR_CMD_VERTEX_EOL;
		Send(&vertex);
	}
}

/**
 * A sprite's picture into SpriteScratch in the chip's pixel order, a texel in from the cell's
 * edges, through its colour table. The key colour is "the chip's tiles show here" in the frame,
 * but in a sprite it is the art's white: drawn as 240 (243,243,243 in every level palette).
 * CLX: rows from the bottom up; below 0x80 a run of see-through pixels, to 0xBE a run of one
 * colour, above that a run of colours; runs go on into the next row.
 */
/** The box round a sprite's drawn pixels, rows counted from the top of its picture; false when it draws none. */
bool SpriteBox(const uint8_t *src, size_t size, unsigned width, unsigned height, unsigned &boxX, unsigned &boxY, unsigned &boxW, unsigned &boxH)
{
	const uint8_t *const end = src + size;
	unsigned x = 0;
	unsigned row = 0;
	unsigned minX = width;
	unsigned maxX = 0;
	unsigned minRow = height;
	unsigned maxRow = 0;
	// n drawn pixels from x on, going on into the rows above
	const auto run = [&](unsigned n) {
		while (n != 0) {
			const unsigned here = std::min(n, width - x);
			if (row < height) {
				minX = std::min(minX, x);
				maxX = std::max(maxX, x + here - 1);
				minRow = std::min(minRow, row);
				maxRow = std::max(maxRow, row);
			}
			x += here;
			n -= here;
			if (x == width) {
				x = 0;
				row++;
			}
		}
	};
	while (src < end) {
		const uint8_t control = *src++;
		if (control < 0x80) {
			x += control;
			while (x >= width) {
				x -= width;
				row++;
			}
		} else if (control <= 0xBE) {
			src++;
			run(0xBFU - control);
		} else {
			const unsigned n = static_cast<uint8_t>(-static_cast<int8_t>(control));
			src += n;
			run(n);
		}
	}
	if (minX > maxX || minRow > maxRow)
		return false;
	boxX = minX;
	boxW = maxX - minX + 1;
	boxY = height - 1 - maxRow;
	boxH = maxRow - minRow + 1;
	return true;
}

void DecodeSprite(const uint8_t *src, size_t size, unsigned width, unsigned height, const uint8_t *trn, unsigned boxX, unsigned boxY, unsigned boxH, int span)
{
	// (a quarter or a half is the start of the cell's run: only that much is copied)
	std::memset(SpriteScratch, ChipKeyColour, static_cast<size_t>(span) * SpriteQuarter * SpriteQuarter);
	// the colour table and the key colour's stand-in in one table
	uint8_t colours[256];
	for (unsigned i = 0; i < 256; i++) {
		const uint8_t c = trn != nullptr ? trn[i] : static_cast<uint8_t>(i);
		colours[i] = c == ChipKeyColour ? 240 : c;
	}
	// A run at a time, split where it goes on into the next row (the rows count from the bottom).
	// (One pixel at a time through a general step it took about twice as long.)
	const uint8_t *const end = src + size;
	unsigned x = 0;
	unsigned row = 0;
	const auto rowBits = [&]() { return SpreadBits[height - row - boxY]; };
	// (a part of a tall picture: the rows above and below it are left out)
	const auto inBox = [&]() { return height - row - boxY - 1 < boxH; };
	while (src < end && row < height) {
		const uint8_t control = *src++;
		if (control < 0x80) {
			x += control;
			while (x >= width) {
				x -= width;
				row++;
			}
			continue;
		}
		const bool same = control <= 0xBE;
		unsigned n = same ? 0xBFU - control : static_cast<uint8_t>(-static_cast<int8_t>(control));
		const uint8_t colour = same ? colours[*src++] : 0;
		while (n != 0 && row < height) {
			const unsigned here = std::min(n, width - x);
			const bool in = inBox();
			const uint32_t ty = in ? rowBits() : 0;
			const unsigned from = x - boxX + 1;
			if (!in) {
				if (!same)
					src += here;
			} else if (same) {
				for (unsigned i = 0; i < here; i++)
					SpriteScratch[ty | (SpreadBits[from + i] << 1)] = colour;
			} else {
				for (unsigned i = 0; i < here; i++)
					SpriteScratch[ty | (SpreadBits[from + i] << 1)] = colours[src[i]];
				src += here;
			}
			n -= here;
			x += here;
			if (x == width) {
				x = 0;
				row++;
			}
		}
		// (what is left of a run of colours past the last row)
		if (!same)
			src += n;
	}
}

/** Times the chip ran out of room for its lists (squares' or pieces') or refused its input (StartVideoChip), and the most spare list room a frame took (64-byte blocks), since the meter last looked. */
volatile unsigned ChipRoomLost = 0;
unsigned ChipSpareBlocks = 0;
/** The same since start-up (test runs). */
volatile unsigned ChipRoomLostAll = 0;
unsigned ChipSpareBlocksMost = 0;

void ChipOutOfRoom(uint32_t, void *)
{
	ChipRoomLost++;
	ChipRoomLostAll++;
}

/** How much of the squares' spare list room this frame took so far (the chip counts where it has got to). */
void NoteSpareRoom()
{
	const uint32_t at = PVR_GET(PVR_TA_OPB_POS) << 2;
	const uint32_t from = PVR_GET(PVR_TA_OPB_INIT);
	// (only a place inside the spare room counts: the emulator gives this register no meaning)
	if (at > from && at <= PVR_GET(PVR_TA_OPB_END) && (at - from) / 64 > ChipSpareBlocks)
		ChipSpareBlocks = (at - from) / 64;
	if (ChipSpareBlocks > ChipSpareBlocksMost)
		ChipSpareBlocksMost = ChipSpareBlocks;
}

bool ChipPresent(const uint8_t *pixels)
{
	const uint64_t start = timer_us_gettime64();
	PaceReady(start);
	// Frame pacing, and the display's own pace when the game is ahead of it.
	{
		const int irq = irq_disable();
		while (ChipRefreshes - ChipLastFrameAt < MinRefreshesPerFrame) {
			if (genwait_wait(const_cast<int *>(&ChipRefreshes), "chip", 100, nullptr) < 0)
				break;
		}
		ChipLastFrameAt = ChipRefreshes;
		irq_restore(irq);
	}
	PaceShown(ChipLastFrameAt);
	pvr_wait_ready();
	const uint64_t ready = timer_us_gettime64();

	// (one frame in 64 whole, as without the chip)
	const bool whole = ChipWholeEveryFrame || !PartialPresent || (FramesPresented & 63) == 0;
	if (whole)
		MarkEverything();
	const bool gameFrame = PartialPresent;
	PartialPresent = false;
	const int target = ChipTarget;
	ChipTarget = (ChipTarget + 1) % NumChipTextures;
	// (a whole frame also refreshes the other texture's key pieces the next time round)
	if (whole)
		std::memset(ChipKeyPieces, 0, sizeof(ChipKeyPieces));
	{
		const DrawPartTimer timer(DrawPart::Upload);
		ChipUpload(pixels, ChipTexture[target], RowFirst[target], RowEnd[target], ChipKeyPieces[target], whole, whole ? 0 : ChipMarkedRows,
		    ChipPieceHash[target], ChipPieceHashValid[target]);
		ChipPieceHashValid[target] = true;
	}
	// (the marks are this frame's: the next one starts again with its own view)
	ChipMarkedRows = 0;
	ChipMarkOn = false;
	std::memset(RowFirst[target], RowBlocks, ScreenRows);
	std::memset(RowEnd[target], 0, ScreenRows);
	// The key colour is see-through only while there is a floor behind it.
	const bool keyOpen = NumFloorQuads != 0;
	// (lit by the chip: palettes 1-3 hold the palette through three more light tables, see LightTablesNow)
	const bool lit = LightTablesNow != nullptr && keyOpen;
	RedNow = RedTable != nullptr && keyOpen;
	static bool banksLit = false;
	static uint32_t banksComputed = 0;
	if (PaletteChanged || keyOpen != ChipKeyOpen || lit != banksLit || (lit && banksComputed != LightComputed)) {
		PaletteChanged = false;
		ChipKeyOpen = keyOpen;
		banksLit = lit;
		banksComputed = LightComputed;
		for (int i = 0; i < 256; i++)
			pvr_set_pal_entry(i, paletteArgb[i]);
		if (keyOpen)
			pvr_set_pal_entry(ChipKeyColour, 0);
		if (lit && !RedNow) {
			for (int bank = 1; bank < 4; bank++) {
				const uint8_t *table = LightTablesNow + BankLevel(bank, false) * 256;
				for (int i = 0; i < 256; i++)
					pvr_set_pal_entry(bank * 256 + i, i == ChipKeyColour ? 0 : paletteArgb[table[i]]);
			}
		}
	}
	if (RedNow) {
		if (lit) {
			// (each level's colour fitted to the reddened palettes themselves: fitted before the
			// reddening, the paused dungeon came out lighter and flatter than the game's)
			uint8_t reddened[16][256];
			for (int level = 0; level < 16; level++) {
				const uint8_t *table = LightTablesNow + level * 256;
				for (int i = 0; i < 256; i++)
					reddened[level][i] = RedKeepCycling && table[i] < 32 ? table[i] : RedTable[table[i]];
			}
			for (int level = 0; level < 16; level++)
				LightRgbRed[level] = FitLight(reddened[BankLevel(BankOf(level, true), true)], reddened[level]);
		}
		for (int bank = 1; bank < (lit ? 4 : 2); bank++) {
			const uint8_t *table = lit ? LightTablesNow + BankLevel(bank, true) * 256 : nullptr;
			for (int i = 0; i < 256; i++) {
				const int at = table != nullptr ? table[i] : i;
				const int from = RedKeepCycling && at < 32 ? at : RedTable[at];
				pvr_set_pal_entry(bank * 256 + i, i == ChipKeyColour ? 0 : paletteArgb[from]);
			}
		}
		// (the usual palettes again after it)
		banksComputed = LightComputed - 1;
	}
	RedTable = nullptr;

	// The picture as one rectangle, fitted by its corners. At its own size every texel is one
	// pixel; squeezed, the chip mixes neighbours instead of leaving rows and columns out.
	const bool fitted = FitRows != ScreenRows || PictureCols != ScreenCols;
	pvr_poly_cxt_t context;
	pvr_poly_cxt_txr(&context, PVR_LIST_PT_POLY, PVR_TXRFMT_PAL8BPP | PVR_TXRFMT_8BPP_PAL(0),
	    ChipTextureWidth, ChipTextureHeight, ChipTexture[target], fitted ? PVR_FILTER_BILINEAR : PVR_FILTER_NEAREST);
	context.gen.culling = PVR_CULLING_NONE;
	pvr_poly_hdr_t header;
	pvr_poly_compile(&header, &context);

	// The flicker filter (see PresentDirect): from filterFrom down each row is shown mixed
	// with the row below it. The chip does the mixing: that part of the picture is drawn with
	// its texture taken a quarter (or half) of a row lower, and the chip mixes the two rows
	// that lies between. (The chip's own tiles are not filtered.)
	const bool filterWanted = FlickerFilter != 0 && (FlickerFilterOnVga || (vid_mode->flags & VID_INTERLACE) != 0);
	// ("Everything" is the chip's own filter, ApplyChipBlur)
	const int filterFrom = !filterWanted || FlickerFilter == 2 ? ScreenRows : (!gameFrame ? 0 : FilterFromRowInGame);
	const float filterShift = (FlickerFilter == 3 ? 0.5f : 0.25f) / ChipTextureHeight;
	pvr_poly_hdr_t filterHeader;
	if (filterFrom < ScreenRows) {
		pvr_poly_cxt_txr(&context, PVR_LIST_PT_POLY, PVR_TXRFMT_PAL8BPP | PVR_TXRFMT_8BPP_PAL(0),
		    ChipTextureWidth, ChipTextureHeight, ChipTexture[target], PVR_FILTER_BILINEAR);
		context.gen.culling = PVR_CULLING_NONE;
		pvr_poly_compile(&filterHeader, &context);
	}

	const float left = static_cast<float>(PictureLeft);
	const float right = static_cast<float>(PictureLeft + PictureCols);
	const float top = static_cast<float>((ScreenRows - FitRows) / 2 + FitShift);
	const float uMax = static_cast<float>(ScreenCols) / ChipTextureWidth;
	pvr_vertex_t vertex {};
	vertex.z = 2.0f; // in front of the floor
	vertex.argb = 0xFFFFFFFF;
	// The chip's own dithering stays off: KOS turns it on again whenever the screen mode is set
	// (vid_set_mode, which SDL calls around the game's videos), and dithered the chip's picture
	// crawls with a fixed grain wherever it moves, most in the dark (Brian, disc 9; the emulator
	// does not dither, so it never showed there).
	if ((PVR_GET(PVR_FB_CFG_2) & 8) != 0) {
		DitherFound++;
		vid_set_dithering(false);
	}
	for (int i = 0; i < (ChipTestRun ? NumFloorQuads : 0); i++) {
		const FloorQuad &q = FloorQuads[i];
		const FloorSlot &held = FloorCache[q.slot & SlotMask];
		if (held.src != QuadHeldSrc[i] || held.tbl != QuadHeldTbl[i]) {
			if (SlotChanged++ < 20)
				std::printf("SLOTCHANGED frame %u piece %d of %d slot %u order %u at %d,%d: was %p/%p now %p/%p\n", static_cast<unsigned>(FloorFrame), i, NumFloorQuads,
				    static_cast<unsigned>(q.slot & SlotMask), static_cast<unsigned>(q.order), q.x, q.y, static_cast<const void *>(QuadHeldSrc[i]), static_cast<const void *>(QuadHeldTbl[i]),
				    static_cast<const void *>(held.src), static_cast<const void *>(held.tbl));
		}
		if (ChipCheckTextures) {
			const unsigned slot = q.slot & SlotMask;
			const uint32_t block = SpreadBits[slot >> 5] | (SpreadBits[slot & 31] << 1);
			const auto *texels = reinterpret_cast<const uint32_t *>(static_cast<uint8_t *>(FloorAtlas) + block * 1024);
			if (HashTexels(texels) != SlotHash[slot] && TextureChanged++ < 20)
				std::printf("TEXCHANGED frame %u slot %u at %d,%d\n", static_cast<unsigned>(FloorFrame), slot, q.x, q.y);
		}
	}
	pvr_scene_begin();
	pvr_dr_init(&Dr);
	if (NumSolidQuads != 0 || NumFloorSolid != 0) {
		pvr_list_begin(PVR_LIST_OP_POLY);
		SubmitFloorSolid();
		SubmitFloor(PieceList::Solid);
		pvr_list_finish();
	}
	SolidQuadsShown += static_cast<unsigned>(NumSolidQuads);
	pvr_list_begin(PVR_LIST_PT_POLY);
	SubmitFloor(PieceList::PunchThrough);
	SubmitSmoothFloor();
	SubmitSprites(false);
	// rows fromRow..toRow of the picture, the texture taken vShift lower
	const auto band = [&](const pvr_poly_hdr_t &bandHeader, int fromRow, int toRow, float vShift) {
		if (fromRow >= toRow)
			return;
		pvr_prim(const_cast<pvr_poly_hdr_t *>(&bandHeader), sizeof(bandHeader));
		// (not where the chip mixes texels: there the exact place is the wanted one)
		const float nudge = &bandHeader == &header && !fitted ? ChipNudge : 0.0f;
		const float bandLeft = left - nudge;
		const float bandRight = right - nudge;
		const float y0 = top + static_cast<float>(fromRow) * static_cast<float>(FitRows) / ScreenRows - nudge;
		const float y1 = top + static_cast<float>(toRow) * static_cast<float>(FitRows) / ScreenRows - nudge;
		const float v0 = static_cast<float>(fromRow) / ChipTextureHeight + vShift;
		const float v1 = static_cast<float>(toRow) / ChipTextureHeight + vShift;
		vertex.flags = PVR_CMD_VERTEX;
		vertex.x = bandLeft;
		vertex.y = y0;
		vertex.u = 0.0f;
		vertex.v = v0;
		Send(&vertex);
		vertex.x = bandRight;
		vertex.u = uMax;
		Send(&vertex);
		vertex.x = bandLeft;
		vertex.y = y1;
		vertex.u = 0.0f;
		vertex.v = v1;
		Send(&vertex);
		vertex.x = bandRight;
		vertex.u = uMax;
		vertex.flags = PVR_CMD_VERTEX_EOL;
		Send(&vertex);
	};
	// With a floor behind it, the game's frame only where it holds something besides the key colour
	// (ChipKeyPieces): over the rest the chip would colour every pixel only to find it see-through.
	// One piece per run of the chip's screen squares in a row of them, so that a square's list takes
	// at most two (its own row's, and the row below's reaching up a quarter of a pixel or onto the
	// border), where the whole picture took one.
	FrameSquaresDrawn = BinRows * BinCols;
	if (keyOpen && filterFrom >= ScreenRows && !ChipWholeFrame) {
		pvr_prim(&header, sizeof(header));
		const float sx = static_cast<float>(PictureCols) / ScreenCols;
		const float sy = static_cast<float>(FitRows) / ScreenRows;
		const float nudge = fitted ? 0.0f : ChipNudge;
		const uint64_t *keyPieces = ChipKeyPieces[target];
		FrameSquaresDrawn = 0;
		for (int k = 0; k < BinRows; k++) {
			const float ys0 = std::max(32.0f * static_cast<float>(k), top);
			const float ys1 = std::min(32.0f * static_cast<float>(k + 1), top + static_cast<float>(FitRows));
			if (ys0 >= ys1)
				continue;
			const float pr0 = (ys0 - top) / sy;
			const float pr1 = (ys1 - top) / sy;
			// (a row more on each side: a filtered picture mixes in its neighbours)
			const int g0 = std::max(0, static_cast<int>(pr0 - 1.0f) / 8);
			const int g1 = std::min(ScreenRows / 8 - 1, static_cast<int>(std::ceil(pr1 + 1.0f) - 1) / 8);
			uint64_t allKey = ~uint64_t { 0 };
			for (int g = g0; g <= g1; g++)
				allKey &= keyPieces[g];
			const auto emit = [&](int colFrom, int colTo) {
				const float xs0 = std::max(32.0f * static_cast<float>(colFrom), left);
				const float xs1 = std::min(32.0f * static_cast<float>(colTo + 1), right);
				const float u0 = (xs0 - left) / sx / ChipTextureWidth;
				const float u1 = (xs1 - left) / sx / ChipTextureWidth;
				vertex.flags = PVR_CMD_VERTEX;
				vertex.x = xs0 - nudge;
				vertex.y = ys0 - nudge;
				vertex.u = u0;
				vertex.v = pr0 / ChipTextureHeight;
				Send(&vertex);
				vertex.x = xs1 - nudge;
				vertex.u = u1;
				Send(&vertex);
				vertex.x = xs0 - nudge;
				vertex.y = ys1 - nudge;
				vertex.u = u0;
				vertex.v = pr1 / ChipTextureHeight;
				Send(&vertex);
				vertex.x = xs1 - nudge;
				vertex.u = u1;
				vertex.flags = PVR_CMD_VERTEX_EOL;
				Send(&vertex);
			};
			int runStart = -1;
			for (int c = 0; c <= BinCols; c++) {
				bool needed = false;
				if (c < BinCols) {
					const float xs0 = std::max(32.0f * static_cast<float>(c), left);
					const float xs1 = std::min(32.0f * static_cast<float>(c + 1), right);
					if (xs0 < xs1) {
						const int p0 = std::max(0, static_cast<int>((xs0 - left) / sx - 1.0f) / 16);
						const int p1 = std::min(ScreenCols / 16 - 1, static_cast<int>(std::ceil((xs1 - left) / sx + 1.0f) - 1) / 16);
						for (int p = p0; p <= p1 && !needed; p++)
							needed = ((allKey >> p) & 1) == 0;
					}
				}
				if (!needed && ChipCheckTextures && c < BinCols) {
					// (test: a square left out must hold nothing but the key colour, a pixel around it included)
					const int px0 = std::max(0, static_cast<int>((std::max(32.0f * static_cast<float>(c), left) - left) / sx) - 1);
					const int px1 = std::min(ScreenCols, static_cast<int>(std::ceil((std::min(32.0f * static_cast<float>(c + 1), right) - left) / sx)) + 1);
					const int py0 = std::max(0, static_cast<int>(pr0) - 1);
					const int py1 = std::min(ScreenRows, static_cast<int>(std::ceil(pr1)) + 1);
					for (int py = py0; py < py1; py++) {
						for (int px = px0; px < px1; px++)
							FrameSkipWrong += pixels[py * ScreenCols + px] != ChipKeyColour ? 1 : 0;
					}
				}
				if (needed) {
					FrameSquaresDrawn++;
					if (runStart < 0)
						runStart = c;
				} else if (runStart >= 0) {
					emit(runStart, c - 1);
					runStart = -1;
				}
			}
		}
	} else {
		band(header, 0, filterFrom, 0.0f);
	}
	// (the last row has no row below it: it would mix with whatever lies past the picture)
	if (filterFrom < ScreenRows) {
		band(filterHeader, filterFrom, ScreenRows - 1, filterShift);
		band(header, ScreenRows - 1, ScreenRows, 0.0f);
	}
	if (FitUnnudged) {
		// (a white mark in the top left corner, above a fitted picture, for the recording to tell it apart)
		pvr_poly_cxt_t markContext;
		pvr_poly_cxt_col(&markContext, PVR_LIST_PT_POLY);
		pvr_poly_hdr_t markHeader;
		pvr_poly_compile(&markHeader, &markContext);
		pvr_prim(&markHeader, sizeof(markHeader));
		pvr_vertex_t mark {};
		mark.z = 3.0f;
		mark.argb = 0xFFFFFFFF;
		const float corners[4][2] = { { 4, 4 }, { 20, 4 }, { 4, 12 }, { 20, 12 } };
		for (int k = 0; k < 4; k++) {
			mark.flags = k == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
			mark.x = corners[k][0];
			mark.y = corners[k][1];
			pvr_prim(&mark, sizeof(mark));
		}
	}
	// (before the last list is finished: then the chip starts drawing and its counts start again)
	NoteSpareRoom();
	pvr_list_finish();
	if (NumSeeThroughQuads != 0 || NumDarkBoxes != 0 || NumBlendedSprites != 0 || NumGlows != 0) {
		pvr_list_begin(PVR_LIST_TR_POLY);
		if (NumSeeThroughQuads != 0)
			SubmitFloor(PieceList::SeeThrough);
		SubmitSprites(true);
		SubmitGlows();
		SubmitDarkBoxes();
		NoteSpareRoom();
		pvr_list_finish();
	}
	pvr_scene_finish();

	const uint64_t end = timer_us_gettime64();
	LastWaitUs = static_cast<uint32_t>(ready - start);
	LastConvertUs = static_cast<uint32_t>(end - ready);
	LastTextBlocks = 0;
	return true;
}

/**
 * A video frame (Hellfire's 320x240, Diablo's 320x156) goes to the chip at its own size and the
 * chip draws it doubled: a quarter of the copying, and no doubling by the processor.
 */
bool ChipPresentVideo(const uint8_t *pixels, int width, int height, int scale)
{
	if ((width & 3) != 0 || width > 512 || height > 512)
		return false;
	// rows past a whole group of 8 (Diablo's 156 = 19 groups and 4): the last group is copied
	// from here with its last row repeated, so a filtered picture's bottom edge stays clean
	alignas(32) static uint8_t lastGroup[512 * 8];
	const int groups = (height + 7) / 8;
	if ((height & 7) != 0) {
		const int whole = height & ~7;
		for (int row = 0; row < 8; row++)
			std::memcpy(lastGroup + row * width, pixels + std::min(whole + row, height - 1) * width, width);
	}
	{
		const int irq = irq_disable();
		while (ChipRefreshes - ChipLastFrameAt < MinRefreshesPerFrame) {
			if (genwait_wait(const_cast<int *>(&ChipRefreshes), "chip", 100, nullptr) < 0)
				break;
		}
		ChipLastFrameAt = ChipRefreshes;
		irq_restore(irq);
	}
	pvr_wait_ready();

	const int target = ChipTarget;
	ChipTarget = (ChipTarget + 1) % NumChipTextures;
	// (the game's next frame finds both textures overwritten: it is copied whole)
	MarkEverything();
	std::memset(ChipKeyPieces, 0, sizeof(ChipKeyPieces));
	std::memset(ChipPieceHashValid, 0, sizeof(ChipPieceHashValid));
	const int stride = width / 4;
	uint32_t *const base = sq_lock(ChipTexture[target]);
	for (int group = 0; group < groups; group++) {
		const auto *r = reinterpret_cast<const uint32_t *>(group * 8 < (height & ~7) ? pixels + group * 8 * width : lastGroup);
		const uint32_t rowBits = SpreadBits[group] << 6;
		for (int block = 0; block < stride; block++, r++) {
			uint32_t *const sq = base + (rowBits | (SpreadBits[block] << 5)) / 4;
			const uint32_t r0 = r[0], r1 = r[stride], r2 = r[stride * 2], r3 = r[stride * 3];
			const uint32_t r4 = r[stride * 4], r5 = r[stride * 5], r6 = r[stride * 6], r7 = r[stride * 7];
			sq[0] = PackTexels(r0, r1);
			sq[1] = PackTexels(r2, r3);
			sq[2] = PackTexels(r0 >> 16, r1 >> 16);
			sq[3] = PackTexels(r2 >> 16, r3 >> 16);
			sq[4] = PackTexels(r4, r5);
			sq[5] = PackTexels(r6, r7);
			sq[6] = PackTexels(r4 >> 16, r5 >> 16);
			sq[7] = PackTexels(r6 >> 16, r7 >> 16);
			sq_flush(sq);
		}
	}
	sq_unlock();
	// (no floor behind a video: the key colour is a colour like any other)
	if (PaletteChanged || ChipKeyOpen) {
		PaletteChanged = false;
		ChipKeyOpen = false;
		for (int i = 0; i < 256; i++)
			pvr_set_pal_entry(i, paletteArgb[i]);
	}

	const bool fitted = FitRows != ScreenRows || PictureCols != ScreenCols;
	pvr_poly_cxt_t context;
	pvr_poly_cxt_txr(&context, PVR_LIST_PT_POLY, PVR_TXRFMT_PAL8BPP | PVR_TXRFMT_8BPP_PAL(0),
	    ChipTextureWidth, ChipTextureHeight, ChipTexture[target], fitted ? PVR_FILTER_BILINEAR : PVR_FILTER_NEAREST);
	context.gen.culling = PVR_CULLING_NONE;
	pvr_poly_hdr_t header;
	pvr_poly_compile(&header, &context);
	if ((PVR_GET(PVR_FB_CFG_2) & 8) != 0) {
		DitherFound++;
		vid_set_dithering(false);
	}

	// where the doubled frame lies in the 640x480 picture, then fitted like the picture
	const float nudge = fitted ? 0.0f : ChipNudge;
	const float sx = static_cast<float>(PictureCols) / ScreenCols;
	const float sy = static_cast<float>(FitRows) / ScreenRows;
	const float x0 = static_cast<float>(PictureLeft) + static_cast<float>((ScreenCols - width * scale) / 2) * sx - nudge;
	const float x1 = x0 + static_cast<float>(width * scale) * sx;
	const float y0 = static_cast<float>((ScreenRows - FitRows) / 2 + FitShift) + static_cast<float>((ScreenRows - height * scale) / 2) * sy - nudge;
	const float y1 = y0 + static_cast<float>(height * scale) * sy;
	const float u1 = static_cast<float>(width) / ChipTextureWidth;
	const float v1 = static_cast<float>(height) / ChipTextureHeight;

	pvr_scene_begin();
	pvr_dr_init(&Dr);
	pvr_list_begin(PVR_LIST_PT_POLY);
	pvr_prim(&header, sizeof(header));
	pvr_vertex_t vertex {};
	vertex.z = 2.0f;
	vertex.argb = 0xFFFFFFFF;
	vertex.flags = PVR_CMD_VERTEX;
	vertex.x = x0;
	vertex.y = y0;
	vertex.u = 0.0f;
	vertex.v = 0.0f;
	Send(&vertex);
	vertex.x = x1;
	vertex.u = u1;
	Send(&vertex);
	vertex.x = x0;
	vertex.y = y1;
	vertex.u = 0.0f;
	vertex.v = v1;
	Send(&vertex);
	vertex.x = x1;
	vertex.u = u1;
	vertex.flags = PVR_CMD_VERTEX_EOL;
	Send(&vertex);
	pvr_list_finish();
	pvr_scene_finish();
	return true;
}
} // namespace

bool PresentVideoFrame(const uint8_t *pixels, int width, int height, int scale)
{
	if (!ChipOn || DisableChipVideo)
		return false;
	FramesPresented++;
	return ChipPresentVideo(pixels, width, height, scale);
}

/**
 * Flicker filter "Everything" with the chip: the chip's own filter, which mixes each row with
 * its neighbour while the finished picture is written out. It costs nothing and takes in the
 * chip's tiles as well. (Drawing the whole frame through the chip's texture filter instead,
 * as the panel still is, cost a real console 30 -> 23 frames a second: Brian, disc 6.)
 */
bool ChipBlurWanted()
{
	return FlickerFilter == 2 && (FlickerFilterOnVga || (vid_mode->flags & VID_INTERLACE) != 0);
}

void ApplyChipBlur()
{
	if (ChipOn)
		// (the chip's register takes 1024 / factor as a whole number: 1025 is the filter, 1024 is off)
		pvr_set_vertical_scale(ChipBlurWanted() ? 1024.0f / 1025.5f : 1.0f);
}

void ChipDisplayClock(int *refresh, uint64_t *atUs, uint32_t *periodUs, int *lastFrameAt)
{
	const int irq = irq_disable();
	*refresh = ChipRefreshes;
	*atUs = ChipRefreshAtUs;
	*periodUs = ChipRefreshPeriodUs;
	*lastFrameAt = ChipLastFrameAt;
	irq_restore(irq);
}

bool VideoChipRunning()
{
	return ChipOn;
}

bool ChipFloorActive()
{
	return ChipOn && FloorWanted && FloorAtlas != nullptr;
}

void SetChipFloorWanted(bool wanted)
{
	FloorWanted = wanted;
}

bool ChipMarkOn = false;
uint32_t ChipTouched[15];
unsigned ChipWallCounts[4];

bool ChipWallsActive()
{
	return ChipFloorActive() && WallsWanted;
}

void SetChipWholeUpload(bool whole)
{
	ChipWholeEveryFrame = whole;
}

void SetChipCheckTextures(bool check)
{
	ChipCheckTextures = check;
}

void SetChipFewWays(bool few)
{
	WaysUsed = few ? 4 : FloorWays;
	std::memset(FloorVictim, 0, sizeof(FloorVictim));
}

void SetChipFitUnnudged(bool unnudged)
{
	FitUnnudged = unnudged;
}

void SetChipSolidWanted(bool wanted)
{
	SolidWanted = wanted;
}

unsigned ChipSolidCount()
{
	return static_cast<unsigned>(NumSolidQuads);
}

void SetChipWholeFrame(bool whole)
{
	ChipWholeFrame = whole;
}

unsigned ChipFrameSquares()
{
	return static_cast<unsigned>(FrameSquaresDrawn);
}

unsigned ChipFrameSkipWrong()
{
	return FrameSkipWrong;
}

void ChipClearView(uint8_t *pixels, int pitch, int width, int height)
{
	// The texture the last frame went into holds what the game's frame holds now (both rows marked
	// for both textures); a 16x8 piece known to be all key there is all key in the frame still.
	const int last = (ChipTarget + NumChipTextures - 1) % NumChipTextures;
	if (!ChipOn || width != ScreenCols || ChipWholeFrame) {
		for (int y = 0; y < height; y++)
			std::memset(pixels + y * pitch, ChipKeyColour, width);
		return;
	}
	// From here until the frame goes to the chip, everything painted into the view marks its
	// squares (ChipMarkTouched): the copy to the chip then looks only at those.
	ChipMarkedRows = height;
	ChipMarkOn = true;
	for (int group = 0; group * 8 < height; group++) {
		const uint64_t allKey = ChipKeyPieces[last][group];
		const int rowEnd = std::min(group * 8 + 8, height);
		int piece = 0;
		while (piece < ScreenCols / 16) {
			if (((allKey >> piece) & 1) != 0) {
				piece++;
				continue;
			}
			const int from = piece;
			while (piece < ScreenCols / 16 && ((allKey >> piece) & 1) == 0)
				piece++;
			for (int y = group * 8; y < rowEnd; y++)
				std::memset(pixels + y * pitch + from * 16, ChipKeyColour, (piece - from) * 16);
		}
	}
	if (ChipCheckTextures) {
		// (test: the whole view must be key colour now)
		for (int y = 0; y < height; y++) {
			for (int x = 0; x < width; x++)
				FrameSkipWrong += pixels[y * pitch + x] != ChipKeyColour ? 1 : 0;
		}
	}
}

bool ChipRedBack(const uint8_t *table, bool keepCycling)
{
	if (!ChipOn || NumFloorQuads == 0)
		return false;
	RedTable = table;
	RedKeepCycling = keepCycling;
	return true;
}

void SetChipVideoWanted(bool wanted)
{
	DisableChipVideo = !wanted;
}

void ChipCheckStats(unsigned *slotChanged, unsigned *textureChanged, unsigned *ditherFound)
{
	*ditherFound = DitherFound;
	*slotChanged = SlotChanged;
	*textureChanged = TextureChanged;
}

void SetChipWallsWanted(bool wanted)
{
	WallsWanted = wanted;
}

void ChipFloorBegin(int scale, int offsetX, const void *frameSurface)
{
	TileSize = 32 * scale;
	TileOffsetX = offsetX;
	NumDarkBoxes = 0;
	BoxSurface = frameSurface;
	NumFloorQuads = 0;
	NumSeeThroughQuads = 0;
	NumSolidQuads = 0;
	NumSpriteQuads = 0;
	NumBlendedSprites = 0;
	NumGlows = 0;
	NumSmoothQuads = 0;
	NumFloorSolid = 0;
	WallOrder = 0;
	std::memset(BinCount, 0, sizeof(BinCount));
	std::memset(ChipTouched, 0, sizeof(ChipTouched));
	std::memset(ChipWallCounts, 0, sizeof(ChipWallCounts));
	FloorFrame++;
	UpdateFitLut();
}

/**
 * The chip's screen squares (32x32) a piece from x0,y0 to x1,y1 (pixels, the end excluded) is listed
 * in: a pixel more on every side than it covers. The chip puts a piece in every square its outline
 * reaches, an edge that lies on a square's border included, and draws it a quarter of a pixel up and
 * to the left (ChipNudge). Counted as covered alone, a square's list could take more than its room;
 * a real console then drops the last pieces of that square, the game's own frame among them, and the
 * emulator never does: grain while walking and a map with pieces missing, on the console only
 * (Brian, discs 8 and 9).
 */
void BinSpan(int x0, int y0, int x1, int y1, int &col0, int &row0, int &col1, int &row1)
{
	col0 = x0 <= 0 ? 0 : (x0 - 1) >> 5;
	row0 = y0 <= 0 ? 0 : (y0 - 1) >> 5;
	col1 = x1 >= ScreenCols ? BinCols - 1 : x1 >> 5;
	row1 = y1 >= ScreenRows ? BinRows - 1 : y1 >> 5;
}

bool ChipDarkBox(const void *surface, int x, int y, int w, int h, uint8_t colour)
{
	if (surface != BoxSurface || BoxSurface == nullptr)
		return false;
	if (NumDarkBoxes >= MaxDarkBoxes || w <= 0 || h <= 0)
		return true;
	const int top = (ScreenRows - FitRows) / 2 + FitShift;
	const int x0 = PictureLeft + x * PictureCols / ScreenCols;
	const int x1 = PictureLeft + ((x + w) * PictureCols + ScreenCols - 1) / ScreenCols;
	const int y0 = top + y * FitRows / ScreenRows;
	const int y1 = top + ((y + h) * FitRows + ScreenRows - 1) / ScreenRows;
	if (x1 <= 0 || y1 <= 0 || x0 >= ScreenCols || y0 >= ScreenRows)
		return true;
	int col0, row0, col1, row1;
	BinSpan(x0, y0, x1, y1, col0, row0, col1, row1);
	for (int row = row0; row <= row1; row++) {
		for (int col = col0; col <= col1; col++) {
			if (BinCount[1][row][col] >= BinLimitBoxes)
				return true; // no room on the chip's list there: the tiles stay undarkened
		}
	}
	for (int row = row0; row <= row1; row++) {
		for (int col = col0; col <= col1; col++)
			BinCount[1][row][col]++;
	}
	DarkBoxes[NumDarkBoxes++] = { static_cast<int16_t>(x), static_cast<int16_t>(y), static_cast<int16_t>(w), static_cast<int16_t>(h),
		0x80000000U | (paletteArgb[colour] & 0x00FFFFFFU) };
	return true;
}

void ChipFloorReset()
{
	NumDarkBoxes = 0;
	BoxSurface = nullptr;
	NumFloorQuads = 0;
	NumSeeThroughQuads = 0;
	NumSolidQuads = 0;
	NumSpriteQuads = 0;
	NumBlendedSprites = 0;
	std::memset(FloorCache, 0, sizeof(FloorCache));
	std::memset(SlotSrc, 0, sizeof(SlotSrc));
	// (a new level makes new light tables at the same addresses)
	SpriteCacheClear();
	std::memset(TooLarge, 0, sizeof(TooLarge));
	// (the palette entry of the key colour depends on whether there is a floor)
	PaletteChanged = true;
	// (and the light tables at the same address, and other tiles)
	LightRgbStale = true;
	std::memset(ColourUse, 0, sizeof(ColourUse));
}

void ChipFloorForget()
{
	LightRgbStale = true;
	// No slot names a tile any more, but one that a frame still waiting showed keeps its texture
	// as long as ChipFloorSlot keeps any other: emptied at once, the next frames would replace
	// textures the chip has yet to draw.
	static const uint8_t forgotten = 0;
	for (int i = 0; i < FloorSlots; i++) {
		if (SlotSrc[i] != nullptr)
			SlotSrc[i] = FloorCache[i].src = &forgotten;
	}
}

int ChipFloorSlot(const uint8_t *src, const uint8_t *tbl, bool *needsPixels)
{
	*needsPixels = false;
	if (NumFloorQuads >= MaxFloorQuads)
		return -1;
	const auto key = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(src)) * 2654435761U
	    ^ static_cast<uint32_t>(reinterpret_cast<uintptr_t>(tbl)) * 40503U;
	const int set = static_cast<int>((key >> 16) & (FloorSlots - FloorWays));
	int free = -1;
	for (int way = 0; way < WaysUsed; way++) {
		if (SlotSrc[set + way] != src)
			continue;
		FloorSlot &slot = FloorCache[set + way];
		if (slot.tbl == tbl) {
			slot.usedInFrame = FloorFrame;
			return set + way;
		}
	}
	for (int way = 0; way < WaysUsed && free < 0; way++) {
		if (SlotSrc[set + way] == nullptr)
			free = set + way;
	}
	if (free < 0) {
		// Replace one that neither this frame nor the two before it show. The chip draws a
		// frame after the game has gone on to the next ones (on a console it takes longer than
		// one refresh): a texture replaced under a frame still waiting showed as squares and
		// wedges of the wrong tile for one frame, all over the view while walking (disc 7).
		uint8_t &victim = FloorVictim[set / FloorWays];
		for (int tries = 0; tries < WaysUsed && free < 0; tries++) {
			const int candidate = set + victim;
			victim = static_cast<uint8_t>((victim + 1) % WaysUsed);
			if (FloorCache[candidate].usedInFrame + FramesKept < FloorFrame)
				free = candidate;
		}
		if (free < 0) {
			FloorRefused++;
			return -1;
		}
	}
	FloorCache[free] = { src, tbl, FloorFrame };
	SlotSrc[free] = src;
	*needsPixels = true;
	return free;
}

void ChipFloorStore(int slot, const uint8_t *pixels, int pitch)
{
	bool solid = true;
	for (int y = 0; y < 32; y++) {
		const uint8_t *row = pixels + y * pitch;
		const uint16_t *to = &TileTwiddle[y * 32];
		for (int x = 0; x < 32; x++) {
			TileScratch[to[x]] = row[x];
			solid = solid && row[x] != ChipKeyColour;
			ColourUse[row[x]]++;
		}
	}
	TilesCounted++;
	FloorCache[slot].solid = solid;
	// A 32x32 square on a 32-pixel grid is one run of 1024 bytes in the chip's pixel order.
	const uint32_t block = SpreadBits[slot >> 5] | (SpreadBits[slot & 31] << 1);
	sq_cpy(static_cast<uint8_t *>(FloorAtlas) + block * 1024, TileScratch, 1024);
	SlotHash[slot] = HashTexels(reinterpret_cast<const uint32_t *>(TileScratch));
	FloorUploads++;
}

namespace {
bool AddTileQuad(int slot, int x, int y, unsigned order, bool seeThrough, int light, const uint8_t *corners = nullptr, int shade = -1)
{
	// (between two levels only with smooth lighting; from level 15 on it is black)
	const auto quarters = static_cast<uint8_t>(shade >= 0 && SmoothWanted && !SmoothWallsOff && LightTablesNow != nullptr ? std::min(shade, 60) : light * 4);
	if (NumFloorQuads >= MaxFloorQuads)
		return false;
	// (Zoom: where the enlarged view shows it)
	if (TileSize != 32) {
		x = TileOffsetX + x * (TileSize / 32);
		y *= TileSize / 32;
	}
	if (x <= -TileSize || y <= -TileSize || x >= ScreenCols || y >= ScreenRows)
		return true; // out of the view: nothing to draw
	// the screen squares it touches, as SubmitFloor will place it (tables made in ChipFloorBegin)
	const int x0 = Lut.binX0[x + LutFrom];
	const int x1 = Lut.binX1[x + TileSize + LutFrom];
	const int y0 = Lut.binY0[y + LutFrom];
	const int y1 = Lut.binY1[y + TileSize + LutFrom];
	if (ChipCheckTextures) {
		// (test: the tables give what the sums give)
		const int top = (ScreenRows - FitRows) / 2 + FitShift;
		FrameSkipWrong += x0 != PictureLeft + x * PictureCols / ScreenCols ? 1 : 0;
		FrameSkipWrong += x1 != PictureLeft + ((x + TileSize) * PictureCols + ScreenCols - 1) / ScreenCols ? 1 : 0;
		FrameSkipWrong += y0 != top + y * FitRows / ScreenRows ? 1 : 0;
		FrameSkipWrong += y1 != top + ((y + TileSize) * FitRows + ScreenRows - 1) / ScreenRows ? 1 : 0;
	}
	if (x1 <= 0 || y1 <= 0 || x0 >= ScreenCols || y0 >= ScreenRows)
		return true; // off the screen: nothing to draw
	int col0, row0, col1, row1;
	BinSpan(x0, y0, x1, y1, col0, row0, col1, row1);
	const auto roomIn = [&](uint8_t (*count)[BinCols], int limit) {
		for (int row = row0; row <= row1; row++) {
			for (int col = col0; col <= col1; col++) {
				if (count[row][col] >= limit)
					return false;
			}
		}
		return true;
	};
	// a piece with no key colour goes on the solid list while its squares there have room
	if (!seeThrough && SolidWanted && FloorCache[slot].solid && roomIn(BinCount[2], BinLimitSolid)) {
		for (int row = row0; row <= row1; row++) {
			for (int col = col0; col <= col1; col++)
				BinCount[2][row][col]++;
		}
		NumSolidQuads++;
		if (ChipTestRun) {
			QuadHeldSrc[NumFloorQuads] = FloorCache[slot].src;
			QuadHeldTbl[NumFloorQuads] = FloorCache[slot].tbl;
		}
		FloorQuads[NumFloorQuads++] = { static_cast<int16_t>(x), static_cast<int16_t>(y), static_cast<uint16_t>(slot | SolidFlag), static_cast<uint16_t>(order), static_cast<uint8_t>(light), { NoCorners, NoCorners, NoCorners, NoCorners }, quarters };
		return true;
	}
	uint8_t (*const count)[BinCols] = BinCount[seeThrough ? 1 : 0];
	const int limit = seeThrough ? BinLimitSeeThrough : BinLimit;
	for (int row = row0; row <= row1; row++) {
		for (int col = col0; col <= col1; col++) {
			if (count[row][col] >= limit) {
				BinRefused++;
				return false;
			}
		}
	}
	for (int row = row0; row <= row1; row++) {
		for (int col = col0; col <= col1; col++)
			count[row][col]++;
	}
	if (seeThrough) {
		slot |= SeeThroughFlag;
		NumSeeThroughQuads++;
	}
	if (ChipTestRun) {
		QuadHeldSrc[NumFloorQuads] = FloorCache[slot & SlotMask].src;
		QuadHeldTbl[NumFloorQuads] = FloorCache[slot & SlotMask].tbl;
	}
	FloorQuad &added = FloorQuads[NumFloorQuads++];
	added = { static_cast<int16_t>(x), static_cast<int16_t>(y), static_cast<uint16_t>(slot), static_cast<uint16_t>(order), static_cast<uint8_t>(light), { NoCorners, NoCorners, NoCorners, NoCorners }, quarters };
	// (all four corners alike: the same as one level for the whole piece, which costs the chip less)
	if (corners != nullptr && !seeThrough && NumSmoothQuads < MaxSmoothQuads
	    && (corners[0] != corners[1] || corners[0] != corners[2] || corners[0] != corners[3])) {
		std::memcpy(added.corners, corners, 4);
		NumSmoothQuads++;
	}
	return true;
}
} // namespace

void ChipSetLighting(const uint8_t *tables)
{
	LightTablesNow = ChipOn ? tables : nullptr;
	if (LightTablesNow != nullptr)
		UpdateLightRgb();
}

int ChipLightLevel(const uint8_t *table)
{
	if (LightTablesNow == nullptr || table < LightTablesNow || table >= LightTablesNow + 16 * 256)
		return -1;
	const auto offset = static_cast<size_t>(table - LightTablesNow);
	return (offset & 255) == 0 ? static_cast<int>(offset >> 8) : -1;
}

bool ChipFloorAdd(int slot, int x, int y, int light, const uint8_t *corners)
{
	return AddTileQuad(slot, x, y, 0, false, light, SmoothWanted && LightTablesNow != nullptr ? corners : nullptr);
}

bool ChipFloorSolidWanted()
{
	return FloorSolidWanted;
}

void SetChipFloorSolidWanted(bool wanted)
{
	FloorSolidWanted = wanted;
}

bool ChipFloorSolidAdd(int slot, int x, int y, bool right, int light, const uint8_t *corners)
{
	if (NumFloorQuads >= MaxFloorQuads)
		return false;
	if (TileSize != 32) {
		x = TileOffsetX + x * (TileSize / 32);
		y *= TileSize / 32;
	}
	if (x <= -TileSize || y <= -TileSize || x >= ScreenCols || y >= ScreenRows)
		return true;
	const int x0 = Lut.binX0[x + LutFrom];
	const int x1 = Lut.binX1[x + TileSize + LutFrom];
	const int y0 = Lut.binY0[y + LutFrom];
	const int y1 = Lut.binY1[y + TileSize + LutFrom];
	if (x1 <= 0 || y1 <= 0 || x0 >= ScreenCols || y0 >= ScreenRows)
		return true;
	int col0, row0, col1, row1;
	BinSpan(x0, y0, x1, y1, col0, row0, col1, row1);
	for (int row = row0; row <= row1; row++) {
		for (int col = col0; col <= col1; col++) {
			if (BinCount[2][row][col] >= BinLimitSolid)
				return false;
		}
	}
	for (int row = row0; row <= row1; row++) {
		for (int col = col0; col <= col1; col++)
			BinCount[2][row][col]++;
	}
	if (ChipTestRun) {
		QuadHeldSrc[NumFloorQuads] = FloorCache[slot].src;
		QuadHeldTbl[NumFloorQuads] = FloorCache[slot].tbl;
	}
	FloorQuad &added = FloorQuads[NumFloorQuads++];
	added = { static_cast<int16_t>(x), static_cast<int16_t>(y), static_cast<uint16_t>(slot | SolidFlag | (right ? RightTriangleFlag : 0)), 0, static_cast<uint8_t>(light), { NoCorners, NoCorners, NoCorners, NoCorners }, static_cast<uint8_t>(light * 4) };
	if (corners != nullptr && SmoothWanted && LightTablesNow != nullptr)
		std::memcpy(added.corners, corners, 4);
	NumFloorSolid++;
	return true;
}

bool ChipSmoothLight()
{
	return SmoothWanted && LightTablesNow != nullptr;
}

void SetChipSmoothLight(bool wanted)
{
	SmoothWanted = wanted;
}

void SetChipSmoothWalls(bool wanted)
{
	SmoothWallsOff = !wanted;
}

bool ChipWallAdd(int slot, int x, int y, bool seeThrough, int light, int shade)
{
	if (!AddTileQuad(slot, x, y, WallOrder + 1, seeThrough, light, nullptr, shade))
		return false;
	WallOrder++;
	return true;
}

bool ChipSpritesNow = false;
bool TestOutlineAll = false;
bool ChipSpriteStampKey = false;
const uint8_t *ChipSpriteFirstTable = nullptr;
const uint8_t *ChipSpriteSecondTable = nullptr;

bool ChipSprite(int outX, int outY, int outW, int outH, int x, int y, const uint8_t *pixelData, size_t pixelDataSize, unsigned width, unsigned height, const uint8_t *trn, bool blended)
{
	if (!ChipOn || !SpritesWanted || SpriteAtlas == nullptr || NumFloorQuads == 0)
		return false;
	// nothing of it in the view (as the processor would find)
	if (y < 0 || y + 1 >= outH + static_cast<int>(height) || x + static_cast<int>(width) <= 0 || x >= outW)
		return true;
	if (NumSpriteQuads >= MaxSpriteQuads) {
		SpritesRefused++;
		SpritesRefusedWhy[0]++;
		return false;
	}
	// its picture kept in a cell, or the box round its drawn pixels (a monster's 128x128 frames draw
	// in much less: the box is what goes in a cell)
	// Lit by the chip: a light table (alone, or after the monster type's own) is left out of the
	// picture, and the chip darkens it by its level instead.
	int light = 0;
	const uint8_t *second = ChipSpriteSecondTable;
	if (LightTablesNow != nullptr) {
		const int level = ChipLightLevel(ChipSpriteFirstTable != nullptr ? second : trn);
		if (level >= 0) {
			light = level;
			if (ChipSpriteFirstTable != nullptr) {
				trn = ChipSpriteFirstTable;
				second = nullptr;
			} else {
				trn = nullptr;
			}
		}
	}
	const uint8_t *const keyTrn = ChipSpriteFirstTable != nullptr ? ChipSpriteFirstTable : trn;
	const auto findCell = [&](uint8_t part) {
		for (int k = SpriteBucket[SpriteBucketOf(pixelData, keyTrn)]; k >= 0; k = SpriteNext[k]) {
			const SpriteCellEntry &entry = SpriteCache[k];
			if (entry.pixels == pixelData && entry.trn == keyTrn && entry.second == second && entry.width == width && entry.height == height && entry.part == part)
				return k;
		}
		return -1;
	};
	// A picture taller than a cell (Hellfire's crypt arches draw 138 rows) goes as two pieces, its
	// top and its bottom half: left to the processor, a see-through arch was drawn solid (it has
	// only the key colour to blend with where the chip draws the floor).
	struct Part {
		unsigned boxY;
		unsigned boxH;
		int cell;
		int frameY;
		int frameH;
		int row0;
		int row1;
	};
	Part parts[2];
	int numParts = 1;
	unsigned boxX, boxY, boxW, boxH;
	parts[0].cell = findCell(0);
	parts[1].cell = -1;
	if (parts[0].cell < 0) {
		const int topCell = findCell(1);
		const int bottomCell = topCell >= 0 ? findCell(2) : -1;
		if (bottomCell >= 0) {
			parts[0].cell = topCell;
			parts[1].cell = bottomCell;
			numParts = 2;
		}
	}
	if (parts[0].cell >= 0) {
		const SpriteCellEntry &first = SpriteCache[parts[0].cell];
		boxX = first.boxX;
		boxY = first.boxY;
		boxW = first.boxW;
		boxH = numParts == 2 ? first.boxH + SpriteCache[parts[1].cell].boxH : first.boxH;
	} else {
		const unsigned seen = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pixelData)) * 2654435761U) >> 26;
		if (TooLarge[seen] == pixelData) {
			SpritesRefused++;
			SpritesRefusedWhy[0]++;
			return false;
		}
		if (!SpriteBox(pixelData, pixelDataSize, width, height, boxX, boxY, boxW, boxH))
			return true; // draws no pixels
		if (boxW > SpriteMax || boxH > SpriteMax * 2) {
			TooLarge[seen] = pixelData;
			SpritesRefused++;
			SpritesRefusedWhy[0]++;
			return false;
		}
		numParts = boxH > SpriteMax ? 2 : 1;
		// (one part may be kept still)
		if (numParts == 2) {
			parts[0].cell = findCell(1);
			parts[1].cell = findCell(2);
		}
	}
	if (numParts == 2) {
		parts[0].boxY = boxY;
		parts[0].boxH = boxH / 2;
		parts[1].boxY = boxY + boxH / 2;
		parts[1].boxH = boxH - boxH / 2;
	} else {
		parts[0].boxY = boxY;
		parts[0].boxH = boxH;
	}
	if (NumSpriteQuads + numParts > MaxSpriteQuads) {
		SpritesRefused++;
		SpritesRefusedWhy[0]++;
		return false;
	}
	const int left = outX + x + static_cast<int>(boxX);
	const int topRow = outY + y - static_cast<int>(height) + 1 + static_cast<int>(boxY);
	// The frame lies in front of all the chip draws: where the processor painted into it already
	// (an outline, a wall piece in full darkness, a sprite left to it), what it painted would show
	// in front of this sprite. The caller then fills the sprite's shape in the frame with the key
	// colour (ChipSpriteStampKey), as a wall piece does: the chip's sprite shows there. Turned
	// away instead, as before, a fight left 6-8 sprites a frame to the processor, each one turning
	// away more (the marks are 32x32 squares). A half see-through sprite shows what lies behind
	// it: that is still turned away.
	const bool stamp = ChipIsTouched(left, topRow, left + static_cast<int>(boxW) - 1, topRow + static_cast<int>(boxH) - 1);
	if (stamp && blended) {
		SpritesRefused++;
		SpritesRefusedWhy[1]++;
		return false;
	}
	// where it goes on the frame (Zoom: the view drawn at half size is enlarged, as the tiles are)
	const int scale = TileSize / 32;
	const int frameX = TileOffsetX + left * scale;
	const int frameW = static_cast<int>(boxW) * scale;
	// the chip's screen squares it touches, as SubmitSprites will place it
	const int top = (ScreenRows - FitRows) / 2 + FitShift;
	const int x0 = PictureLeft + frameX * PictureCols / ScreenCols;
	const int x1 = PictureLeft + ((frameX + frameW) * PictureCols + ScreenCols - 1) / ScreenCols;
	const int wholeY0 = top + topRow * scale * FitRows / ScreenRows;
	const int wholeY1 = top + ((topRow + static_cast<int>(boxH)) * scale * FitRows + ScreenRows - 1) / ScreenRows;
	if (x1 <= 0 || wholeY1 <= 0 || x0 >= ScreenCols || wholeY0 >= ScreenRows)
		return true;
	uint8_t (*const count)[BinCols] = BinCount[blended ? 1 : 0];
	const int limit = blended ? BinLimitSeeThrough : BinLimit;
	int col0 = 0;
	int col1 = 0;
	for (int i = 0; i < numParts; i++) {
		Part &part = parts[i];
		part.frameY = (topRow + static_cast<int>(part.boxY - boxY)) * scale;
		part.frameH = static_cast<int>(part.boxH) * scale;
		const int y0 = top + part.frameY * FitRows / ScreenRows;
		const int y1 = top + ((part.frameY + part.frameH) * FitRows + ScreenRows - 1) / ScreenRows;
		BinSpan(x0, y0, x1, y1, col0, part.row0, col1, part.row1);
		// (the two parts can share a row of squares: each must have room for both)
		for (int row = part.row0; row <= part.row1; row++) {
			for (int col = col0; col <= col1; col++) {
				if (count[row][col] + numParts > limit) {
					SpritesRefused++;
					SpritesRefusedWhy[2]++;
					return false;
				}
			}
		}
	}
	// a picture not kept: made where no frame still waiting shows anything
	for (int i = 0; i < numParts; i++) {
		Part &part = parts[i];
		if (part.cell >= 0)
			continue;
		const int span = boxW <= SpriteMaxSmall && part.boxH <= SpriteMaxSmall ? 1 : (boxW <= SpriteMaxSmall ? 2 : 4);
		part.cell = SpriteRoom(span);
		if (part.cell < 0) {
			SpritesRefused++;
			SpritesRefusedWhy[3]++;
			return false;
		}
		const int cell = part.cell;
		DecodeSprite(pixelData, pixelDataSize, width, height, trn, boxX, part.boxY, part.boxH, span);
		NoteSpriteColours(cell, span);
		const int cellX = (cell >> 2) % (SpriteAtlasSize / SpriteCell);
		const int cellY = (cell >> 2) / (SpriteAtlasSize / SpriteCell);
		const uint32_t base = ((SpreadBits[cellY] | (SpreadBits[cellX] << 1)) << 14) + static_cast<uint32_t>(cell & 3) * SpriteQuarter * SpriteQuarter;
		sq_cpy(static_cast<uint8_t *>(SpriteAtlas) + base, SpriteScratch, static_cast<size_t>(span) * SpriteQuarter * SpriteQuarter);
		SpriteCache[cell] = { pixelData, keyTrn, second, static_cast<uint16_t>(width), static_cast<uint16_t>(height), FloorFrame,
			static_cast<uint16_t>(boxX), static_cast<uint16_t>(part.boxY), static_cast<uint16_t>(boxW), static_cast<uint16_t>(part.boxH), static_cast<uint8_t>(span),
			static_cast<uint8_t>(numParts == 2 ? i + 1 : 0) };
		for (int q = cell; q < cell + span; q++)
			QuarterOwner[q] = static_cast<int16_t>(cell);
		const unsigned bucket = SpriteBucketOf(pixelData, keyTrn);
		SpriteNext[cell] = SpriteBucket[bucket];
		SpriteBucket[bucket] = static_cast<int16_t>(cell);
		SpritesMade++;
		if (numParts == 2 && ChipTestRun)
			std::printf("SPRITE in two: %ux%u, %s part %u rows%s\n", boxW, boxH, i == 0 ? "top" : "bottom", part.boxH, blended ? ", see-through" : "");
	}
	ChipSpriteStampKey = stamp;
	SpritesStamped += stamp ? 1 : 0;
	WallOrder++;
	for (int i = 0; i < numParts; i++) {
		const Part &part = parts[i];
		SpriteCache[part.cell].usedInFrame = FloorFrame;
		for (int row = part.row0; row <= part.row1; row++) {
			for (int col = col0; col <= col1; col++)
				count[row][col]++;
		}
		NumBlendedSprites += blended ? 1 : 0;
		SpriteQuads[NumSpriteQuads++] = { static_cast<int16_t>(frameX), static_cast<int16_t>(part.frameY), static_cast<int16_t>(frameW), static_cast<int16_t>(part.frameH),
			static_cast<uint8_t>(boxW), static_cast<uint8_t>(part.boxH), static_cast<uint8_t>(part.cell), blended, static_cast<uint16_t>(WallOrder), static_cast<uint8_t>(light) };
	}
	return true;
}

bool ChipGlow(int x, int y, int radius, uint32_t rgb, int strength)
{
	if (!ChipOn || GlowTexture == nullptr || NumFloorQuads == 0 || radius <= 0)
		return false;
	// one of the same colour close by already: that one stands for both
	for (int i = 0; i < NumGlows; i++) {
		const Glow &other = Glows[i];
		const int dx = (other.x + other.w / 2) - (TileOffsetX + x * (TileSize / 32));
		const int dy = (other.y + other.h / 2) - y * (TileSize / 32);
		if ((other.argb & 0x00FFFFFF) == (rgb & 0x00FFFFFF) && std::abs(dx) < other.w / 3 && std::abs(dy) < other.h / 3)
			return true;
	}
	if (NumGlows >= MaxGlows)
		return false;
	// an ellipse on the floor, twice as wide as it is tall (Zoom: twice the size, as the tiles)
	const int scale = TileSize / 32;
	const int w = radius * 2 * scale;
	const int h = radius * scale;
	const int frameX = TileOffsetX + x * scale - w / 2;
	const int frameY = y * scale - h / 2;
	const int top = (ScreenRows - FitRows) / 2 + FitShift;
	const int x0 = PictureLeft + frameX * PictureCols / ScreenCols;
	const int x1 = PictureLeft + ((frameX + w) * PictureCols + ScreenCols - 1) / ScreenCols;
	const int y0 = top + frameY * FitRows / ScreenRows;
	const int y1 = top + ((frameY + h) * FitRows + ScreenRows - 1) / ScreenRows;
	if (x1 <= 0 || y1 <= 0 || x0 >= ScreenCols || y0 >= ScreenRows)
		return true;
	int col0, row0, col1, row1;
	BinSpan(x0, y0, x1, y1, col0, row0, col1, row1);
	for (int row = row0; row <= row1; row++) {
		for (int col = col0; col <= col1; col++) {
			if (BinCount[1][row][col] >= BinLimitSeeThrough)
				return false;
		}
	}
	for (int row = row0; row <= row1; row++) {
		for (int col = col0; col <= col1; col++)
			BinCount[1][row][col]++;
	}
	Glows[NumGlows++] = { static_cast<int16_t>(frameX), static_cast<int16_t>(frameY), static_cast<int16_t>(w), static_cast<int16_t>(h),
		(static_cast<uint32_t>(std::clamp(strength, 0, 255)) << 24) | (rgb & 0x00FFFFFF), static_cast<uint16_t>(WallOrder) };
	return true;
}

void SetChipSpritesWanted(bool wanted)
{
	SpritesWanted = wanted;
}

bool ChipSpritesWanted()
{
	return SpritesWanted && SpriteAtlas != nullptr;
}

void ChipSpriteStats(unsigned *shown, unsigned *made, unsigned *refused, unsigned why[5])
{
	*shown = static_cast<unsigned>(NumSpriteQuads);
	*made = SpritesMade;
	*refused = SpritesRefused;
	for (int i = 0; i < 4; i++) {
		why[i] = SpritesRefusedWhy[i];
		SpritesRefusedWhy[i] = 0;
	}
	why[4] = SpritesStamped;
	SpritesStamped = 0;
	SpritesMade = 0;
	SpritesRefused = 0;
}

void ChipWallStats(unsigned *walls, unsigned *binRefused)
{
	*walls = WallOrder;
	*binRefused = BinRefused;
	BinRefused = 0;
}

void SetChipTestRun()
{
	ChipTestRun = true;
}

bool ChipViewMarking()
{
	return ChipMarkedRows != 0;
}

void ChipUploadStats(unsigned *copied, unsigned *skipped, unsigned *unlooked, unsigned *missed)
{
	*copied = ChipPiecesCopied;
	*skipped = ChipPiecesSkipped;
	*unlooked = ChipPiecesUnlooked;
	*missed = MarkMissed;
	ChipPiecesCopied = 0;
	ChipPiecesSkipped = 0;
	ChipPiecesUnlooked = 0;
}

unsigned ChipUnchangedTaken()
{
	const unsigned unchanged = ChipPiecesUnchanged;
	ChipPiecesUnchanged = 0;
	return unchanged;
}

void ChipFloorStats(unsigned *quads, unsigned *uploads, unsigned *refused)
{
	*quads = static_cast<unsigned>(NumFloorQuads);
	*uploads = FloorUploads;
	*refused = FloorRefused;
	FloorUploads = 0;
	FloorRefused = 0;
}

unsigned CountKeyPixels(const SDL_Surface *src)
{
	unsigned count = 0;
	if (src == nullptr || src->pixels == nullptr)
		return 0;
	const auto *pixels = static_cast<const uint8_t *>(src->pixels);
	for (int i = 0; i < src->pitch * src->h; i++)
		count += pixels[i] == ChipKeyColour ? 1 : 0;
	return count;
}

unsigned ChipListRoomSinceStart(unsigned *lost)
{
	*lost = ChipRoomLostAll;
	return ChipSpareBlocksMost;
}

unsigned ChipListRoom(unsigned *lost)
{
	*lost = ChipRoomLost;
	ChipRoomLost = 0;
	const unsigned blocks = ChipSpareBlocks;
	ChipSpareBlocks = 0;
	return blocks;
}

bool StartVideoChip()
{
	if (ChipOn)
		return true;
	if (GetVramHeapStats().used != 0) {
		printf("VIDEO CHIP not started: the video-memory heap is already in use\n");
		InitStreamBuffers();
		return false;
	}
	pvr_init_params_t params {};
	// tile and wall pieces with no key colour in them
	params.opb_sizes[PVR_LIST_OP_POLY] = PVR_BINSIZE_16;
	params.opb_sizes[PVR_LIST_PT_POLY] = PVR_BINSIZE_32;
	// see-through wall pieces, blended in the order they are handed over
	params.opb_sizes[PVR_LIST_TR_POLY] = PVR_BINSIZE_16;
	params.autosort_disabled = 1;
	// Room for a square's list to go on past its own (the counts in AddTileQuad keep to it, but
	// the console dropped whole squares of a dungeon's walls for a few frames at a time: Brian's
	// video, disc 12; the emulator has no such limit). 150 KB, out of the heap below.
	params.opb_overflow_count = 1;
	// (64 bytes a tile, MaxFloorQuads of them; every KB here is 2 KB less texture memory)
	params.vertex_buf_size = 128 * 1024;
	if (pvr_init(&params) < 0) {
		printf("VIDEO CHIP not started: pvr_init failed\n");
		InitStreamBuffers();
		return false;
	}
	// (KOS leaves these unwatched: counted for the meter. The last three, the chip refusing what
	// it was sent, only a console ever raises; they count as out of room too. A plain count: the
	// handler calls nothing and is set once.)
	for (const uint16_t event : { ASIC_EVT_PVR_OPB_OUTOFMEM, ASIC_EVT_PVR_ISP_OUTOFMEM, ASIC_EVT_PVR_PARAM_OUTOFMEM,
	         ASIC_EVT_PVR_STRIP_HALT, ASIC_EVT_PVR_TA_INPUT_ERR, ASIC_EVT_PVR_TA_INPUT_OVERFLOW }) {
		asic_evt_set_handler(event, ChipOutOfRoom, nullptr);
		asic_evt_enable(event, ASIC_IRQ_DEFAULT);
	}
	// (on a television cable KOS turns on a blur over the whole picture: not wanted)
	pvr_set_vertical_scale(1.0f);
	vid_set_dithering(false);
	pvr_set_bg_color(0.0f, 0.0f, 0.0f);
	pvr_set_pal_format(PVR_PAL_ARGB8888);
	for (pvr_ptr_t &texture : ChipTexture) {
		texture = pvr_mem_malloc(ChipTextureBytes);
		if (texture != nullptr)
			sq_set(texture, 0, ChipTextureBytes);
	}
	// The heap for sounds and animations: as large as without the chip, out of the chip's
	// texture memory, read through the cached address range as before.
	// (half a megabyte less than without the chip, for the tiles' texture; the game's own
	// cache of lit tiles in main memory is that much and more smaller in return, lighting.cpp)
	// (and a megabyte less again for the sprites' texture: the sound effects that kept it full
	// went to the sound chip's own memory, dc_aica_voices.cpp)
	// (and 192 KB less for the squares' spare list room, opb_overflow_count above)
	constexpr size_t HeapBytes = 0x780000 - 0x260000 - 0x80000 - SpriteAtlasSize * SpriteAtlasSize - 0x30000;
	bool heapMoved = false;
	if (!DisableVramHeap) {
		if (void *heap = pvr_mem_malloc(HeapBytes); heap != nullptr)
			heapMoved = SetVramHeapRange((reinterpret_cast<uintptr_t>(heap) & 0x00FFFFFF) | 0x84000000, HeapBytes);
		if (!heapMoved)
			DisableVramHeap = true; // its old place now belongs to the chip
	}
	for (int i = 0; i < 128; i++) {
		uint32_t spread = 0;
		for (int bit = 0; bit < 7; bit++)
			spread |= ((static_cast<uint32_t>(i) >> bit) & 1U) << (2 * bit);
		SpreadBits[i] = spread;
	}
	if (!FlipHandlerInstalled) {
		FlipHandlerInstalled = true;
		vblank_handler_add(VblankFlip, nullptr);
	}
	// The floor's lit tiles, if there is room left for them.
	FloorAtlas = pvr_mem_malloc(FloorAtlasWidth * FloorAtlasHeight);
	if (FloorAtlas != nullptr) {
		sq_set(FloorAtlas, ChipKeyColour, FloorAtlasWidth * FloorAtlasHeight);
		pvr_sprite_cxt_t floorContext;
		pvr_sprite_cxt_txr(&floorContext, PVR_LIST_PT_POLY, PVR_TXRFMT_PAL8BPP | PVR_TXRFMT_8BPP_PAL(0),
		    FloorAtlasWidth, FloorAtlasHeight, FloorAtlas, PVR_FILTER_NEAREST);
		floorContext.gen.culling = PVR_CULLING_NONE;
		pvr_sprite_compile(&FloorHeader, &floorContext);
		pvr_sprite_cxt_txr(&floorContext, PVR_LIST_OP_POLY, PVR_TXRFMT_PAL8BPP | PVR_TXRFMT_8BPP_PAL(0),
		    FloorAtlasWidth, FloorAtlasHeight, FloorAtlas, PVR_FILTER_NEAREST);
		floorContext.gen.culling = PVR_CULLING_NONE;
		pvr_sprite_compile(&SolidHeader, &floorContext);
		{
			// (the same tiles as polygons, shaded between their corners: smooth lighting)
			pvr_poly_cxt_t polyContext;
			pvr_poly_cxt_txr(&polyContext, PVR_LIST_PT_POLY, PVR_TXRFMT_PAL8BPP | PVR_TXRFMT_8BPP_PAL(0),
			    FloorAtlasWidth, FloorAtlasHeight, FloorAtlas, PVR_FILTER_NEAREST);
			polyContext.gen.culling = PVR_CULLING_NONE;
			polyContext.gen.shading = PVR_SHADE_GOURAUD;
			pvr_poly_compile(&FloorPolyHeader, &polyContext);
			// (and the floor's triangles on the solid list, SubmitFloorSolid)
			pvr_poly_cxt_txr(&polyContext, PVR_LIST_OP_POLY, PVR_TXRFMT_PAL8BPP | PVR_TXRFMT_8BPP_PAL(0),
			    FloorAtlasWidth, FloorAtlasHeight, FloorAtlas, PVR_FILTER_NEAREST);
			polyContext.gen.culling = PVR_CULLING_NONE;
			polyContext.gen.shading = PVR_SHADE_GOURAUD;
			pvr_poly_compile(&FloorSolidHeader, &polyContext);
		}
		// the same tiles at half strength over what the chip has drawn so far
		pvr_sprite_cxt_txr(&floorContext, PVR_LIST_TR_POLY, PVR_TXRFMT_PAL8BPP | PVR_TXRFMT_8BPP_PAL(0),
		    FloorAtlasWidth, FloorAtlasHeight, FloorAtlas, PVR_FILTER_NEAREST);
		floorContext.gen.culling = PVR_CULLING_NONE;
		floorContext.gen.alpha = PVR_ALPHA_ENABLE;
		floorContext.txr.alpha = PVR_TXRALPHA_ENABLE;
		floorContext.txr.env = PVR_TXRENV_MODULATEALPHA;
		floorContext.blend.src = PVR_BLEND_SRCALPHA;
		floorContext.blend.dst = PVR_BLEND_INVSRCALPHA;
		pvr_sprite_compile(&SeeThroughHeader, &floorContext);
		SeeThroughHeader.argb = 0x80FFFFFF;
		// (the same, reading the second palette: pause and death)
		FloorHeaderRed = FloorHeader;
		SolidHeaderRed = SolidHeader;
		SeeThroughHeaderRed = SeeThroughHeader;
		FloorHeaderRed.mode3 |= PVR_TXRFMT_8BPP_PAL(1);
		SolidHeaderRed.mode3 |= PVR_TXRFMT_8BPP_PAL(1);
		SeeThroughHeaderRed.mode3 |= PVR_TXRFMT_8BPP_PAL(1);
		pvr_poly_cxt_t boxContext;
		pvr_poly_cxt_col(&boxContext, PVR_LIST_TR_POLY);
		boxContext.gen.culling = PVR_CULLING_NONE;
		pvr_poly_compile(&DarkBoxHeader, &boxContext);
		for (int y = 0; y < 32; y++) {
			for (int x = 0; x < 32; x++)
				TileTwiddle[y * 32 + x] = static_cast<uint16_t>(SpreadBits[y] | (SpreadBits[x] << 1));
		}
		// The sprites' pictures, if there is room for them too.
		SpriteAtlas = pvr_mem_malloc(SpriteAtlasSize * SpriteAtlasSize);
		SpriteCacheClear();
		if (SpriteAtlas != nullptr) {
			sq_set(SpriteAtlas, ChipKeyColour, SpriteAtlasSize * SpriteAtlasSize);
			pvr_poly_cxt_t spriteContext;
			pvr_poly_cxt_txr(&spriteContext, PVR_LIST_PT_POLY, PVR_TXRFMT_PAL8BPP | PVR_TXRFMT_8BPP_PAL(0),
			    SpriteAtlasSize, SpriteAtlasSize, SpriteAtlas, PVR_FILTER_NEAREST);
			spriteContext.gen.culling = PVR_CULLING_NONE;
			pvr_poly_compile(&SpriteHeader, &spriteContext);
			SpriteHeaderRed = SpriteHeader;
			SpriteHeaderRed.mode3 |= PVR_TXRFMT_8BPP_PAL(1);
			pvr_poly_cxt_txr(&spriteContext, PVR_LIST_TR_POLY, PVR_TXRFMT_PAL8BPP | PVR_TXRFMT_8BPP_PAL(0),
			    SpriteAtlasSize, SpriteAtlasSize, SpriteAtlas, PVR_FILTER_NEAREST);
			spriteContext.gen.culling = PVR_CULLING_NONE;
			spriteContext.gen.alpha = PVR_ALPHA_ENABLE;
			spriteContext.txr.alpha = PVR_TXRALPHA_ENABLE;
			spriteContext.txr.env = PVR_TXRENV_MODULATEALPHA;
			spriteContext.blend.src = PVR_BLEND_SRCALPHA;
			spriteContext.blend.dst = PVR_BLEND_INVSRCALPHA;
			pvr_poly_compile(&SpriteHeaderBlend, &spriteContext);
			SpriteHeaderBlendRed = SpriteHeaderBlend;
			SpriteHeaderBlendRed.mode3 |= PVR_TXRFMT_8BPP_PAL(1);
		}
	}
	// The spell light's pool: white, fading from the middle to nothing at the edge (8 KB).
	GlowTexture = FloorAtlas != nullptr ? pvr_mem_malloc(64 * 64 * 2) : nullptr;
	if (GlowTexture != nullptr) {
		static uint16_t glow[64 * 64];
		for (int y = 0; y < 64; y++) {
			for (int x = 0; x < 64; x++) {
				const float dx = (static_cast<float>(x) + 0.5f - 32.0f) / 32.0f;
				const float dy = (static_cast<float>(y) + 0.5f - 32.0f) / 32.0f;
				const float fade = std::max(0.0f, 1.0f - std::sqrt(dx * dx + dy * dy));
				const auto alpha = static_cast<uint16_t>(fade * fade * 15.0f + 0.5f);
				// (in the chip's own pixel order, as every other texture here)
				glow[SpreadBits[y] | (SpreadBits[x] << 1)] = static_cast<uint16_t>((alpha << 12) | 0x0FFF);
			}
		}
		pvr_txr_load(glow, GlowTexture, sizeof(glow));
		pvr_poly_cxt_t glowContext;
		pvr_poly_cxt_txr(&glowContext, PVR_LIST_TR_POLY, PVR_TXRFMT_ARGB4444 | PVR_TXRFMT_TWIDDLED, 64, 64, GlowTexture, PVR_FILTER_BILINEAR);
		glowContext.gen.culling = PVR_CULLING_NONE;
		glowContext.blend.src = PVR_BLEND_SRCALPHA;
		glowContext.blend.dst = PVR_BLEND_ONE;
		glowContext.txr.env = PVR_TXRENV_MODULATEALPHA;
		glowContext.depth.write = PVR_DEPTHWRITE_DISABLE;
		pvr_poly_compile(&GlowHeader, &glowContext);
	}
	PaletteChanged = true;
	MarkEverything();
	ChipOn = ChipTexture[0] != nullptr && ChipTexture[1] != nullptr;
	// Which texels of a punch-through texture are drawn: alpha at least this. Left at its power-on
	// 255, a fitted picture (drawn mixing neighbours) lost every texel next to a key colour one:
	// thin lines such as the outline round the object under the pointer went, but for a dot
	// (Brian, disc 13). Half: such a texel is drawn when it is at least half the line.
	PVR_SET(0x011c, 0x80);
	ApplyChipBlur();
	printf("VIDEO CHIP %s: heap in video memory %s, floor by the chip %s, sprites by the chip %s, %u KB of texture memory left\n", ChipOn ? "on" : "has no room for its textures",
	    heapMoved ? "moved" : "off", FloorAtlas != nullptr ? "yes" : "no (no room)", SpriteAtlas != nullptr ? "yes" : "no (no room)", static_cast<unsigned>(pvr_mem_available() / 1024));
	InitStreamBuffers();
	return ChipOn;
}

namespace {
} // namespace

void SetPictureFit(int rows, int shift, int cols, int shiftX)
{
	rows = rows < 240 ? 240 : (rows > ScreenRows ? ScreenRows : rows);
	shift = shift < -48 ? -48 : (shift > 48 ? 48 : shift);
	cols = (cols < 320 ? 320 : (cols > ScreenCols ? ScreenCols : cols)) & ~1;
	shiftX = shiftX < -48 ? -48 : (shiftX > 48 ? 48 : shiftX);
	if (rows == FitRows && shift == FitShift && cols == FitCols && shiftX == FitShiftX)
		return;
	FitRows = rows;
	FitShift = shift;
	FitCols = cols;
	FitShiftX = shiftX;
	BuildColumnMap();
	InvalidateScreen();
}

void SetFlickerFilter(int mode, bool alsoOnVga)
{
	if (mode == FlickerFilter && alsoOnVga == FlickerFilterOnVga)
		return;
	FlickerFilter = mode;
	FlickerFilterOnVga = alsoOnVga;
	ApplyChipBlur();
	InvalidateScreen();
}

unsigned ChipRenderMs()
{
	if (!ChipOn)
		return 0;
	pvr_stats_t stats;
	pvr_get_stats(&stats);
	// (the chip's time comes in millionths of a millisecond)
	return static_cast<unsigned>(stats.rnd_last_time / 1000000);
}

unsigned ChipRenderUs()
{
	if (!ChipOn)
		return 0;
	pvr_stats_t stats;
	pvr_get_stats(&stats);
	return static_cast<unsigned>(stats.rnd_last_time / 1000);
}

void SetTextCare(bool on)
{
	TextCare = on;
}

void InvalidateScreen()
{
	MarkEverything();
	for (bool &dirty : BorderDirty)
		dirty = true;
}

bool PresentDirect(const SDL_Surface *src)
{
	FramesPresented++;
	if (ChipOn) {
		// (anything but the game's frame is left out: SDL's own way to the screen would write
		// into what is now the chip's memory)
		if (src == nullptr || src->pixels == nullptr || src->format->BitsPerPixel != 8
		    || src->w != 640 || src->h != 480 || src->pitch != 640)
			return true;
		return ChipPresent(static_cast<const uint8_t *>(src->pixels));
	}
	// Only the case the game uses: the full 640x480 8-bit frame, rows with no padding.
	if (src == nullptr || src->pixels == nullptr || src->format->BitsPerPixel != 8
	    || src->w != 640 || src->h != 480 || src->pitch != 640)
		return false;

	if (!FlipHandlerInstalled) {
		FlipHandlerInstalled = true;
		vblank_handler_add(VblankFlip, nullptr);
	}

	// A palette change recolours every pixel. One frame in 64 is converted whole regardless,
	// so a panel update the game did not announce cannot stay wrong for more than a second.
	const bool gameFrame = PartialPresent;
	if (!PartialPresent || PaletteChanged || (FramesPresented & 63) == 0)
		MarkEverything();
	PartialPresent = false;
	PaletteChanged = false;

	// Emulators only redraw a CPU-written frame buffer when they see a write into the buffer
	// that is on screen, and with page flipping nothing ever writes there. Rewriting one word
	// of it with its own value makes Flycast pick up the frame shown at the last blank. It
	// costs a real console nothing.
	{
		auto *firstWord = reinterpret_cast<volatile uint32_t *>(0xa5000000 + static_cast<uint32_t>(FrontBuffer) * FrameBufferBytes);
		*firstWord = *firstWord;
	}

	// The buffer that is neither on screen nor waiting to be. (Without page flipping: the
	// one on screen, which then never changes.)
	int target = 0;
	if (!DisablePageFlip) {
		const int irq = irq_disable();
		while (target == FrontBuffer || target == PendingBuffer)
			target++;
		irq_restore(irq);
	}
	const uint64_t convertStart = timer_us_gettime64();
	uint8_t *const rowFirst = RowFirst[target];
	uint8_t *const rowEnd = RowEnd[target];
	const auto *pixels = static_cast<const uint8_t *>(src->pixels);
	// video memory through the uncached range, where the store queues write
	auto *const frameBuffer = reinterpret_cast<uint32_t *>(0xa5000000 + static_cast<uint32_t>(target) * FrameBufferBytes);

	// The flicker filter: each row is shown mixed with the row below. In play only the panel
	// gets it (it is redrawn rarely and in small pieces; the view above it changes every frame
	// and has few one-line details); every other screen gets it whole. Mode 2 filters the view
	// as well. Modes 1 and 2 take a quarter of the lower row, mode 3 (the first version) half.
	const bool filterWanted = FlickerFilter != 0 && (FlickerFilterOnVga || (vid_mode->flags & VID_INTERLACE) != 0);
	const int filterFrom = !filterWanted ? ScreenRows : ((FlickerFilter == 2 || !gameFrame) ? 0 : FilterFromRowInGame);
	const int filterQuarters = FlickerFilter == 3 ? 2 : 1;
	// Rows from here on hold text and are fitted with care (a video is all picture: none).
	const int textFrom = gameFrame ? TextFromRowInGame : (TextCare ? 0 : ScreenRows);
	const bool narrowed = FitCols != ScreenCols || FitShiftX != 0;
	const int top = (ScreenRows - FitRows) / 2 + FitShift;
	const bool border = BorderDirty[target];
	BorderDirty[target] = false;
	// (for the narrowed picture's text rows)
	PreparedLine lineA { LineA, -1, 0, 0 };
	PreparedLine lineB { LineB, -1, 0, 0 };
	uint32_t textBlocks = 0;

	uint32_t *const sqBase = sq_lock(frameBuffer);
	for (int out = 0; out < ScreenRows; out++) {
		uint32_t *const sq = sqBase + out * 320;
		const int inPicture = out - top;
		if (inPicture < 0 || inPicture >= FitRows) {
			if (border)
				RowBlack(sq);
			continue;
		}
		// the source row, and how much of the one below it goes in (quarters)
		int y = inPicture;
		int quarters = 0;
		if (FitRows != ScreenRows) {
			const int position = inPicture * ScreenRows * 4 / FitRows;
			y = position >> 2;
			quarters = position & 3;
		}
		const bool text = y >= textFrom;
		if (!text)
			quarters = 0; // the view: the nearest row, as fast as can be
		if (quarters == 0 && y >= filterFrom)
			quarters = filterQuarters;
		if (y + 1 >= ScreenRows)
			quarters = 0;
		int first = rowFirst[y];
		int end = rowEnd[y];
		if (quarters != 0) {
			if (rowFirst[y + 1] < first)
				first = rowFirst[y + 1];
			if (rowEnd[y + 1] > end)
				end = rowEnd[y + 1];
		}
		if (first >= end)
			continue;
		const uint8_t *s = pixels + y * 640;
		if (!narrowed) {
			if (quarters == 0)
				BlocksPlain(sq + first * 8, s + first * 16, end - first);
			else
				BlocksBlend(sq + first * 8, s + first * 16, s + 640 + first * 16, end - first, quarters);
			continue;
		}
		if (!text) {
			if (quarters == 0)
				RowMapped(sq, s);
			else
				RowMappedBlend(sq, s, s + 640);
			continue;
		}
		// Narrowed, with care: the screen columns these source blocks land on, a pixel more
		// on each side (a mixed pixel takes from its neighbour), in whole blocks.
		int from = (PictureLeft + first * 16 * PictureCols / ScreenCols - 1) / 16;
		int to = (PictureLeft + (end * 16 * PictureCols + ScreenCols - 1) / ScreenCols + 1 + 15) / 16;
		if (first == 0 || from < 0)
			from = 0;
		if (end == RowBlocks || to > RowBlocks)
			to = RowBlocks;
		// (the lower line of one row is usually the upper line of the next)
		if (lineB.row == y)
			std::swap(lineA, lineB);
		for (int block = from; block < to;) {
			if (gameFrame && OrbBlock[block]) {
				uint32_t *const blockSq = sq + block * 8;
				HalfPlain(blockSq, s, HalfBase[block * 2]);
				HalfPlain(blockSq + 4, s, HalfBase[block * 2 + 1]);
				sq_flush(blockSq);
				block++;
				continue;
			}
			int runEnd = block + 1;
			while (runEnd < to && !(gameFrame && OrbBlock[runEnd]))
				runEnd++;
			PrepareLine(lineA, s, y, block * 16, runEnd * 16);
			if (quarters != 0)
				PrepareLine(lineB, s + 640, y + 1, block * 16, runEnd * 16);
			BlocksFromLines(sq, lineA.pixels, lineB.pixels, block, runEnd, quarters);
			textBlocks += static_cast<uint32_t>(runEnd - block);
			block = runEnd;
		}
	}
	sq_unlock();
	LastTextBlocks = textBlocks;
	std::memset(rowFirst, RowBlocks, ScreenRows);
	std::memset(rowEnd, 0, ScreenRows);
	const uint64_t convertEnd = timer_us_gettime64();
	LastConvertUs = static_cast<uint32_t>(convertEnd - convertStart);
	LastWaitUs = 0;
	if (!DisablePageFlip) {
		// If the previous frame is still waiting for its blank, the game is ahead of the
		// display: wait for it to be shown, then queue this one.
		const int irq = irq_disable();
		if (PendingBuffer >= 0)
			genwait_wait(const_cast<int *>(&PendingBuffer), "flip", 100, nullptr);
		PendingBuffer = target;
		irq_restore(irq);
		LastWaitUs = static_cast<uint32_t>(timer_us_gettime64() - convertEnd);
	}
	return true;
}

} // namespace dc
} // namespace devilution

#endif // __DREAMCAST__
