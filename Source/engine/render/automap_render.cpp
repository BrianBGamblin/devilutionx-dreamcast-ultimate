/**
 * @file automap_render.cpp
 *
 * Line drawing routines for the automap.
 */
#include "engine/render/automap_render.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>

#include "automap.h"
#include "utils/palette_blending.hpp"
#include "engine/render/primitive_render.hpp"

#ifdef __DREAMCAST__
#include "platform/dreamcast/dc_video.h"
#endif

namespace devilution {
namespace {

#ifdef __DREAMCAST__
// The map's pixels as they were last drawn, each relative to the map's corner: see
// MapRecordBegin in the header. One word a pixel: x and y in 12 bits each, the colour on top.
constexpr unsigned MaxMapPixels = 32768;
constexpr int MapCoordBias = 2048;
uint32_t *MapPixels = nullptr;
unsigned NumMapPixels = 0;
bool MapRecording = false;
bool MapPixelsOverflowed = false;
Point MapOrigin;
#endif

enum class DirectionX : int8_t {
	EAST = 1,
	WEST = -1,
};

enum class DirectionY : int8_t {
	SOUTH = 1,
	NORTH = -1,
};

template <DirectionX DirX, DirectionY DirY>
void DrawMapLine(const Surface &out, Point from, int height, std::uint8_t colorIndex)
{
	while (height-- > 0) {
		SetMapPixel(out, { from.x, from.y + 1 }, 0);
		SetMapPixel(out, from, colorIndex);
		from.x += static_cast<int>(DirX);
		SetMapPixel(out, { from.x, from.y + 1 }, 0);
		SetMapPixel(out, from, colorIndex);
		from.x += static_cast<int>(DirX);
		from.y += static_cast<int>(DirY);
	}
	SetMapPixel(out, { from.x, from.y + 1 }, 0);
	SetMapPixel(out, from, colorIndex);
}

template <DirectionX DirX, DirectionY DirY>
void DrawMapLineSteep(const Surface &out, Point from, int width, std::uint8_t colorIndex)
{
	while (width-- > 0) {
		SetMapPixel(out, { from.x, from.y + 1 }, 0);
		SetMapPixel(out, from, colorIndex);
		from.y += static_cast<int>(DirY);
		SetMapPixel(out, { from.x, from.y + 1 }, 0);
		SetMapPixel(out, from, colorIndex);
		from.y += static_cast<int>(DirY);
		from.x += static_cast<int>(DirX);
	}
	SetMapPixel(out, { from.x, from.y + 1 }, 0);
	SetMapPixel(out, from, colorIndex);
}

} // namespace

void DrawMapLineNS(const Surface &out, Point from, int height, std::uint8_t colorIndex)
{
#ifdef __DREAMCAST__
	if (MapRecording) {
		for (int i = 0; i < height; ++i)
			SetMapPixel(out, { from.x, from.y + i }, colorIndex);
		return;
	}
#endif
	if (from.x < 0 || from.x >= out.w() || from.y >= out.h() || height <= 0 || from.y + height <= 0)
		return;

	if (from.y < 0) {
		height += from.y;
		from.y = 0;
	}

	if (from.y + height > out.h())
		height = out.h() - from.y;

	for (int i = 0; i < height; ++i) {
		SetMapPixel(out, { from.x, from.y + i }, colorIndex);
	}
}

void DrawMapLineWE(const Surface &out, Point from, int width, std::uint8_t colorIndex)
{
#ifdef __DREAMCAST__
	if (MapRecording) {
		for (int i = 0; i < width; ++i)
			SetMapPixel(out, { from.x + i, from.y }, colorIndex);
		return;
	}
#endif
	if (from.y < 0 || from.y >= out.h() || from.x >= out.w() || width <= 0 || from.x + width <= 0)
		return;

	if (from.x < 0) {
		width += from.x;
		from.x = 0;
	}

	if (from.x + width > out.w())
		width = out.w() - from.x;

	for (int i = 0; i < width; ++i) {
		SetMapPixel(out, { from.x + i, from.y }, colorIndex);
	}
}

void DrawMapLineNE(const Surface &out, Point from, int height, std::uint8_t colorIndex)
{
	DrawMapLine<DirectionX::EAST, DirectionY::NORTH>(out, from, height, colorIndex);
}

void DrawMapLineSE(const Surface &out, Point from, int height, std::uint8_t colorIndex)
{
	DrawMapLine<DirectionX::EAST, DirectionY::SOUTH>(out, from, height, colorIndex);
}

void DrawMapLineNW(const Surface &out, Point from, int height, std::uint8_t colorIndex)
{
	DrawMapLine<DirectionX::WEST, DirectionY::NORTH>(out, from, height, colorIndex);
}

void DrawMapLineSW(const Surface &out, Point from, int height, std::uint8_t colorIndex)
{
	DrawMapLine<DirectionX::WEST, DirectionY::SOUTH>(out, from, height, colorIndex);
}

void DrawMapLineSteepNE(const Surface &out, Point from, int width, std::uint8_t colorIndex)
{
	DrawMapLineSteep<DirectionX::EAST, DirectionY::NORTH>(out, from, width, colorIndex);
}

void DrawMapLineSteepSE(const Surface &out, Point from, int width, std::uint8_t colorIndex)
{
	DrawMapLineSteep<DirectionX::EAST, DirectionY::SOUTH>(out, from, width, colorIndex);
}

void DrawMapLineSteepNW(const Surface &out, Point from, int width, std::uint8_t colorIndex)
{
	DrawMapLineSteep<DirectionX::WEST, DirectionY::NORTH>(out, from, width, colorIndex);
}

void DrawMapLineSteepSW(const Surface &out, Point from, int width, std::uint8_t colorIndex)
{
	DrawMapLineSteep<DirectionX::WEST, DirectionY::SOUTH>(out, from, width, colorIndex);
}

/**
 * @brief Draws a line from first point to second point, unrestricted to the standard automap angles. Doesn't include shadow.
 */
void DrawMapFreeLine(const Surface &out, Point from, Point to, uint8_t colorIndex)
{
	const int dx = std::abs(to.x - from.x);
	const int dy = std::abs(to.y - from.y);
	const int sx = from.x < to.x ? 1 : -1;
	const int sy = from.y < to.y ? 1 : -1;
	int err = dx - dy;

	while (true) {
		SetMapPixel(out, from, colorIndex);

		if (from.x == to.x && from.y == to.y) {
			break;
		}

		const int e2 = 2 * err;
		if (e2 > -dy) {
			err -= dy;
			from.x += sx;
		}
		if (e2 < dx) {
			err += dx;
			from.y += sy;
		}
	}
}

#ifdef __DREAMCAST__
bool MapRecordBegin(Point origin)
{
	if (MapPixels == nullptr)
		MapPixels = static_cast<uint32_t *>(std::malloc(MaxMapPixels * sizeof(uint32_t)));
	NumMapPixels = 0;
	MapPixelsOverflowed = false;
	MapOrigin = origin;
	MapRecording = MapPixels != nullptr;
	return MapRecording;
}

bool MapRecordEnd()
{
	const bool complete = MapRecording && !MapPixelsOverflowed;
	MapRecording = false;
	return complete;
}

void MapReplay(const Surface &out, Point origin)
{
	// What SetMapPixel does, for all of them at once: the part of `out` they may land in
	// (the minimap's box, for the minimap), then plain or half see-through.
	int left = 0;
	int top = 0;
	int right = out.w();
	int bottom = out.h();
	if (GetAutomapType() == AutomapType::Minimap) {
		left = std::max(left, MinimapRect.position.x);
		top = std::max(top, MinimapRect.position.y);
		right = std::min(right, MinimapRect.position.x + MinimapRect.size.width);
		bottom = std::min(bottom, MinimapRect.position.y + MinimapRect.size.height);
	}
	if (right <= left || bottom <= top)
		return;
	const bool seeThrough = GetAutomapType() == AutomapType::Transparent;
	const int pitch = out.pitch();
	uint8_t *corner = out.at(left, top);
	const unsigned width = static_cast<unsigned>(right - left);
	const unsigned height = static_cast<unsigned>(bottom - top);
	const int baseX = origin.x - MapCoordBias - left;
	const int baseY = origin.y - MapCoordBias - top;
	const uint32_t *pixel = MapPixels;
	// (the screen squares the map lands in, for the copy to the chip: dc::ChipViewMarking)
	const int markX = out.region.x + left;
	const int markY = out.region.y + top;
	const bool marking = dc::ChipMarkOn;
	for (const uint32_t *end = pixel + NumMapPixels; pixel != end; pixel++) {
		const unsigned x = static_cast<unsigned>(baseX + static_cast<int>(*pixel & 0xFFF));
		const unsigned y = static_cast<unsigned>(baseY + static_cast<int>((*pixel >> 12) & 0xFFF));
		if (x >= width || y >= height)
			continue;
		if (marking) {
			const unsigned sx = static_cast<unsigned>(markX + static_cast<int>(x));
			const unsigned sy = static_cast<unsigned>(markY + static_cast<int>(y));
			if (sx < 640 && sy < 480)
				dc::ChipTouched[sy >> 5] |= 1U << (sx >> 5);
		}
		uint8_t *target = corner + static_cast<int>(y) * pitch + x;
		const uint8_t color = static_cast<uint8_t>(*pixel >> 24);
		*target = seeThrough ? paletteTransparencyLookup[color][*target] : color;
	}
}

bool MapRecordHeld()
{
	return MapPixels != nullptr;
}

bool MapRecordFree()
{
	if (MapPixels == nullptr || MapRecording)
		return false;
	std::free(MapPixels);
	MapPixels = nullptr;
	NumMapPixels = 0;
	return true;
}
#endif

void SetMapPixel(const Surface &out, Point position, uint8_t color)
{
#ifdef __DREAMCAST__
	if (MapRecording) {
		const unsigned x = static_cast<unsigned>(position.x - MapOrigin.x + MapCoordBias);
		const unsigned y = static_cast<unsigned>(position.y - MapOrigin.y + MapCoordBias);
		// (further than that from the map's corner is off the screen wherever the map is put)
		if (x < 4096 && y < 4096) {
			if (NumMapPixels < MaxMapPixels)
				MapPixels[NumMapPixels++] = x | (y << 12) | (static_cast<uint32_t>(color) << 24);
			else
				MapPixelsOverflowed = true;
		}
	}
	if (dc::ChipMarkOn && out.InBounds(position))
		dc::ChipMarkTouched(out.region.x + position.x, out.region.y + position.y, out.region.x + position.x, out.region.y + position.y);
#endif
	if (GetAutomapType() == AutomapType::Opaque) {
		out.SetPixel(position, color);
		return;
	}
	if (GetAutomapType() == AutomapType::Minimap && !MinimapRect.contains(position))
		return;

	if (GetAutomapType() == AutomapType::Transparent) {
		SetHalfTransparentPixel(out, position, color);
	} else {
		out.SetPixel(position, color);
	}
}

} // namespace devilution
