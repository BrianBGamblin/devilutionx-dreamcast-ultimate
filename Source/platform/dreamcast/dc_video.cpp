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

#include <cstring>

#include <kos.h>

#include "dc_init.hpp"

namespace devilution {
namespace dc {

namespace {

// RGB565 palette lookup table (256 entries x 2 bytes = 512 bytes)
// Aligned to 32 bytes for cache efficiency
alignas(32) uint16_t palette565[256];
// 32-bit word lookup tables used by the packed conversion path.
alignas(32) uint32_t palette565FirstWord[256];
alignas(32) uint32_t palette565SecondWord[256];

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

// Rows each buffer still has to receive. The game marks what it redrew (the play area every
// frame, parts of the bottom panel only when they change); everything else that presents a
// frame - menus, loading screens, fades - marks nothing and gets the whole screen. A row has to
// reach both buffers, so each keeps its own list.
bool PartialPresent = false;
bool PaletteChanged = true;
uint8_t RowDirty[NumFrameBuffers][ScreenRows];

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

void VblankFlip(uint32_t, void *)
{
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
int FilterFromRowInGame = 336;

void BeginPartialPresent()
{
	PartialPresent = true;
}

void MarkRowsForPresent(int top, int bottom)
{
	if (top < 0)
		top = 0;
	if (bottom > ScreenRows)
		bottom = ScreenRows;
	if (top >= bottom)
		return;
	for (auto &rows : RowDirty)
		std::memset(rows + top, 1, static_cast<size_t>(bottom - top));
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
/** Buffers whose rows outside the picture still have to be blacked out. */
bool BorderDirty[NumFrameBuffers];

// The narrowed or moved picture, in stretches of 8 screen pixels (half a store-queue block):
// each shows 8 neighbouring source columns starting at HalfBase, or black (-1). Between two
// stretches a source column or two is left out. The first version left columns out one at a
// time anywhere, through a table look-up per pixel: on a console that doubled the time of
// the whole convert step (7.8 -> 16 ms). This costs what the plain row costs.
int16_t HalfBase[80];

void BuildColumnMap()
{
	// (the left edge on a multiple of 8, so that every stretch is wholly in or out)
	const int left = ((ScreenCols - FitCols) / 2 + FitShiftX) & ~7;
	const int cols = FitCols & ~7;
	for (int half = 0; half < 80; half++) {
		const int inPicture = half * 8 - left;
		HalfBase[half] = inPicture < 0 || inPicture + 8 > cols ? -1 : static_cast<int16_t>(inPicture * ScreenCols / cols);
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

inline void RowPlain(uint32_t *sq, const uint8_t *s)
{
	const uint32_t *const first = palette565FirstWord;
	const uint32_t *const second = palette565SecondWord;
	for (int block = 40; block > 0; block--) {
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

/** The mean of two rows: what takes the flicker out of one-line details on an interlaced display. */
inline void RowBlend(uint32_t *sq, const uint8_t *s, const uint8_t *t)
{
	const uint32_t *const first = palette565FirstWord;
	const uint32_t *const second = palette565SecondWord;
	for (int block = 40; block > 0; block--) {
		__builtin_prefetch(s + 32);
		__builtin_prefetch(t + 32);
		for (int i = 0; i < 8; i++) {
			const uint32_t a = first[s[2 * i]] | second[s[2 * i + 1]];
			const uint32_t b = first[t[2 * i]] | second[t[2 * i + 1]];
			sq[i] = ((a & HalfMask) >> 1) + ((b & HalfMask) >> 1);
		}
		sq_flush(sq);
		sq += 8;
		s += 16;
		t += 16;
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
	InvalidateScreen();
}

void InvalidateScreen()
{
	std::memset(RowDirty, 1, sizeof(RowDirty));
	for (bool &dirty : BorderDirty)
		dirty = true;
}

bool PresentDirect(const SDL_Surface *src)
{
	FramesPresented++;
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
		std::memset(RowDirty, 1, sizeof(RowDirty));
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
	uint8_t *const dirty = RowDirty[target];
	const auto *pixels = static_cast<const uint8_t *>(src->pixels);
	// video memory through the uncached range, where the store queues write
	auto *const frameBuffer = reinterpret_cast<uint32_t *>(0xa5000000 + static_cast<uint32_t>(target) * FrameBufferBytes);

	// The flicker filter: each row is shown as the mean of itself and the row below. In play
	// only the panel gets it (it is redrawn rarely, so this costs next to nothing; the view
	// above it changes every frame and has few one-line details); every other screen gets it
	// whole. Mode 2 filters the view as well.
	const bool filterWanted = FlickerFilter != 0 && (FlickerFilterOnVga || (vid_mode->flags & VID_INTERLACE) != 0);
	const int filterFrom = !filterWanted ? ScreenRows : ((FlickerFilter == 2 || !gameFrame) ? 0 : FilterFromRowInGame);
	const bool fitted = FitRows != ScreenRows || FitShift != 0 || FitCols != ScreenCols || FitShiftX != 0;

	if (fitted || filterWanted) {
		const bool mapped = FitCols != ScreenCols || FitShiftX != 0;
		const int top = (ScreenRows - FitRows) / 2 + FitShift;
		const bool border = BorderDirty[target];
		BorderDirty[target] = false;
		uint32_t *const sqBase = sq_lock(frameBuffer);
		for (int out = 0; out < ScreenRows; out++) {
			uint32_t *const sq = sqBase + out * 320;
			const int inPicture = out - top;
			if (inPicture < 0 || inPicture >= FitRows) {
				if (border)
					RowBlack(sq);
				continue;
			}
			const int y = inPicture * ScreenRows / FitRows;
			const bool blend = y >= filterFrom && y + 1 < ScreenRows;
			if (dirty[y] == 0 && !(blend && dirty[y + 1] != 0))
				continue;
			const uint8_t *s = pixels + y * 640;
			if (mapped && blend)
				RowMappedBlend(sq, s, s + 640);
			else if (mapped)
				RowMapped(sq, s);
			else if (blend)
				RowBlend(sq, s, s + 640);
			else
				RowPlain(sq, s);
		}
		sq_unlock();
	} else
	for (int y = 0; y < ScreenRows;) {
		if (dirty[y] == 0) {
			y++;
			continue;
		}
		int end = y + 1;
		while (end < ScreenRows && dirty[end] != 0)
			end++;
		uint32_t *sq = sq_lock(frameBuffer + y * 320);
		for (; y < end; y++) {
			RowPlain(sq, pixels + y * 640);
			sq += 320;
		}
		sq_unlock();
	}
	std::memset(dirty, 0, ScreenRows);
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
