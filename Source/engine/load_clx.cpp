#include "engine/load_clx.hpp"

#include <cstddef>
#include <cstdint>

#include <expected.hpp>

#include "appfat.h"
#include "engine/assets.hpp"
#include "engine/load_file.hpp"
#include "utils/endian_read.hpp"
#include "utils/str_cat.hpp"

#ifdef __DREAMCAST__
#include <cstdio>
#include <cstring>

extern "C" void dc_iso_forget_data(void);
#endif

namespace devilution {

#ifdef __DREAMCAST__
namespace dc {
int TestDamageClx = 0;
unsigned DamagedClxReads = 0;
unsigned DamagedClxGivenUp = 0;
} // namespace dc

namespace {

/** How often a file is read before it is given up as unreadable. */
constexpr int ClxReadAttempts = 3;

/** One sprite list in `size` bytes: its offsets start after the table, never go back and end at `size`. */
bool ClxListIsSound(const uint8_t *data, size_t size)
{
	if (size < 12)
		return false;
	const uint32_t numSprites = LoadLE32(data);
	if (numSprites < 1 || numSprites > 65535)
		return false;
	const size_t tableEnd = 4 + 4 * (static_cast<size_t>(numSprites) + 1);
	if (tableEnd > size)
		return false;
	uint32_t previous = LoadLE32(&data[4]);
	if (previous != tableEnd)
		return false;
	for (uint32_t i = 1; i <= numSprites; i++) {
		const uint32_t offset = LoadLE32(&data[4 + 4 * i]);
		if (offset < previous)
			return false;
		previous = offset;
	}
	return previous == size;
}

/**
 * Whether what came off the disc has the shape of a CLX file (a sprite list, or a sheet of
 * them), every offset inside the file. A burned disc can give back a file that is not what was
 * written (a player's console stopped at the title screen: Hellfire's title art, read from the
 * end of the disc, claimed to be far larger than memory). Every CLX file of Diablo and Hellfire
 * passes this.
 */
bool ClxDataIsSound(const char *path, uint8_t *data, size_t size, int attempt)
{
	if (dc::TestDamageClx == 1 && attempt == 0 && size >= 12)
		std::memset(data + 4, 0xA5, 8);
	if (dc::TestDamageClx == 2 && size >= 12 && (std::strstr(path, "logo1") != nullptr || std::strstr(path, "title") != nullptr))
		std::memset(data + 4, 0xA5, 8);
	bool sound = ClxListIsSound(data, size);
	if (!sound && size >= 16) {
		const uint32_t first = LoadLE32(data);
		sound = first >= 4 && first % 4 == 0 && first <= size - 12;
		const uint32_t numLists = first / 4;
		for (uint32_t i = 0; sound && i < numLists; i++) {
			const uint32_t start = LoadLE32(&data[4 * i]);
			const uint32_t end = i + 1 < numLists ? LoadLE32(&data[4 * (i + 1)]) : static_cast<uint32_t>(size);
			sound = start < end && end <= size && ClxListIsSound(&data[start], end - start);
		}
	}
	if (!sound) {
		dc::DamagedClxReads++;
		std::printf("DISC damaged data in %s (%u bytes), read %d of %d\n", path, static_cast<unsigned>(size), attempt + 1, ClxReadAttempts);
	}
	return sound;
}

} // namespace
#endif

OptionalOwnedClxSpriteListOrSheet LoadOptionalClxListOrSheet(const char *path)
{
#ifdef __DREAMCAST__
	// Read again when the drive reports an error or the data is not a CLX file, each time from
	// the drive itself; then the picture is left out, as if it were not on the disc.
	for (int attempt = 0; attempt < ClxReadAttempts; attempt++) {
		AssetRef ref = FindAsset(path);
		if (!ref.ok())
			return std::nullopt;
		const size_t size = ref.size();
		std::unique_ptr<uint8_t[]> data { NewForFile<uint8_t>(path, size) };
		{
			AssetHandle handle = OpenAsset(std::move(ref));
			if (handle.ok() && handle.read(data.get(), size) && ClxDataIsSound(path, data.get(), size, attempt))
				return OwnedClxSpriteListOrSheet::FromBuffer(std::move(data), size);
		}
		data = nullptr;
		dc_iso_forget_data();
	}
	dc::DamagedClxGivenUp++;
	std::printf("DISC gave up on %s\n", path);
	return std::nullopt;
#else
	AssetRef ref = FindAsset(path);
	if (!ref.ok())
		return std::nullopt;
	const size_t size = ref.size();
	std::unique_ptr<uint8_t[]> data { new uint8_t[size] };
	{
		AssetHandle handle = OpenAsset(std::move(ref));
		if (!handle.ok() || !handle.read(data.get(), size))
			return std::nullopt;
	}
	return OwnedClxSpriteListOrSheet::FromBuffer(std::move(data), size);
#endif
}

tl::expected<OwnedClxSpriteListOrSheet, std::string> LoadClxListOrSheetWithStatus(const char *path)
{
#ifdef __DREAMCAST__
	std::string problem;
	for (int attempt = 0; attempt < ClxReadAttempts; attempt++) {
		size_t size;
		tl::expected<std::unique_ptr<uint8_t[]>, std::string> data = LoadFileInMemWithStatus<uint8_t>(path, &size);
		if (data.has_value() && ClxDataIsSound(path, data.value().get(), size, attempt))
			return OwnedClxSpriteListOrSheet::FromBuffer(std::move(data).value(), size);
		problem = data.has_value() ? StrCat("The disc gave back damaged data for\n", path, "\n\nThe disc may be scratched or badly burned.") : std::move(data).error();
		dc_iso_forget_data();
	}
	dc::DamagedClxGivenUp++;
	std::printf("DISC gave up on %s\n", path);
	return tl::make_unexpected(std::move(problem));
#else
	size_t size;
	tl::expected<std::unique_ptr<uint8_t[]>, std::string> data = LoadFileInMemWithStatus<uint8_t>(path, &size);
	if (!data.has_value()) return tl::make_unexpected(std::move(data).error());
	return OwnedClxSpriteListOrSheet::FromBuffer(std::move(data).value(), size);
#endif
}

OwnedClxSpriteListOrSheet LoadClxListOrSheet(const char *path)
{
	tl::expected<OwnedClxSpriteListOrSheet, std::string> result = LoadClxListOrSheetWithStatus(path);
	if (!result.has_value()) app_fatal(result.error());
	return std::move(result).value();
}

} // namespace devilution
