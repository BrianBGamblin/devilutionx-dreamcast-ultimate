#pragma once
// Controller actions implementation

#include <cstddef>
#include <cstdint>
#include <string>

#ifdef USE_SDL3
#include <SDL3/SDL_events.h>
#else
#include <SDL.h>
#endif

#include "DiabloUI/ui_flags.hpp"
#include "controls/controller.h"
#include "controls/game_controls.h"
#include "player.h"

namespace devilution {

enum class BeltItemType : uint8_t {
	Healing,
	Mana,
};

extern GameActionType ControllerActionHeld;
extern bool StandToggle;

// Runs every frame.
// Handles menu movement.
void plrctrls_every_frame();

// Run after every game logic iteration.
// Handles player movement.
void plrctrls_after_game_logic();

// Runs at the end of CheckCursMove()
// Handles item, object, and monster auto-aim.
void plrctrls_after_check_curs_move();

// Moves the map if active, the cursor otherwise.
void HandleRightStickMotion();

// Whether we're in a dialog menu that the game handles natively with keyboard controls.
bool InGameMenu();

void SetPointAndClick(bool value);

bool IsPointAndClick();
bool IsMovementHandlerActive();

void DetectInputMethod(const SDL_Event &event, const ControllerButtonEvent &gamepadEvent);
void ProcessGameAction(const GameAction &action);

void UseBeltItem(BeltItemType type);

/** Walks a local co-op hero one step in the direction its controller holds. */
void CoopWalkInDir(Player &player, AxisDirection dir);

enum class CoopAction : uint8_t {
	Primary,   // attack, talk
	Secondary, // pick up, open, walk to the stairs
	Spell,     // cast the readied spell
	Heal,      // drink from the belt
	Mana,
	// The second half of a spell that asks what it is for: sent to whatever the hero faces.
	HealOther,
	Resurrect,
	Telekinesis,
	Disarm,
};

/**
 * A button of a local co-op hero's controller. The caller has made that hero MyPlayer
 * (LocalPlayerScope). Aims the way player 1's controller does, at whatever is nearest in
 * front of the hero, without disturbing player 1's own target, cursor or open panels.
 */
void CoopPerform(CoopAction action);

/**
 * The fallen hero nearest to MyPlayer on this level, for Resurrect cast with a pad; nullptr if
 * nobody lies there. Searched by itself: the pad's aim follows the readied spell (a scroll used
 * from the inventory is not that) and, in town, gives way to a towner standing near.
 */
const Player *FindFallenHeroNearby();

/**
 * What a local co-op hero's B button would act on now, aimed as CoopPerform aims: the first line the
 * main panel's text box would show about it, and its colour (empty when there is nothing). The
 * caller has made that hero MyPlayer (LocalPlayerScope). Nothing of player 1's is disturbed.
 * search false: for the hero whose controller already searched this frame (player 1), its result is read.
 */
void CoopTargetLabel(std::string &text, UiFlags &color, bool search);

// Talk to towners, click on inv items, attack, etc.
void PerformPrimaryAction();

// Open chests, doors, pickup items.
void PerformSecondaryAction();
void UpdateSpellTarget(SpellID spell);
bool TryDropItem();
void InvalidateInventorySlot();
void FocusOnInventory();
void PerformSpellAction();
void QuickCast(size_t slot);

extern int speedspellcount;

} // namespace devilution
