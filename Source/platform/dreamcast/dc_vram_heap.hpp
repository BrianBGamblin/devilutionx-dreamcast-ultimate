/**
 * @file dc_vram_heap.hpp
 * @brief A second heap in the video memory the software renderer does not use
 *
 * The Dreamcast has 16 MB of main RAM and 8 MB of video RAM. This port draws in software into a
 * 640x480 frame buffer, so most of the video RAM is idle. It is ordinary memory to the CPU, only
 * slower to read than main RAM, which makes it the right home for data that is read rarely or
 * slowly: sound samples (a few KB per second while playing), animations seen once.
 *
 * Layout of the 8 MB: [0, 1.76 MB) three frame buffers (dc_video.cpp), then 0.6 MB that SDL
 * believes is its screen surface, [2.375 MB, 7.5 MB) this heap, [7.5 MB, 8 MB) the allocation
 * tracker's tables in DC_MEMTRACK builds.
 *
 * Not for anything the PVR renders from: nothing here is a texture.
 */
#pragma once

#ifdef __DREAMCAST__

#include <cstddef>
#include <cstdint>

namespace devilution {
namespace dc {

/**
 * Puts the heap somewhere else (cached address, 32-byte aligned). Only while nothing is in
 * it; false otherwise.
 */
bool SetVramHeapRange(uintptr_t base, size_t size);

/**
 * Returns nullptr when there is no block of that size; callers fall back to main RAM.
 * @param high take the block from the top of the heap. Sounds do (many, small, kept across
 * levels) and sprites do not (few, large, freed with the level), so the two kinds meet in the
 * middle and a lingering sound does not split the space the next level's sprites need.
 */
void *VramAlloc(size_t size, bool high = false);

/**
 * While one of these exists, sounds that are loaded belong to the level (a monster's sounds:
 * freed with it) and go with the sprites; otherwise a sound is one of the general effects,
 * which are kept across levels and have the top part of the heap to themselves.
 */
struct VramLevelScope {
	VramLevelScope() { depth++; }
	~VramLevelScope() { depth--; }
	static inline int depth = 0;
};

/**
 * How much of the top of the heap is for what is kept across levels (the audio read-ahead and
 * the general sound effects). 640 KB unless set: Diablo's levels leave far more of video
 * memory free than Hellfire's, so Diablo keeps more effects loaded.
 */
void SetVramKeptBytes(size_t bytes);
/** The largest block a kept sound could get right now (0: it would go to main RAM). */
size_t VramKeptLargestFree();

/** Accepts only pointers from VramAlloc. */
void VramFree(void *ptr);

bool IsVramPointer(const void *ptr);

struct VramHeapStats {
	size_t used;
	size_t free;
	size_t largestFree;
};
VramHeapStats GetVramHeapStats();

} // namespace dc
} // namespace devilution

#endif
