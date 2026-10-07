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
constexpr uintptr_t HeapBase = 0x85260000;
constexpr uintptr_t HeapEnd = 0x85780000;
constexpr size_t Alignment = 32; // one cache line: no block shares a line with its neighbour
constexpr size_t MaxBlocks = 768;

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
