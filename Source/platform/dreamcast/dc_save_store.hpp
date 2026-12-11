/**
 * @file dc_save_store.hpp
 * @brief Dreamcast save storage: compressed entries in RAM, written to the memory card as a few small files per slot
 *
 * The engine treats a save as a folder of small files (hero, game, one file per visited level,
 * temporary copies of the levels visited since the last save). Here every such file is an entry
 * held zlib-compressed in main RAM (about 10 KB per visited level instead of the 170 KB the KOS
 * RAM disk used), and the memory card gets two files per save slot, written only when their
 * contents changed:
 *   <slot>.he  the hero (small; rewritten whenever the engine stores the hero)
 *   <slot>.ga  the saved game state (rewritten on Save Game)
 *   <slot>.l0 .. .l7, .s0 .. .s3  the visited levels, four to a file, and the quest levels;
 *              a save rewrites only the files whose levels changed
 * Temporary level copies ("temp...") never reach the card.
 *
 * An archive is named by the engine's save path prefix, e.g. "/ram/dvx_s0_".
 */
#pragma once

#ifdef __DREAMCAST__

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

namespace devilution {
namespace dc {

bool SaveStoreHas(std::string_view archive, const char *name);
std::unique_ptr<std::byte[]> SaveStoreRead(std::string_view archive, const char *name, size_t &size);
bool SaveStoreWrite(std::string_view archive, const char *name, const std::byte *data, size_t size);
void SaveStoreRename(std::string_view archive, const char *from, const char *to);
void SaveStoreRemove(std::string_view archive, const char *name);

/** Writes what changed to the memory card. False if the card write failed (the data stays in RAM). */
bool SaveStoreCommit(std::string_view archive);

/**
 * Drops archives that were only read (the other heroes shown in the hero list), keeping `keep`.
 * Until then they stay cached, so listing the heroes reads the memory card once.
 */
void SaveStoreTrim(std::string_view keep);

/**
 * Call when a game has ended and given its memory back: what the store keeps between games was
 * made during play, high in memory, where it splits the next game's free memory. Made again
 * now, it goes into the room lower down.
 */
void SaveStoreCompact();

/**
 * What went wrong with a memory card write since the last call, as a sentence for the player,
 * or an empty string. The game shows it instead of "Game saved".
 */
std::string SaveStoreTakeProblem();

/**
 * Another memory card is in use (dc_init.hpp, UseVmuCard): everything held of the old one is
 * dropped, to be read from the new one when next asked for. Not during a game.
 */
void SaveStoreCardChanged();

/** Test hook: pretend the card has at most this many blocks available (negative = no limit). */
void SaveStoreTestLimitBlocks(int blocks);

/** Deletes the archive from RAM and from the memory card. */
void SaveStoreDelete(std::string_view archive);

} // namespace dc
} // namespace devilution

#endif
