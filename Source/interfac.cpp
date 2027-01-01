/**
 * @file interfac.cpp
 *
 * Implementation of load screens.
 */

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#ifdef USE_SDL3
#include <SDL3/SDL_error.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_rect.h>
#include <SDL3/SDL_surface.h>
#include <SDL3/SDL_timer.h>
#else
#include <SDL.h>
#endif

#include <expected.hpp>

#include "control/control.hpp"
#include "controls/input.h"
#include "controls/local_coop.hpp"
#include "cursor.h"
#include "towners.h"
#include "controls/plrctrls.h"
#include "gamemenu.h"
#include "gmenu.h"
#include "help.h"
#include "minitext.h"
#include "panels/spell_list.hpp"
#include "stores.h"
#ifdef __DREAMCAST__
#include <kos/thread.h>
#include "platform/dreamcast/dc_init.hpp"
#endif
#ifdef __DREAMCAST__
#include "DiabloUI/diabloui.h"
#include "engine/sound.h"
#endif
#include "engine/clx_sprite.hpp"
#include "engine/dx.h"
#include "engine/events.hpp"
#include "engine/load_cel.hpp"
#include "engine/load_clx.hpp"
#include "engine/palette.h"
#include "engine/path.h"
#include "inv.h"
#include "items.h"
#include "objects.h"
#include "engine/render/clx_render.hpp"
#include "engine/render/primitive_render.hpp"
#ifdef __DREAMCAST__
#include "crawl.hpp"
#include "levels/gendung.h"
#include "effects.h"
#include "levels/tile_properties.hpp"
#include "lighting.h"
#include "monster.h"
#endif
#include "game_mode.hpp"
#include "headless_mode.hpp"
#include "hwcursor.hpp"
#include "loadsave.h"
#include "multi.h"
#include "pfile.h"
#include "qol/stash.h"
#include "plrmsg.h"
#include "utils/log.hpp"
#include "utils/sdl_compat.h"
#include "utils/sdl_geometry.h"
#include "utils/sdl_thread.h"

#ifndef USE_SDL1
#include "controls/touch/renderers.h"
#endif

#ifdef __DJGPP__
#define LOAD_ON_MAIN_THREAD
#endif

namespace devilution {

namespace {

constexpr uint32_t MaxProgress = 534;
constexpr uint32_t ProgressStepSize = 23;

OptionalOwnedClxSpriteList sgpBackCel;

bool IsProgress;
uint32_t sgdwProgress;
int progress_id;

/** The color used for the progress bar as an index into the palette. */
const uint8_t BarColor[3] = { 138, 43, 254 };
/** The screen position of the top left corner of the progress bar. */
const int BarPos[3][2] = { { 53, 37 }, { 53, 421 }, { 53, 37 } };

OptionalOwnedClxSpriteList ArtCutsceneWidescreen;

SdlEventType CustomEventType = SDL_EVENT_USER;

Cutscenes GetCutSceneFromLevelType(dungeon_type type)
{
	switch (type) {
	case DTYPE_TOWN:
		return CutTown;
	case DTYPE_CATHEDRAL:
		return CutLevel1;
	case DTYPE_CATACOMBS:
		return CutLevel2;
	case DTYPE_CAVES:
		return CutLevel3;
	case DTYPE_HELL:
		return CutLevel4;
	case DTYPE_NEST:
		return CutLevel6;
	case DTYPE_CRYPT:
		return CutLevel5;
	default:
		return CutLevel1;
	}
}

Cutscenes PickCutscene(interface_mode uMsg)
{
	switch (uMsg) {
	case WM_DIABLOADGAME:
	case WM_DIABNEWGAME:
		return CutStart;
	case WM_DIABRETOWN:
		return CutTown;
	case WM_DIABNEXTLVL:
	case WM_DIABPREVLVL:
	case WM_DIABTOWNWARP:
	case WM_DIABTWARPUP: {
		const int lvl = MyPlayer->plrlevel;
		if (lvl == 1 && uMsg == WM_DIABNEXTLVL)
			return CutTown;
		if (lvl == 16 && uMsg == WM_DIABNEXTLVL)
			return CutGate;
		return GetCutSceneFromLevelType(GetLevelType(lvl));
	}
	case WM_DIABWARPLVL:
		return CutPortal;
	case WM_DIABSETLVL:
	case WM_DIABRTNLVL:
		if (setlvlnum == SL_BONECHAMB)
			return CutLevel2;
		if (setlvlnum == SL_VILEBETRAYER)
			return CutPortalRed;
		if (IsArenaLevel(setlvlnum)) {
			if (uMsg == WM_DIABSETLVL)
				return GetCutSceneFromLevelType(setlvltype);
			return CutTown;
		}
		return CutLevel1;
	default:
		app_fatal("Unknown progress mode");
	}
}

void LoadCutsceneBackground(interface_mode uMsg)
{
	const char *celPath;
	const char *palPath;

	switch (PickCutscene(uMsg)) {
	case CutStart:
		ArtCutsceneWidescreen = LoadOptionalClx("gendata\\cutstartw.clx");
		celPath = "gendata\\cutstart";
		palPath = "gendata\\cutstart.pal";
		progress_id = 1;
		break;
	case CutTown:
		ArtCutsceneWidescreen = LoadOptionalClx("gendata\\cutttw.clx");
		celPath = "gendata\\cuttt";
		palPath = "gendata\\cuttt.pal";
		progress_id = 1;
		break;
	case CutLevel1:
		ArtCutsceneWidescreen = LoadOptionalClx("gendata\\cutl1dw.clx");
		celPath = "gendata\\cutl1d";
		palPath = "gendata\\cutl1d.pal";
		progress_id = 0;
		break;
	case CutLevel2:
		ArtCutsceneWidescreen = LoadOptionalClx("gendata\\cut2w.clx");
		celPath = "gendata\\cut2";
		palPath = "gendata\\cut2.pal";
		progress_id = 2;
		break;
	case CutLevel3:
		ArtCutsceneWidescreen = LoadOptionalClx("gendata\\cut3w.clx");
		celPath = "gendata\\cut3";
		palPath = "gendata\\cut3.pal";
		progress_id = 1;
		break;
	case CutLevel4:
		ArtCutsceneWidescreen = LoadOptionalClx("gendata\\cut4w.clx");
		celPath = "gendata\\cut4";
		palPath = "gendata\\cut4.pal";
		progress_id = 1;
		break;
	case CutLevel5:
		ArtCutsceneWidescreen = LoadOptionalClx("nlevels\\cutl5w.clx");
		celPath = "nlevels\\cutl5";
		palPath = "nlevels\\cutl5.pal";
		progress_id = 1;
		break;
	case CutLevel6:
		ArtCutsceneWidescreen = LoadOptionalClx("nlevels\\cutl6w.clx");
		celPath = "nlevels\\cutl6";
		palPath = "nlevels\\cutl6.pal";
		progress_id = 1;
		break;
	case CutPortal:
		ArtCutsceneWidescreen = LoadOptionalClx("gendata\\cutportlw.clx");
		celPath = "gendata\\cutportl";
		palPath = "gendata\\cutportl.pal";
		progress_id = 1;
		break;
	case CutPortalRed:
		ArtCutsceneWidescreen = LoadOptionalClx("gendata\\cutportrw.clx");
		celPath = "gendata\\cutportr";
		palPath = "gendata\\cutportr.pal";
		progress_id = 1;
		break;
	case CutGate:
		ArtCutsceneWidescreen = LoadOptionalClx("gendata\\cutgatew.clx");
		celPath = "gendata\\cutgate";
		palPath = "gendata\\cutgate.pal";
		progress_id = 1;
		break;
	}

	assert(!sgpBackCel);
	sgpBackCel = LoadCel(celPath, 640);
	LoadPalette(palPath);
	UpdateSystemPalette(logical_palette);

	sgdwProgress = 0;
}

void FreeCutsceneBackground()
{
	sgpBackCel = std::nullopt;
	ArtCutsceneWidescreen = std::nullopt;
}

void DrawCutsceneBackground()
{
	const Rectangle &uiRectangle = GetUIRectangle();
	const Surface &out = GlobalBackBuffer();
	SDL_FillSurfaceRect(out.surface, nullptr, 0);
	if (ArtCutsceneWidescreen) {
		const ClxSprite sprite = (*ArtCutsceneWidescreen)[0];
		RenderClxSprite(out, sprite, { uiRectangle.position.x - (sprite.width() - uiRectangle.size.width) / 2, uiRectangle.position.y });
	}
	ClxDraw(out, { uiRectangle.position.x, 480 - 1 + uiRectangle.position.y }, (*sgpBackCel)[0]);
}

void DrawCutsceneForeground()
{
	const Rectangle &uiRectangle = GetUIRectangle();
	const Surface &out = GlobalBackBuffer();
	constexpr int ProgressHeight = 22;
	SDL_Rect rect = MakeSdlRect(
	    out.region.x + BarPos[progress_id][0] + uiRectangle.position.x,
	    out.region.y + BarPos[progress_id][1] + uiRectangle.position.y,
	    sgdwProgress,
	    ProgressHeight);
	SDL_FillSurfaceRect(out.surface, &rect, BarColor[progress_id]);

	if (DiabloUiSurface() == PalSurface)
		BltFast(&rect, &rect);
	RenderPresent();
}

struct {
	uint32_t loadStartedAt;
	EventHandler prevHandler;
	bool skipRendering;
	bool done;
	uint32_t drawnProgress;
	std::array<SDL_Color, 256> palette;
} ProgressEventHandlerState;

void InitRendering()
{
	// Blit the background once and then free it.
	DrawCutsceneBackground();
	if (RenderDirectlyToOutputSurface && PalSurface != nullptr) {
		// Render into all the backbuffers if there are multiple.
		const void *initialPixels = PalSurface->pixels;
		if (DiabloUiSurface() == PalSurface)
			BltFast(nullptr, nullptr);
		RenderPresent();
		while (PalSurface->pixels != initialPixels) {
			DrawCutsceneBackground();
			if (DiabloUiSurface() == PalSurface)
				BltFast(nullptr, nullptr);
			RenderPresent();
		}
	}
	FreeCutsceneBackground();

	// The loading thread sets `logical_palette`, so we make sure to use
	// our own palette for the fade-in.
	PaletteFadeIn(8, ProgressEventHandlerState.palette);
}

void CheckShouldSkipRendering()
{
	if (!ProgressEventHandlerState.skipRendering) return;
	const bool shouldSkip = ProgressEventHandlerState.loadStartedAt + *GetOptions().Gameplay.skipLoadingScreenThresholdMs > SDL_GetTicks();
	if (shouldSkip) return;
	ProgressEventHandlerState.skipRendering = false;
	if (!HeadlessMode) InitRendering();
}

bool HandleProgressBarUpdate()
{
	CheckShouldSkipRendering();
	SDL_Event event;
	// We use the real `PollEvent` here instead of `FetchMessage`
	// to process real events rather than the recorded ones in demo mode.
	while (PollEvent(&event)) {
		CheckShouldSkipRendering();
		if (event.type != SDL_EVENT_QUIT) {
			HandleMessage(event, SDL_GetModState());
		}
		if (ProgressEventHandlerState.done) return false;
	}
	return true;
}

/**
 * True when ShowProgress has already saved and unloaded the level being left (Dreamcast).
 * DoLoad's own save and unload steps then do nothing.
 */
bool OldLevelUnloaded = false;

void SaveOldLevel()
{
	if (OldLevelUnloaded)
		return;
	if (!gbIsMultiplayer) {
		pfile_save_level();
	} else {
		DeltaSaveLevel();
	}
}

void FreeOldLevel()
{
	if (!OldLevelUnloaded)
		FreeGameMem();
}

#ifdef __DREAMCAST__
extern "C" void dc_memtrack_layout(uint32_t span);
#endif

void DoLoad(interface_mode uMsg)
{
	IncProgress();
	sound_init();
#ifdef __DREAMCAST__
	DcPreloadHeroSounds();
#endif
	IncProgress();

	Player &myPlayer = *MyPlayer;
	tl::expected<void, std::string> loadResult;
	switch (uMsg) {
	case WM_DIABLOADGAME:
		IncProgress(2);
		loadResult = LoadGame(true);
		if (loadResult.has_value()) IncProgress(2);
		break;
	case WM_DIABNEWGAME:
		myPlayer.pOriginalCathedral = !gbIsHellfire;
		IncProgress();
		FreeOldLevel();
		IncProgress();
		pfile_remove_temp_files();
		IncProgress();
		loadResult = LoadGameLevel(true, ENTRY_MAIN);
		if (loadResult.has_value()) IncProgress();
		break;
	case WM_DIABNEXTLVL:
		IncProgress();
		SaveOldLevel();
		IncProgress();
		FreeOldLevel();
		setlevel = false;
		currlevel = myPlayer.plrlevel;
		leveltype = GetLevelType(currlevel);
		IncProgress();
		loadResult = LoadGameLevel(false, ENTRY_MAIN);
		if (loadResult.has_value()) IncProgress();
		break;
	case WM_DIABPREVLVL:
		IncProgress();
		SaveOldLevel();
		IncProgress();
		FreeOldLevel();
		currlevel--;
		leveltype = GetLevelType(currlevel);
		assert(myPlayer.isOnActiveLevel());
		IncProgress();
		loadResult = LoadGameLevel(false, ENTRY_PREV);
		if (loadResult.has_value()) IncProgress();
		break;
	case WM_DIABSETLVL:
		// Note: ReturnLevel, ReturnLevelType and ReturnLvlPosition is only set to ensure vanilla compatibility
		ReturnLevel = GetMapReturnLevel();
		ReturnLevelType = GetLevelType(ReturnLevel);
		ReturnLvlPosition = GetMapReturnPosition();
		IncProgress();
		SaveOldLevel();
		IncProgress();
		setlevel = true;
		leveltype = setlvltype;
		currlevel = static_cast<uint8_t>(setlvlnum);
		FreeOldLevel();
		IncProgress();
		loadResult = LoadGameLevel(false, ENTRY_SETLVL);
		if (loadResult.has_value()) IncProgress();
		break;
	case WM_DIABRTNLVL:
		IncProgress();
		SaveOldLevel();
		IncProgress();
		setlevel = false;
		FreeOldLevel();
		IncProgress();
		currlevel = GetMapReturnLevel();
		leveltype = GetLevelType(currlevel);
		loadResult = LoadGameLevel(false, ENTRY_RTNLVL);
		if (loadResult.has_value()) IncProgress();
		break;
	case WM_DIABWARPLVL:
		IncProgress();
		SaveOldLevel();
		IncProgress();
		FreeOldLevel();
		GetPortalLevel();
		IncProgress();
		loadResult = LoadGameLevel(false, ENTRY_WARPLVL);
		if (loadResult.has_value()) IncProgress();
		break;
	case WM_DIABTOWNWARP:
		IncProgress();
		SaveOldLevel();
		IncProgress();
		FreeOldLevel();
		setlevel = false;
		currlevel = myPlayer.plrlevel;
		leveltype = GetLevelType(currlevel);
		IncProgress();
		loadResult = LoadGameLevel(false, ENTRY_TWARPDN);
		if (loadResult.has_value()) IncProgress();
		break;
	case WM_DIABTWARPUP:
		IncProgress();
		SaveOldLevel();
		IncProgress();
		FreeOldLevel();
		currlevel = myPlayer.plrlevel;
		leveltype = GetLevelType(currlevel);
		IncProgress();
		loadResult = LoadGameLevel(false, ENTRY_TWARPUP);
		if (loadResult.has_value()) IncProgress();
		break;
	case WM_DIABRETOWN:
		IncProgress();
		SaveOldLevel();
		IncProgress();
		FreeOldLevel();
		setlevel = false;
		currlevel = myPlayer.plrlevel;
		leveltype = GetLevelType(currlevel);
		IncProgress();
		loadResult = LoadGameLevel(false, ENTRY_MAIN);
		if (loadResult.has_value()) IncProgress();
		break;
	default:
		loadResult = tl::make_unexpected<std::string>("Unknown progress mode");
		break;
	}

	if (!loadResult.has_value()) {
		SDL_Event event;
		CustomEventToSdlEvent(event, WM_ERROR);
		event.user.data1 = new std::string(std::move(loadResult).error());
		if (!SDLC_PushEvent(&event)) {
			LogError("Failed to send WM_ERROR {}", SDL_GetError());
			SDL_ClearError();
		}
#ifdef LOAD_ON_MAIN_THREAD
		HandleProgressBarUpdate();
#endif
		return;
	}

	SDL_Event event;
	CustomEventToSdlEvent(event, WM_DONE);
	if (!SDLC_PushEvent(&event)) {
		LogError("Failed to send WM_DONE {}", SDL_GetError());
		SDL_ClearError();
	}
#ifdef LOAD_ON_MAIN_THREAD
	HandleProgressBarUpdate();
#endif
}

void ProgressEventHandler(const SDL_Event &event, uint16_t modState)
{
	DisableInputEventHandler(event, modState);
	if (!IsCustomEvent(event.type)) return;

	const interface_mode customEvent = GetCustomEvent(event);
	switch (customEvent) {
	case WM_PROGRESS:
		if (!HeadlessMode && ProgressEventHandlerState.drawnProgress != sgdwProgress && !ProgressEventHandlerState.skipRendering) {
			DrawCutsceneForeground();
			ProgressEventHandlerState.drawnProgress = sgdwProgress;
		}
		break;
	case WM_ERROR:
		app_fatal(*static_cast<std::string *>(event.user.data1));
		break;
	case WM_DONE: {
#ifdef __DREAMCAST__
		if (dc::LoadGaveUp()) {
			// Half the level is loaded: nothing of it is drawn, and the game leaves (RunGameLoop).
			SetEventHandler(ProgressEventHandlerState.prevHandler);
			ProgressEventHandlerState.prevHandler = nullptr;
			IsProgress = false;
			ProgressEventHandlerState.done = true;
			break;
		}
#endif
		if (!ProgressEventHandlerState.skipRendering) {
			NewCursor(CURSOR_HAND);

			if (!HeadlessMode) {
				assert(ghMainWnd);

				// The loading thread sets `logical_palette`, so we make sure to use
				// our own palette for drawing the foreground.
				UpdateSystemPalette(ProgressEventHandlerState.palette);

				// Ensure that all back buffers have the full progress bar.
				const void *initialPixels = PalSurface->pixels;
				do {
					DrawCutsceneForeground();
					if (DiabloUiSurface() == PalSurface)
						BltFast(nullptr, nullptr);
					RenderPresent();
				} while (PalSurface->pixels != initialPixels);

				// The loading thread sets `logical_palette`, so we make sure to use
				// our own palette for the fade-out.
				PaletteFadeOut(8, ProgressEventHandlerState.palette);

				// Once the fade-out is done, restore the system palette.
				UpdateSystemPalette(logical_palette);
			}
		}

		[[maybe_unused]] EventHandler prevHandler = SetEventHandler(ProgressEventHandlerState.prevHandler);
		assert(prevHandler == ProgressEventHandler);
		ProgressEventHandlerState.prevHandler = nullptr;
		IsProgress = false;

		const Player &myPlayer = *MyPlayer;
		NetSendCmdLocParam2(true, CMD_PLAYER_JOINLEVEL, myPlayer.position.tile, myPlayer.plrlevel, myPlayer.plrIsOnSetLevel ? 1 : 0);
		LocalCoopArrive();
		DelayPlrMessages(SDL_GetTicks() - ProgressEventHandlerState.loadStartedAt);

		if (gbSomebodyWonGameKludge && myPlayer.isOnLevel(16)) {
			PrepDoEnding();
		}

		gbSomebodyWonGameKludge = false;
		ProgressEventHandlerState.done = true;

#if !defined(USE_SDL1) && !defined(__vita__)
		if (renderer != nullptr) {
			InitVirtualGamepadTextures(*renderer);
		}
#endif
	} break;
	default:
		app_fatal("Unknown progress mode");
		break;
	}
#ifdef LOAD_ON_MAIN_THREAD
	HandleProgressBarUpdate();
#endif
}

} // namespace

void RegisterCustomEvents()
{
#ifndef USE_SDL1
	CustomEventType = SDL_RegisterEvents(1);
#endif
}

bool IsCustomEvent(SdlEventType eventType)
{
	return eventType == CustomEventType;
}

interface_mode GetCustomEvent(const SDL_Event &event)
{
	return static_cast<interface_mode>(event.user.code);
}

void CustomEventToSdlEvent(SDL_Event &event, interface_mode eventType)
{
	event.type = CustomEventType;
	event.user.code = static_cast<int>(eventType);
}

void interface_msg_pump()
{
	SDL_Event event;
	uint16_t modState;
	while (FetchMessage(&event, &modState)) {
		if (event.type != SDL_EVENT_QUIT) {
			HandleMessage(event, modState);
		}
	}
}

void IncProgress(uint32_t steps)
{
	if (!IsProgress)
		return;
	const uint32_t prevProgress = sgdwProgress;
	sgdwProgress += ProgressStepSize * steps;
	if (sgdwProgress > MaxProgress)
		sgdwProgress = MaxProgress;
	if (!HeadlessMode && sgdwProgress != prevProgress) {
		SDL_Event event;
		CustomEventToSdlEvent(event, WM_PROGRESS);
		if (!SDLC_PushEvent(&event)) {
#ifdef __DREAMCAST__
			static bool loggedDreamcastProgressPushFailure = false;
			if (!loggedDreamcastProgressPushFailure) {
				LogError("Failed to send WM_PROGRESS {}", SDL_GetError());
				loggedDreamcastProgressPushFailure = true;
			}
#else
			LogError("Failed to send WM_PROGRESS {}", SDL_GetError());
#endif
			SDL_ClearError();
		}
#ifdef LOAD_ON_MAIN_THREAD
		HandleProgressBarUpdate();
#endif
	}
}

void CompleteProgress()
{
	if (HeadlessMode)
		return;
	if (!IsProgress)
		return;
	if (sgdwProgress < MaxProgress) {
		IncProgress((MaxProgress - sgdwProgress) / ProgressStepSize);
	}
}

void ShowProgress(interface_mode uMsg)
{
	IsProgress = true;
	gbSomebodyWonGameKludge = false;

#ifdef __DREAMCAST__
	// Leave the old level before anything is allocated for the loading screen. Its picture
	// and the loader thread's 256 KB stack otherwise land above the old level, are left in
	// the middle of the heap when it goes, and the next level's tile set (2.3 MB for the
	// town) finds no gap large enough although three times that is free.
	OldLevelUnloaded = false;
	// Coming from the menu: its music goes now, not when the town's starts. Left playing, it
	// ran dry as soon as the load took the drive, and the sound thread stood still with it.
	if (IsAnyOf(uMsg, WM_DIABLOADGAME, WM_DIABNEWGAME))
		music_stop();
	else
		DcMusicPauseForLoad();
	DcWarmCheckpoint();
	DcDeferMusic = true;
	DcDeferredMusic = NUM_MUSIC;
	if (IsNoneOf(uMsg, WM_DIABLOADGAME, WM_DIABNEWGAME)) {
		SaveOldLevel();
		DcPauseBackgroundSounds();
		FreeGameMem();
		DcFreeHeroGraphics();
		dc_memtrack_layout(4 * 1024 * 1024);
		OldLevelUnloaded = true;
	}
#endif

	ProgressEventHandlerState.loadStartedAt = SDL_GetTicks();
	ProgressEventHandlerState.prevHandler = SetEventHandler(ProgressEventHandler);
	ProgressEventHandlerState.skipRendering = true;
	ProgressEventHandlerState.done = false;
	ProgressEventHandlerState.drawnProgress = 0;

#ifndef USE_SDL1
	DeactivateVirtualGamepad();
	FreeVirtualGamepadTextures();
#endif

	if (!HeadlessMode) {
		assert(ghMainWnd);

		interface_msg_pump();
		ClearScreenBuffer();
		scrollrt_draw_game_screen();

		if (IsHardwareCursor())
			SetHardwareCursorVisible(false);

		BlackPalette();

#ifdef __DREAMCAST__
		// Free ALL UI assets before heavy level loading to reclaim ~2-3MB RAM.
		// Dreamcast only has 16MB and level loading needs every byte we can get.
		music_stop();

		ArtBackground = std::nullopt;
		ArtBackgroundWidescreen = std::nullopt;
		ArtLogo = std::nullopt;
		ArtCursor = std::nullopt;
		DifficultyIndicator = std::nullopt;
		for (auto &focus : ArtFocus) {
			focus = std::nullopt;
		}
#endif

		// Always load the background (even if we end up skipping rendering it).
		// This is because the MPQ archive can only be read by a single thread at a time.
		LoadCutsceneBackground(uMsg);

		// Save the palette at this point because the loading process may replace it.
		ProgressEventHandlerState.palette = logical_palette;
	}

	// Begin loading
#ifdef LOAD_ON_MAIN_THREAD
	const uint32_t start = SDL_GetTicks();
	DoLoad(uMsg);
	LogVerbose("Loading finished in {}ms", SDL_GetTicks() - start);
#else
	static interface_mode loadTarget;
	loadTarget = uMsg;
#ifdef __DREAMCAST__
	// A KOS thread, not an SDL one: SDL threads get KOS's default 32 KB stack, and level
	// generation overruns it (first seen entering dungeon level 1).
	kthread_attr_t loadAttr {};
	loadAttr.stack_size = 256 * 1024;
	loadAttr.prio = PRIO_DEFAULT;
	loadAttr.label = "loader";
	kthread_t *loadThread = thd_create_ex(
	    &loadAttr, [](void *) -> void * {
		    const uint32_t start = SDL_GetTicks();
		    dc::SetLoaderThread(true);
		    if (setjmp(dc::LoaderExitPoint()) == 0) {
			    dc::ArmLoaderExit(true);
			    DoLoad(loadTarget);
			    dc::ArmLoaderExit(false);
		    } else {
			    // A large file found no room (dc::OutOfRoomForFile): the load is given up, and
			    // the game goes back to the menu (RunGameLoop) instead of stopping.
			    LogError("LOADTIME load given up: main memory ran out");
			    SDL_Event event;
			    CustomEventToSdlEvent(event, WM_DONE);
			    if (!SDLC_PushEvent(&event)) {
				    LogError("Failed to send WM_DONE {}", SDL_GetError());
				    SDL_ClearError();
			    }
		    }
		    dc::SetLoaderThread(false);
		    LogInfo("LOADTIME load thread {} ms (started {} ms after ShowProgress)", SDL_GetTicks() - start,
		        start - ProgressEventHandlerState.loadStartedAt);
		    return nullptr;
	    },
	    nullptr);
	if (loadThread == nullptr)
		app_fatal("Unable to start the load thread");
	while (HandleProgressBarUpdate()) {
		// One CPU: without a pause this loop takes half of it away from the load thread.
		SDL_Delay(10);
	}
	thd_join(loadThread, nullptr);
	if (!dc::LoadGaveUp())
		DcStartDeferredMusic();
	LogInfo("LOADTIME ShowProgress total {} ms", SDL_GetTicks() - ProgressEventHandlerState.loadStartedAt);
#else
	SdlThread loadThread = SdlThread([]() {
		const uint32_t start = SDL_GetTicks();
		DoLoad(loadTarget);
		LogVerbose("Load thread finished in {}ms", SDL_GetTicks() - start);
	});
	while (HandleProgressBarUpdate()) { }
	loadThread.join();
#endif
#endif
}

#ifdef __DREAMCAST__
void DcPrintSpeechState(SfxID nSFX);

namespace dc {

void TestGotoLevel(int level)
{
	// Same call the stairs make.
	if (MyPlayer != nullptr)
		StartNewLvl(*MyPlayer, WM_DIABNEXTLVL, level);
}

void TestSpawnMonsters(int count)
{
	// Monsters of the level's types (not the golem in slot 0), in turn, on the free tiles
	// nearest the hero: a repeatable crowded scene.
	if (MyPlayer == nullptr || leveltype == DTYPE_TOWN || LevelMonsterTypeCount < 2)
		return;
	const Player &myPlayer = *MyPlayer;
	int spawned = 0;
	DoCrawl(1, MaxCrawlRadius, [&](Displacement displacement) {
		// DoCrawl goes on while this returns true
		if (spawned >= count || ActiveMonsterCount >= MaxMonsters)
			return false;
		const Point pos = myPlayer.position.tile + displacement;
		if (!InDungeonBounds(pos) || dPlayer[pos.x][pos.y] != 0 || dMonster[pos.x][pos.y] != 0 || !IsTileWalkable(pos))
			return true;
		SpawnMonster(pos, myPlayer._pdir, 1 + static_cast<size_t>(spawned) % (LevelMonsterTypeCount - 1));
		spawned++;
		return true;
	});
}

bool TestPlaySfx(int id)
{
	// Returns true if the sound was already playing; otherwise starts it.
	const auto sfx = static_cast<SfxID>(id);
	if (effect_is_playing(sfx))
		return true;
	PlaySFX(sfx);
	return false;
}

bool TestInPlay()
{
	return gbRunGame && !IsProgress;
}

void TestToughHero(int spellSet)
{
	// Enough life to stand in a crowd for the length of a benchmark.
	if (MyPlayer == nullptr)
		return;
	// (-1: the hero dies, as to a monster)
	if (spellSet == -1) {
		StartPlayerKill(*MyPlayer, DeathReason::MonsterOrTrap);
		return;
	}
	// (-107: every fallen hero's place in dPlayer is cleared, as when a hero walks over the body and on)
	if (spellSet == -107) {
		for (const Player &player : Players) {
			if (player.plractive && player.isOnActiveLevel() && player.hasNoLife() && dPlayer[player.position.tile.x][player.position.tile.y] != 0) {
				dPlayer[player.position.tile.x][player.position.tile.y] = 0;
				std::printf("BODY of player %d left out of dPlayer\n", static_cast<int>(player.getId()) + 1);
			}
		}
		return;
	}
	// (-106: the first other hero played on this console dies, as to a monster)
	if (spellSet == -106) {
		for (Player &player : Players) {
			if (&player != MyPlayer && player.plractive && IsLocalPlayer(player)) {
				StartPlayerKill(player, DeathReason::MonsterOrTrap);
				break;
			}
		}
		return;
	}
	// (-121, -122, -123: the pointer of the hero on the keyboard and mouse goes onto the nearest
	// monster, item on the floor, object; -128: onto the nearest townsperson; -124 / -125: the
	// mouse's left button goes down / up where the pointer is; -126 / -127: the right one)
	if ((spellSet <= -121 && spellSet >= -123) || spellSet == -128) {
		LocalCoopTestPointer(spellSet == -128 ? 3 : -121 - spellSet);
		return;
	}
	if (spellSet <= -124 && spellSet >= -127) {
		SDL_Event click {};
		const bool down = spellSet == -124 || spellSet == -126;
		click.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
		click.button.button = spellSet >= -125 ? SDL_BUTTON_LEFT : SDL_BUTTON_RIGHT;
		click.button.state = down ? SDL_PRESSED : SDL_RELEASED;
		click.button.x = static_cast<Uint16>(MousePosition.x);
		click.button.y = static_cast<Uint16>(MousePosition.y);
		SDL_PushEvent(&click);
		return;
	}
	// (-129: every hero played on this console is put down two or three steps from the blacksmith)
	if (spellSet == -129) {
		const Towner *smith = nullptr;
		for (const Towner &towner : Towners) {
			if (towner._ttype == TOWN_SMITH)
				smith = &towner;
		}
		if (smith == nullptr)
			return;
		for (Player &player : Players) {
			if (!player.plractive || !IsLocalPlayer(player) || !player.isOnActiveLevel())
				continue;
			std::optional<Point> to;
			DoCrawl(2, 4, [&](Displacement displacement) {
				const Point pos = smith->position + displacement;
				if (!InDungeonBounds(pos) || dPlayer[pos.x][pos.y] != 0 || dMonster[pos.x][pos.y] != 0 || !IsTileWalkable(pos))
					return true;
				to = pos;
				return false;
			});
			if (!to)
				continue;
			dPlayer[player.position.tile.x][player.position.tile.y] = 0;
			ClrPlrPath(player);
			player.destAction = ACTION_NONE;
			player.position.tile = *to;
			player.position.future = *to;
			player.position.old = *to;
			player.occupyTile(*to, false);
			ChangeLightXY(player.lightId, *to);
			ChangeVisionXY(player.getId(), *to);
			std::printf("HEROES player %d put at %d,%d by the blacksmith at %d,%d\n", static_cast<int>(player.getId()) + 1, to->x, to->y, smith->position.x, smith->position.y);
		}
		return;
	}
	// (-120: the pointer's arithmetic checked against the frame, tile by tile: POINTERCHECK)
	if (spellSet == -120) {
		TestPointerCheck();
		return;
	}
	// (-102: the game stops for 2.5 seconds, for the stall line under the FPS figure)
	if (spellSet == -102) {
		thd_sleep(2500);
		return;
	}
	// (-103: the game menu's Quit Game: back to the main menu)
	if (spellSet == -103) {
		gamemenu_quit_game(false);
		return;
	}
	// (-104: the next level load's first large file asks for more than the console has; the
	// load is given up and the game goes back to the menu)
	if (spellSet == -104) {
		dc::TestFileLoadTooLarge = true;
		return;
	}
	// (-105: the game's own thread asks for more than the console has: the error screen)
	if (spellSet == -105) {
		static std::byte *volatile TooLarge = nullptr; // (the pointer is the volatile thing, or the request may be optimized away)
		TooLarge = new std::byte[64U << 20];
		return;
	}
	// (-100: the death animation kept ready is let go)
	if (spellSet == -100) {
		DcDropDeathStash();
		return;
	}
	// (-101: something in every place he wears things, each kind of item its own sound when it drops)
	if (spellSet == -101) {
		Player &player = *MyPlayer;
		const std::pair<inv_body_loc, _item_indexes> Gear[] = {
			{ INVLOC_HEAD, IDI_SKCROWN }, { INVLOC_RING_LEFT, IDI_INFRARING }, { INVLOC_RING_RIGHT, IDI_TRING },
			{ INVLOC_AMULET, IDI_OPTAMULET }, { INVLOC_HAND_LEFT, IDI_GRISWOLD }, { INVLOC_HAND_RIGHT, IDI_WARRSHLD },
			{ INVLOC_CHEST, IDI_ARMOFVAL },
		};
		for (const auto &[place, index] : Gear) {
			Item item;
			InitializeItem(item, index);
			item._iIdentified = true;
			player.InvBody[place] = item;
		}
		CalcPlrInv(player, true);
		std::printf("GEAR on, graphic %d\n", player._pgfxnum);
		return;
	}
	// (-108: the Lazarus quest as it stands when the red portal is open, and the hero goes through it)
	if (spellSet == -108) {
		Quests[Q_BETRAYER]._qactive = QUEST_ACTIVE;
		Quests[Q_BETRAYER]._qvar1 = 3;
		setlvltype = Quests[Q_BETRAYER]._qlvltype;
		StartNewLvl(*MyPlayer, WM_DIABSETLVL, SL_VILEBETRAYER);
		return;
	}
	// (-109: in Lazarus' chamber the hero stands on the last circle with its books read: the circle sends him on)
	if (spellSet == -109) {
		Player &player = *MyPlayer;
		const Point to { 35, 36 };
		for (int i = 0; i < ActiveObjectCount; i++) {
			Object &object = Objects[ActiveObjects[i]];
			if (object.position == to)
				object._oVar5 = 3;
		}
		dPlayer[player.position.tile.x][player.position.tile.y] = 0;
		PlrClrTrans(player.position.tile);
		player.position.tile = to;
		player.position.future = to;
		player.position.old = to;
		PlrDoTrans(to);
		player.occupyTile(to, false);
		ChangeLightXY(player.lightId, to);
		ChangeVisionXY(player.getId(), to);
		ViewPosition = to;
		return;
	}
	// (-112: the hero with the panel reads a Resurrect scroll from the last belt place, as the pad
	// does from the belt; -113: whether a scroll is still there)
	if (spellSet == -112 || spellSet == -113) {
		Player &player = *MyPlayer;
		Item &item = player.SpdList[MaxBeltItems - 1];
		if (spellSet == -112) {
			if (item.isEmpty()) {
				InitializeItem(item, IDI_RESURRECT);
				item._iStatFlag = true;
			}
			const bool read = UseInvItem(INVITEM_BELT_FIRST + MaxBeltItems - 1);
			std::printf("SCROLL Resurrect read: %d\n", read ? 1 : 0);
		} else {
			std::printf("SCROLL in the last belt place: %d\n", item.isEmpty() ? 0 : 1);
		}
		return;
	}
	// (-114: a healing potion and 123 gold go into the town stash, as putting them there by hand
	// does; -115: what the stash holds)
	if (spellSet == -114 || spellSet == -115) {
		if (spellSet == -114) {
			Item item;
			InitializeItem(item, IDI_HEAL);
			const bool placed = AutoPlaceItemInStash(*MyPlayer, item, /*persistItem=*/true);
			Stash.gold += 123;
			Stash.dirty = true;
			std::printf("STASH put: %d\n", placed ? 1 : 0);
		}
		std::printf("STASH items %u gold %d first %d\n", static_cast<unsigned>(Stash.stashList.size()), Stash.gold,
		    Stash.stashList.empty() ? -1 : static_cast<int>(Stash.stashList[0].IDidx));
		return;
	}
	// (-111: the Memory Card setting moves on to the next card in its list)
	if (spellSet == -111) {
		auto &card = GetOptions().Dreamcast.memoryCard;
		const size_t size = card.GetListSize();
		std::printf("MEMCARD list of %u, active %u\n", static_cast<unsigned>(size), static_cast<unsigned>(card.GetActiveListIndex()));
		if (size > 0)
			card.SetActiveListIndex((card.GetActiveListIndex() + 1) % size);
		std::printf("MEMCARD now active %u: %s\n", static_cast<unsigned>(card.GetActiveListIndex()), std::string(card.GetListDescription(card.GetActiveListIndex())).c_str());
		return;
	}
	// (-110: where the Lazarus talk stands)
	if (spellSet == -110) {
		const Monster *lazarus = FindUniqueMonster(UniqueMonsterType::Lazarus);
		std::printf("LAZ qvar1 %d hero %d,%d greeting playing %d qtext %d",
		    static_cast<int>(Quests[Q_BETRAYER]._qvar1), MyPlayer->position.tile.x, MyPlayer->position.tile.y,
		    effect_is_playing(SfxID::LazarusGreeting) ? 1 : 0, qtextflag ? 1 : 0);
		if (lazarus != nullptr)
			std::printf(" goal %d mode %d talk %d hp %d at %d,%d", static_cast<int>(lazarus->goal), static_cast<int>(lazarus->mode),
			    static_cast<int>(lazarus->talkMsg), lazarus->hitPoints >> 6, lazarus->position.tile.x, lazarus->position.tile.y);
		std::printf("\n");
		DcPrintSpeechState(SfxID::LazarusGreeting);
		return;
	}
	// (-2 to -9: the hero stands at one of 8 arches spread over the level, see-through as he
	// passes; -200 to -207: at one of 8 doors)
	if (spellSet <= -2) {
		const bool door = spellSet <= -200;
		const int which = door ? -spellSet - 200 : -spellSet - 2;
		std::vector<Point> spots;
		if (door) {
			for (int i = 0; i < ActiveObjectCount; i++) {
				const Object &object = Objects[ActiveObjects[i]];
				if (object.isDoor())
					spots.push_back(object.position);
			}
		} else {
			for (int y = 0; y < MAXDUNY; y++) {
				for (int x = 0; x < MAXDUNX; x++) {
					if (dSpecial[x][y] != 0)
						spots.push_back(Point { x, y });
				}
			}
		}
		std::optional<Point> to;
		Player &player = *MyPlayer;
		if (!spots.empty()) {
			const Point spot = spots[(door ? static_cast<size_t>(which) : static_cast<size_t>(which) * spots.size() / 8) % spots.size()];
			to = FindClosestValidPosition([&player](Point target) { return PosOkPlayer(player, target); }, spot, 0, 5);
		}
		std::printf("%s %d of %u: %s %d,%d\n", door ? "DOOR" : "ARCH", which + 1, static_cast<unsigned>(spots.size()), to ? "hero at" : "none", to ? to->x : 0, to ? to->y : 0);
		if (!to)
			return;
		dPlayer[player.position.tile.x][player.position.tile.y] = 0;
		PlrClrTrans(player.position.tile);
		player.position.tile = *to;
		player.position.future = *to;
		player.position.old = *to;
		PlrDoTrans(*to);
		player.occupyTile(*to, false);
		ChangeLightXY(player.lightId, *to);
		ChangeVisionXY(player.getId(), *to);
		ViewPosition = *to;
		TestNextSpot();
		return;
	}
	// (5 to 8: every hero on this console gets a skill that asks for something to be pointed at on the
	// spell button: repair, recharge, identify, telekinesis)
	// (20 to 26: things that share the bottom corners with the co-op strips. 20: points to spend
	// and worn-out gear, for the level-up button and the durability icons; 21 the smith's
	// menu; 22 a quest text; 23 the quick spell list; 24 the help screen; 25 the game menu;
	// 26 puts all of them away; 27 the inventory, which leaves the other corner's strip up)
	if (spellSet >= 20 && spellSet <= 27) {
		Player &player = *MyPlayer;
		switch (spellSet) {
		case 20:
			player._pStatPts = 5;
			for (Item &item : player.InvBody) {
				if (!item.isEmpty() && item._iMaxDur > 0 && item._iMaxDur != DUR_INDESTRUCTIBLE)
					item._iDurability = 1;
			}
			break;
		case 21:
			StartStore(TalkID::Smith);
			break;
		case 22:
			InitQTextMsg(TEXT_INTRO);
			break;
		case 23:
			DoSpeedBook();
			break;
		case 24:
			DisplayHelp();
			break;
		case 25:
			gamemenu_on();
			break;
		case 27:
			if (!invflag)
				ProcessGameAction(GameAction { GameActionType_TOGGLE_INVENTORY });
			break;
		default:
			if (IsPlayerInStore())
				ActiveStore = TalkID::None;
			qtextflag = false;
			SpellSelectFlag = false;
			HelpFlag = false;
			if (gmenu_is_active())
				gamemenu_off();
			if (invflag)
				ProcessGameAction(GameAction { GameActionType_TOGGLE_INVENTORY });
			break;
		}
		LocalCoopUpdateLayout(); // (as the next frame would)
		std::printf("CORNERS case %d: store %d text %d spells %d help %d menu %d strips at %d small panels %d\n", spellSet, IsPlayerInStore() ? 1 : 0, qtextflag ? 1 : 0,
		    SpellSelectFlag ? 1 : 0, HelpFlag ? 1 : 0, gmenu_is_active() ? 1 : 0, LocalCoopStripTop(), LocalCoopSmallPanels() ? 1 : 0);
		return;
	}
	// (9: resurrect)
	if (spellSet >= 5 && spellSet <= 9) {
		static const SpellID Pointed[5] = { SpellID::ItemRepair, SpellID::StaffRecharge, SpellID::Identify, SpellID::Telekinesis, SpellID::Resurrect };
		const SpellID spell = Pointed[spellSet - 5];
		for (Player &player : Players) {
			if (!player.plractive || !IsLocalPlayer(player))
				continue;
			player._pMaxManaBase = player._pManaBase = 30000 << 6;
			player._pMaxMana = player._pMana = 30000 << 6;
			player._pMemSpells |= GetSpellBitmask(spell);
			player._pSplLvl[static_cast<int8_t>(spell)] = 10;
			player._pRSpell = spell;
			player._pRSplType = SpellType::Spell;
		}
		std::printf("HEROES pointed spell %d\n", static_cast<int>(spell));
		return;
	}
	if (spellSet <= 0) {
		Player &myPlayer = *MyPlayer;
		myPlayer._pMaxHPBase = myPlayer._pHPBase = 30000 << 6;
		myPlayer._pMaxHP = myPlayer._pHitPoints = 30000 << 6;
		return;
	}
	// Late-game heroes: every hero played on this console gets that life, mana to match and
	// one of the spells with the largest graphics on the spell button, a different one for
	// each hero and for each set.
	static const SpellID Sets[4][3] = {
		{ SpellID::Fireball, SpellID::ChainLightning, SpellID::FlameWave },
		{ SpellID::Guardian, SpellID::Elemental, SpellID::Apocalypse },
		{ SpellID::Nova, SpellID::Golem, SpellID::Inferno },
		{ SpellID::BoneSpirit, SpellID::FireWall, SpellID::StoneCurse },
	};
	int hero = 0;
	for (Player &player : Players) {
		if (!player.plractive || !IsLocalPlayer(player))
			continue;
		player._pMaxHPBase = player._pHPBase = 30000 << 6;
		player._pMaxHP = player._pHitPoints = 30000 << 6;
		player._pMaxManaBase = player._pManaBase = 30000 << 6;
		player._pMaxMana = player._pMana = 30000 << 6;
		const SpellID spell = Sets[(spellSet - 1) & 3][hero % 3];
		player._pMemSpells |= GetSpellBitmask(spell);
		player._pSplLvl[static_cast<int8_t>(spell)] = 10;
		player._pRSpell = spell;
		player._pRSplType = SpellType::Spell;
		std::printf("HERO %d spell %d\n", hero + 1, static_cast<int>(spell));
		hero++;
	}
}

void TestKillMonsters(bool wholeLevel)
{
	if (MyPlayer == nullptr)
		return;
	for (size_t i = 0; i < ActiveMonsterCount; i++) {
		Monster &monster = Monsters[ActiveMonsters[i]];
		if (monster.isPlayerMinion() || monster.hitPoints <= 0)
			continue;
		if (!wholeLevel && monster.position.tile.WalkingDistance(MyPlayer->position.tile) > 12)
			continue;
		StartMonsterDeath(monster, *MyPlayer, true);
	}
}

} // namespace dc
#endif

} // namespace devilution
