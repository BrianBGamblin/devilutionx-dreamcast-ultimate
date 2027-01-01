/**
 * @file controls/local_coop.cpp
 * @brief Several heroes on one console and one screen, each with its own controller,
 * or one of them with the keyboard and mouse
 */
#include "controls/local_coop.hpp"

#include "player.h"

#ifdef DEVILUTIONX_LOCAL_COOP

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>

#include <SDL.h>
#include <dc/maple.h>
#include <dc/maple/controller.h>
#include <fmt/format.h>

#include "controls/axis_direction.h"
#include "controls/control_mode.hpp"
#include "controls/game_controls.h"
#include "controls/plrctrls.h"
#include "engine/render/scrollrt.h"
#include "levels/dun_tile.hpp"
#include "control/control.hpp"
#include "cursor.h"
#include "engine/backbuffer_state.hpp"
#include "engine/load_clx.hpp"
#include "engine/palette.h"
#include "inv.h"
#include "items.h"
#include "utils/display.h"
#include "engine/render/clx_render.hpp"
#include "engine/render/primitive_render.hpp"
#include "engine/render/text_render.hpp"
#include "engine/surface.hpp"
#include "diablo.h"
#include "gmenu.h"
#include "help.h"
#include "levels/trigs.h"
#include "lighting.h"
#include "minitext.h"
#include "menu.h"
#include "missiles.h"
#include "monster.h"
#include "objects.h"
#include "options.h"
#include "panels/spell_icons.hpp"
#include "panels/spell_list.hpp"
#include "pfile.h"
#include "tables/playerdat.hpp"
#include "towners.h"
#include "msg.h"
#include "multi.h"
#include "platform/dreamcast/dc_input_script.hpp"
#include "plrmsg.h"
#include "qol/chatlog.h"
#include "qol/stash.h"
#include "levels/setmaps.h"
#include "stores.h"
#include "spells.h"
#include "utils/language.h"
#include "utils/str_cat.hpp"
#include "utils/utf8.hpp"

#endif

#ifdef DEVILUTIONX_LOCAL_COOP
extern "C" void SDL_DC_SetPrimaryPad(int port);
#endif

namespace devilution {

#ifndef DEVILUTIONX_LOCAL_COOP

bool IsLocalPlayer(const Player &player)
{
	return &player == MyPlayer;
}

#else

namespace {

/** How many LocalPlayerScopes are open. */
int ScopeDepth = 0;
/** MyPlayer outside every scope: the hero who holds the main panel. */
Player *ScopeOuterPlayer = nullptr;

/** The hero who holds the main panel, even while another hero stands in as MyPlayer. */
Player *PanelHolder()
{
	return ScopeDepth != 0 ? ScopeOuterPlayer : MyPlayer;
}

/** Which of Players[] joined on this console. Player 1 is MyPlayer and is not marked here. */
bool Joined[MAX_PLRS];
unsigned JoinedCount = 0;

struct PadState {
	bool present = false;
	uint32_t buttons = 0;
	int stickX = 0;
	int stickY = 0;
	bool leftTrigger = false;
	bool rightTrigger = false;
};

/** Card slot of each local hero; only valid where HasSave is set. */
uint32_t SaveNumbers[MAX_PLRS];
bool HasSave[MAX_PLRS];

/** The hero who asked for the main panel this tick, or -1. */
int PanelRequest = -1;
/** A hero waiting for the panel to finish a spell in its inventory, the cursor for it, and the ticks left to wait. */
int PanelCursorPlayer = -1;
int PanelCursor = CURSOR_HAND;
int PanelCursorTicks = 0;

/**
 * Who plays with what. A hero's number is its place in Players[]; the controllers are counted as
 * KallistiOS counts those plugged in (the first, the second...), which is the hero's number too
 * until the keyboard and mouse take a hero of their own: that hero's place has no controller, and
 * the controller that would have had it takes the next free place when it presses Start
 * (and so does a controller whose place that was, in turn).
 */
int SlotPad[MAX_PLRS] = { 0, 1, 2, 3 };
/** The hero the keyboard and mouse play as their own, or -1: they are the panel holder's, beside its controller. */
int KbmSlot = -1;
/** The place whose join box the keyboard has open, or -1. */
int KbmChoosingSlot = -1;
/** The key that brings in a hero for the keyboard and mouse. (F2 saves a game for one; a game for several has no use for it.) */
constexpr SDLKey KbmJoinKey = SDLK_F2;

/** The keyboard and mouse of a hero of their own, while that hero does not hold the main panel. */
struct KeyboardMouse {
	CoopPointer pointer;
	/** Keys pressed since the last tick. */
	SDLKey keys[8];
	int keyCount = 0;
	/** A key that asked for the main panel this tick: pressed again for the hero once it has it. */
	SDLKey panelKey = SDLK_UNKNOWN;
	/** What the pointer is on, for the hero's line. */
	std::string text;
	UiFlags color {};
};
KeyboardMouse Kbm;
/**
 * That hero's pointer was drawn over the main panel in the last frame; and: the main panel has to be
 * drawn again with the next frame (it is drawn only when asked, and the pointer would leave a trail).
 */
bool PointerOverPanel = false;
bool PointerPanelDirty = false;

/** The place the controller plays, or -1. */
int SlotOfPad(int padIndex)
{
	for (int slot = 0; slot < MAX_PLRS; slot++) {
		if (SlotPad[slot] == padIndex)
			return slot;
	}
	return -1;
}

/** Buttons held at the previous tick, per controller, to see presses. */
uint32_t LastButtons[MAX_PLRS];
bool LastLeftTrigger[MAX_PLRS];
bool LastRightTrigger[MAX_PLRS];

/**
 * Per controller: Start is held and neither trigger has been down with it. Only then
 * does letting Start go ask for the main panel.
 */
bool StartAlone[MAX_PLRS];

/** Heroes who put their own strip away with Start + Y. */
bool StripHidden[MAX_PLRS];

/**
 * Per hero: stood on a way out (stairs, a town entrance, a town portal) at the last tick; set on
 * arrival, so a hero put down on one has to step off before it counts. And: stepped onto one while
 * the holder had something open, waiting for the panel.
 */
bool OnExit[MAX_PLRS];
bool ExitWaiting[MAX_PLRS];

PadState ReadPad(int index)
{
	PadState pad;
	if (maple_device_t *dev = maple_enum_type(index, MAPLE_FUNC_CONTROLLER); dev != nullptr) {
		if (const auto *state = static_cast<const cont_state_t *>(maple_dev_status(dev)); state != nullptr) {
			pad.present = true;
			pad.buttons = state->buttons;
			pad.stickX = state->joyx;
			pad.stickY = state->joyy;
			pad.leftTrigger = state->ltrig > 96;
			pad.rightTrigger = state->rtrig > 96;
		}
	}
	// Test scripts hold buttons on controllers that may not be plugged in.
	if (dc::TestPadState(index, pad.buttons, pad.stickX, pad.stickY, pad.leftTrigger, pad.rightTrigger))
		pad.present = true;
	return pad;
}

AxisDirection PadDirection(const PadState &pad)
{
	constexpr int StickThreshold = 48;
	AxisDirection dir { AxisDirectionX_NONE, AxisDirectionY_NONE };
	if ((pad.buttons & CONT_DPAD_LEFT) != 0 || pad.stickX < -StickThreshold)
		dir.x = AxisDirectionX_LEFT;
	else if ((pad.buttons & CONT_DPAD_RIGHT) != 0 || pad.stickX > StickThreshold)
		dir.x = AxisDirectionX_RIGHT;
	if ((pad.buttons & CONT_DPAD_UP) != 0 || pad.stickY < -StickThreshold)
		dir.y = AxisDirectionY_UP;
	else if ((pad.buttons & CONT_DPAD_DOWN) != 0 || pad.stickY > StickThreshold)
		dir.y = AxisDirectionY_DOWN;
	return dir;
}

/** What a controller that has pressed Start, but not joined yet, can pick from. */
struct HeroChoice {
	bool isNew;
	CoopSavedHero hero; // for a new hero only the class is meaningful
};

constexpr size_t MaxSavedChoices = 8;
HeroChoice Choices[MaxSavedChoices + 6];
size_t ChoiceCount = 0;

/** Index into Choices of each place whose controller (or the keyboard) is choosing, or -1. */
int Choosing[MAX_PLRS] = { -1, -1, -1, -1 };

bool ChoiceIsTaken(const HeroChoice &choice)
{
	if (choice.isNew || JoinedCount == 0) {
		// Before anybody joined, only the hero who started the session is in play.
		return !choice.isNew && choice.hero.saveNumber == gSaveNumber;
	}
	for (size_t i = 0; i < MAX_PLRS; i++) {
		if (HasSave[i] && Players[i].plractive && SaveNumbers[i] == choice.hero.saveNumber)
			return true;
	}
	return false;
}

void BuildChoices()
{
	CoopSavedHero saved[MaxSavedChoices];
	const size_t savedCount = pfile_coop_list_heroes(saved, MaxSavedChoices);
	ChoiceCount = 0;
	for (size_t i = 0; i < savedCount; i++)
		Choices[ChoiceCount++] = { false, saved[i] };
	for (size_t i = 0; i < GetNumPlayerClasses() && ChoiceCount < std::size(Choices); i++) {
		// The same classes the hero menu offers.
		const auto heroClass = static_cast<HeroClass>(i);
		if (heroClass == HeroClass::Bard && !*GetOptions().Gameplay.testBard)
			continue;
		if (heroClass == HeroClass::Barbarian && !*GetOptions().Gameplay.testBarbarian)
			continue;
		HeroChoice &choice = Choices[ChoiceCount++];
		choice = {};
		choice.isNew = true;
		choice.hero.heroClass = static_cast<HeroClass>(i);
		choice.hero.level = 1;
	}
}

/** The next choice in direction `step` that no other hero in play has. */
int NextChoice(int from, int step)
{
	int index = from;
	for (size_t tries = 0; tries < ChoiceCount; tries++) {
		index = (index + step + static_cast<int>(ChoiceCount)) % static_cast<int>(ChoiceCount);
		if (!ChoiceIsTaken(Choices[index]))
			return index;
	}
	return from;
}

const char *NewHeroName(HeroClass heroClass, uint8_t pnum)
{
	static const char *const Names[6][3] = {
		{ "Aidan", "Vane", "Born" },       // Warrior
		{ "Moreina", "Akara", "Flavie" },  // Rogue
		{ "Jazreth", "Valthek", "Horazon" }, // Sorcerer
		{ "Akyev", "Dvorak", "Kagan" },    // Monk
		{ "Mahala", "Lita", "Devak" },     // Bard
		{ "Korlic", "Talic", "Madawc" },   // Barbarian
	};
	const size_t row = std::min<size_t>(static_cast<size_t>(heroClass), 5);
	return Names[row][(pnum + SDL_GetTicks()) % 3];
}

/** The chosen hero for the place `pnum`, standing next to the panel holder. */
void Join(uint8_t pnum, const HeroChoice &choice)
{
	Player &player = Players[pnum];
	const Player &host = *MyPlayer;

	uint32_t saveNumber = choice.hero.saveNumber;
	bool hasSave = false;
	if (!choice.isNew) {
		if (!pfile_coop_read_hero(saveNumber, player)) {
			EventPlrMsg(_("That hero could not be read from the memory card"), UiFlags::ColorRed);
			return;
		}
		hasSave = true;
	} else {
		CreatePlayer(player, choice.hero.heroClass);
		CopyUtf8(player._pName, NewHeroName(choice.hero.heroClass, pnum), sizeof(player._pName));
		hasSave = pfile_coop_create_hero(player, saveNumber);
		if (!hasSave)
			EventPlrMsg(fmt::format(fmt::runtime(_("No room on the memory card: {:s} will not be saved")), player._pName), UiFlags::ColorRed);
	}

	player.plrlevel = host.plrlevel;
	player.plrIsOnSetLevel = host.plrIsOnSetLevel;
	player.position.tile = host.position.tile;
	player.position.future = host.position.tile;
	player._pLvlChanging = false;
	ClrPlrPath(player);
	player.destAction = ACTION_NONE;

	ResetPlayerGFX(player);
	player.plractive = true;
	gbActivePlayers++;
	if (JoinedCount == 0) {
		// The hero who started the session: local from now on whoever holds the panel, and
		// saved where the menu loaded it from.
		Joined[MyPlayerId] = true;
		SaveNumbers[MyPlayerId] = gSaveNumber;
		HasSave[MyPlayerId] = true;
	}
	Joined[pnum] = true;
	player.leftFallen = false;
	HasSave[pnum] = hasSave;
	SaveNumbers[pnum] = saveNumber;
	OnExit[pnum] = true;
	ExitWaiting[pnum] = false;
	JoinedCount++;
	// Now that the hero is local, which of its items it can use (read from the card before, as
	// some other console's hero, nobody had worked that out: everything showed red).
	CalcPlrInv(player, false);

	InitPlayer(player, true);
	SyncInitPlrPos(player);
	player.lightId = AddLight(player.position.tile, player._pLightRad);
	ChangeLightXY(player.lightId, player.position.tile);
	ChangeVisionXY(player.getId(), player.position.tile);
	StartStand(player, Direction::South);

	EventPlrMsg(fmt::format(fmt::runtime(_("{:s} joins the party")), player._pName), UiFlags::ColorWhite);
	std::printf("COOP join player %d %s class %d level %d slot %d at %d,%d dungeon level %d\n", pnum + 1, player._pName, static_cast<int>(player._pClass),
	    static_cast<int>(player.getCharacterLevel()), hasSave ? static_cast<int>(saveNumber) : -1, player.position.tile.x, player.position.tile.y, player.plrlevel);
}

} // namespace

bool IsLocalPlayer(const Player &player)
{
	if (&player == MyPlayer)
		return true;
	if (JoinedCount == 0)
		return false;
	const size_t pnum = static_cast<size_t>(&player - Players.data());
	return pnum < MAX_PLRS && Joined[pnum] && player.plractive;
}

bool IsLocalCoopActive()
{
	return JoinedCount != 0;
}

namespace {

/** Where a tile is on an endless screen, in pixels: the same projection the renderer uses. */
Point TilePixel(Point tile)
{
	return { (tile.x - tile.y) * (TILE_WIDTH / 2), (tile.x + tile.y) * (TILE_HEIGHT / 2) };
}

bool OnSharedScreen(const Player &player)
{
	return player.plractive && IsLocalPlayer(player) && player.isOnActiveLevel() && !player._pLvlChanging && !player.hasNoLife();
}

/** How far apart two heroes may be, in level pixels without Zoom: a margin less than the view. */
constexpr int LeashWidth = 480;
constexpr int LeashHeight = 220;

Point CameraPixel;
bool CameraValid = false;

} // namespace

void LocalCoopMoveCamera()
{
	if (JoinedCount == 0)
		return;

	int sumX = 0;
	int sumY = 0;
	int count = 0;
	for (const Player &player : Players) {
		if (!OnSharedScreen(player))
			continue;
		Point pixel = TilePixel(player.position.tile);
		if (player.isWalking())
			pixel += GetOffsetForWalking(player.AnimInfo, player._pdir);
		sumX += pixel.x;
		sumY += pixel.y;
		count++;
	}
	if (count == 0) {
		// Nobody left standing: stay where the camera was.
		return;
	} else {
		const Point target { sumX / count, sumY / count };
		// Follow at once while the heroes walk; glide when the middle jumps (a join, a death).
		constexpr int MaxStep = 24;
		constexpr int SnapDistance = 640;
		const Displacement delta = target - CameraPixel;
		if (!CameraValid || std::abs(delta.deltaX) > SnapDistance || std::abs(delta.deltaY) > SnapDistance) {
			CameraPixel = target;
		} else {
			CameraPixel.x += std::clamp(delta.deltaX, -MaxStep, MaxStep);
			CameraPixel.y += std::clamp(delta.deltaY, -MaxStep, MaxStep);
		}
		CameraValid = true;
	}
}

bool LocalCoopView(Point &viewTile, Displacement &sceneOffset)
{
	if (JoinedCount == 0)
		return false;
	// (asked before the first frame of a level: the camera goes to the heroes at once)
	if (!CameraValid)
		LocalCoopMoveCamera();
	if (!CameraValid)
		return false;

	// The tile whose centre is nearest, and what is left over.
	const int diagonal = CameraPixel.x / (TILE_WIDTH / 2);      // tile.x - tile.y
	const int depth = CameraPixel.y / (TILE_HEIGHT / 2);        // tile.x + tile.y
	Point best { (depth + diagonal) / 2, (depth - diagonal) / 2 };
	int bestDistance = INT32_MAX;
	const Point around = best;
	for (int dy = -1; dy <= 1; dy++) {
		for (int dx = -1; dx <= 1; dx++) {
			const Point candidate = around + Displacement { dx, dy };
			const Displacement rest = CameraPixel - TilePixel(candidate);
			const int distance = std::abs(rest.deltaX) + 2 * std::abs(rest.deltaY);
			if (distance < bestDistance) {
				bestDistance = distance;
				best = candidate;
			}
		}
	}
	viewTile = best;
	sceneOffset = TilePixel(best) - CameraPixel;
	return true;
}

bool LocalCoopMayStep(const Player &player, Point tile)
{
	if (JoinedCount == 0)
		return true;
	// Zoom draws the view at double size: half as much of the level each way, half the leash.
	const int zoomFactor = *GetOptions().Graphics.zoom ? 2 : 1;
	const int leashWidth = LeashWidth / zoomFactor;
	const int leashHeight = LeashHeight / zoomFactor;
	const Point from = TilePixel(player.position.future);
	const Point to = TilePixel(tile);
	for (const Player &other : Players) {
		if (&other == &player || !OnSharedScreen(other))
			continue;
		const Point otherPixel = TilePixel(other.position.future);
		const int widthNow = std::abs(from.x - otherPixel.x);
		const int heightNow = std::abs(from.y - otherPixel.y);
		const int width = std::abs(to.x - otherPixel.x);
		const int height = std::abs(to.y - otherPixel.y);
		if ((width > leashWidth && width > widthNow) || (height > leashHeight && height > heightNow))
			return false;
	}
	return true;
}

namespace {

/** Diablo's "Restart in Town" for a fallen hero: one point of life and no mana (RestartTownLvl). */
void GetUpAsInTown(Player &player)
{
	player.leftFallen = false;
	SetPlayerHitPoints(player, 64);
	player._pMana = 0;
	player._pManaBase = player._pMana - (player._pMaxMana - player._pMaxManaBase);
	CalcPlrInv(player, false);
}

} // namespace

namespace {
/** Heroes whose equipment was left in the dungeon by the restart in town now under way. */
bool GearLeft[MAX_PLRS];
} // namespace

void LocalCoopLeaveGear()
{
	if (JoinedCount == 0)
		return;
	for (Player &player : Players) {
		if (!player.plractive || !IsLocalPlayer(player))
			continue;
		if (player.plrlevel == 0 && !player.plrIsOnSetLevel)
			continue;
		int left = 0;
		for (Item &item : player.InvBody) {
			// (a level whose floor is full keeps nothing more: the hero keeps that piece)
			if (item.isEmpty() || !DeltaLeaveItem(item, player.position.tile, player))
				continue;
			item.clear();
			left++;
		}
		std::printf("COOP player %d leaves %d worn items on level %d at %d,%d\n", static_cast<int>(player.getId()) + 1, left, static_cast<int>(player.plrlevel), player.position.tile.x, player.position.tile.y);
		if (left == 0)
			continue;
		CalcPlrInv(player, false);
		GearLeft[player.getId()] = true; // said in town (LocalCoopArrive): a line shown now is gone before the loading screen is
	}
}

void LocalCoopRestartFallen()
{
	if (JoinedCount == 0)
		return;
	for (Player &player : Players) {
		if (player.plractive && IsLocalPlayer(player) && player.hasNoLife()) {
			GetUpAsInTown(player);
			std::printf("COOP player %d leaves the game fallen: saved as restarted in town\n", static_cast<int>(player.getId()) + 1);
		}
	}
}

void LocalCoopFollow(const Player &leader, bool restartInTown)
{
	if (JoinedCount == 0)
		return;
	for (Player &player : Players) {
		if (&player == &leader || !player.plractive || !IsLocalPlayer(player))
			continue;
		if (player.isOnActiveLevel()) {
			RemovePlrMissiles(player);
			FixPlrWalkTags(player);
			SetPlayerOld(player);
		}
		ClrPlrPath(player);
		player.destAction = ACTION_NONE;
		// The whole party fell and restarts in town: everybody gets up there, wherever it lay.
		// Otherwise a fallen hero stays where it fell, on that level, as in Diablo's own
		// multiplayer (Yuri Pourre's suggestion): the party has to come back to it and cast
		// Resurrect. It counts as fallen while the party is in town too (Player::hasNoLife).
		const bool fallen = player.hasNoLife();
		if (fallen && restartInTown)
			GetUpAsInTown(player);
		player.leftFallen = fallen && !restartInTown;
		if (player.leftFallen) {
			std::printf("COOP player %d stays fallen on level %d\n", static_cast<int>(player.getId()) + 1, static_cast<int>(player.plrlevel));
			continue;
		}
		player.plrlevel = leader.plrlevel;
		player.plrIsOnSetLevel = leader.plrIsOnSetLevel;
		player._pLvlChanging = true;
		player._pmode = PM_NEWLVL;
		player._pInvincible = true;
	}
}

void LocalCoopArrive()
{
	if (JoinedCount == 0)
		return;
	Player *const arrived = MyPlayer;
	for (Player &player : Players) {
		if (&player == arrived || !player.plractive || !IsLocalPlayer(player))
			continue;
		const LocalPlayerScope scope(player);
		NetSendCmdLocParam2(true, CMD_PLAYER_JOINLEVEL, player.position.tile, player.plrlevel, player.plrIsOnSetLevel ? 1 : 0);
	}
	for (size_t pnum = 0; pnum < MAX_PLRS; pnum++) {
		if (!GearLeft[pnum])
			continue;
		GearLeft[pnum] = false;
		if (Players[pnum].plractive)
			EventPlrMsg(fmt::format(fmt::runtime(_("{:s}: your equipment lies where you fell")), Players[pnum]._pName), UiFlags::ColorRed);
	}
	// (a hero put down on a way out has to step off it before it counts)
	for (size_t pnum = 0; pnum < MAX_PLRS; pnum++) {
		OnExit[pnum] = true;
		ExitWaiting[pnum] = false;
	}
	CameraValid = false;
	// (what the keyboard hero's pointer was on stayed on the old level)
	const Point pointerAt = Kbm.pointer.position;
	Kbm.pointer = {};
	Kbm.pointer.position = pointerAt;
}

namespace {

/** Whether the hero holding the main panel has nothing open that another hero would walk into. */
bool PanelIsFree()
{
	return !IsLeftPanelOpen() && !IsRightPanelOpen() && !SpellSelectFlag && !DropGoldFlag && !InGameMenu()
	    && pcurs == CURSOR_HAND && MyPlayer->HoldItem.isEmpty() && !MyPlayer->_pLvlChanging;
}

void GivePanelTo(Player &player)
{
	if (KbmSlot >= 0 && KbmSlot == MyPlayerId) {
		// from the hero on the keyboard and mouse: its pointer stays where it is, as its own,
		// and a button it holds is not the next holder's
		Kbm.pointer = {};
		Kbm.pointer.position = MousePosition;
		Kbm.keyCount = 0;
		sgbMouseDown = CLICK_NONE;
		LastPlayerAction = PlayerActionType::None;
	}
	MyPlayer = &player;
	MyPlayerId = player.getId();
	InspectPlayer = MyPlayer;
	// Joystick 0, which the full control scheme listens to, now reads this hero's controller;
	// none at all for the hero on the keyboard and mouse.
	const bool keyboard = KbmSlot >= 0 && KbmSlot == MyPlayerId;
	SDL_DC_SetPrimaryPad(keyboard ? -1 : SlotPad[MyPlayerId]);
	if (KbmSlot >= 0)
		CoopSetControlMode(keyboard);
	if (keyboard) {
		// the game's pointer is this hero's from here on
		MousePosition = Kbm.pointer.position;
		SetCursorPos(MousePosition);
		sgbMouseDown = CLICK_NONE;
		LastPlayerAction = PlayerActionType::None;
		Kbm.pointer.down = 0;
		Kbm.keyCount = 0;
	}
	InitLevelCursor();
	for (uint32_t &buttons : LastButtons)
		buttons = ~0U; // nothing held right now counts as a new press
	MyPlayerIsDead = LocalCoopAllDead();
	RedrawEverything();
	EventPlrMsg(fmt::format(fmt::runtime(_("{:s} has the panel")), player._pName), UiFlags::ColorWhite);
	std::printf("COOP panel to player %d\n", MyPlayerId + 1);
}

bool StandsOnExit(const Player &player)
{
	const Point tile = player.position.tile;
	for (int i = 0; i < numtrigs; i++) {
		if (trigs[i].position == tile)
			return true;
	}
	for (const Missile &missile : Missiles) {
		if (missile._mitype == MissileID::TownPortal && missile.position.tile == tile)
			return true;
	}
	return false;
}

/**
 * A hero without the panel who walks onto a way out (stairs, the cathedral door, a town portal)
 * takes the party through it: it is handed the panel, and at the next tick the holder's own
 * checks (CheckTriggers, ProcessTownPortal) do the rest. If the holder has something open, a
 * message says so and the hero gets the panel as soon as it is free, while it stays there.
 */
void HandExitsToWalkers()
{
	for (size_t pnum = 0; pnum < Players.size() && pnum < MAX_PLRS; pnum++) {
		Player &player = Players[pnum];
		if (!player.plractive || !IsLocalPlayer(player) || !player.isOnActiveLevel() || player._pLvlChanging || player.hasNoLife())
			continue;
		const bool onExit = player._pmode == PM_STAND && StandsOnExit(player);
		const bool steppedOn = onExit && !OnExit[pnum];
		OnExit[pnum] = onExit;
		if (&player == MyPlayer || !onExit) {
			ExitWaiting[pnum] = false;
			continue;
		}
		if (!steppedOn && !ExitWaiting[pnum])
			continue;
		if (PanelIsFree()) {
			ExitWaiting[pnum] = false;
			std::printf("COOP player %d walked onto a way out\n", static_cast<int>(pnum) + 1);
			GivePanelTo(player);
			return;
		}
		if (!ExitWaiting[pnum]) {
			ExitWaiting[pnum] = true;
			EventPlrMsg(fmt::format(fmt::runtime(_("{:s}: the panel is in use")), player._pName), UiFlags::ColorWhite);
			std::printf("COOP player %d waits on a way out: the holder is busy\n", static_cast<int>(pnum) + 1);
		}
	}
}

} // namespace

void LocalCoopRequestPanel(const Player &player)
{
	// (asked from inside the hero's own scope, as walking up to a townsperson does, MyPlayer is
	// that hero: what counts is who holds the panel)
	if (JoinedCount != 0 && &player != PanelHolder() && IsLocalPlayer(player))
		PanelRequest = player.getId();
}

void LocalCoopRequestPanelCursor(const Player &player, int cursor)
{
	if (JoinedCount == 0 || !IsLocalPlayer(player))
		return;
	PanelCursorPlayer = player.getId();
	PanelCursor = cursor;
	PanelCursorTicks = 40;
}

bool LocalCoopSaveNumber(const Player &player, uint32_t &saveNumber)
{
	const size_t pnum = static_cast<size_t>(&player - Players.data());
	if (JoinedCount == 0 || pnum >= MAX_PLRS || !HasSave[pnum])
		return false;
	saveNumber = SaveNumbers[pnum];
	return true;
}

namespace {

constexpr int ScratchSize = 56;
std::optional<OwnedSurface> Scratch;

/** Copies the top left `from` square of the scratch surface to `out`, shrunk to a `to` square at x, y. */
void DrawScratchShrunk(const Surface &out, int x, int y, int from, int to)
{
	if (x < 0 || y < 0 || x + to > out.w() || y + to > out.h())
		return;
	for (int dy = 0; dy < to; dy++) {
		const uint8_t *src = Scratch->at(0, dy * from / to);
		uint8_t *dst = out.at(x, y + dy);
		for (int dx = 0; dx < to; dx++)
			dst[dx] = src[dx * from / to];
	}
}

/** The spell a hero has ready, as the main panel would show it, at half size. */
void DrawStripSpell(const Surface &out, const Player &player, int x, int y)
{
	SpellID spell = player._pRSpell;
	SpellType type = player._pRSplType;
	if (!IsValidSpell(spell)) {
		type = SpellType::Invalid;
		spell = SpellID::Null;
	} else if (type == SpellType::Spell && (player.GetSpellLevel(spell) <= 0 || CheckSpell(player, spell, type, true) != SpellCheckResult::Success)) {
		type = SpellType::Invalid;
	}
	if (leveltype == DTYPE_TOWN && type != SpellType::Invalid && !GetSpellData(spell).isAllowedInTown())
		type = SpellType::Invalid;
	SetSpellTrans(type);
	DrawLargeSpellIcon(*Scratch, { 0, ScratchSize - 1 }, spell);
	DrawScratchShrunk(out, x, y, ScratchSize, ScratchSize / 2);
}

/** A hero's belt, each slot two thirds of its size on the main panel. */
void DrawStripBelt(const Surface &out, const Player &player, int x, int y)
{
	constexpr int Slot = 19;
	constexpr int ItemSize = 28;
	for (int i = 0; i < MaxBeltItems; i++) {
		const int sx = x + i * (Slot + 1);
		FillRect(out, sx, y, Slot, Slot, PAL16_GRAY + 12);
		const Item &item = player.SpdList[i];
		if (item.isEmpty()) {
			FillRect(out, sx + 1, y + 1, Slot - 2, Slot - 2, 0);
			continue;
		}
		const ClxSprite sprite = GetInvItemSprite(item._iCurs + CURSOR_FIRSTITEM);
		if (sprite.width() != ItemSize || sprite.height() != ItemSize)
			continue;
		SDL_FillRect(Scratch->surface, nullptr, 0);
		ClxDraw(*Scratch, { 0, ItemSize - 1 }, sprite);
		DrawScratchShrunk(out, sx, y, ItemSize, Slot);
	}
}

} // namespace

namespace {
constexpr int BoxWidth = 164;
/** The line at the foot of a strip for what its hero is aiming at. */
constexpr int StripTargetH = 13;
constexpr int BoxHeight = 55 + StripTargetH;
// The strips sit in the bottom corners, clear of the main panel and of its two orbs,
// which rise 16 pixels above the panel's edge.
constexpr int GapAbovePanel = 16 + 8;
} // namespace

// ---- The small panels: one for every local hero along the bottom of the screen, in place of the
// main panel, while two or three heroes play here and nothing is open that needs the main panel.
// The design is Yuri Pourre's (DevilutionX pull request 8354): the character sheet's rock, golden
// boxes, the hero's number, life and mana, level, belt and spell. His panel is 314 by 87; three do
// not fit side by side on 640 pixels, so it is shown at two thirds: picture pixel (dx, dy) shows
// full-size pixel (dx * 3 / 2, dy * 3 / 2). Only the two-thirds pictures are kept (memory is
// tight in deep Hellfire with three heroes): what changes (belt items, spell icon) is drawn at full
// size on a small patch, over the pixels the picture shows there, and the shown pixels copied back,
// the same picture to the pixel as drawing the whole panel at full size. The texts are written
// afterwards at their own size.
namespace {
constexpr int PanelW = 314;
constexpr int PanelH = 87;
constexpr int PanelOutW = PanelW * 2 / 3;
constexpr int PanelOutH = PanelH * 2 / 3;
/** The line over each panel for what its hero is aiming at (the main panel's text box, in short). */
constexpr int NameLineH = LocalCoopPanelRowHeight - PanelOutH;
static_assert(NameLineH >= 13);
constexpr int PanelSlots = 3;
constexpr int PanelContentX = 7;
constexpr int PanelRowY = 13;
constexpr int PanelFieldW = 28;
constexpr int PanelBarX = PanelContentX + PanelFieldW - 1;
constexpr int PanelBarW = 238 - 2 * PanelFieldW + 1;
constexpr int PanelBarH = 11;
constexpr int PanelBeltY = PanelRowY + 2 * PanelBarH + 5;
constexpr int PanelIconX = PanelContentX + 237 + 1 + 3;
constexpr int PanelIconY = (PanelH - 56) / 2 + 1;

/** Whether the small panels are up (the main panel's rectangle is then the row they stand in). */
bool SmallPanelsUp = false;
/** Whether the camera keeps the row's height (two or more heroes here: LocalCoopCameraPanelHeight). */
bool CameraSteady = false;
/** What each local hero is aiming at, worked out once a game tick while the small panels are up. */
std::string TargetText[MAX_PLRS];
UiFlags TargetColor[MAX_PLRS] {};

/** A line of text drawn once and then only copied each frame (drawing text costs far more than copying it). */
struct LineCache {
	std::string text;
	UiFlags color {};
	std::optional<OwnedSurface> pixels;
	/** 1 where the text has a pixel: kept only for a line over a see-through background. */
	std::optional<OwnedSurface> drawn;
};
LineCache PanelLines[PanelSlots];
LineCache StripLines[MAX_PLRS];

/** What a panel shows; it is drawn again only when this changes. */
struct PanelLook {
	int pnum = -1;
	int level = 0;
	bool dead = false;
	/** This hero holds the main panel (talks to townspeople, opens the menus): its number is yellow. */
	bool holder = false;
	int life = 0;
	int mana = 0;
	int spell = 0;
	int spellType = 0;
	uint32_t belt = 0;
	bool operator==(const PanelLook &other) const
	{
		return pnum == other.pnum && level == other.level && dead == other.dead && holder == other.holder && life == other.life && mana == other.mana && spell == other.spell && spellType == other.spellType && belt == other.belt;
	}
};
/** The empty panel and each hero's finished picture, at two thirds; the full-size patch things are drawn on. */
std::optional<OwnedSurface> PanelTemplate;
std::optional<OwnedSurface> PanelPictures[PanelSlots];
std::optional<OwnedSurface> PanelPatch;
constexpr int PanelPatchSize = 56; // the large spell icon, the largest thing drawn on it
PanelLook PanelLooks[PanelSlots];

/** The full-size column (or row) that column (or row) d of a two-thirds picture shows. */
constexpr int FullOf(int d)
{
	return d * 3 / 2;
}
/** The first column (or row) of a two-thirds picture that shows full-size column (or row) x or one after it. */
constexpr int OutFrom(int x)
{
	return (2 * x + 2) / 3;
}

/** Copies between a full-size patch standing at (x, y) on the panel and the pixels of the picture that show it. */
void PatchCopy(const Surface &picture, const Surface &patch, int x, int y, bool toPatch)
{
	for (int dy = OutFrom(y); dy < PanelOutH && FullOf(dy) < y + patch.h(); dy++) {
		uint8_t *row = picture.at(0, dy);
		uint8_t *patchRow = patch.at(0, FullOf(dy) - y);
		for (int dx = OutFrom(x); dx < PanelOutW && FullOf(dx) < x + patch.w(); dx++) {
			if (toPatch)
				patchRow[FullOf(dx) - x] = row[dx];
			else
				row[dx] = patchRow[FullOf(dx) - x];
		}
	}
}

/** A rectangle filled at full size, as the picture shows it. */
void PictureFill(const Surface &picture, int x, int y, int w, int h, uint8_t colour)
{
	for (int dy = OutFrom(y); dy < PanelOutH && FullOf(dy) < y + h; dy++) {
		for (int dx = OutFrom(x); dx < PanelOutW && FullOf(dx) < x + w; dx++)
			*picture.at(dx, dy) = colour;
	}
}

void PanelTile(const Surface &out, int x, int y, int w, int h, ClxSprite sprite, int srcX = 0, int srcY = 0)
{
	if (w > 0 && h > 0)
		RenderClxSprite(out.subregion(x, y, w, h), sprite, { -srcX, -srcY });
}

/** A golden box of any size from the three box pieces: the top half, the bottom half, and the middle row repeated between them. */
void PanelGoldenBox(const Surface &out, ClxSprite left, ClxSprite middle, ClxSprite right, int x, int y, int w, int h)
{
	const int sh = left.height();
	const int top = std::min(h / 2, sh / 2);
	const int bottom = std::min(h - top, sh - sh / 2);
	const int midW = w - left.width() - right.width();
	const auto rows = [&](int ry, int count, int spriteRow) {
		PanelTile(out, x, ry, left.width(), count, left, 0, spriteRow);
		for (int mx = 0; mx < midW; mx += middle.width())
			PanelTile(out, x + left.width() + mx, ry, std::min<int>(middle.width(), midW - mx), count, middle, 0, spriteRow);
		PanelTile(out, x + w - right.width(), ry, right.width(), count, right, 0, spriteRow);
	};
	rows(y, top, 0);
	for (int ry = y + top; ry < y + h - bottom; ry++)
		rows(ry, 1, sh / 2);
	rows(y + h - bottom, bottom, sh - bottom);
}

/**
 * The empty panel is put together once at full size and kept at two thirds; the full-size surface
 * and the art it is made of are let go again (the rock alone is 100 KB).
 */
void BuildPanelTemplate()
{
	// (what stays first, so what is let go again leaves no hole under it)
	PanelTemplate.emplace(PanelOutW, PanelOutH);
	PanelPatch.emplace(PanelPatchSize, PanelPatchSize);
	const OwnedSurface full(PanelW, PanelH);
	const Surface s = full;
	FillRect(s, 0, 0, PanelW, PanelH, PAL16_GRAY + 1);
	const OptionalOwnedClxSpriteList rock = LoadOptionalClx("data\\charbg.clx");
	const OptionalOwnedClxSpriteList boxLeft = LoadOptionalClx("data\\boxleftend.clx");
	const OptionalOwnedClxSpriteList boxMiddle = LoadOptionalClx("data\\boxmiddle.clx");
	const OptionalOwnedClxSpriteList boxRight = LoadOptionalClx("data\\boxrightend.clx");
	std::printf("COOPUI panel art: rock %d boxes %d %d %d\n", rock ? 1 : 0, boxLeft ? 1 : 0, boxMiddle ? 1 : 0, boxRight ? 1 : 0);
	if (rock) {
		// the rock, with its own right and bottom edges as the panel's
		const ClxSprite bg = (*rock)[0];
		const int mainW = PanelW - 7;
		const int mainH = PanelH - 11;
		for (int x = 0; x < mainW; x += bg.width())
			PanelTile(s, x, 0, std::min<int>(bg.width(), mainW - x), mainH, bg);
		PanelTile(s, mainW, 0, 7, mainH, bg, bg.width() - 7, 0);
		for (int x = 0; x < mainW; x += bg.width())
			PanelTile(s, x, mainH, std::min<int>(bg.width(), mainW - x), 11, bg, 0, bg.height() - 11);
		PanelTile(s, mainW, mainH, 7, 11, bg, bg.width() - 7, bg.height() - 11);
	}
	if (boxLeft && boxMiddle && boxRight) {
		const ClxSprite l = (*boxLeft)[0];
		const ClxSprite m = (*boxMiddle)[0];
		const ClxSprite r = (*boxRight)[0];
		PanelGoldenBox(s, l, m, r, PanelContentX, PanelRowY, PanelFieldW - 1, 20);
		PanelGoldenBox(s, l, m, r, PanelContentX + 238 - PanelFieldW, PanelRowY, PanelFieldW, 20);
		PanelGoldenBox(s, l, m, r, PanelBarX, PanelRowY, PanelBarW, PanelBarH);
		PanelGoldenBox(s, l, m, r, PanelBarX, PanelRowY + PanelBarH - 1, PanelBarW, PanelBarH);
		PanelGoldenBox(s, l, m, r, PanelContentX, PanelBeltY, 237, 34);
		PanelGoldenBox(s, l, m, r, PanelIconX - 3, PanelIconY - 3, 56 + 5, 56 + 6);
	}
	FillRect(s, PanelBarX + 3, PanelRowY + 3, PanelBarW - 6, PanelBarH - 6, 0);
	FillRect(s, PanelBarX + 3, PanelRowY + PanelBarH + 2, PanelBarW - 6, PanelBarH - 6, 0);
	DrawPanelBox(s, { 205, 21, 232, 28 }, { PanelContentX + 3, PanelBeltY + 3 });
	FillRect(s, PanelIconX, PanelIconY, 56, 56, 0);
	const Surface picture = *PanelTemplate;
	for (int dy = 0; dy < PanelOutH; dy++) {
		const uint8_t *src = s.at(0, FullOf(dy));
		uint8_t *dst = picture.at(0, dy);
		for (int dx = 0; dx < PanelOutW; dx++)
			dst[dx] = src[FullOf(dx)];
	}
}

void PanelSpell(const Player &player, SpellID &spell, SpellType &type)
{
	spell = player._pRSpell;
	type = player._pRSplType;
	if (!IsValidSpell(spell)) {
		type = SpellType::Invalid;
		spell = SpellID::Null;
	} else if (type == SpellType::Spell && (player.GetSpellLevel(spell) <= 0 || CheckSpell(player, spell, type, true) != SpellCheckResult::Success)) {
		type = SpellType::Invalid;
	}
	if (leveltype == DTYPE_TOWN && type != SpellType::Invalid && !GetSpellData(spell).isAllowedInTown())
		type = SpellType::Invalid;
}

PanelLook LookOf(const Player &player)
{
	constexpr int Inner = PanelBarW - 6;
	PanelLook look;
	look.pnum = player.getId();
	look.level = player.getCharacterLevel();
	look.dead = player.hasNoLife();
	look.holder = &player == PanelHolder();
	look.life = player._pMaxHP > 0 ? std::clamp(Inner * std::max(player._pHitPoints, 0) / player._pMaxHP, 0, Inner) : 0;
	look.mana = player._pMaxMana > 0 ? std::clamp(Inner * std::max(player._pMana, 0) / player._pMaxMana, 0, Inner) : 0;
	SpellID spell;
	SpellType type;
	PanelSpell(player, spell, type);
	look.spell = static_cast<int>(spell);
	look.spellType = static_cast<int>(type);
	for (int i = 0; i < MaxBeltItems; i++) {
		const Item &item = player.SpdList[i];
		const uint32_t what = item.isEmpty() ? 0 : static_cast<uint32_t>(item._iCurs + 1) * 4 + static_cast<uint32_t>(item._iMagical) + (item._iStatFlag ? 0 : 3);
		look.belt = look.belt * 131 + what;
	}
	return look;
}

/** Puts a hero's picture together: the empty panel, then what changes. */
void BuildPanelPicture(int slot, const Player &player, const PanelLook &look)
{
	if (!PanelPictures[slot])
		PanelPictures[slot].emplace(PanelOutW, PanelOutH);
	const Surface picture = *PanelPictures[slot];
	for (int dy = 0; dy < PanelOutH; dy++)
		std::memcpy(picture.at(0, dy), PanelTemplate->at(0, dy), PanelOutW);
	const int barY[2] = { PanelRowY + 3, PanelRowY + PanelBarH + 2 };
	const int fill[2] = { look.life, look.mana };
	const uint8_t colour[2] = { PAL8_RED + 2, PAL8_BLUE + 2 };
	for (int i = 0; i < 2; i++) {
		if (fill[i] <= 0)
			continue;
		PictureFill(picture, PanelBarX + 3, barY[i], fill[i], PanelBarH - 6, colour[i]);
		PictureFill(picture, PanelBarX + 3, barY[i], fill[i], 1, colour[i] + 2);
	}
	// a belt item: the slot's shading and the item over it, both drawn upwards from the bottom row
	const Surface slotPatch = PanelPatch->subregion(0, 0, InventorySlotSizeInPixels.width, InventorySlotSizeInPixels.height);
	for (int i = 0; i < MaxBeltItems; i++) {
		const Item &item = player.SpdList[i];
		if (item.isEmpty())
			continue;
		const int x = PanelContentX + i * 29 + 3;
		const int y = PanelBeltY + 4;
		const Point bottomLeft { 0, InventorySlotSizeInPixels.height - 1 };
		PatchCopy(picture, slotPatch, x, y, true);
		InvDrawSlotBack(slotPatch, bottomLeft, InventorySlotSizeInPixels, item._iMagical);
		DrawItem(item, slotPatch, bottomLeft, GetInvItemSprite(item._iCurs + CURSOR_FIRSTITEM));
		PatchCopy(picture, slotPatch, x, y, false);
	}
	const Surface iconPatch = *PanelPatch;
	PatchCopy(picture, iconPatch, PanelIconX, PanelIconY, true);
	SetSpellTrans(static_cast<SpellType>(look.spellType));
	DrawLargeSpellIcon(iconPatch, { 0, PanelPatchSize - 1 }, static_cast<SpellID>(look.spell));
	PatchCopy(picture, iconPatch, PanelIconX, PanelIconY, false);
	// the hero's number and level go in the picture too, so nothing is written on it each frame
	DrawString(picture, StrCat("P", look.pnum + 1), Rectangle { { PanelContentX * 2 / 3, PanelRowY * 2 / 3 }, { 18, 13 } },
	    { .flags = UiFlags::AlignCenter | UiFlags::VerticalCenter | (look.dead ? UiFlags::ColorRed : (look.holder ? UiFlags::ColorYellow : UiFlags::ColorWhite)), .spacing = 0 });
	DrawString(picture, StrCat(look.level), Rectangle { { (PanelContentX + 238 - PanelFieldW) * 2 / 3, PanelRowY * 2 / 3 }, { 19, 13 } },
	    { .flags = UiFlags::AlignCenter | UiFlags::VerticalCenter | UiFlags::ColorWhite, .spacing = 0 });
	PanelLooks[slot] = look;
}

/** The local heroes in the order of their numbers; returns how many. */
int LocalHeroes(const Player *heroes[MAX_PLRS])
{
	int n = 0;
	for (size_t pnum = 0; pnum < Players.size() && pnum < MAX_PLRS; pnum++) {
		const Player &player = Players[pnum];
		if (player.plractive && IsLocalPlayer(player))
			heroes[n++] = &player;
	}
	return n;
}

bool WantSmallPanels()
{
	if (JoinedCount == 0 || MyPlayer == nullptr || !gbRunGame)
		return false;
	const Player *heroes[MAX_PLRS];
	const int n = LocalHeroes(heroes);
	if (n < 2 || n > PanelSlots)
		return false;
	// whatever needs the main panel, or was laid out around it, has it back for as long as it is open
	// (not the quick spell list: it stands over the row as over the main panel, and the name of the
	// spell picked in it goes on its hero's line, UpdateTargetText)
	return !(IsLeftPanelOpen() || IsRightPanelOpen() || IsPlayerInStore() || qtextflag || HelpFlag || ChatLogFlag || gmenu_is_active()
	    || DropGoldFlag || IsStashOpen || ChatFlag);
}

bool WantSteadyCamera()
{
	if (JoinedCount == 0 || MyPlayer == nullptr || !gbRunGame)
		return false;
	const Player *heroes[MAX_PLRS];
	return LocalHeroes(heroes) >= 2;
}

/** The text as it fits in `width` pixels: cut short with "..." when it is too long. */
std::string_view FitLine(std::string_view text, int width, std::string &buffer)
{
	if (GetLineWidth(text, GameFont12, 1) <= width)
		return text;
	buffer.assign(text.data(), text.size());
	while (!buffer.empty()) {
		// the last character, all of its bytes
		while (!buffer.empty() && (static_cast<uint8_t>(buffer.back()) & 0xC0) == 0x80)
			buffer.pop_back();
		if (!buffer.empty())
			buffer.pop_back();
		while (!buffer.empty() && buffer.back() == ' ')
			buffer.pop_back();
		if (GetLineWidth(StrCat(buffer, "..."), GameFont12, 1) <= width)
			break;
	}
	buffer += "...";
	return buffer;
}

/**
 * Text in a w x h box at (x, y), cut to `fitWidth` with "...": drawn into `cache` only when it changes, copied each frame.
 * Over a see-through background only the text's own pixels are copied.
 */
void DrawCachedLine(const Surface &out, int x, int y, int w, int h, int fitWidth, UiFlags align, bool seeThrough,
    const std::string &text, UiFlags color, LineCache &cache)
{
	if (text.empty())
		return;
	if (!cache.pixels || cache.text != text || cache.color != color) {
		cache.text = text;
		cache.color = color;
		std::string cut;
		const std::string_view fitted = FitLine(text, fitWidth, cut);
		const auto draw = [&](const Surface &s, uint8_t background) {
			FillRect(s, 0, 0, w, h, background);
			DrawString(s, fitted, Rectangle { { 0, 0 }, { w, h } }, { .flags = color | align, .spacing = 1 });
		};
		if (!cache.pixels)
			cache.pixels.emplace(w, h);
		draw(*cache.pixels, 0);
		if (seeThrough) {
			// drawn a second time over another colour: where the two differ, the text left the background alone
			if (!cache.drawn)
				cache.drawn.emplace(w, h);
			const Surface drawn = *cache.drawn;
			draw(drawn, 1);
			for (int dy = 0; dy < h; dy++) {
				const uint8_t *a = cache.pixels->at(0, dy);
				uint8_t *b = drawn.at(0, dy);
				for (int dx = 0; dx < w; dx++)
					b[dx] = a[dx] == b[dx] ? 1 : 0;
			}
		}
	}
	const int cw = std::min(w, out.w() - x);
	if (x < 0 || cw <= 0)
		return;
	for (int dy = std::max(0, -y); dy < h && y + dy < out.h(); dy++) {
		const uint8_t *src = cache.pixels->at(0, dy);
		uint8_t *dst = out.at(x, y + dy);
		if (!seeThrough) {
			std::memcpy(dst, src, cw);
			continue;
		}
		const uint8_t *mask = cache.drawn->at(0, dy);
		for (int dx = 0; dx < cw; dx++) {
			if (mask[dx] != 0)
				dst[dx] = src[dx];
		}
	}
}

void FreePanelPictures()
{
	PanelTemplate = std::nullopt;
	PanelPatch = std::nullopt;
	for (int i = 0; i < PanelSlots; i++) {
		PanelPictures[i] = std::nullopt;
		PanelLooks[i] = {};
		PanelLines[i] = {};
	}
}
} // namespace

bool LocalCoopSmallPanels()
{
	return SmallPanelsUp;
}

int LocalCoopCameraPanelHeight(int panelHeight)
{
	return CameraSteady ? LocalCoopPanelRowHeight : panelHeight;
}

void LocalCoopUpdateLayout()
{
	if (PointerPanelDirty) {
		PointerPanelDirty = false;
		RedrawEverything();
	}
	const bool want = WantSmallPanels();
	const bool steady = WantSteadyCamera();
	if (want == SmallPanelsUp && steady == CameraSteady)
		return;
	SmallPanelsUp = want;
	CameraSteady = steady;
	CalculatePanelAreas();
	CalcViewportGeometry();
	RedrawEverything();
	if (!want) {
		// no longer two or three heroes here (not just a menu open): the pictures' memory goes back
		const Player *heroes[MAX_PLRS];
		const int n = LocalHeroes(heroes);
		if (n < 2 || n > PanelSlots)
			FreePanelPictures();
	}
	std::printf("COOPUI layout: %s, view height %d, camera %s\n", want ? "small panels" : "main panel", static_cast<int>(gnViewportHeight), steady ? "steady" : "classic");
}

void LocalCoopDrawPanels(const Surface &out)
{
	if (!SmallPanelsUp)
		return;
	const Player *heroes[MAX_PLRS];
	const int n = LocalHeroes(heroes);
	if (!PanelTemplate)
		BuildPanelTemplate();
	const int rowY = out.h() - LocalCoopPanelRowHeight;
	const int y = out.h() - PanelOutH;
	FillRect(out, 0, rowY, out.w(), LocalCoopPanelRowHeight, 0);
	for (int slot = 0; slot < PanelSlots; slot++) {
		// two heroes: left and right, the middle place empty; three: the second in the middle
		const Player *player = nullptr;
		if (n >= PanelSlots)
			player = heroes[slot];
		else if (slot != 1)
			player = heroes[slot == 0 ? 0 : 1];
		if (player == nullptr) {
			PanelPictures[slot] = std::nullopt; // an empty place stays blank
			PanelLooks[slot] = {};
			PanelLines[slot] = {};
			continue;
		}
		if (const PanelLook look = LookOf(*player); !PanelPictures[slot] || !(look == PanelLooks[slot]))
			BuildPanelPicture(slot, *player, look);
		const int x = 4 + slot * (PanelOutW + 3);
		const Surface picture = *PanelPictures[slot];
		for (int dy = 0; dy < PanelOutH; dy++)
			std::memcpy(out.at(x, y + dy), picture.at(0, dy), PanelOutW);
		// what the hero is aiming at, in the line over its panel and never past its edges
		DrawCachedLine(out, x, rowY, PanelOutW, NameLineH, PanelOutW - 4, UiFlags::AlignCenter | UiFlags::VerticalCenter, false,
		    TargetText[player->getId()], TargetColor[player->getId()], PanelLines[slot]);
	}
}
// ---- end of the small panels

/** Whether something is open that the strips would lie over: they are put away until it closes. */
bool StripsGiveWay()
{
	return BottomCornersCovered() || DropGoldFlag || IsStashOpen || PauseMode != 0;
}

/** A third strip (four heroes here) stands above the second, in the right corner. */
constexpr int StripStackStep = BoxHeight + 4;

int LocalCoopStripTop()
{
	if (JoinedCount == 0 || SmallPanelsUp || StripsGiveWay())
		return -1;
	int top = -1;
	int strips = 0;
	for (size_t pnum = 0; pnum < Players.size() && pnum < MAX_PLRS; pnum++) {
		const Player &player = Players[pnum];
		if (!player.plractive || &player == MyPlayer || !IsLocalPlayer(player))
			continue;
		const int place = strips++;
		if (!StripHidden[pnum])
			top = GetMainPanel().position.y - GapAbovePanel - BoxHeight - (place >= 2 ? StripStackStep : 0);
	}
	return top;
}

namespace {
/**
 * What each local hero is aiming at, for the line over its small panel or at the foot of its strip
 * (the hero who holds the main panel has its text box for that).
 */
void UpdateTargetText()
{
	const bool strips = !SmallPanelsUp && JoinedCount > 0 && !StripsGiveWay();
	const size_t count = std::min<size_t>(Players.size(), MAX_PLRS);
	bool due[MAX_PLRS] = {};
	for (size_t pnum = 0; pnum < count; pnum++) {
		Player &player = Players[pnum];
		const bool shown = SmallPanelsUp || (strips && &player != MyPlayer && !StripHidden[pnum]);
		if (shown && player.plractive && IsLocalPlayer(player) && player.leftFallen && !player.isOnActiveLevel()) {
			// fallen on another level: where the party has to go to bring this hero back
			if (player.plrIsOnSetLevel)
				TargetText[pnum] = std::string(_(QuestLevelNames[player.plrlevel]));
			else if (player.plrlevel > 20)
				TargetText[pnum] = fmt::format(fmt::runtime(_("Level: Crypt {:d}")), player.plrlevel - 20);
			else if (player.plrlevel > 16)
				TargetText[pnum] = fmt::format(fmt::runtime(_("Level: Nest {:d}")), player.plrlevel - 16);
			else
				TargetText[pnum] = fmt::format(fmt::runtime(_("Level: {:d}")), player.plrlevel);
			TargetColor[pnum] = UiFlags::ColorRed;
		} else if (!shown || !OnSharedScreen(player)) {
			TargetText[pnum].clear();
		} else if (&player == MyPlayer && SpellSelectFlag) {
			// the quick spell list is open: the spell picked in it, as the main panel's text box would say
			TargetText[pnum] = SpellListSelectionTitle();
			TargetColor[pnum] = UiFlags::ColorWhite;
		} else if (&player == MyPlayer)
			CoopTargetLabel(TargetText[pnum], TargetColor[pnum], false); // its controller searched this frame already
		else if (static_cast<int>(pnum) == KbmSlot) {
			// what its own pointer is on (ProcessKeyboardMouse)
			TargetText[pnum] = Kbm.text;
			TargetColor[pnum] = Kbm.color;
		} else
			due[pnum] = true;
	}
	// The others search in turn, one a game tick: each search walks the floor around its hero.
	static size_t next = 0;
	for (size_t k = 0; k < count; k++) {
		const size_t pnum = (next + k) % count;
		if (!due[pnum])
			continue;
		const LocalPlayerScope scope(Players[pnum]);
		CoopTargetLabel(TargetText[pnum], TargetColor[pnum], true);
		next = pnum + 1;
		break;
	}
	for (size_t pnum = 0; pnum < count; pnum++) {
		if (dc::TestScriptOnDisc()) {
			static std::string printed[MAX_PLRS];
			if (printed[pnum] != TargetText[pnum]) {
				printed[pnum] = TargetText[pnum];
				std::printf("COOPNAME %d %s\n", static_cast<int>(pnum) + 1, printed[pnum].c_str());
			}
		}
	}
}
} // namespace

void LocalCoopDrawHud(const Surface &out)
{
	constexpr int BarWidth = BoxWidth - 39;
	// (with the small panels up every hero has a panel, and nobody a strip)
	const int stripY = SmallPanelsUp || StripsGiveWay() ? -1 : GetMainPanel().position.y - GapAbovePanel - BoxHeight;
	int strips = 0;
	int choiceY = 6;
	for (size_t pnum = 0; pnum < Players.size() && pnum < MAX_PLRS; pnum++) {
		const Player &player = Players[pnum];
		if (Choosing[pnum] >= 0 && !Joined[pnum]) {
			constexpr int ChoiceWidth = 196;
			constexpr int ChoiceHeight = 44;
			const int cx = out.w() - ChoiceWidth - 6;
			const HeroChoice &choice = Choices[Choosing[pnum]];
			const std::string_view className = _(GetPlayerDataForClass(choice.hero.heroClass).className);
			DrawHalfTransparentRectTo(out, cx, choiceY, ChoiceWidth, ChoiceHeight);
			DrawString(out, StrCat(pnum + 1, "  < ", choice.isNew ? _("New Hero") : std::string_view(choice.hero.name), " >"), Rectangle { { cx + 4, choiceY + 2 }, { ChoiceWidth - 8, 14 } },
			    { .flags = UiFlags::ColorWhitegold });
			DrawString(out, choice.isNew ? std::string(className) : fmt::format(fmt::runtime(_("{:s}, level {:d}")), className, static_cast<int>(choice.hero.level)),
			    Rectangle { { cx + 4, choiceY + 15 }, { ChoiceWidth - 8, 14 } }, { .flags = UiFlags::ColorWhite });
			DrawString(out, static_cast<int>(pnum) == KbmChoosingSlot ? _("Enter join   Esc back") : _("A join   B back"), Rectangle { { cx + 4, choiceY + 28 }, { ChoiceWidth - 8, 14 } }, { .flags = UiFlags::ColorWhite });
			choiceY += ChoiceHeight + 4;
			continue;
		}
		if (JoinedCount == 0 || !player.plractive || &player == MyPlayer || !IsLocalPlayer(player))
			continue;
		// The first hero without the main panel has the left corner, the next one the right,
		// a third one the right corner above the second; a hidden strip keeps its place.
		const int place = strips++;
		const bool left = place == 0;
		const int x = left ? 6 : out.w() - BoxWidth - 6;
		if (StripHidden[pnum] || stripY < 0)
			continue;
		// An open character sheet or inventory covers that corner: the strip waits behind it.
		if (left ? IsLeftPanelOpen() : IsRightPanelOpen())
			continue;
		if (!Scratch)
			Scratch.emplace(ScratchSize, ScratchSize);
		const int y = stripY - (place >= 2 ? StripStackStep : 0);
		DrawHalfTransparentRectTo(out, x, y, BoxWidth, BoxHeight);
		DrawStripSpell(out, player, x + 3, y + 3);
		const bool dead = player.hasNoLife();
		DrawString(out, StrCat(player.getId() + 1, " ", player._pName), Rectangle { { x + 35, y + 2 }, { BoxWidth - 39, 14 } },
		    { .flags = dead ? UiFlags::ColorRed : UiFlags::ColorWhite });
		const int life = player._pMaxHP > 0 ? std::clamp(BarWidth * std::max(player._pHitPoints, 0) / player._pMaxHP, 0, BarWidth) : 0;
		const int mana = player._pMaxMana > 0 ? std::clamp(BarWidth * std::max(player._pMana, 0) / player._pMaxMana, 0, BarWidth) : 0;
		FillRect(out, x + 35, y + 17, BarWidth, 4, PAL16_GRAY + 13);
		FillRect(out, x + 35, y + 23, BarWidth, 4, PAL16_GRAY + 13);
		if (life > 0)
			FillRect(out, x + 35, y + 17, life, 4, PAL8_RED + 2);
		if (mana > 0)
			FillRect(out, x + 35, y + 23, mana, 4, PAL8_BLUE + 2);
		DrawStripBelt(out, player, x + 2, y + 34);
		DrawCachedLine(out, x + 4, y + BoxHeight - StripTargetH - 1, BoxWidth - 8, StripTargetH, BoxWidth - 8, UiFlags::VerticalCenter, true,
		    TargetText[pnum], TargetColor[pnum], StripLines[pnum]);
	}
	// The pointer of the hero on the keyboard and mouse while it does not hold the main panel (the
	// game's own pointer is the holder's). The view and the row of small panels are drawn again
	// every frame; the main panel is not.
	bool onPanel = false;
	if (KbmSlot >= 0 && KbmSlot != MyPlayerId && OnSharedScreen(Players[KbmSlot])) {
		const Size size = GetInvItemSize(CURSOR_HAND);
		const Point at = Kbm.pointer.position;
		DrawSoftwareCursor(out, at + Displacement { 0, size.height - 1 }, CURSOR_HAND);
		onPanel = !SmallPanelsUp && at.y + size.height > GetMainPanel().position.y;
	}
	// (for as long as the pointer is over the main panel, and once more when it has left, the
	// panel is drawn again with the next frame: LocalCoopUpdateLayout)
	if (onPanel || PointerOverPanel)
		PointerPanelDirty = true;
	PointerOverPanel = onPanel;
}

bool LocalCoopAllDead()
{
	for (const Player &player : Players) {
		if (player.plractive && IsLocalPlayer(player) && !player.hasNoLife())
			return false;
	}
	return true;
}

void LocalCoopTestDump()
{
	std::printf("COOP inspect==my %d my %d\n", InspectPlayer == MyPlayer ? 1 : 0, static_cast<int>(MyPlayerId));
	std::printf("COOPDEV keyboard hero %d choosing %d pointer %d,%d on %d,%d; controllers of the heroes %d %d %d %d; control mode %d device %d; game pointer %d,%d; store %d\n", KbmSlot + 1, KbmChoosingSlot + 1,
	    Kbm.pointer.position.x, Kbm.pointer.position.y, Kbm.pointer.tile.x, Kbm.pointer.tile.y, SlotPad[0], SlotPad[1], SlotPad[2], SlotPad[3],
	    static_cast<int>(ControlMode), static_cast<int>(ControlDevice), MousePosition.x, MousePosition.y, IsPlayerInStore() ? 1 : 0);
	std::printf("COOPUI holder %d inventory %d cursor %d\n", static_cast<int>(MyPlayerId) + 1, invflag ? 1 : 0, pcurs);
	for (size_t i = 0; i < Players.size(); i++) {
		const Player &player = Players[i];
		if (player.plractive)
			std::printf("PLAYERSTAT %u str %d mag %d dex %d belt0 type %d stat %d curs %d idx %d misc %d belt1 type %d curs %d\n", static_cast<unsigned>(i + 1), player._pStrength, player._pMagic, player._pDexterity, static_cast<int>(player.SpdList[0]._itype), player.SpdList[0]._iStatFlag ? 1 : 0, player.SpdList[0]._iCurs, static_cast<int>(player.SpdList[0].IDidx), static_cast<int>(player.SpdList[0]._iMiscId), static_cast<int>(player.SpdList[1]._itype), player.SpdList[1]._iCurs);
		if (player.plractive)
			std::printf("PLAYER %u at %d,%d level %d mode %d hp %d exp %u gold %d local %d spell %d type %d mana %d\n", static_cast<unsigned>(i + 1), player.position.tile.x, player.position.tile.y, player.plrlevel, static_cast<int>(player._pmode), player._pHitPoints >> 6, static_cast<unsigned>(player._pExperience), player._pGold, IsLocalPlayer(player) ? 1 : 0,
			    static_cast<int>(player._pRSpell), static_cast<int>(player._pRSplType), player._pMana >> 6);
		if (player.plractive) {
			int worn = 0;
			for (const Item &item : player.InvBody)
				worn += item.isEmpty() ? 0 : 1;
			std::printf("COOPGEAR %u worn %d floor %d\n", static_cast<unsigned>(i + 1), worn, static_cast<int>(ActiveItemCount));
		}
	}
}

void LocalCoopTestPointer(int what)
{
	if (KbmSlot < 0)
		return;
	const Player &player = Players[KbmSlot];
	Point tile {};
	int best = INT32_MAX;
	const auto consider = [&](Point at) {
		const int distance = player.position.tile.WalkingDistance(at);
		if (distance < best) {
			best = distance;
			tile = at;
		}
	};
	static const char *const Names[] = { "monster", "item", "object", "townsperson" };
	if (what == 0) {
		for (size_t i = 0; i < ActiveMonsterCount; i++) {
			const Monster &monster = Monsters[ActiveMonsters[i]];
			if (monster.hitPoints > 0 && !monster.isPlayerMinion())
				consider(monster.position.tile);
		}
	} else if (what == 1) {
		for (int i = 0; i < ActiveItemCount; i++)
			consider(Items[ActiveItems[i]].position);
	} else if (what == 2) {
		for (int i = 0; i < ActiveObjectCount; i++) {
			const Object &object = Objects[ActiveObjects[i]];
			if (object.canInteractWith())
				consider(object.position);
		}
	} else if (what == 3) {
		for (const Towner &towner : Towners)
			consider(towner.position);
	} else {
		return;
	}
	if (best == INT32_MAX) {
		std::printf("COOPTEST no %s for the pointer\n", Names[what]);
		return;
	}
	const int zoom = *GetOptions().Graphics.zoom ? 2 : 1;
	const Point shown = GetScreenPosition(tile) + Displacement { TILE_WIDTH / 2, -TILE_HEIGHT / 2 };
	const Point screen { std::clamp<int>(shown.x * zoom, 0, gnScreenWidth - 1), std::clamp<int>(shown.y * zoom, 0, gnScreenHeight - 1) };
	if (KbmSlot == MyPlayerId) {
		MousePosition = screen;
		SetCursorPos(screen);
	} else {
		Kbm.pointer.position = screen;
	}
	const Object *const objectThere = what == 2 ? FindObjectAtPosition(tile) : nullptr;
	std::printf("COOPTEST pointer of player %d on the %s at %d,%d (screen %d,%d), %d steps away; object type %d state %d\n", KbmSlot + 1, Names[what], tile.x, tile.y, screen.x, screen.y, best,
	    objectThere != nullptr ? static_cast<int>(objectThere->_otype) : -1, objectThere != nullptr ? objectThere->_oVar4 : -1);
}

LocalPlayerScope::LocalPlayerScope(Player &player)
    : savedPlayer_(MyPlayer)
    , savedPlayerId_(MyPlayerId)
    , active_(&player != MyPlayer && IsLocalPlayer(player))
{
	if (!active_)
		return;
	if (ScopeDepth++ == 0)
		ScopeOuterPlayer = MyPlayer;
	MyPlayer = &player;
	MyPlayerId = player.getId();
}

bool LocalPlayerScope::IsActive()
{
	return ScopeDepth != 0;
}

LocalPlayerScope::~LocalPlayerScope()
{
	if (!active_)
		return;
	ScopeDepth--;
	MyPlayer = savedPlayer_;
	MyPlayerId = savedPlayerId_;
}

void LocalCoopReset()
{
	CameraValid = false;
	PanelRequest = -1;
	PanelCursorPlayer = -1;
	SDL_DC_SetPrimaryPad(0);
	for (int slot = 0; slot < MAX_PLRS; slot++)
		SlotPad[slot] = slot;
	KbmSlot = -1;
	KbmChoosingSlot = -1;
	Kbm = {};
	for (bool &hasSave : HasSave)
		hasSave = false;
	for (int &choosing : Choosing)
		choosing = -1;
	for (bool &joined : Joined)
		joined = false;
	JoinedCount = 0;
	for (bool &left : GearLeft)
		left = false;
	for (uint32_t &buttons : LastButtons)
		buttons = 0;
	for (bool &startAlone : StartAlone)
		startAlone = false;
	for (bool &hidden : StripHidden)
		hidden = false;
	for (size_t pnum = 0; pnum < MAX_PLRS; pnum++) {
		OnExit[pnum] = true;
		ExitWaiting[pnum] = false;
	}
	FreePanelPictures();
	for (std::string &text : TargetText)
		text.clear();
	for (LineCache &line : StripLines)
		line = {};
	if (SmallPanelsUp || CameraSteady) {
		SmallPanelsUp = false;
		CameraSteady = false;
		CalculatePanelAreas();
		CalcViewportGeometry();
	}
}

bool LocalCoopKeyboardHeroHolds()
{
	return KbmSlot >= 0 && KbmSlot == (ScopeDepth != 0 ? static_cast<int>(ScopeOuterPlayer->getId()) : static_cast<int>(MyPlayerId));
}

const CoopPointer *LocalCoopOwnPointer(const Player &player)
{
	if (KbmSlot < 0 || static_cast<int>(player.getId()) != KbmSlot || LocalCoopKeyboardHeroHolds())
		return nullptr;
	return &Kbm.pointer;
}

bool LocalCoopKeyboardMouseEvent(const SDL_Event &event)
{
	const bool key = event.type == SDL_KEYDOWN || event.type == SDL_KEYUP;
	const bool mouse = event.type == SDL_MOUSEMOTION || event.type == SDL_MOUSEBUTTONDOWN || event.type == SDL_MOUSEBUTTONUP;
	if ((!key && !mouse) || !gbIsMultiplayer || !IsLoopback || MyPlayer == nullptr || !gbRunGame)
		return false;
	const auto noteKey = [&] {
		if (event.type == SDL_KEYDOWN && Kbm.keyCount < static_cast<int>(std::size(Kbm.keys)))
			Kbm.keys[Kbm.keyCount++] = event.key.keysym.sym;
	};
	if (KbmSlot < 0) {
		// Not a hero of their own (yet): only the key that brings one in, and the join box's keys.
		if (!key || (KbmChoosingSlot < 0 && event.key.keysym.sym != KbmJoinKey))
			return false;
		noteKey();
		return true;
	}
	if (KbmSlot == MyPlayerId)
		return false; // that hero holds the main panel: the game's own keyboard and mouse

	// Its own hero, who does not hold the panel: noted here, acted on at the game tick.
	CoopPointer &pointer = Kbm.pointer;
	if (key) {
		const SDLKey sym = event.key.keysym.sym;
		if (sym == SDLK_LSHIFT || sym == SDLK_RSHIFT)
			pointer.shift = event.type == SDL_KEYDOWN;
		else
			noteKey();
		return true;
	}
	if (event.type == SDL_MOUSEMOTION) {
		// The mouse says how far it moved. (A test script says where the pointer is.)
		if (event.motion.xrel != 0 || event.motion.yrel != 0) {
			pointer.position.x += event.motion.xrel;
			pointer.position.y += event.motion.yrel;
		} else {
			pointer.position = { event.motion.x, event.motion.y };
		}
		pointer.position.x = std::clamp<int>(pointer.position.x, 0, gnScreenWidth - 1);
		pointer.position.y = std::clamp<int>(pointer.position.y, 0, gnScreenHeight - 1);
		return true;
	}
	const bool down = event.type == SDL_MOUSEBUTTONDOWN;
	if (event.button.button == SDL_BUTTON_LEFT) {
		if (down && pointer.down == 0) {
			pointer.down = CLICK_LEFT;
			pointer.leftPressed = true;
		} else if (!down && pointer.down == CLICK_LEFT) {
			pointer.down = 0;
		}
	} else if (event.button.button == SDL_BUTTON_RIGHT) {
		if (down && pointer.down == 0) {
			pointer.down = CLICK_RIGHT;
			pointer.rightPressed = true;
		} else if (!down && pointer.down == CLICK_RIGHT) {
			pointer.down = 0;
		}
	}
	return true;
}

namespace {

/** F2 on the keyboard: the join box for a hero played with the keyboard and mouse. */
void OpenKeyboardJoinBox()
{
	// Only beside a hero who has a controller: the keyboard and mouse were that hero's too until now.
	if (MyPlayer->_pLvlChanging || SlotPad[MyPlayerId] < 0 || !ReadPad(SlotPad[MyPlayerId]).present)
		return;
	// The first place nobody plays: the heroes are numbered in the order they came in. (A
	// controller that would have had that place takes the next free one when it presses Start.)
	int slot = -1;
	for (int place = 0; place < MAX_PLRS && slot < 0; place++) {
		if (place != MyPlayerId && !Joined[place] && !Players[place].plractive && Choosing[place] < 0)
			slot = place;
	}
	if (slot < 0)
		return;
	SlotPad[slot] = -1;
	BuildChoices();
	Choosing[slot] = NextChoice(static_cast<int>(ChoiceCount) - 1, 1);
	KbmChoosingSlot = slot;
	std::printf("COOP keyboard opens the join box for player %d\n", slot + 1);
}

/** The keys and the mouse of the hero played with them, once a game tick. */
void ProcessKeyboardMouse()
{
	SDLKey keys[std::size(Kbm.keys)];
	const int keyCount = Kbm.keyCount;
	std::copy_n(Kbm.keys, keyCount, keys);
	Kbm.keyCount = 0;

	if (KbmSlot < 0) {
		for (int i = 0; i < keyCount; i++) {
			if (KbmChoosingSlot < 0) {
				if (keys[i] == KbmJoinKey)
					OpenKeyboardJoinBox();
				continue;
			}
			const int slot = KbmChoosingSlot;
			int &choosing = Choosing[slot];
			if (choosing < 0) {
				KbmChoosingSlot = -1;
				continue;
			}
			switch (keys[i]) {
			case SDLK_LEFT:
				choosing = NextChoice(choosing, -1);
				break;
			case SDLK_RIGHT:
				choosing = NextChoice(choosing, 1);
				break;
			case SDLK_ESCAPE:
				choosing = -1;
				KbmChoosingSlot = -1;
				break;
			case SDLK_RETURN:
			case SDLK_KP_ENTER: {
				const HeroChoice choice = Choices[choosing];
				choosing = -1;
				KbmChoosingSlot = -1;
				if (ChoiceIsTaken(choice) || MyPlayer->_pLvlChanging)
					break;
				Join(static_cast<uint8_t>(slot), choice);
				if (!Joined[slot])
					break;
				// From here on the keyboard and mouse are this hero's, and the hero who holds the
				// panel plays with its controller alone.
				KbmSlot = slot;
				Kbm = {};
				Kbm.pointer.position = MousePosition;
				sgbMouseDown = CLICK_NONE;
				LastPlayerAction = PlayerActionType::None;
				CoopSetControlMode(false);
				std::printf("COOP keyboard and mouse play player %d\n", slot + 1);
				return;
			}
			default:
				break;
			}
		}
		// (as for a controller's box: it closes when the party changes level)
		if (KbmChoosingSlot >= 0 && MyPlayer->_pLvlChanging) {
			Choosing[KbmChoosingSlot] = -1;
			KbmChoosingSlot = -1;
		}
		return;
	}
	if (KbmSlot == MyPlayerId)
		return;

	Player &player = Players[KbmSlot];
	const bool able = player.plractive && player.isOnActiveLevel() && !player._pLvlChanging && !player.hasNoLife();
	if (!able) {
		const Point at = Kbm.pointer.position;
		Kbm.pointer = {};
		Kbm.pointer.position = at;
		Kbm.text.clear();
		return;
	}
	const LocalPlayerScope scope(player);
	for (int i = 0; i < keyCount; i++) {
		const SDLKey sym = keys[i];
		if (sym >= SDLK_1 && sym <= SDLK_8) {
			CoopPerform(CoopAction::Belt, sym - SDLK_1);
		} else if (sym >= SDLK_F5 && sym <= SDLK_F8) {
			CoopPerform(CoopAction::QuickSpell, sym - SDLK_F5);
		} else if (sym != KbmJoinKey && sym != SDLK_LCTRL && sym != SDLK_RCTRL && sym != SDLK_LALT && sym != SDLK_RALT && sym != SDLK_CAPSLOCK && sym != SDLK_NUMLOCK) {
			// Everything else is the main panel's (inventory, character, spell book, quick spells,
			// the map, the menu): the hero asks for the panel, and has the key when it gets it.
			LocalCoopRequestPanel(player);
			Kbm.panelKey = sym;
		}
	}
	CoopPointerTick(Kbm.pointer, Kbm.text, Kbm.color);
}

} // namespace

void LocalCoopProcessInput()
{
	if (!gbIsMultiplayer || !IsLoopback || MyPlayer == nullptr)
		return;

	// Every controller but the one of the hero who holds the main panel: that one goes
	// through the full control scheme (joystick 0).
	for (int padIndex = 0; padIndex < MAX_PLRS; padIndex++) {
		int slot = SlotOfPad(padIndex);
		if (slot == MyPlayerId)
			continue;
		const PadState pad = ReadPad(padIndex);
		const uint32_t pressed = pad.buttons & ~LastButtons[padIndex];
		LastButtons[padIndex] = pad.buttons;
		if (!pad.present)
			continue;
		if (slot < 0) {
			// its place went to the hero on the keyboard and mouse: Start takes the next free one
			if ((pressed & CONT_START) == 0)
				continue;
			// (a controller that would have had that place, and has not joined, is sent on the same way)
			for (int free = 0; free < MAX_PLRS && slot < 0; free++) {
				if (free != MyPlayerId && free != KbmSlot && free != KbmChoosingSlot && Choosing[free] < 0 && !Joined[free] && !Players[free].plractive)
					slot = free;
			}
			if (slot < 0)
				continue;
			SlotPad[slot] = padIndex;
		}
		const auto pnum = static_cast<uint8_t>(slot);

		Player &player = Players[pnum];
		if (!Joined[pnum]) {
			// Start opens the join box; left and right pick a hero; A joins, B closes it.
			if (player.plractive || MyPlayer->_pLvlChanging) {
				Choosing[pnum] = -1;
			} else if (Choosing[pnum] < 0) {
				if ((pressed & CONT_START) != 0) {
					BuildChoices();
					Choosing[pnum] = NextChoice(static_cast<int>(ChoiceCount) - 1, 1);
				}
			} else if ((pressed & CONT_DPAD_LEFT) != 0) {
				Choosing[pnum] = NextChoice(Choosing[pnum], -1);
			} else if ((pressed & CONT_DPAD_RIGHT) != 0) {
				Choosing[pnum] = NextChoice(Choosing[pnum], 1);
			} else if ((pressed & CONT_B) != 0) {
				Choosing[pnum] = -1;
			} else if ((pressed & (CONT_A | CONT_START)) != 0) {
				const HeroChoice choice = Choices[Choosing[pnum]];
				Choosing[pnum] = -1;
				if (!ChoiceIsTaken(choice))
					Join(pnum, choice);
			}
			continue;
		}
		// Start asks for the main panel when it is let go, and only if neither trigger was
		// down while it was held: Start + L (performance meter) and Start + R (Zoom) belong
		// to the hero who holds the panel, and tried on this controller they must not take
		// the panel away from that hero.
		const bool startHeld = (pad.buttons & CONT_START) != 0;
		if ((pressed & CONT_START) != 0)
			StartAlone[padIndex] = true;
		if (pad.leftTrigger || pad.rightTrigger)
			StartAlone[padIndex] = false;
		// Start + Y puts this hero's strip away, and brings it back.
		if (startHeld && (pressed & CONT_Y) != 0) {
			StartAlone[padIndex] = false;
			StripHidden[pnum] = !StripHidden[pnum];
			std::printf("COOP strip of player %d %s\n", pnum + 1, StripHidden[pnum] ? "hidden" : "shown");
		}
		if (!startHeld && StartAlone[padIndex]) {
			StartAlone[padIndex] = false;
			LocalCoopRequestPanel(player);
		}
		if (!player.plractive || !player.isOnActiveLevel() || player._pLvlChanging || player.hasNoLife())
			continue;

		const LocalPlayerScope scope(player);
		CoopWalkInDir(player, PadDirection(pad));

		// The same buttons as player 1's defaults. Held attack repeats; the rest act once.
		const bool leftTriggerPressed = pad.leftTrigger && !LastLeftTrigger[padIndex];
		const bool rightTriggerPressed = pad.rightTrigger && !LastRightTrigger[padIndex];
		LastLeftTrigger[padIndex] = pad.leftTrigger;
		LastRightTrigger[padIndex] = pad.rightTrigger;
		if ((pad.buttons & CONT_B) != 0) {
			if ((pressed & CONT_B) != 0 || (player._pmode == PM_STAND && player.destAction == ACTION_NONE))
				CoopPerform(CoopAction::Primary);
		} else if ((pressed & CONT_Y) != 0 && !startHeld) {
			CoopPerform(CoopAction::Secondary);
		} else if ((pressed & CONT_X) != 0) {
			CoopPerform(CoopAction::Spell);
		}
		// (no potion for a trigger pressed with Start: that was meant as one of the two above)
		if (leftTriggerPressed && !startHeld)
			CoopPerform(CoopAction::Heal);
		if (rightTriggerPressed && !startHeld)
			CoopPerform(CoopAction::Mana);
	}

	ProcessKeyboardMouse();

	if (PanelCursorPlayer >= 0) {
		Player &player = Players[PanelCursorPlayer];
		if (!player.plractive || !player.isOnActiveLevel() || player._pLvlChanging || player.hasNoLife()) {
			PanelCursorPlayer = -1;
		} else if (PanelIsFree()) {
			PanelCursorPlayer = -1;
			PanelRequest = -1;
			if (&player != MyPlayer)
				GivePanelTo(player);
			SpellbookFlag = false;
			invflag = true;
			FocusOnInventory();
			NewCursor(PanelCursor);
			std::printf("COOP inventory for player %d with cursor %d\n", MyPlayerId + 1, PanelCursor);
		} else if (--PanelCursorTicks <= 0) {
			PanelCursorPlayer = -1;
			EventPlrMsg(fmt::format(fmt::runtime(_("{:s}: the panel is in use")), player._pName), UiFlags::ColorWhite);
			std::printf("COOP inventory for player %d refused: panel in use\n", static_cast<int>(player.getId()) + 1);
		}
	}

	if (PanelRequest >= 0) {
		Player &player = Players[PanelRequest];
		PanelRequest = -1;
		// (a hero lying fallen on another level cannot hold the panel)
		if (player.plractive && &player != MyPlayer && player.isOnActiveLevel()) {
			if (PanelIsFree()) {
				GivePanelTo(player);
			} else {
				EventPlrMsg(fmt::format(fmt::runtime(_("{:s}: the panel is in use")), player._pName), UiFlags::ColorWhite);
				std::printf("COOP panel asked by player %d while the holder is busy\n", static_cast<int>(player.getId()) + 1);
			}
		}
	}

	// The key that asked for the panel for the hero on the keyboard: now that it has it, the key
	// is pressed for it (one press of I hands over the panel and opens the inventory).
	if (Kbm.panelKey != SDLK_UNKNOWN) {
		if (KbmSlot >= 0 && KbmSlot == MyPlayerId) {
			SDL_Event again {};
			again.type = SDL_KEYDOWN;
			again.key.state = SDL_PRESSED;
			again.key.keysym.sym = Kbm.panelKey;
			SDL_PushEvent(&again);
		}
		Kbm.panelKey = SDLK_UNKNOWN;
	}

	// The holder fell: a hero still standing gets the panel at once. (A fallen holder can open
	// nothing, and InGameMenu counts its death as a menu open, so PanelIsFree would refuse every
	// other hero's Start for as long as it lies there.)
	if (MyPlayer->hasNoLife() && !MyPlayer->_pLvlChanging) {
		for (Player &player : Players) {
			if (&player == MyPlayer || !OnSharedScreen(player))
				continue;
			CloseInventory();
			CloseCharPanel();
			CloseGoldDrop();
			SpellbookFlag = false;
			QuestLogIsOpen = false;
			SpellSelectFlag = false;
			std::printf("COOP the holder fell: panel to player %d\n", static_cast<int>(player.getId()) + 1);
			GivePanelTo(player);
			break;
		}
	}

	HandExitsToWalkers();
	UpdateTargetText();
}

#endif

} // namespace devilution
