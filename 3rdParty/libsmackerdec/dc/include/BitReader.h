/*
 * libsmackerdec - Smacker video decoder
 * Copyright (C) 2011 Barry Duncan
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 */

#ifndef _SmackerBitReader_h_
#define _SmackerBitReader_h_

#include <stdint.h>
#include "FileStream.h"

namespace SmackerCommon {

/*
 * Dreamcast: the whole packet is read into memory with one read when the reader is made, and
 * bits come from there (the upstream reader read the file four bytes at a time, each a call
 * through SDL, and skipped what was left of a packet bit by bit). The file ends up where it
 * did: just past the packet.
 */
class BitReader
{
	public:
		BitReader(SmackerCommon::FileStream &file, uint32_t size);

		uint32_t GetBit()
		{
			if (currentOffset >= totalBits)
				return 0;
			const uint32_t ret = (data[currentOffset >> 3] >> (currentOffset & 7)) & 1;
			currentOffset++;
			return ret;
		}

		uint32_t GetBits(uint32_t n)
		{
			uint32_t ret = 0;
			for (uint32_t shift = 0; shift < n; shift++)
				ret |= GetBit() << shift;
			return ret;
		}

		/** The next 8 bits, first bit lowest, without taking them (zeros past the packet). */
		uint32_t Peek8()
		{
			const uint32_t at = currentOffset >> 3;
			return ((data[at] | (data[at + 1] << 8)) >> (currentOffset & 7)) & 0xFF;
		}

		void SkipBits(uint32_t n)
		{
			currentOffset += n;
			if (currentOffset > totalBits)
				currentOffset = totalBits;
		}

		uint32_t GetSize() { return totalBits; }
		uint32_t GetPosition() { return currentOffset; }

	private:
		const uint8_t *data;
		uint32_t totalBits;
		uint32_t currentOffset;
};

} // close namespace SmackerCommon

#endif
