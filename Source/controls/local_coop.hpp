/**
 * @file controls/local_coop.hpp
 * @brief Several heroes on one console and one screen, each with its own controller
 *
 * A co-op game is an ordinary multiplayer session over the loopback provider in which more
 * than one of the players is local. The engine's rule "only MyPlayer's client decides what
 * happens to MyPlayer" is kept: whatever a local hero does (input, its own network messages,
 * its turn in the per-player game logic) runs inside a LocalPlayerScope, which makes that hero
 * MyPlayer for the duration. Code that asks whether some other party's action lands on a
 * player this console is responsible for (a monster's blow, a trap) asks IsLocalPlayer().
 */
#pragma once

#include <cstdint>

namespace devilution {

struct Player;

#ifdef __DREAMCAST__
#define DEVILUTIONX_LOCAL_COOP 1
#endif

#ifdef DEVILUTIONX_LOCAL_COOP

/** True if this console decides what happens to the player: MyPlayer and every hero who joined here. */
bool IsLocalPlayer(const Player &player);

/** True while more than one hero is being played on this console. */
bool IsLocalCoopActive();

/** Makes a local hero MyPlayer until the scope ends. Does nothing for MyPlayer itself. */
class LocalPlayerScope {
public:
	explicit LocalPlayerScope(Player &player);
	~LocalPlayerScope();
	LocalPlayerScope(const LocalPlayerScope &) = delete;
	LocalPlayerScope &operator=(const LocalPlayerScope &) = delete;

private:
	Player *savedPlayer_;
	uint8_t savedPlayerId_;
	bool active_;
};

/** Call when a session starts or ends: nobody but MyPlayer is local. */
void LocalCoopReset();

/** Call once per game tick, after the game logic: joins, and the other heroes' controllers. */
void LocalCoopProcessInput();

/** Prints a line per active player, for test scripts. */
void LocalCoopTestDump();

#else

bool IsLocalPlayer(const Player &player);
inline bool IsLocalCoopActive() { return false; }
class LocalPlayerScope {
public:
	explicit LocalPlayerScope(Player &) { }
};
inline void LocalCoopReset() { }
inline void LocalCoopProcessInput() { }

#endif

} // namespace devilution
