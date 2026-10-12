/**
 * @file dc_keyboard.hpp
 * @brief A keyboard on the screen, for typing a hero's name with the controller
 *
 * Shown under any text field of the menus (the hero's name is the one there is on the disc):
 * five rows of keys in the menus' own lettering, the chosen key in gold inside a gold frame.
 *   D-pad  choose a key (held: keeps moving)
 *   A      press it
 *   B      delete the last letter (with no letters left: back, as before)
 *   X      capitals on and off
 *   Y      a space
 *   Start  done, the same as the Done key
 * The field starts with the suggested name, all of it marked: the first letter typed replaces
 * it, and Start straight away keeps it. The first letter of a word comes out as a capital.
 */
#pragma once

#ifdef __DREAMCAST__

#include <SDL.h>

#include "DiabloUI/text_input.hpp"
#include "engine/surface.hpp"

namespace devilution {
namespace dc {

enum class KeyboardResult : uint8_t {
	/** Not the keyboard's business: the menu deals with the event as usual. */
	NotHandled,
	/** Taken, nothing to hear. */
	Handled,
	/** Another key was chosen. */
	Moved,
	/** A key was pressed. */
	Pressed,
	/** The Done key: the menu accepts the text. */
	Done,
};

/** A text field has just been put on the screen. */
void KeyboardOpen(TextInputState &text);
KeyboardResult KeyboardHandleEvent(const SDL_Event &event, TextInputState &text);
/** Once a frame: a direction held down keeps moving. @return whether another key was chosen */
bool KeyboardTick();
/** @param field the text field's rectangle; the keys are drawn below it, centred on it */
void KeyboardDraw(const Surface &out, const SDL_Rect &field);

} // namespace dc
} // namespace devilution

#endif
