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

#include "engine/displacement.hpp"
#include "engine/point.hpp"

namespace devilution {

struct Player;
struct Surface;
struct CoopPointer;
} // namespace devilution

union SDL_Event;

namespace devilution {

#ifdef __DREAMCAST__
#define DEVILUTIONX_LOCAL_COOP 1
#endif

#ifdef DEVILUTIONX_LOCAL_COOP

/** True if this console decides what happens to the player: MyPlayer and every hero who joined here. */
bool IsLocalPlayer(const Player &player);

/** True while more than one hero is being played on this console. */
bool IsLocalCoopActive();

/** True when no local hero is alive: only then is the game over for this console. */
bool LocalCoopAllDead();

/**
 * Makes a local hero MyPlayer until the scope ends. Does nothing for MyPlayer itself or for a
 * player who is not local, so it can be put wherever something happens to "a player".
 */
class LocalPlayerScope {
public:
	explicit LocalPlayerScope(Player &player);
	~LocalPlayerScope();
	LocalPlayerScope(const LocalPlayerScope &) = delete;

	/** True while some local hero other than player 1 is standing in as MyPlayer. */
	static bool IsActive();
	LocalPlayerScope &operator=(const LocalPlayerScope &) = delete;

private:
	Player *savedPlayer_;
	uint8_t savedPlayerId_;
	bool active_;
};

/**
 * The shared camera: the middle of the living local heroes, as the tile to centre the view
 * on and the pixels to shift the scene by. Returns false when co-op is not active.
 */
bool LocalCoopView(Point &viewTile, Displacement &sceneOffset);

/** Call once before a frame is drawn: the shared camera follows the heroes. */
void LocalCoopMoveCamera();

/**
 * A hero can be played with the keyboard and mouse instead of a controller: F2 on the keyboard
 * opens the join box (left and right pick, Enter joins, Esc closes it). Until then the keyboard
 * and mouse are the panel holder's, beside its controller, as in a game for one.
 *
 * Give every keyboard and mouse event of the game to this first. It returns true when the event
 * is that hero's own while it does not hold the main panel (or the join box's), and is not to go
 * anywhere else; false when it is the panel holder's, as always.
 */
bool LocalCoopKeyboardMouseEvent(const SDL_Event &event);

/** True while the hero played with the keyboard and mouse holds the main panel. */
bool LocalCoopKeyboardHeroHolds();

/**
 * What the own pointer of a hero is on: for the hero played with the keyboard and mouse while it
 * does not hold the main panel; nullptr for everybody else (the holder's pointer is the game's).
 */
const CoopPointer *LocalCoopOwnPointer(const Player &player);

/**
 * The leash: whether a local hero may step onto `tile`. A step that would take the party
 * further apart than the screen shows is refused; one that brings it together never is.
 */
bool LocalCoopMayStep(const Player &player, Point tile);

/**
 * One screen, one level: call when a local hero starts a level change (stairs, portal, restart
 * in town). Every other local hero is taken along. A fallen one stays where it fell, on that
 * level; with `restartInTown` (the whole party fell and restarts in town) it gets up and comes too.
 */
void LocalCoopFollow(const Player &leader, bool restartInTown = false);

/**
 * The whole party fell and restarts in town (rhyon1024-max's rule): what each hero wears and
 * holds stays on the floor where that hero fell, to be fetched; the inventory and belt are kept.
 * Call before the heroes leave their levels.
 */
void LocalCoopLeaveGear();

/** Call when the new level is loaded: the heroes who were taken along arrive too. */
void LocalCoopArrive();

/**
 * Call when the game is left, before the heroes are saved: a fallen hero leaves as if it had
 * restarted in town (one point of life, no mana), so it does not come back dead next time.
 */
void LocalCoopRestartFallen();

/**
 * The main panel, its side panels, the shops and the full control scheme belong to one hero
 * at a time: MyPlayer outside any scope. Another local hero asks for them with Start on its
 * controller (pressed and let go without a trigger: Start + L and Start + R are the holder's
 * performance meter and Zoom), or by walking up to a townsperson; it gets them at the end of
 * the tick if the holder has nothing open. The request is dropped otherwise.
 */
void LocalCoopRequestPanel(const Player &player);

/**
 * A local hero who does not hold the main panel cast a spell that is finished in the
 * inventory (repair, recharge, identify). The inventory and the cursor on screen are the
 * holder's, so the hero is handed the panel first, as with Start, and then its own inventory
 * opens with that cursor. If the holder has something open for the next two seconds the
 * spell comes to nothing and a message says so.
 */
void LocalCoopRequestPanelCursor(const Player &player, int cursor);

/**
 * Where a local hero is saved: false if it has no slot on the card (and is not saved).
 */
bool LocalCoopSaveNumber(const Player &player, uint32_t &saveNumber);

/**
 * Name, life and mana of the local heroes who do not hold the main panel (its globes show
 * the holder's), in the top right corner of the view.
 */
void LocalCoopDrawHud(const Surface &out);

/** The top edge of the strips of the heroes without the main panel, or -1 when none is on the screen. */
int LocalCoopStripTop();

/**
 * True while every local hero has a small panel of its own along the bottom of the screen and the
 * main panel is away: two or three heroes on this console and nothing open that needs the main
 * panel. The design is Yuri Pourre's (DevilutionX pull request 8354), shown at two thirds.
 */
bool LocalCoopSmallPanels();
/** The height of that row on the screen: a line for what each hero is aiming at, over the panels themselves. */
constexpr int LocalCoopPanelRowHeight = 72;
/**
 * The panel height the camera leaves out when it centres the view: while two or more heroes play
 * here, that of the small panels' row, whether the row or the main panel is up, so the picture does
 * not move when a menu opens or closes; otherwise `panelHeight`, the main panel's.
 */
int LocalCoopCameraPanelHeight(int panelHeight);
/** Call before a frame is drawn: changes between the main panel and the small panels when needed. */
void LocalCoopUpdateLayout();
/** Draws the row of small panels (only while LocalCoopSmallPanels). */
void LocalCoopDrawPanels(const Surface &out);

/** Call when a session starts or ends: nobody but MyPlayer is local. */
void LocalCoopReset();

/** Call once per game tick, after the game logic: joins, and the other heroes' controllers. */
void LocalCoopProcessInput();

/** Prints a line per active player, for test scripts. */
void LocalCoopTestDump();

/** Test scripts: the pointer of the hero on the keyboard and mouse goes onto the nearest monster (0), item on the floor (1) or object (2). */
void LocalCoopTestPointer(int what);

#else

bool IsLocalPlayer(const Player &player);
inline bool IsLocalCoopActive() { return false; }
inline bool LocalCoopAllDead() { return true; }
inline bool LocalCoopView(Point &, Displacement &) { return false; }
inline void LocalCoopMoveCamera() { }
inline bool LocalCoopKeyboardMouseEvent(const SDL_Event &) { return false; }
inline bool LocalCoopKeyboardHeroHolds() { return false; }
inline const CoopPointer *LocalCoopOwnPointer(const Player &) { return nullptr; }
inline bool LocalCoopMayStep(const Player &, Point) { return true; }
inline void LocalCoopFollow(const Player &, bool = false) { }
inline void LocalCoopArrive() { }
inline void LocalCoopRestartFallen() { }
inline void LocalCoopRequestPanel(const Player &) { }
inline void LocalCoopRequestPanelCursor(const Player &, int) { }
inline void LocalCoopDrawHud(const Surface &) { }
inline int LocalCoopStripTop() { return -1; }
inline bool LocalCoopSmallPanels() { return false; }
constexpr int LocalCoopPanelRowHeight = 72;
inline int LocalCoopCameraPanelHeight(int panelHeight) { return panelHeight; }
inline void LocalCoopUpdateLayout() { }
inline void LocalCoopDrawPanels(const Surface &) { }
inline bool LocalCoopSaveNumber(const Player &, uint32_t &) { return false; }
class LocalPlayerScope {
public:
	explicit LocalPlayerScope(Player &) { }
	static bool IsActive() { return false; }
};
inline void LocalCoopReset() { }
inline void LocalCoopProcessInput() { }

#endif

} // namespace devilution
