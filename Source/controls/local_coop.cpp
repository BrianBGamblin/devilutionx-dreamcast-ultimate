/**
 * @file controls/local_coop.cpp
 * @brief Several heroes on one console and one screen, each with its own controller
 */
#include "controls/local_coop.hpp"

#include "player.h"

#ifdef DEVILUTIONX_LOCAL_COOP

#include <cstdio>

#include <dc/maple.h>
#include <dc/maple/controller.h>

#include "controls/axis_direction.h"
#include "controls/plrctrls.h"
#include "lighting.h"
#include "multi.h"
#include "platform/dreamcast/dc_input_script.hpp"
#include "utils/str_cat.hpp"
#include "utils/utf8.hpp"

#endif

namespace devilution {

#ifndef DEVILUTIONX_LOCAL_COOP

bool IsLocalPlayer(const Player &player)
{
	return &player == MyPlayer;
}

#else

namespace {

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

/** Buttons held at the previous tick, per controller port, to see presses. */
uint32_t LastButtons[MAX_PLRS];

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

/** A new hero for the controller in port `pnum`, standing next to player 1. */
void Join(uint8_t pnum)
{
	Player &player = Players[pnum];
	const Player &host = *MyPlayer;

	// Until heroes can be picked from the memory card: a fresh one, a class per port.
	const HeroClass heroClass = pnum == 1 ? HeroClass::Rogue : (pnum == 2 ? HeroClass::Sorcerer : HeroClass::Warrior);
	CreatePlayer(player, heroClass);
	CopyUtf8(player._pName, StrCat("Player ", pnum + 1), sizeof(player._pName));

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
	Joined[pnum] = true;
	JoinedCount++;

	InitPlayer(player, true);
	SyncInitPlrPos(player);
	player.lightId = AddLight(player.position.tile, player._pLightRad);
	ChangeLightXY(player.lightId, player.position.tile);
	ChangeVisionXY(player.getId(), player.position.tile);
	StartStand(player, Direction::South);

	std::printf("COOP join player %d at %d,%d level %d\n", pnum + 1, player.position.tile.x, player.position.tile.y, player.plrlevel);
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

void LocalCoopTestDump()
{
	for (size_t i = 0; i < Players.size(); i++) {
		const Player &player = Players[i];
		if (player.plractive)
			std::printf("PLAYER %u at %d,%d level %d mode %d hp %d local %d\n", static_cast<unsigned>(i + 1), player.position.tile.x, player.position.tile.y, player.plrlevel, static_cast<int>(player._pmode), player._pHitPoints >> 6, IsLocalPlayer(player) ? 1 : 0);
	}
}

LocalPlayerScope::LocalPlayerScope(Player &player)
    : savedPlayer_(MyPlayer)
    , savedPlayerId_(MyPlayerId)
    , active_(&player != MyPlayer)
{
	if (!active_)
		return;
	MyPlayer = &player;
	MyPlayerId = player.getId();
}

LocalPlayerScope::~LocalPlayerScope()
{
	if (!active_)
		return;
	MyPlayer = savedPlayer_;
	MyPlayerId = savedPlayerId_;
}

void LocalCoopReset()
{
	for (bool &joined : Joined)
		joined = false;
	JoinedCount = 0;
	for (uint32_t &buttons : LastButtons)
		buttons = 0;
}

void LocalCoopProcessInput()
{
	if (!gbIsMultiplayer || MyPlayer == nullptr || MyPlayerId != 0)
		return;

	for (uint8_t pnum = 1; pnum < Players.size() && pnum < MAX_PLRS; pnum++) {
		const PadState pad = ReadPad(pnum);
		const uint32_t pressed = pad.buttons & ~LastButtons[pnum];
		LastButtons[pnum] = pad.buttons;
		if (!pad.present)
			continue;

		Player &player = Players[pnum];
		if (!Joined[pnum]) {
			if ((pressed & CONT_START) != 0 && !player.plractive && !MyPlayer->_pLvlChanging)
				Join(pnum);
			continue;
		}
		if (!player.plractive || !player.isOnActiveLevel() || player._pLvlChanging || player.hasNoLife())
			continue;

		const LocalPlayerScope scope(player);
		CoopWalkInDir(player, PadDirection(pad));
	}
}

#endif

} // namespace devilution
