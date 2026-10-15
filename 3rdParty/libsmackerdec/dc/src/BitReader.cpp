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

#include "BitReader.h"

#include <string.h>
#include <vector>

namespace SmackerCommon {

namespace {
// One packet at a time is read (the decoder never has two readers open), so one buffer
// serves them all; it grows to the largest packet and stays.
std::vector<uint8_t> PacketBuffer;
}

BitReader::BitReader(SmackerCommon::FileStream &file, uint32_t size)
{
	// (two spare bytes for Peek8 at the very end)
	if (PacketBuffer.size() < size + 2)
		PacketBuffer.resize(size + 2);
	const int32_t got = size != 0 ? file.ReadBytes(PacketBuffer.data(), size) : 0;
	const uint32_t kept = got > 0 ? static_cast<uint32_t>(got) : 0;
	memset(PacketBuffer.data() + kept, 0, size + 2 - kept);
	data = PacketBuffer.data();
	totalBits = size * 8;
	currentOffset = 0;
}

} // close namespace SmackerCommon
