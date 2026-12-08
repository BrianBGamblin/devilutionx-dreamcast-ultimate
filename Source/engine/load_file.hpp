#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#ifdef __DREAMCAST__
#include <type_traits>
#endif

#include <expected.hpp>

#include "appfat.h"
#include "engine/assets.hpp"
#include "headless_mode.hpp"
#include "mpq/mpq_common.hpp"
#include "utils/static_vector.hpp"
#include "utils/str_cat.hpp"

namespace devilution {

#ifdef __DREAMCAST__
namespace dc {
/**
 * Room for a large file (or a buffer made from one), from malloc: this C++ library has no
 * exceptions, so a `new` that finds no room stops the game, even `new (std::nothrow)`. What can
 * be loaded again later is let go until it fits; with still no room, OutOfRoomForFile.
 * Never null. The buffer may be given to a unique_ptr<T[]> (delete[] is free here).
 */
void *AllocateForFile(const char *path, std::size_t bytes);
/**
 * A large file found no room even after everything that can be loaded again was let go (main
 * memory in pieces): a level load is given up and the game goes back to the menu (see
 * ShowProgress); anywhere else the game stops with the reason on the screen.
 */
[[noreturn]] void OutOfRoomForFile(const char *path, std::size_t bytes);
} // namespace dc

/** `new T[count]` for a file's contents: with no room, not the end of the game (see above). */
template <typename T>
T *NewForFile(const char *path, std::size_t count)
{
	// (filled from the file's bytes, freed without destructors)
	static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T>);
	return static_cast<T *>(dc::AllocateForFile(path, count * sizeof(T)));
}
#endif

template <typename T>
tl::expected<void, std::string> LoadFileInMemWithStatus(const char *path, T *data)
{
	size_t size;
	AssetHandle handle = OpenAsset(path, size);
	if (!handle.ok()) {
		if (HeadlessMode) return {};
		return tl::make_unexpected(FailedToOpenFileErrorMessage(path, handle.error()));
	}
	if ((size % sizeof(T)) != 0) {
		return tl::make_unexpected(StrCat("File size does not align with type\n", path));
	}
	if (!handle.read(data, size)) {
		return tl::make_unexpected("handle.read failed");
	}
	return {};
}

template <typename T>
void LoadFileInMem(const char *path, T *data)
{
	const tl::expected<void, std::string> result = LoadFileInMemWithStatus<T>(path, data);
	if (!result.has_value()) app_fatal(result.error());
}

template <typename T>
tl::expected<void, std::string> LoadFileInMemWithStatus(const char *path, T *data, std::size_t count)
{
	AssetHandle handle = OpenAsset(path);
	if (!handle.ok()) {
		if (HeadlessMode) return {};
		return tl::make_unexpected(FailedToOpenFileErrorMessage(path, handle.error()));
	}
	if (!handle.read(data, count * sizeof(T))) {
		return tl::make_unexpected("handle.read failed");
	}
	return {};
}

template <typename T>
void LoadFileInMem(const char *path, T *data, std::size_t count)
{
	tl::expected<void, std::string> result = LoadFileInMemWithStatus<T>(path, data, count);
	if (!result.has_value()) app_fatal(result.error());
}

template <typename T>
bool LoadOptionalFileInMem(const char *path, T *data, std::size_t count)
{
	AssetHandle handle = OpenAsset(path);
	return handle.ok() && handle.read(data, count * sizeof(T));
}

template <typename T, std::size_t N>
tl::expected<void, std::string> LoadFileInMemWithStatus(const char *path, std::array<T, N> &data)
{
	return LoadFileInMemWithStatus(path, data.data(), N);
}

template <typename T, std::size_t N>
void LoadFileInMem(const char *path, std::array<T, N> &data)
{
	LoadFileInMem(path, data.data(), N);
}

template <typename T = std::byte>
tl::expected<std::unique_ptr<T[]>, std::string> LoadFileInMemWithStatus(const char *path, std::size_t *numRead = nullptr)
{
	size_t size;
	AssetHandle handle = OpenAsset(path, size);
	if (!handle.ok()) {
		if (HeadlessMode) return {};
		return tl::make_unexpected(FailedToOpenFileErrorMessage(path, handle.error()));
	}
	if ((size % sizeof(T)) != 0) {
		return tl::make_unexpected(StrCat("File size does not align with type\n", path));
	}

	if (numRead != nullptr)
		*numRead = size / sizeof(T);

#ifdef __DREAMCAST__
	std::unique_ptr<T[]> buf { NewForFile<T>(path, size / sizeof(T)) };
#else
	std::unique_ptr<T[]> buf { new T[size / sizeof(T)] };
#endif
	if (!handle.read(buf.get(), size)) {
		return tl::make_unexpected("handle.read failed");
	}
	return { std::move(buf) };
}

/**
 * @brief Load a file in to a buffer
 * @param path Path of file
 * @param numRead Number of T elements read
 * @return Buffer with content of file
 */
template <typename T = std::byte>
std::unique_ptr<T[]> LoadFileInMem(const char *path, std::size_t *numRead = nullptr)
{
	tl::expected<std::unique_ptr<T[]>, std::string> result = LoadFileInMemWithStatus<T>(path, numRead);
	if (!result.has_value()) app_fatal(result.error());
	return std::move(result).value();
}

/**
 * @brief Reads multiple files into a single buffer
 *
 * @tparam MaxFiles maximum number of files
 */
template <size_t MaxFiles>
struct MultiFileLoader {
	struct DefaultFilterFn {
		bool operator()(size_t i) const
		{
			return true;
		}
	};

	/**
	 * @param numFiles number of files to read
	 * @param pathFn a function that returns the path for the given index
	 * @param outOffsets a buffer index for the start of each file will be written here, then the total file size at the end.
	 * @param filterFn a function that returns whether to load a file for the given index
	 * @return std::unique_ptr<std::byte[]> the buffer with all the files
	 */
	template <typename PathFn, typename FilterFn = DefaultFilterFn>
	[[nodiscard]] std::unique_ptr<std::byte[]> operator()(size_t numFiles, PathFn &&pathFn, uint32_t *outOffsets,
	    FilterFn filterFn = DefaultFilterFn {})
	{
		StaticVector<std::array<char, MaxMpqPathSize>, MaxFiles> paths;
		StaticVector<AssetRef, MaxFiles> files;
		StaticVector<uint32_t, MaxFiles> sizes;
		size_t totalSize = 0;
		for (size_t i = 0, j = 0; i < numFiles; ++i) {
			if (!filterFn(i))
				continue;
			{
				const char *path = pathFn(i);
				paths.emplace_back();
				memcpy(paths.back().data(), path, strlen(path) + 1);
			}
			const char *path = paths.back().data();
			files.emplace_back(FindAsset(path));
			if (!ValidatAssetRef(path, files.back()))
				return nullptr;

			const size_t size = files.back().size();
			sizes.emplace_back(static_cast<uint32_t>(size));
			outOffsets[j] = static_cast<uint32_t>(totalSize);
			totalSize += size;
			++j;
		}
		outOffsets[files.size()] = static_cast<uint32_t>(totalSize);
#ifdef __DREAMCAST__
		std::unique_ptr<std::byte[]> buf { NewForFile<std::byte>(paths.empty() ? "" : paths[0].data(), totalSize) };
#else
		std::unique_ptr<std::byte[]> buf { new std::byte[totalSize] };
#endif
		for (size_t i = 0, j = 0; i < numFiles; ++i) {
			if (!filterFn(i))
				continue;
			AssetHandle handle = OpenAsset(std::move(files[j]));
			if (!handle.ok() || !handle.read(&buf[outOffsets[j]], sizes[j])) {
				FailedToOpenFileError(paths[j].data(), handle.error());
			}
			++j;
		}
		return buf;
	}
};

} // namespace devilution
