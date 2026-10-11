/**
 * @file dc_vram_heap.cpp
 * @brief A second heap in the video memory the software renderer does not use
 */

#ifdef __DREAMCAST__

#include "dc_vram_heap.hpp"

#include <cstdint>
#include <cstring>

#include <arch/irq.h>

#include "dc_init.hpp"

namespace devilution {
namespace dc {

namespace {

// Video RAM through the cached address range, so repeated reads cost a cache line fill each
// instead of a bus access per byte.
// (Variables: with the video chip showing the picture the heap is a block of the chip's own
// texture memory instead, see SetVramHeapRange.)
uintptr_t HeapBase = 0x85260000;
uintptr_t HeapEnd = 0x85780000;
constexpr size_t Alignment = 32; // one cache line: no block shares a line with its neighbour
constexpr size_t MaxBlocks = 768;
/**
 * The top 640 KB (256 KB of read-ahead and room for the 24 or so effects kept from level to
 * level; more than that go to main RAM and are dropped at the next level change) is for the
 * `high` kind (what is kept across levels: the general sound
 * effects and the audio read-ahead), the rest for what a level brings and takes with it (its
 * monsters' sounds and sprites). The kept kind is never given room below the line. With one
 * shared space an effect kept from an earlier level ended up in the middle of it, the next
 * level's sprites no longer found blocks large enough and went to main RAM instead: the same
 * level cost 0.7 MB more of the main heap on a third visit than on the first.
 */
constexpr uint32_t DefaultHighRegionSize = 640 * 1024;
uint32_t Boundary = static_cast<uint32_t>(HeapEnd - HeapBase) - DefaultHighRegionSize;

/** Blocks in address order, covering the whole heap with no gaps. */
struct Block {
	uint32_t offset;
	uint32_t size;
	bool used;
};

Block Blocks[MaxBlocks];
size_t NumBlocks = 0;

void InitIfNeeded()
{
	if (NumBlocks != 0)
		return;
	Blocks[0] = { 0, static_cast<uint32_t>(HeapEnd - HeapBase), false };
	NumBlocks = 1;
}

void RemoveBlock(size_t index)
{
	std::memmove(&Blocks[index], &Blocks[index + 1], (NumBlocks - index - 1) * sizeof(Block));
	NumBlocks--;
}

} // namespace

bool SetVramHeapRange(uintptr_t base, size_t size)
{
	if (size < 2 * DefaultHighRegionSize)
		return false;
	for (size_t i = 0; i < NumBlocks; i++) {
		if (Blocks[i].used)
			return false;
	}
	NumBlocks = 0;
	HeapBase = base;
	HeapEnd = base + size;
	Boundary = static_cast<uint32_t>(size) - DefaultHighRegionSize;
	return true;
}

void *VramAlloc(size_t size, bool high)
{
	if (size == 0 || DisableVramHeap)
		return nullptr;
	size = (size + Alignment - 1) & ~(Alignment - 1);
	void *result = nullptr;
	const int irq = irq_disable();
	InitIfNeeded();
	if (high) {
		// The highest free block that is large enough, and the top end of it.
		for (size_t i = NumBlocks; i-- > 0;) {
			Block &block = Blocks[i];
			if (block.used || block.size < size)
				continue;
			if (block.offset + block.size - size < Boundary)
				break; // would reach down into the sprites' part; so would every block below
			size_t taken = i;
			if (block.size > size) {
				if (NumBlocks == MaxBlocks)
					break;
				std::memmove(&Blocks[i + 2], &Blocks[i + 1], (NumBlocks - i - 1) * sizeof(Block));
				block.size -= static_cast<uint32_t>(size);
				Blocks[i + 1] = { block.offset + block.size, static_cast<uint32_t>(size), false };
				NumBlocks++;
				taken = i + 1;
			}
			Blocks[taken].used = true;
			result = reinterpret_cast<void *>(HeapBase + Blocks[taken].offset);
			break;
		}
		irq_restore(irq);
		return result;
	}
	for (size_t i = 0; i < NumBlocks; i++) {
		Block &block = Blocks[i];
		if (block.used || block.size < size)
			continue;
		// (No limit this way: what a level brings may spill into whatever the top part has
		// free. It all goes again with the level, so it cannot be left in anybody's way.)
		if (block.size > size) {
			if (NumBlocks == MaxBlocks)
				break;
			std::memmove(&Blocks[i + 2], &Blocks[i + 1], (NumBlocks - i - 1) * sizeof(Block));
			Blocks[i + 1] = { static_cast<uint32_t>(block.offset + size), static_cast<uint32_t>(block.size - size), false };
			NumBlocks++;
			block.size = static_cast<uint32_t>(size);
		}
		block.used = true;
		result = reinterpret_cast<void *>(HeapBase + block.offset);
		break;
	}
	irq_restore(irq);
	return result;
}

void VramFree(void *ptr)
{
	if (ptr == nullptr)
		return;
	const auto offset = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ptr) - HeapBase);
	const int irq = irq_disable();
	for (size_t i = 0; i < NumBlocks; i++) {
		if (Blocks[i].offset != offset || !Blocks[i].used)
			continue;
		Blocks[i].used = false;
		if (i + 1 < NumBlocks && !Blocks[i + 1].used) {
			Blocks[i].size += Blocks[i + 1].size;
			RemoveBlock(i + 1);
		}
		if (i > 0 && !Blocks[i - 1].used) {
			Blocks[i - 1].size += Blocks[i].size;
			RemoveBlock(i);
		}
		break;
	}
	irq_restore(irq);
}

void SetVramKeptBytes(size_t bytes)
{
	const auto total = static_cast<uint32_t>(HeapEnd - HeapBase);
	if (bytes < 256 * 1024)
		bytes = 256 * 1024;
	if (bytes > total / 2)
		bytes = total / 2;
	Boundary = total - (static_cast<uint32_t>(bytes) & ~31U);
}

size_t VramKeptLargestFree()
{
	if (DisableVramHeap)
		return 0;
	size_t largest = 0;
	const int irq = irq_disable();
	InitIfNeeded();
	for (size_t i = 0; i < NumBlocks; i++) {
		const Block &block = Blocks[i];
		if (block.used || block.offset + block.size <= Boundary)
			continue;
		const uint32_t from = block.offset < Boundary ? Boundary : block.offset;
		const size_t usable = block.offset + block.size - from;
		if (usable > largest)
			largest = usable;
	}
	irq_restore(irq);
	return largest;
}

bool IsVramPointer(const void *ptr)
{
	const auto address = reinterpret_cast<uintptr_t>(ptr);
	return address >= HeapBase && address < HeapEnd;
}

VramHeapStats GetVramHeapStats()
{
	VramHeapStats stats {};
	const int irq = irq_disable();
	InitIfNeeded();
	for (size_t i = 0; i < NumBlocks; i++) {
		if (Blocks[i].used) {
			stats.used += Blocks[i].size;
		} else {
			stats.free += Blocks[i].size;
			if (Blocks[i].size > stats.largestFree)
				stats.largestFree = Blocks[i].size;
		}
	}
	irq_restore(irq);
	return stats;
}

} // namespace dc
} // namespace devilution

#endif
