/**
 * @file DiabloUI/multi/dc_link_menu.cpp
 * @brief Menu screens of the Dreamcast system link: progress of a connection, pad entry of numbers
 *
 * Built from the widgets the other multiplayer screens use. The number entry is a list one row
 * high that holds every value the chosen place can take: the menu code then gives up/down, key
 * repeat and wrap-around for nothing, and only left/right and the triggers are handled here.
 */
#ifdef DC_LINK

#include "DiabloUI/multi/dc_link_menu.hpp"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include <SDL.h>

#include "DiabloUI/diabloui.h"
#include "DiabloUI/ui_flags.hpp"
#include "DiabloUI/ui_item.h"
#include "dvlnet/dc_link/dc_link_session.hpp"
#include "dvlnet/relay.hpp"
#include "engine/point.hpp"
#include "engine/render/text_render.hpp"
#include "storm/storm_net.hpp"
#include "utils/language.h"
#include "utils/str_cat.hpp"
#include "utils/ui_fwd.h"
#include "utils/utf8.hpp"

namespace devilution {

namespace {

constexpr int TextWidth = 560;

std::vector<std::unique_ptr<UiItemBase>> Dialog;
std::vector<std::unique_ptr<UiListItem>> ListItems;
bool EndDialog;
bool Accepted;
bool Cancelled;

void DialogAccept(size_t /*value*/)
{
	Accepted = true;
	EndDialog = true;
}

void DialogCancel()
{
	Accepted = false;
	EndDialog = true;
}

void FreeDialog()
{
	UiInitList_clear();
	Dialog.clear();
	ListItems.clear();
}

void AddFrame(const char *title)
{
	UiAddBackground(&Dialog);
	UiAddLogo(&Dialog);

	const Point uiPosition = GetUIRectangle().position;
	const SDL_Rect rect = { (Sint16)(uiPosition.x + 24), (Sint16)(uiPosition.y + 161), 590, 35 };
	Dialog.push_back(std::make_unique<UiArtText>(title, rect, UiFlags::AlignCenter | UiFlags::FontSize30 | UiFlags::ColorUiSilver, 3));
}

// ---- Number entry ----

/** A phone number's places; the first symbol is "nothing here". */
constexpr char NumberSymbols[] = " 0123456789*#";
constexpr int NumberPlaces = 20;
constexpr int AddressPlaces = 4;

/** An address (four numbers), a phone number, or an online game's code (letters). */
enum class EntryMode : uint8_t {
	Address,
	Number,
	Code,
};
EntryMode Mode;
int Places[NumberPlaces];
int PlaceCount;
int CurrentPlace;
char EntryText[96];
uint8_t LastHat;

void BuildEntryText()
{
	std::string text;
	for (int i = 0; i < PlaceCount; i++) {
		if (Mode == EntryMode::Address && i != 0)
			text += '.';
		const bool current = i == CurrentPlace;
		if (current)
			text += '[';
		if (Mode == EntryMode::Address) {
			StrAppend(text, Places[i]);
		} else if (Mode == EntryMode::Code) {
			text += net::relay::CodeLetters[Places[i]];
		} else if (Places[i] != 0) {
			text += NumberSymbols[Places[i]];
		} else if (current) {
			text += '_';
		}
		if (current)
			text += ']';
	}
	CopyUtf8(EntryText, text, sizeof(EntryText));
}

void EntryFocus(size_t value)
{
	Places[CurrentPlace] = static_cast<int>(value);
	BuildEntryText();
}

void StartEntryList()
{
	UiInitList(EntryFocus, DialogAccept, DialogCancel, Dialog, true, nullptr, nullptr, static_cast<size_t>(Places[CurrentPlace]));
}

void MovePlace(int delta)
{
	CurrentPlace = (CurrentPlace + delta + PlaceCount) % PlaceCount;
	StartEntryList();
}

void ChangeValue(int delta)
{
	const int count = static_cast<int>(ListItems.size());
	Places[CurrentPlace] = ((Places[CurrentPlace] + delta) % count + count) % count;
	StartEntryList();
}

/**
 * Left/right and the triggers, which the menu code has no use for in a list. Read from the raw
 * events: asking the controller layer here would use up the presses the list is waiting for.
 */
bool EntryEvent(SDL_Event &event)
{
	switch (event.type) {
	case SDL_JOYHATMOTION: {
		const uint8_t hat = event.jhat.value;
		const uint8_t pressed = hat & ~LastHat;
		LastHat = hat;
		if ((pressed & SDL_HAT_LEFT) != 0)
			MovePlace(-1);
		if ((pressed & SDL_HAT_RIGHT) != 0)
			MovePlace(1);
		// Not swallowed: the same event carries up and down for the list.
		return false;
	}
	case SDL_JOYBUTTONDOWN:
#ifdef JOY_BUTTON_LEFTSHOULDER
		if (event.jbutton.button == JOY_BUTTON_LEFTSHOULDER) {
			ChangeValue(Mode == EntryMode::Address ? -10 : -1);
			return true;
		}
#endif
#ifdef JOY_BUTTON_RIGHTSHOULDER
		if (event.jbutton.button == JOY_BUTTON_RIGHTSHOULDER) {
			ChangeValue(Mode == EntryMode::Address ? 10 : 1);
			return true;
		}
#endif
		return false;
	case SDL_KEYDOWN:
		// For a keyboard on the console, and for test scripts in the emulator.
		if (event.key.keysym.sym == SDLK_LEFT) {
			MovePlace(-1);
			return true;
		}
		if (event.key.keysym.sym == SDLK_RIGHT) {
			MovePlace(1);
			return true;
		}
		return false;
	default:
		return false;
	}
}

bool RunEntry(const char *title, const char *hint)
{
	FreeDialog();
	AddFrame(title);

	const Point uiPosition = GetUIRectangle().position;

	const SDL_Rect rectText = { (Sint16)(uiPosition.x + 24), (Sint16)(uiPosition.y + 225), 590, 35 };
	Dialog.push_back(std::make_unique<UiArtText>(EntryText, rectText, UiFlags::AlignCenter | UiFlags::FontSize30 | UiFlags::ColorUiGold, 2));

	if (Mode == EntryMode::Address) {
		for (int i = 0; i < 256; i++)
			ListItems.push_back(std::make_unique<UiListItem>(StrCat(i), i));
	} else if (Mode == EntryMode::Code) {
		for (int i = 0; net::relay::CodeLetters[i] != '\0'; i++)
			ListItems.push_back(std::make_unique<UiListItem>(std::string(1, net::relay::CodeLetters[i]), i));
	} else {
		ListItems.push_back(std::make_unique<UiListItem>(_("(empty)"), 0));
		for (int i = 1; NumberSymbols[i] != '\0'; i++)
			ListItems.push_back(std::make_unique<UiListItem>(std::string(1, NumberSymbols[i]), i));
	}
	Dialog.push_back(std::make_unique<UiList>(ListItems, 1, uiPosition.x + 230, uiPosition.y + 285, 180, 35, UiFlags::AlignCenter | UiFlags::FontSize30 | UiFlags::ColorUiGold));

	const SDL_Rect rectHint = { (Sint16)(uiPosition.x + 40), (Sint16)(uiPosition.y + 345), TextWidth, 66 };
	Dialog.push_back(std::make_unique<UiArtText>(hint, rectHint, UiFlags::AlignCenter | UiFlags::FontSize12 | UiFlags::ColorUiSilverDark, 1, 16));

	const SDL_Rect rectOk = { (Sint16)(uiPosition.x + 299), (Sint16)(uiPosition.y + 427), 140, 35 };
	Dialog.push_back(std::make_unique<UiArtTextButton>(_("OK"), &UiFocusNavigationSelect, rectOk, UiFlags::AlignCenter | UiFlags::VerticalCenter | UiFlags::FontSize30 | UiFlags::ColorUiGold));

	const SDL_Rect rectCancel = { (Sint16)(uiPosition.x + 449), (Sint16)(uiPosition.y + 427), 140, 35 };
	Dialog.push_back(std::make_unique<UiArtTextButton>(_("CANCEL"), &UiFocusNavigationEsc, rectCancel, UiFlags::AlignCenter | UiFlags::VerticalCenter | UiFlags::FontSize30 | UiFlags::ColorUiGold));

	LastHat = 0;
	EndDialog = false;
	Accepted = false;
	StartEntryList();
	while (!EndDialog) {
		UiClearScreen();
		UiPollAndRender(EntryEvent);
	}
	FreeDialog();
	return Accepted;
}

} // namespace

bool IsDcLinkProvider(int provider)
{
	return provider == SELCONN_DC_ETHERNET || provider == SELCONN_DC_SERIAL || provider == SELCONN_DC_MODEM;
}

bool UiDcLinkProgress(const char *title)
{
	static char statusText[256];

	FreeDialog();
	AddFrame(title);

	const Point uiPosition = GetUIRectangle().position;

	statusText[0] = '\0';
	const SDL_Rect rectText = { (Sint16)(uiPosition.x + 40), (Sint16)(uiPosition.y + 230), TextWidth, 120 };
	Dialog.push_back(std::make_unique<UiArtText>(statusText, rectText, UiFlags::AlignCenter | UiFlags::FontSize24 | UiFlags::ColorUiSilver));

	ListItems.push_back(std::make_unique<UiListItem>(_("Cancel"), 0));
	Dialog.push_back(std::make_unique<UiList>(ListItems, 1, uiPosition.x + 230, uiPosition.y + 390, 180, 35, UiFlags::AlignCenter | UiFlags::FontSize30 | UiFlags::ColorUiGold));

	// A and B both cancel: there is nothing else to choose here.
	UiInitList(nullptr, [](size_t) { DialogCancel(); }, DialogCancel, Dialog, false);

	EndDialog = false;
	Cancelled = false;
	bool succeeded = false;
	while (true) {
		UiClearScreen();
		UiPollAndRender();

		char status[sizeof(net::dc_link::Progress::text)];
		const net::dc_link::TaskState state = net::dc_link::PollTask(status, sizeof(status));
		CopyUtf8(statusText, WordWrapString(status, TextWidth, GameFont24), sizeof(statusText));

		if (EndDialog) {
			net::dc_link::CancelTask();
			Cancelled = true;
			break;
		}
		if (state != net::dc_link::TaskState::Running) {
			succeeded = state == net::dc_link::TaskState::Succeeded;
			break;
		}
	}
	FreeDialog();
	return succeeded;
}

bool UiDcLinkCancelled()
{
	return Cancelled;
}

bool UiDcLinkEnterAddress(char *address, size_t size)
{
	Mode = EntryMode::Address;
	PlaceCount = AddressPlaces;

	unsigned parts[4];
	bool valid = std::sscanf(address, "%u.%u.%u.%u", &parts[0], &parts[1], &parts[2], &parts[3]) == 4;
	for (unsigned i = 0; valid && i < 4; i++)
		valid = parts[i] <= 255;
	if (!valid) {
		// Start on this console's own network: usually only the last number differs.
		char own[32] = "";
		if (net::dc_link::Transport *transport = net::dc_link::ActiveTransport(); transport != nullptr && !net::dc_link::TaskBusy())
			transport->LocalAddress(own, sizeof(own));
		if (std::sscanf(own, "%u.%u.%u.%u", &parts[0], &parts[1], &parts[2], &parts[3]) != 4) {
			parts[0] = 192;
			parts[1] = 168;
			parts[2] = 1;
		}
		parts[3] = 1;
	}
	for (int i = 0; i < 4; i++)
		Places[i] = static_cast<int>(parts[i] & 0xFF);
	CurrentPlace = 3;

	if (!RunEntry(_("Join by address").data(), _("Enter the address shown on the hosting console.\nLeft / right: next number.  Up / down: change it.\nL / R triggers: change it by ten.").data()))
		return false;
	std::snprintf(address, size, "%d.%d.%d.%d", Places[0], Places[1], Places[2], Places[3]);
	return true;
}

bool UiDcLinkEnterCode(char *code, size_t size)
{
	Mode = EntryMode::Code;
	PlaceCount = static_cast<int>(net::relay::CodeLength);
	// Start from the last code (or a test script's), else from AAAA.
	const bool valid = net::relay::IsRoomCode(code);
	for (int i = 0; i < PlaceCount; i++) {
		const char *letter = valid ? std::strchr(net::relay::CodeLetters, std::toupper(static_cast<unsigned char>(code[i]))) : nullptr;
		Places[i] = letter != nullptr ? static_cast<int>(letter - net::relay::CodeLetters) : 0;
	}
	CurrentPlace = 0;

	if (!RunEntry(_("Join an online game").data(), _("Enter the code the host's screen shows.\nLeft / right: next letter.  Up / down: change it.").data()))
		return false;
	size_t length = 0;
	for (int i = 0; i < PlaceCount && length + 1 < size; i++)
		code[length++] = net::relay::CodeLetters[Places[i]];
	if (size != 0)
		code[length] = '\0';
	return true;
}

bool UiDcLinkEnterServer(char *server, size_t size)
{
	Mode = EntryMode::Address;
	PlaceCount = AddressPlaces;

	unsigned parts[4];
	bool valid = std::sscanf(server, "%u.%u.%u.%u", &parts[0], &parts[1], &parts[2], &parts[3]) == 4;
	for (unsigned i = 0; valid && i < 4; i++)
		valid = parts[i] <= 255;
	for (int i = 0; i < 4; i++)
		Places[i] = valid ? static_cast<int>(parts[i]) : 0;
	CurrentPlace = 0;

	if (!RunEntry(_("Online server").data(), _("Enter the address of an online relay (see the project's page).\nLeft / right: next number.  Up / down: change it.  L / R: by ten.\n0.0.0.0 turns online games off.").data()))
		return false;
	if (Places[0] == 0 && Places[1] == 0 && Places[2] == 0 && Places[3] == 0) {
		if (size != 0)
			server[0] = '\0';
	} else
		std::snprintf(server, size, "%d.%d.%d.%d", Places[0], Places[1], Places[2], Places[3]);
	return true;
}

bool UiDcLinkEnterNumber(char *number, size_t size)
{
	Mode = EntryMode::Number;
	PlaceCount = NumberPlaces;

	int count = 0;
	for (const char *c = number; *c != '\0' && count < NumberPlaces; c++) {
		const char *symbol = std::strchr(NumberSymbols + 1, *c);
		if (symbol != nullptr)
			Places[count++] = static_cast<int>(symbol - NumberSymbols);
	}
	// On the first free place, ready for the next digit.
	CurrentPlace = count < NumberPlaces ? count : NumberPlaces - 1;
	for (; count < NumberPlaces; count++)
		Places[count] = 0;

	if (!RunEntry(_("Dial a number").data(), _("Enter the phone number of the hosting console.\nLeft / right: next place.  Up / down: change it.\nAn empty place is skipped.").data()))
		return false;

	size_t length = 0;
	for (int i = 0; i < NumberPlaces; i++) {
		if (Places[i] != 0 && length + 1 < size)
			number[length++] = NumberSymbols[Places[i]];
	}
	if (size != 0)
		number[length] = '\0';
	return true;
}

} // namespace devilution

#endif // DC_LINK
