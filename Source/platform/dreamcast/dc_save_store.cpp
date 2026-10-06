/**
 * @file dc_save_store.cpp
 * @brief Dreamcast save storage: compressed entries in RAM, written to the memory card as two files per slot
 */

#ifdef __DREAMCAST__

#include "dc_save_store.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <zlib.h>

#include <dc/maple.h>
#include <dc/vmufs.h>
#include <kos/fs.h>

#include "dc_init.hpp"
#include "dc_save_codec.hpp"
#include "utils/log.hpp"
#include "utils/str_cat.hpp"

namespace devilution {
namespace dc {

namespace {

constexpr char ContainerMagic[4] = { 'D', 'V', 'X', 'A' };
constexpr uint32_t ContainerVersion = 1;
constexpr size_t NameSize = 20;
constexpr size_t ContainerHeaderSize = 12;
constexpr size_t ContainerEntrySize = NameSize + 8;
constexpr size_t VmuBlockSize = 512;
/** VMU package header (128 bytes) plus one 512-byte icon, see dc_save_codec.cpp; and its "DXZ1" header. */
constexpr size_t VmuFileOverhead = 128 + 512 + 16;

/** The two memory card files of a save slot. */
enum CardFile : uint8_t {
	HeroFile,
	GameFile,
	NumCardFiles,
};
constexpr const char *CardFileSuffix[NumCardFiles] = { ".he", ".ga" };

struct Entry {
	std::string name;
	std::unique_ptr<std::byte[]> packed;
	uint32_t packedSize;
	uint32_t rawSize;
	/** Compressed at the highest level (what goes to the card). */
	bool best;
};

struct Archive {
	std::string dir;
	std::vector<Entry> entries;
	bool dirty[NumCardFiles] = { false, false };
	/** Written to in this session: it is the game being played, so it stays in RAM. */
	bool written = false;
};

std::vector<Archive> Archives;
std::string LastProblem;
int TestBlockLimit = -1;

bool IsTemp(std::string_view name)
{
	return name.substr(0, 4) == "temp";
}

CardFile CardFileOf(std::string_view name)
{
	if (name == "game" || name.substr(0, 4) == "perm" || name == "levelseeds" || name == "additionalMissiles")
		return GameFile;
	return HeroFile;
}

std::string CardFileName(const Archive &archive, CardFile file)
{
	// "/ram/dvx_s0h_" -> "dvx_s0h.he" (memory card names hold 12 characters)
	std::string_view base = archive.dir;
	if (const size_t slash = base.rfind('/'); slash != std::string_view::npos)
		base.remove_prefix(slash + 1);
	while (!base.empty() && base.back() == '_')
		base.remove_suffix(1);
	std::string result { base.substr(0, 9) };
	result += CardFileSuffix[file];
	return result;
}

uint32_t ReadU32(const std::byte *p)
{
	uint32_t v;
	std::memcpy(&v, p, 4);
	return v;
}

void WriteU32(std::byte *p, uint32_t v)
{
	std::memcpy(p, &v, 4);
}

Entry *Find(Archive &archive, std::string_view name)
{
	for (Entry &entry : archive.entries) {
		if (entry.name == name)
			return &entry;
	}
	return nullptr;
}

void Erase(Archive &archive, std::string_view name)
{
	for (size_t i = 0; i < archive.entries.size(); i++) {
		if (archive.entries[i].name == name) {
			archive.entries.erase(archive.entries.begin() + i);
			return;
		}
	}
}

void MarkChanged(Archive &archive, std::string_view name)
{
	archive.written = true;
	if (!IsTemp(name))
		archive.dirty[CardFileOf(name)] = true;
}

void LoadCardFile(Archive &archive, CardFile file)
{
	if (!IsVmuAvailable())
		return;
	const std::string fileName = CardFileName(archive, file);
	if (!VmuFileExists(GetVmuPath(), fileName.c_str()))
		return;
	size_t size = 0;
	const std::unique_ptr<std::byte[]> blob = ReadFromVmu(GetVmuPath(), fileName.c_str(), size);
	if (blob == nullptr || size < ContainerHeaderSize || std::memcmp(blob.get(), ContainerMagic, 4) != 0
	    || ReadU32(blob.get() + 4) != ContainerVersion) {
		LogError("[DC Save] {} on the memory card is not a save of this version", fileName);
		return;
	}
	const uint32_t count = ReadU32(blob.get() + 8);
	size_t offset = ContainerHeaderSize + count * ContainerEntrySize;
	if (offset > size) {
		LogError("[DC Save] {} is damaged", fileName);
		return;
	}
	for (uint32_t i = 0; i < count; i++) {
		const std::byte *header = blob.get() + ContainerHeaderSize + i * ContainerEntrySize;
		char name[NameSize + 1] = {};
		std::memcpy(name, header, NameSize);
		Entry entry;
		entry.name = name;
		entry.rawSize = ReadU32(header + NameSize);
		entry.packedSize = ReadU32(header + NameSize + 4);
		if (offset + entry.packedSize > size) {
			LogError("[DC Save] {} is damaged", fileName);
			return;
		}
		entry.packed.reset(new std::byte[entry.packedSize]);
		entry.best = true;
		std::memcpy(entry.packed.get(), blob.get() + offset, entry.packedSize);
		offset += entry.packedSize;
		Erase(archive, entry.name);
		archive.entries.push_back(std::move(entry));
	}
	Log("[DC Save] loaded {} from the memory card: {} entries", fileName, count);
}

Archive &GetArchive(std::string_view dir)
{
	for (Archive &archive : Archives) {
		if (archive.dir == dir)
			return archive;
	}
	Archive &archive = Archives.emplace_back();
	archive.dir = dir;
	for (uint8_t file = 0; file < NumCardFiles; file++)
		LoadCardFile(archive, static_cast<CardFile>(file));
	return archive;
}

/** Free blocks on the card, counting the blocks the file being replaced gives back. */
size_t BlocksAvailableFor(const std::string &fileName)
{
	maple_device_t *vmu = maple_enum_type(0, MAPLE_FUNC_MEMCARD);
	if (vmu == nullptr)
		return 0;
	const int freeBlocks = vmufs_free_blocks(vmu);
	size_t blocks = freeBlocks > 0 ? static_cast<size_t>(freeBlocks) : 0;
	const std::string path = std::string(GetVmuPath()) + fileName;
	const file_t fd = fs_open(path.c_str(), O_RDONLY);
	if (fd != FILEHND_INVALID) {
		const size_t total = fs_total(fd);
		fs_close(fd);
		if (total != static_cast<size_t>(-1))
			blocks += (total + 128 + 512 + VmuBlockSize - 1) / VmuBlockSize;
	}
	if (TestBlockLimit >= 0 && blocks > static_cast<size_t>(TestBlockLimit))
		blocks = static_cast<size_t>(TestBlockLimit);
	return blocks;
}

bool Pack(Entry &entry, const std::byte *data, size_t size, bool best)
{
	uLongf packedSize = compressBound(static_cast<uLong>(size));
	const std::unique_ptr<std::byte[]> scratch { new std::byte[packedSize] };
	if (compress2(reinterpret_cast<Bytef *>(scratch.get()), &packedSize, reinterpret_cast<const Bytef *>(data), static_cast<uLong>(size),
	        best ? Z_BEST_COMPRESSION : Z_DEFAULT_COMPRESSION)
	    != Z_OK)
		return false;
	entry.rawSize = static_cast<uint32_t>(size);
	entry.packedSize = static_cast<uint32_t>(packedSize);
	entry.packed.reset(new std::byte[packedSize]);
	entry.best = best;
	std::memcpy(entry.packed.get(), scratch.get(), packedSize);
	return true;
}

std::unique_ptr<std::byte[]> Unpack(const Entry &entry)
{
	std::unique_ptr<std::byte[]> result { new std::byte[entry.rawSize > 0 ? entry.rawSize : 1] };
	uLongf rawSize = entry.rawSize;
	if (entry.rawSize > 0
	    && (uncompress(reinterpret_cast<Bytef *>(result.get()), &rawSize, reinterpret_cast<const Bytef *>(entry.packed.get()), entry.packedSize) != Z_OK
	        || rawSize != entry.rawSize))
		return nullptr;
	return result;
}

bool CommitCardFile(Archive &archive, CardFile file)
{
	const std::string fileName = CardFileName(archive, file);
	uint32_t count = 0;
	size_t size = ContainerHeaderSize;
	for (Entry &entry : archive.entries) {
		if (IsTemp(entry.name) || CardFileOf(entry.name) != file)
			continue;
		// Levels are compressed quickly when the hero leaves them (best compression adds
		// 0.7 s to every level change for 8% less). What goes to the card is worth the time.
		if (!entry.best) {
			if (const std::unique_ptr<std::byte[]> raw = Unpack(entry); raw != nullptr)
				Pack(entry, raw.get(), entry.rawSize, /*best=*/true);
		}
		count++;
		size += ContainerEntrySize + entry.packedSize;
	}
	if (count == 0) {
		const std::string path = std::string(GetVmuPath()) + fileName;
		fs_unlink(path.c_str());
		return true;
	}

	// Check the space first: writing replaces the old file, and a failed write must not cost
	// the player the save that was there.
	const size_t blocksNeeded = (size + VmuFileOverhead + VmuBlockSize - 1) / VmuBlockSize;
	const size_t blocksAvailable = BlocksAvailableFor(fileName);
	if (blocksNeeded > blocksAvailable) {
		LogError("[DC Save] memory card full: {} needs {} blocks, {} available", fileName, blocksNeeded, blocksAvailable);
		LastProblem = StrCat("Memory card full: not saved (", blocksNeeded, " blocks needed, ", blocksAvailable, " free)");
		return false;
	}

	const std::unique_ptr<std::byte[]> blob { new std::byte[size] };
	std::memcpy(blob.get(), ContainerMagic, 4);
	WriteU32(blob.get() + 4, ContainerVersion);
	WriteU32(blob.get() + 8, count);
	std::byte *header = blob.get() + ContainerHeaderSize;
	std::byte *data = header + count * ContainerEntrySize;
	for (const Entry &entry : archive.entries) {
		if (IsTemp(entry.name) || CardFileOf(entry.name) != file)
			continue;
		std::memset(header, 0, NameSize);
		std::memcpy(header, entry.name.data(), std::min(entry.name.size(), NameSize));
		WriteU32(header + NameSize, entry.rawSize);
		WriteU32(header + NameSize + 4, entry.packedSize);
		header += ContainerEntrySize;
		std::memcpy(data, entry.packed.get(), entry.packedSize);
		data += entry.packedSize;
	}
	if (!WriteToVmu(GetVmuPath(), fileName.c_str(), blob.get(), size)) {
		LogError("[DC Save] writing {} to the memory card failed", fileName);
		LastProblem = "Memory card error: not saved";
		return false;
	}
	Log("[DC Save] {}: {} entries, {} bytes, {} blocks", fileName, count, size, blocksNeeded);
	return true;
}

} // namespace

bool SaveStoreHas(std::string_view archive, const char *name)
{
	return Find(GetArchive(archive), name) != nullptr;
}

std::unique_ptr<std::byte[]> SaveStoreRead(std::string_view archive, const char *name, size_t &size)
{
	size = 0;
	const Entry *entry = Find(GetArchive(archive), name);
	if (entry == nullptr)
		return nullptr;
	std::unique_ptr<std::byte[]> result = Unpack(*entry);
	if (result == nullptr) {
		LogError("[DC Save] {}{} does not decompress", archive, name);
		return nullptr;
	}
	size = entry->rawSize;
	return result;
}

bool SaveStoreWrite(std::string_view archive, const char *name, const std::byte *data, size_t size)
{
	Archive &target = GetArchive(archive);
	Entry entry;
	entry.name = name;
	if (!Pack(entry, data, size, /*best=*/!IsTemp(name))) {
		LogError("[DC Save] compressing {}{} failed", archive, name);
		return false;
	}
	Erase(target, name);
	target.entries.push_back(std::move(entry));
	MarkChanged(target, name);
	return true;
}

void SaveStoreRename(std::string_view archive, const char *from, const char *to)
{
	Archive &target = GetArchive(archive);
	if (Find(target, from) == nullptr)
		return;
	Erase(target, to);
	Find(target, from)->name = to;
	MarkChanged(target, from);
	MarkChanged(target, to);
}

void SaveStoreRemove(std::string_view archive, const char *name)
{
	Archive &target = GetArchive(archive);
	if (Find(target, name) == nullptr)
		return;
	Erase(target, name);
	MarkChanged(target, name);
}

void SaveStoreTrim(std::string_view keep)
{
	for (size_t i = 0; i < Archives.size();) {
		if (!Archives[i].written && Archives[i].dir != keep)
			Archives.erase(Archives.begin() + i);
		else
			i++;
	}
}

bool SaveStoreCommit(std::string_view archive)
{
	for (Archive &target : Archives) {
		if (target.dir != archive)
			continue;
		bool ok = true;
		for (uint8_t file = 0; file < NumCardFiles; file++) {
			if (!target.dirty[file])
				continue;
			if (!IsVmuAvailable()) {
				LogError("[DC Save] no memory card: {} is kept in memory only", CardFileName(target, static_cast<CardFile>(file)));
				LastProblem = "No memory card in controller A: not saved";
				ok = false;
			} else if (CommitCardFile(target, static_cast<CardFile>(file))) {
				target.dirty[file] = false;
			} else {
				ok = false;
			}
		}
		return ok;
	}
	return true;
}

std::string SaveStoreTakeProblem()
{
	std::string result = std::move(LastProblem);
	LastProblem.clear();
	return result;
}

void SaveStoreTestLimitBlocks(int blocks)
{
	TestBlockLimit = blocks;
}

void SaveStoreDelete(std::string_view archive)
{
	for (size_t i = 0; i < Archives.size(); i++) {
		if (Archives[i].dir != archive)
			continue;
		if (IsVmuAvailable()) {
			for (uint8_t file = 0; file < NumCardFiles; file++) {
				const std::string path = std::string(GetVmuPath()) + CardFileName(Archives[i], static_cast<CardFile>(file));
				fs_unlink(path.c_str());
			}
		}
		Archives.erase(Archives.begin() + i);
		return;
	}
	// not in RAM: remove the card files directly
	Archive probe;
	probe.dir = archive;
	if (IsVmuAvailable()) {
		for (uint8_t file = 0; file < NumCardFiles; file++) {
			const std::string path = std::string(GetVmuPath()) + CardFileName(probe, static_cast<CardFile>(file));
			fs_unlink(path.c_str());
		}
	}
}

} // namespace dc
} // namespace devilution

#endif
