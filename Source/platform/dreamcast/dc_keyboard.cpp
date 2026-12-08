/**
 * @file dc_keyboard.cpp
 * @brief A keyboard on the screen, for typing a hero's name with the controller
 */
#ifdef __DREAMCAST__

#include "platform/dreamcast/dc_keyboard.hpp"

#include <cstdint>
#include <string_view>

#include "DiabloUI/ui_flags.hpp"
#include "controls/axis_direction.h"
#include "controls/control_mode.hpp"
#include "controls/controller.h"
#include "controls/controller_buttons.h"
#include "controls/controller_motion.h"
#include "controls/plrctrls.h"
#include "engine/palette.h"
#include "engine/point.hpp"
#include "engine/rectangle.hpp"
#include "engine/render/primitive_render.hpp"
#include "engine/render/text_render.hpp"
#include "utils/language.h"

namespace devilution {
namespace dc {
namespace {

constexpr int Columns = 10;
constexpr int LetterRows = 4;
constexpr int Rows = LetterRows + 1;
constexpr int KeyWidth = 34;
constexpr int KeyHeight = 23;
/** Between the text field and the first row of keys. */
constexpr int GapBelowField = 6;

constexpr char Letters[LetterRows][Columns + 1] = {
	"abcdefghij",
	"klmnopqrst",
	"uvwxyz'-._",
	"1234567890",
};

/** The last row: four wide keys. */
enum WideKey : uint8_t {
	KeyCapitals,
	KeySpace,
	KeyDelete,
	KeyDone,
	NumWideKeys,
};
// (translated with the "keyboard" context: the game's own "Delete" is for deleting a hero)
constexpr const char *WideKeyNames[NumWideKeys] = { P_("keyboard", "Caps"), P_("keyboard", "Space"), P_("keyboard", "Delete"), P_("keyboard", "Done") };
constexpr int WideKeyWidth = Columns * KeyWidth / NumWideKeys;

int Row = 0;
/** In the last row: which of the wide keys. */
int Column = 0;
/** Capitals until switched off (X, or the Caps key). */
bool CapitalsHeld = false;
/** The next letter is a capital: the first of a word. */
bool CapitalNext = true;

/** A direction held down moves on this often. */
constexpr int RepeatMs = 170;

bool Capital()
{
	return CapitalsHeld || CapitalNext;
}

char KeyLetter(int row, int column)
{
	const char letter = Letters[row][column];
	return Capital() && letter >= 'a' && letter <= 'z' ? static_cast<char>(letter - 'a' + 'A') : letter;
}

void Move(ControllerButton direction)
{
	switch (direction) {
	case ControllerButton_BUTTON_DPAD_LEFT:
	case ControllerButton_BUTTON_DPAD_RIGHT: {
		const int count = Row == LetterRows ? NumWideKeys : Columns;
		Column = (Column + (direction == ControllerButton_BUTTON_DPAD_LEFT ? count - 1 : 1)) % count;
	} break;
	case ControllerButton_BUTTON_DPAD_UP:
	case ControllerButton_BUTTON_DPAD_DOWN: {
		const int row = (Row + (direction == ControllerButton_BUTTON_DPAD_UP ? Rows - 1 : 1)) % Rows;
		// to and from the wide keys: the key above or below the middle of this one
		if (row == LetterRows && Row != LetterRows)
			Column = Column * NumWideKeys / Columns;
		else if (Row == LetterRows && row != LetterRows)
			Column = (Column * Columns + Columns / 2) / NumWideKeys;
		Row = row;
	} break;
	default:
		break;
	}
}

void AfterChange(const TextInputState &text)
{
	const std::string_view value = text.value();
	CapitalNext = value.empty() || value.back() == ' ';
}

void Type(TextInputState &text, char letter)
{
	const char typed[2] = { letter, '\0' };
	text.type(std::string_view(typed, 1));
	AfterChange(text);
}

void Delete(TextInputState &text)
{
	text.backspace(false);
	AfterChange(text);
}

KeyboardResult PressChosenKey(TextInputState &text)
{
	if (Row < LetterRows) {
		Type(text, KeyLetter(Row, Column));
		return KeyboardResult::Pressed;
	}
	switch (Column) {
	case KeyCapitals:
		CapitalsHeld = !Capital();
		CapitalNext = false;
		return KeyboardResult::Pressed;
	case KeySpace:
		Type(text, ' ');
		return KeyboardResult::Pressed;
	case KeyDelete:
		Delete(text);
		return KeyboardResult::Pressed;
	default:
		return KeyboardResult::Done;
	}
}

/** The colour of the current palette nearest to the menus' gold, for the chosen key's frame. */
uint8_t GoldOfPalette()
{
	int best = 0;
	int bestDistance = INT32_MAX;
	for (int i = 0; i < 256; i++) {
		const SDL_Color &color = logical_palette[i];
		const int red = color.r - 198;
		const int green = color.g - 165;
		const int blue = color.b - 88;
		const int distance = red * red + green * green + blue * blue;
		if (distance < bestDistance) {
			bestDistance = distance;
			best = i;
		}
	}
	return static_cast<uint8_t>(best);
}

} // namespace

void KeyboardOpen(TextInputState &text)
{
	Row = LetterRows;
	Column = KeyDone;
	CapitalsHeld = false;
	// The suggested name, all of it marked: the first key pressed replaces it.
	text.setCursorToEnd();
	text.setSelectCursorToStart();
	CapitalNext = true;
}

KeyboardResult KeyboardHandleEvent(const SDL_Event &event, TextInputState &text)
{
	KeyboardResult result = KeyboardResult::NotHandled;
	for (const ControllerButtonEvent buttonEvent : ToControllerButtonEvents(event)) {
		if (buttonEvent.button == ControllerButton_IGNORE)
			continue;
		// (the directions, D-pad or stick, are read once a frame: KeyboardTick)
		if (IsControllerMotion(event)) {
			result = KeyboardResult::Handled;
			continue;
		}
		if (buttonEvent.up)
			continue;
		switch (TranslateTo(GamepadType, buttonEvent.button)) {
		case ControllerButton_BUTTON_DPAD_UP:
		case ControllerButton_BUTTON_DPAD_DOWN:
		case ControllerButton_BUTTON_DPAD_LEFT:
		case ControllerButton_BUTTON_DPAD_RIGHT:
			result = KeyboardResult::Handled;
			break;
		case ControllerButton_BUTTON_A:
			result = PressChosenKey(text);
			break;
		case ControllerButton_BUTTON_B:
			// (with nothing left to delete: back out of the screen, as without the keyboard)
			if (text.value().empty())
				break;
			Delete(text);
			result = KeyboardResult::Pressed;
			break;
		case ControllerButton_BUTTON_X:
			CapitalsHeld = !Capital();
			CapitalNext = false;
			result = KeyboardResult::Pressed;
			break;
		case ControllerButton_BUTTON_Y:
			Type(text, ' ');
			result = KeyboardResult::Pressed;
			break;
		default:
			break;
		}
	}
	return result;
}

bool KeyboardTick()
{
	static AxisDirectionRepeater repeater { RepeatMs };
	const AxisDirection direction = repeater.Get(GetLeftStickOrDpadDirection(false));
	if (direction.x == AxisDirectionX_LEFT)
		Move(ControllerButton_BUTTON_DPAD_LEFT);
	else if (direction.x == AxisDirectionX_RIGHT)
		Move(ControllerButton_BUTTON_DPAD_RIGHT);
	if (direction.y == AxisDirectionY_UP)
		Move(ControllerButton_BUTTON_DPAD_UP);
	else if (direction.y == AxisDirectionY_DOWN)
		Move(ControllerButton_BUTTON_DPAD_DOWN);
	return direction.x != AxisDirectionX_NONE || direction.y != AxisDirectionY_NONE;
}

void KeyboardDraw(const Surface &out, const SDL_Rect &field)
{
	const int left = field.x + (field.w - Columns * KeyWidth) / 2;
	const int top = field.y + field.h + GapBelowField;
	const uint8_t gold = GoldOfPalette();

	// The wide keys' names in a smaller size when one of them does not fit its key in the large
	// one (Spanish: Mayús, Espacio, Borrar ran into each other), all four alike.
	bool wideKeysSmall = false;
	for (const char *name : WideKeyNames)
		wideKeysSmall = wideKeysSmall || GetLineWidth(pgettext("keyboard", name), GameFont24, 1) > WideKeyWidth - 8;

	const auto drawKey = [&](std::string_view label, int x, int y, int width, bool chosen, bool lit, bool small) {
		if (chosen) {
			DrawHorizontalLine(out, { x + 1, y }, width - 2, gold);
			DrawHorizontalLine(out, { x + 1, y + KeyHeight - 1 }, width - 2, gold);
			DrawVerticalLine(out, { x, y + 1 }, KeyHeight - 2, gold);
			DrawVerticalLine(out, { x + width - 1, y + 1 }, KeyHeight - 2, gold);
		}
		DrawString(out, label, Rectangle { { x, y + 1 }, { width, KeyHeight - 2 } },
		    { .flags = UiFlags::AlignCenter | UiFlags::VerticalCenter | (small ? UiFlags::FontSize12 : UiFlags::FontSize24) | (chosen || lit ? UiFlags::ColorUiGold : UiFlags::ColorUiSilver) });
	};

	for (int row = 0; row < LetterRows; row++) {
		for (int column = 0; column < Columns; column++) {
			const char letter = KeyLetter(row, column);
			drawKey(std::string_view(&letter, 1), left + column * KeyWidth, top + row * KeyHeight, KeyWidth, row == Row && column == Column, false, false);
		}
	}
	for (int key = 0; key < NumWideKeys; key++) {
		drawKey(pgettext("keyboard", WideKeyNames[key]), left + key * WideKeyWidth, top + LetterRows * KeyHeight, WideKeyWidth, Row == LetterRows && key == Column,
		    key == KeyCapitals && CapitalsHeld, wideKeysSmall);
	}
}

} // namespace dc
} // namespace devilution

#endif
