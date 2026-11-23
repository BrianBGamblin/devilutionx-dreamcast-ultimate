#include <cstdio>
#include <memory>
#include <optional>
#include <vector>

#ifdef USE_SDL3
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_rect.h>
#include <SDL3/SDL_timer.h>
#else
#include <SDL.h>
#endif

#include "DiabloUI/diabloui.h"
#include "DiabloUI/ui_flags.hpp"
#include "DiabloUI/ui_item.h"
#include "controls/input.h"
#include "controls/menu_controls.h"
#include "discord/discord.h"
#include "engine/clx_sprite.hpp"
#include "engine/dx.h"
#include "engine/load_clx.hpp"
#include "engine/load_pcx.hpp"
#include "engine/palette.h"
#include "engine/point.hpp"
#include "utils/algorithm/container.hpp"
#include "utils/language.h"
#include "utils/sdl_compat.h"
#include "utils/sdl_geometry.h"
#include "utils/ui_fwd.h"

namespace devilution {
namespace {

OptionalOwnedClxSpriteList DiabloTitleLogo;

std::vector<std::unique_ptr<UiItemBase>> vecTitleScreen;

void TitleLoad()
{
	ArtBackgroundWidescreen = LoadOptionalClx("ui_art\\hf_titlew.clx");
	if (ArtBackgroundWidescreen.has_value()) {
		LoadBackgroundArt("ui_art\\hf_logo1", 16);
	} else {
		LoadBackgroundArt("ui_art\\title");
		DiabloTitleLogo = LoadPcxSpriteList("ui_art\\logo", /*numFrames=*/15, /*transparentColor=*/250);
	}
}

void TitleFree()
{
	ArtBackground = std::nullopt;
	ArtBackgroundWidescreen = std::nullopt;
	DiabloTitleLogo = std::nullopt;

	vecTitleScreen.clear();
}

} // namespace

#ifdef __DREAMCAST__
void UiGamblinCard()
{
	// The port's own card: once per boot, after Blizzard's logo movie and before the title.
	// Loaded directly (not through LoadBackgroundArt) so it is not kept in the background cache.
	UiLoadBlackBackground(); // blacks the screen and restarts the menu fade-in
	OptionalOwnedClxSpriteList card = LoadPcxSpriteList("ui_art\\gamblin", 1, std::nullopt, logical_palette.data(), /*logError=*/false);
	if (!card)
		return;
	UpdateSystemPalette(logical_palette);

	std::vector<std::unique_ptr<UiItemBase>> items;
	items.push_back(std::make_unique<UiImageClx>((*card)[0], MakeSdlRect(0, GetUIRectangle().position.y, 0, 0), UiFlags::AlignCenter));

	bool skipped = false;
	const Uint32 timeOut = SDL_GetTicks() + 2500;
	SDL_Event event;
	while (!skipped && SDL_GetTicks() < timeOut) {
		UiRenderItems(items);
		UiFadeIn();
		// The press that skipped the intro video is still arriving: nothing skips the card in
		// its first 700 ms.
		const bool guard = SDL_GetTicks() + 1800 < timeOut;
		while (PollEvent(&event)) {
			if (guard)
				continue;
			if (c_any_of(GetMenuActions(event), [](MenuAction menuAction) { return menuAction != MenuAction_NONE; })
			    || event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
				skipped = true;
				break;
			}
			UiHandleEvents(&event);
		}
	}

	if (!skipped) {
		// Fade to black from wherever the fade-in got to (it is finished by now).
		SDL_Color palette[256];
		ApplyGlobalBrightness(palette, logical_palette.data());
		const Uint32 fadeStart = SDL_GetTicks();
		constexpr Uint32 FadeMs = 400;
		for (Uint32 t = 0; t < FadeMs; t = SDL_GetTicks() - fadeStart) {
			ApplyFadeLevel(256 - 256 * t / FadeMs, system_palette.data(), palette);
			SystemPaletteUpdated();
			UiRenderItems(items);
			if (DiabloUiSurface() == PalSurface)
				BltFast(nullptr, nullptr);
			RenderPresent();
		}
	}
	BlackPalette();
	std::printf("CARD Gamblin Games: %s after %u ms\n", skipped ? "skipped" : "ran out", static_cast<unsigned>(SDL_GetTicks() - (timeOut - 2500)));
}
#endif

void UiTitleDialog()
{
	TitleLoad();
	const Point uiPosition = GetUIRectangle().position;
	if (ArtBackgroundWidescreen.has_value()) {
		const SDL_Rect rect = MakeSdlRect(0, uiPosition.y, 0, 0);
		if (ArtBackgroundWidescreen)
			vecTitleScreen.push_back(std::make_unique<UiImageClx>((*ArtBackgroundWidescreen)[0], rect, UiFlags::AlignCenter));
		vecTitleScreen.push_back(std::make_unique<UiImageAnimatedClx>(*ArtBackground, rect, UiFlags::AlignCenter));
	} else {
		UiAddBackground(&vecTitleScreen);

		vecTitleScreen.push_back(std::make_unique<UiImageAnimatedClx>(
		    *DiabloTitleLogo, MakeSdlRect(0, uiPosition.y + 182, 0, 0), UiFlags::AlignCenter));

		const SDL_Rect rect = MakeSdlRect(uiPosition.x, uiPosition.y + 410, 640, 26);
		vecTitleScreen.push_back(std::make_unique<UiArtText>(_("Copyright © 1996-2001 Blizzard Entertainment").data(), rect, UiFlags::AlignCenter | UiFlags::FontSize24 | UiFlags::ColorUiSilver));
	}

	bool endMenu = false;
	const Uint32 timeOut = SDL_GetTicks() + 7000;

	SDL_Event event;
	while (!endMenu && SDL_GetTicks() < timeOut) {
		UiRenderItems(vecTitleScreen);
		UiFadeIn();

		discord_manager::UpdateMenu();

		while (PollEvent(&event)) {
			if (c_any_of(GetMenuActions(event), [](MenuAction menuAction) { return menuAction != MenuAction_NONE; })) {
				endMenu = true;
				break;
			}
			switch (event.type) {
			case SDL_EVENT_KEY_DOWN:
			case SDL_EVENT_MOUSE_BUTTON_UP:
				endMenu = true;
				break;
			}
			UiHandleEvents(&event);
		}
	}

	TitleFree();
}

} // namespace devilution
