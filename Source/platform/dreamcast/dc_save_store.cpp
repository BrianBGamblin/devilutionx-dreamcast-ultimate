/**
 * @file dc_save_store.cpp
 * @brief Dreamcast save storage: compressed entries in RAM, written to the memory card as two files per slot
 */

#ifdef __DREAMCAST__

#include "dc_save_store.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <zlib.h>

#include <dc/maple.h>
#include <dc/vmufs.h>
#include <kos/fs.h>

#include "dc_init.hpp"
#include "dc_save_codec.hpp"
#include "utils/language.h"
#include "utils/log.hpp"
#include "utils/str_cat.hpp"

namespace devilution {

/** The dungeon level the hero is on (levels/gendung.h, out of this library's include path). */
extern uint8_t currlevel;

namespace dc {

namespace {

constexpr char ContainerMagic[4] = { 'D', 'V', 'X', 'A' };
constexpr uint32_t ContainerVersion = 1;
constexpr size_t NameSize = 20;
constexpr size_t ContainerHeaderSize = 12;
constexpr size_t ContainerEntrySize = NameSize + 8;
constexpr size_t VmuBlockSize = 512;

/**
 * The memory card files of a save slot: the hero, the game state, then the visited levels in
 * groups of four, and the quest levels. A card writes about ten blocks a second, so a save
 * rewrites only the groups holding levels that changed since the last one: a few seconds
 * however far the game has got, where one file for everything took 17 s by level 15.
 */
using CardFile = uint8_t;
constexpr CardFile HeroFile = 0;
constexpr CardFile GameFile = 1;
constexpr CardFile FirstLevelFile = 2;
constexpr CardFile NumLevelFiles = 8;
constexpr CardFile FirstSetLevelFile = FirstLevelFile + NumLevelFiles;
constexpr CardFile NumSetLevelFiles = 4;
constexpr CardFile NumCardFiles = FirstSetLevelFile + NumSetLevelFiles;
constexpr unsigned LevelsPerFile = 4;
constexpr const char *CardFileSuffix[NumCardFiles] = {
	".he", ".ga", ".l0", ".l1", ".l2", ".l3", ".l4", ".l5", ".l6", ".l7", ".s0", ".s1", ".s2", ".s3"
};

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
	bool dirty[NumCardFiles] = {};
	/** Written to in this session: it is the game being played, so it stays in RAM. */
	bool written = false;
};

std::vector<Archive> Archives;
std::string LastProblem;
/** Levels left out of saves because the card was full, since the player was last told. */
std::vector<int> LevelsLeftOut;
/** Names of the files on the card, read once and kept current as we write and delete. */
std::vector<std::string> CardDirectory;
bool CardDirectoryKnown = false;
int TestBlockLimit = -1;

bool IsTemp(std::string_view name)
{
	return name.substr(0, 4) == "temp";
}

CardFile CardFileOf(std::string_view name)
{
	if (name == "game" || name == "levelseeds" || name == "additionalMissiles")
		return GameFile;
	// "perml07": level 7; "perms02": quest level 2
	if (name.size() == 7 && name.substr(0, 4) == "perm" && name[5] >= '0' && name[5] <= '9' && name[6] >= '0' && name[6] <= '9') {
		const unsigned number = static_cast<unsigned>(name[5] - '0') * 10 + static_cast<unsigned>(name[6] - '0');
		const unsigned group = number / LevelsPerFile;
		if (name[4] == 'l')
			return static_cast<CardFile>(FirstLevelFile + std::min<unsigned>(group, NumLevelFiles - 1));
		return static_cast<CardFile>(FirstSetLevelFile + std::min<unsigned>(group, NumSetLevelFiles - 1));
	}
	if (name.substr(0, 4) == "perm")
		return GameFile;
	return HeroFile;
}

bool CardHasFile(const std::string &fileName)
{
	if (!CardDirectoryKnown) {
		CardDirectory.clear();
		std::string dir = GetVmuPath();
		while (!dir.empty() && dir.back() == '/')
			dir.pop_back();
		const file_t fd = fs_open(dir.c_str(), O_RDONLY | O_DIR);
		if (fd != FILEHND_INVALID) {
			while (const dirent_t *entry = fs_readdir(fd))
				CardDirectory.emplace_back(entry->name);
			fs_close(fd);
		}
		CardDirectoryKnown = true;
	}
	return std::find(CardDirectory.begin(), CardDirectory.end(), fileName) != CardDirectory.end();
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
	if (!CardHasFile(fileName))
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
		// An entry found in another file than the one it belongs to now (a save made before
		// the levels got files of their own): rewrite both files at the next save.
		if (const CardFile home = CardFileOf(entry.name); home != file) {
			archive.dirty[home] = true;
			archive.dirty[file] = true;
		}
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

/** Blocks the file occupies on the card now (0 if it is not there). */
size_t BlocksOnCard(const std::string &fileName)
{
	if (!CardHasFile(fileName))
		return 0;
	const std::string path = std::string(GetVmuPath()) + fileName;
	const file_t fd = fs_open(path.c_str(), O_RDONLY);
	if (fd == FILEHND_INVALID)
		return 0;
	const size_t total = fs_total(fd);
	fs_close(fd);
	// KallistiOS gives the whole file in blocks, its package header and icon included (adding
	// them again counted each file a block or two large: a full card passed the check for the
	// whole save, then a file of it did not fit).
	return total != static_cast<size_t>(-1) ? (total + VmuBlockSize - 1) / VmuBlockSize : 0;
}

size_t FreeBlocksOnCard()
{
	return static_cast<size_t>(VmuFreeBlocks());
}

/** Free blocks on the card, counting the blocks the file being replaced gives back. */
size_t BlocksAvailableFor(const std::string &fileName)
{
	size_t blocks = FreeBlocksOnCard() + BlocksOnCard(fileName);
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

/**
 * Gets the entries of a card file ready to be written and returns the size of the container
 * (0 when the file has no entries and should not exist).
 */
size_t PrepareCardFile(Archive &archive, CardFile file, uint32_t &count)
{
	count = 0;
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
	return count != 0 ? size : 0;
}

size_t BlocksFor(size_t containerSize)
{
	// KallistiOS grows the file's data in whole blocks as it is written, then puts the package
	// header and icon (640 bytes) in front and pads again: data blocks + 2. (Header, icon and data
	// added up and padded once came a block short, and the old file is gone before a new one that
	// does not fit fails.) The "DXZ1" wrapper's own pass can only make the data smaller.
	return containerSize != 0 ? (containerSize + 16 + VmuBlockSize - 1) / VmuBlockSize + 2 : 0;
}

bool CommitCardFile(Archive &archive, CardFile file)
{
	const std::string fileName = CardFileName(archive, file);
	uint32_t count = 0;
	const size_t size = PrepareCardFile(archive, file, count);
	if (count == 0) {
		if (CardHasFile(fileName)) {
			const std::string path = std::string(GetVmuPath()) + fileName;
			fs_unlink(path.c_str());
			CardDirectoryKnown = false;
		}
		return true;
	}

	// Check the space first: writing replaces the old file, and a failed write must not cost
	// the player the save that was there.
	const size_t blocksNeeded = BlocksFor(size);
	const size_t blocksAvailable = BlocksAvailableFor(fileName);
	if (blocksNeeded > blocksAvailable) {
		LogError("[DC Save] memory card full: {} needs {} blocks, {} available", fileName, blocksNeeded, blocksAvailable);
		LastProblem = fmt::format(fmt::runtime(_("Memory card full: not saved ({:d} blocks needed, {:d} free)")), blocksNeeded, blocksAvailable);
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
	CardDirectoryKnown = false;
	if (!WriteToVmu(GetVmuPath(), fileName.c_str(), blob.get(), size)) {
		LogError("[DC Save] writing {} to the memory card failed", fileName);
		LastProblem = _("Memory card error: not saved");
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

namespace {

/** Counts the bytes of what is put (no buffer), or copies them to the buffer. */
struct PutBytes {
	std::byte *to;
	size_t size = 0;

	void Bytes(const void *data, size_t count)
	{
		if (to != nullptr && count != 0)
			std::memcpy(to + size, data, count);
		size += count;
	}
	void Number(uint32_t value)
	{
		Bytes(&value, sizeof(value));
	}
	void Text(const std::string &text)
	{
		Number(static_cast<uint32_t>(text.size()));
		Bytes(text.data(), text.size());
	}
};

struct TakeBytes {
	const std::byte *from;

	void Bytes(void *data, size_t count)
	{
		if (count != 0)
			std::memcpy(data, from, count);
		from += count;
	}
	uint32_t Number()
	{
		uint32_t value;
		Bytes(&value, sizeof(value));
		return value;
	}
	std::string Text()
	{
		const uint32_t length = Number();
		std::string text(reinterpret_cast<const char *>(from), length);
		from += length;
		return text;
	}
};

void PutSaveStore(PutBytes &out)
{
	out.Number(static_cast<uint32_t>(Archives.size()));
	for (const Archive &archive : Archives) {
		out.Text(archive.dir);
		out.Bytes(archive.dirty, sizeof(archive.dirty));
		out.Number(archive.written ? 1 : 0);
		out.Number(static_cast<uint32_t>(archive.entries.size()));
		for (const Entry &entry : archive.entries) {
			out.Text(entry.name);
			out.Number(entry.packedSize);
			out.Number(entry.rawSize);
			out.Number(entry.best ? 1 : 0);
			out.Number(entry.packed != nullptr ? 1 : 0);
			if (entry.packed != nullptr)
				out.Bytes(entry.packed.get(), entry.packedSize);
		}
	}
	out.Number(static_cast<uint32_t>(CardDirectory.size()));
	for (const std::string &name : CardDirectory)
		out.Text(name);
	out.Number(static_cast<uint32_t>(LevelsLeftOut.size()));
	for (const int level : LevelsLeftOut)
		out.Number(static_cast<uint32_t>(level));
}

void TakeSaveStore(TakeBytes &in)
{
	const uint32_t archives = in.Number();
	Archives.reserve(archives);
	for (uint32_t i = 0; i < archives; i++) {
		Archive &archive = Archives.emplace_back();
		archive.dir = in.Text();
		in.Bytes(archive.dirty, sizeof(archive.dirty));
		archive.written = in.Number() != 0;
		const uint32_t entries = in.Number();
		archive.entries.reserve(entries);
		for (uint32_t j = 0; j < entries; j++) {
			Entry &entry = archive.entries.emplace_back();
			entry.name = in.Text();
			entry.packedSize = in.Number();
			entry.rawSize = in.Number();
			entry.best = in.Number() != 0;
			if (in.Number() != 0) {
				entry.packed.reset(new std::byte[entry.packedSize > 0 ? entry.packedSize : 1]);
				in.Bytes(entry.packed.get(), entry.packedSize);
			}
		}
	}
	const uint32_t names = in.Number();
	CardDirectory.reserve(names);
	for (uint32_t i = 0; i < names; i++)
		CardDirectory.emplace_back(in.Text());
	const uint32_t levels = in.Number();
	LevelsLeftOut.reserve(levels);
	for (uint32_t i = 0; i < levels; i++)
		LevelsLeftOut.push_back(static_cast<int>(in.Number()));
}

} // namespace

void SaveStoreCompact()
{
	// What a game saved was packed while its level was loaded, so it sits high in the heap, and it
	// is kept (the card is slow to read). Made again piece by piece, a new piece went to the gap
	// that fitted it best, which now and then was a small one between the old pieces, as high as
	// they were: the next game's free memory was in two pieces (a co-op town after a single player
	// game: 4.1 MB in one piece, not 5.7). So all of it goes into one block first, the pieces are
	// given back, and they are made again once the heap has joined what is free: with the old
	// pieces gone there is no gap up there, only the heap's open end, which is used last.
	PutBytes count { nullptr };
	PutSaveStore(count);
	std::byte *kept = static_cast<std::byte *>(std::malloc(count.size));
	if (kept == nullptr)
		return;
	PutBytes out { kept };
	PutSaveStore(out);

	// (shrink_to_fit() does nothing without exceptions)
	std::vector<Archive>().swap(Archives);
	std::vector<std::string>().swap(CardDirectory);
	std::vector<int>().swap(LevelsLeftOut);
	// A small block that is given back is kept as it is for the next request of its size
	// (dlmalloc's "fast bins"); a request for a large block makes the heap join what is free.
	// (volatile: the compiler takes out a request whose block is given straight back)
	void *volatile joined = std::malloc(4096);
	std::free(joined);

	TakeBytes in { kept };
	TakeSaveStore(in);
	std::free(kept);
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
		// All of it has to fit before any of it is written: half a save (new levels, old game
		// state) would be worse than none.
		if (IsVmuAvailable()) {
			size_t needed = 0;
			size_t available = 0;
			const auto measure = [&]() {
				needed = 0;
				available = FreeBlocksOnCard();
				for (uint8_t file = 0; file < NumCardFiles; file++) {
					if (!target.dirty[file])
						continue;
					uint32_t count = 0;
					needed += BlocksFor(PrepareCardFile(target, file, count));
					available += BlocksOnCard(CardFileName(target, file));
				}
				if (TestBlockLimit >= 0 && available > static_cast<size_t>(TestBlockLimit))
					available = static_cast<size_t>(TestBlockLimit);
			};
			measure();
			// A whole game's levels can outgrow one card (Hellfire's 24, littered with drops:
			// about 270 blocks of 200). Rather than refuse the save, the levels farthest from the
			// hero are left out of it; the game makes them afresh on the next visit, as a new
			// multiplayer game does. Town, quest levels and the hero's own level always stay.
			while (needed > available) {
				Entry *farthest = nullptr;
				int farthestLevel = 0;
				for (Entry &entry : target.entries) {
					const std::string &name = entry.name;
					if (name.size() != 7 || name.compare(0, 5, "perml") != 0 || name[5] < '0' || name[5] > '9' || name[6] < '0' || name[6] > '9')
						continue;
					const int level = (name[5] - '0') * 10 + (name[6] - '0');
					if (level == 0 || level == currlevel)
						continue;
					if (farthest == nullptr || std::abs(level - currlevel) > std::abs(farthestLevel - currlevel)) {
						farthest = &entry;
						farthestLevel = level;
					}
				}
				if (farthest == nullptr)
					break;
				const std::string name = farthest->name;
				target.dirty[CardFileOf(name)] = true;
				Erase(target, name);
				LevelsLeftOut.push_back(farthestLevel);
				LogError("[DC Save] memory card full: level {} left out of the save (made afresh on the next visit)", farthestLevel);
				measure();
			}
			if (needed > available) {
				LogError("[DC Save] memory card full: the save needs {} blocks, {} available", needed, available);
				LastProblem = fmt::format(fmt::runtime(_("Memory card full: not saved ({:d} blocks needed, {:d} free)")), needed, available);
				return false;
			}
		}
		// Files that shrink first: the save fits as a whole, but a file that grows is written
		// whole before the old one goes, so it needs the blocks the others give back.
		uint8_t order[NumCardFiles];
		int growth[NumCardFiles] = {};
		for (uint8_t file = 0; file < NumCardFiles; file++) {
			order[file] = file;
			if (target.dirty[file] && IsVmuAvailable()) {
				uint32_t count = 0;
				growth[file] = static_cast<int>(BlocksFor(PrepareCardFile(target, file, count))) - static_cast<int>(BlocksOnCard(CardFileName(target, file)));
			}
		}
		std::stable_sort(order, order + NumCardFiles, [&](uint8_t a, uint8_t b) { return growth[a] < growth[b]; });
		for (const uint8_t file : order) {
			if (!target.dirty[file])
				continue;
			if (!IsVmuAvailable()) {
				LogError("[DC Save] no memory card: {} is kept in memory only", CardFileName(target, static_cast<CardFile>(file)));
				LastProblem = _("No memory card in controller A: not saved");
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
	if (result.empty() && !LevelsLeftOut.empty()) {
		std::sort(LevelsLeftOut.begin(), LevelsLeftOut.end());
		std::string levels;
		for (size_t i = 0; i < LevelsLeftOut.size(); i++)
			StrAppend(levels, i == 0 ? "" : ", ", LevelsLeftOut[i]);
		result = fmt::format(fmt::runtime(ngettext("Saved. Memory card full: level {:s} will be new when you return",
		                         "Saved. Memory card full: levels {:s} will be new when you return", static_cast<int>(LevelsLeftOut.size()))),
		    levels);
	}
	LevelsLeftOut.clear();
	return result;
}

void SaveStoreCardChanged()
{
	std::vector<Archive>().swap(Archives); // (shrink_to_fit() does nothing without exceptions)
	CardDirectory.clear();
	CardDirectoryKnown = false;
	LastProblem.clear();
	LevelsLeftOut.clear();
}

void SaveStoreTestLimitBlocks(int blocks)
{
	TestBlockLimit = blocks;
}

void SaveStoreDelete(std::string_view archive)
{
	CardDirectoryKnown = false;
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
