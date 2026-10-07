/**
 * @file pfile.h
 *
 * Interface of the save game encoding functionality.
 */
#pragma once

#include <cstdint>
#include <string>

#include <expected.hpp>

#include "DiabloUI/diabloui.h"
#include "player.h"

#ifdef UNPACKED_SAVES
#include "utils/file_util.h"
#ifdef __DREAMCAST__
#include "platform/dreamcast/dc_save_store.hpp"
#endif
#else
#include "mpq/mpq_reader.hpp"
#include "mpq/mpq_writer.hpp"
#endif

namespace devilution {

#define MAX_CHARACTERS 99

extern bool gbValidSaveFile;

#ifdef UNPACKED_SAVES
struct SaveReader {
	explicit SaveReader(std::string &&dir)
	    : dir_(std::move(dir))
	{
	}

	const std::string &dir() const
	{
		return dir_;
	}

	std::unique_ptr<std::byte[]> ReadFile(const char *filename, std::size_t &fileSize, int32_t &error);

	bool HasFile(const char *path);

private:
	std::string dir_;
};

struct SaveWriter {
	explicit SaveWriter(std::string &&dir)
	    : dir_(std::move(dir))
	{
	}

	bool WriteFile(const char *filename, const std::byte *data, size_t size);

#ifdef __DREAMCAST__
	// Entries live in the Dreamcast save store; what changed goes to the memory card when the
	// writer is done.
	~SaveWriter()
	{
		dc::SaveStoreCommit(dir_);
	}

	bool HasFile(const char *path)
	{
		return dc::SaveStoreHas(dir_, path);
	}

	void RenameFile(const char *from, const char *to)
	{
		dc::SaveStoreRename(dir_, from, to);
	}

	void RemoveHashEntry(const char *path)
	{
		dc::SaveStoreRemove(dir_, path);
	}
#else
	bool HasFile(const char *path)
	{
		return ::devilution::FileExists((dir_ + path).c_str());
	}

	void RenameFile(const char *from, const char *to)
	{
		::devilution::RenameFile((dir_ + from).c_str(), (dir_ + to).c_str());
	}

	void RemoveHashEntry(const char *path)
	{
		RemoveFile((dir_ + path).c_str());
	}
#endif

	void RemoveHashEntries(bool (*fnGetName)(uint8_t, char *));

private:
	std::string dir_;
};

#else
using SaveReader = MpqArchive;
using SaveWriter = MpqWriter;
#endif

/**
 * @brief Comparison result of pfile_compare_hero_demo
 */
struct HeroCompareResult {
	enum Status : uint8_t {
		ReferenceNotFound,
		Same,
		Difference,
	};
	Status status;
	std::string message;
};

std::optional<SaveReader> OpenSaveArchive(uint32_t saveNum);
std::optional<SaveReader> OpenStashArchive();
const char *pfile_get_password();
std::unique_ptr<std::byte[]> ReadArchive(SaveReader &archive, const char *pszName, size_t *pdwLen = nullptr);
void pfile_write_hero(bool writeGameData = false);

#ifndef DISABLE_DEMOMODE
/**
 * @brief Save a reference game-state (save game) for the demo recording
 * @param demo that is recorded
 */
void pfile_write_hero_demo(int demo);
/**
 * @brief Compares the actual game-state (savegame) with a reference game-state (save game from demo recording)
 * @param demo for the comparison
 * @param logDetails in case of a difference log details
 * @return The comparison result.
 */
HeroCompareResult pfile_compare_hero_demo(int demo, bool logDetails);
#endif

void sfile_write_stash();
bool pfile_ui_set_hero_infos(bool (*uiAddHeroInfo)(_uiheroinfo *));
void pfile_ui_set_class_stats(HeroClass playerClass, _uidefaultstats *classStats);
uint32_t pfile_ui_get_first_unused_save_num();
bool pfile_ui_save_create(_uiheroinfo *heroinfo);
bool pfile_delete_save(_uiheroinfo *heroInfo);
void pfile_read_player_from_save(uint32_t saveNum, Player &player);

/** A saved hero as the co-op join box lists it. */
struct CoopSavedHero {
	uint32_t saveNumber;
	char name[PlayerNameLength];
	HeroClass heroClass;
	uint8_t level;
};

/**
 * The heroes saved for the current kind of game (multiplayer), read without touching
 * Players[]: the menu's own listing uses Players[0] as scratch space, which a running game
 * cannot afford. Returns how many were written to `heroes`.
 */
size_t pfile_coop_list_heroes(CoopSavedHero *heroes, size_t max);

/** Loads a saved hero into a player slot of a running game. False if it cannot be read. */
bool pfile_coop_read_hero(uint32_t saveNum, Player &player);

/** Saves a new hero to the first free slot. False if there is none or the card is full. */
bool pfile_coop_create_hero(Player &player, uint32_t &saveNum);
void pfile_save_level();
tl::expected<void, std::string> pfile_convert_levels();
void pfile_remove_temp_files();
std::unique_ptr<std::byte[]> pfile_read(const char *pszName, size_t *pdwLen);
void pfile_update(bool forceSave);

} // namespace devilution
