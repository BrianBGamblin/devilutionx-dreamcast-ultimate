/**
 * @file dc_extras.cpp
 * @brief What the Dreamcast section of the settings menu switches: start-up fallbacks, rumble, the memory card's screen
 */

#ifdef __DREAMCAST__

#include "dc_extras.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <arch/timer.h>
#include <dc/maple.h>
#include <dc/maple/purupuru.h>
#include <dc/maple/vmu.h>

#include "dc_diag.hpp"
#include "dc_init.hpp"
#include "dc_perf.hpp"
#include "dc_stream_buffer.hpp"
#include "game_mode.hpp"
#include "lua/lua_global.hpp"
#include "movie.h"
#include "dc_video.h"
#include "control/control.hpp"
#include "diablo.h"
#include "engine/render/scrollrt.h"
#include "options.h"
#include "player.h"

namespace devilution {
namespace dc {

namespace {

constexpr int LcdWidth = 48;
constexpr int LcdHeight = 32;
constexpr int BarLeft = 3;
constexpr int BarWidth = 42; // outline included
constexpr int BarHeight = 11;
constexpr int LifeTop = 3;
constexpr int ManaTop = 18;

uint64_t LastRumbleMs = 0;
uint64_t LastLcdMs = 0;
int ShownLife = -1;
int ShownMana = -1;
bool LcdCleared = true;

void SetPixel(uint8_t *bitmap, int x, int y)
{
	bitmap[y * (LcdWidth / 8) + x / 8] |= static_cast<uint8_t>(0x80 >> (x % 8));
}

/** An outlined bar with `filled` of its inner columns set (0 to BarWidth - 4). */
void DrawBar(uint8_t *bitmap, int top, int filled)
{
	for (int x = 0; x < BarWidth; x++) {
		SetPixel(bitmap, BarLeft + x, top);
		SetPixel(bitmap, BarLeft + x, top + BarHeight - 1);
	}
	for (int y = 0; y < BarHeight; y++) {
		SetPixel(bitmap, BarLeft, top + y);
		SetPixel(bitmap, BarLeft + BarWidth - 1, top + y);
	}
	for (int x = 0; x < filled; x++) {
		for (int y = 2; y < BarHeight - 2; y++)
			SetPixel(bitmap, BarLeft + 2 + x, top + y);
	}
}

int BarColumns(int value, int maximum)
{
	if (maximum <= 0 || value <= 0)
		return 0;
	const int columns = static_cast<int>(static_cast<int64_t>(value) * (BarWidth - 4) / maximum);
	// never show an empty bar while there is something left
	return columns < 1 ? 1 : (columns > BarWidth - 4 ? BarWidth - 4 : columns);
}

} // namespace

unsigned RumblesSent = 0;

void ApplyStartupOptions()
{
	Options &options = GetOptions();
	if (SafeDefaultsRequested) {
		printf("SAFE MODE: L+R+Start held at start, Dreamcast settings back to their defaults\n");
		options.Dreamcast.handPointer.SetValue(false);
		options.Dreamcast.rumble.SetValue(true);
		options.Dreamcast.vmuScreen.SetValue(true);
		options.Dreamcast.videoMemory.SetValue(true);
		options.Dreamcast.pageFlipping.SetValue(true);
		options.Dreamcast.videoChip.SetValue(false);
		options.Dreamcast.backgroundSounds.SetValue(true);
		options.Dreamcast.hardwareReport.SetValue(false);
		options.Dreamcast.steady30.SetValue(false);
		options.Dreamcast.framePacing.SetValue(DcFramePacing::Auto);
		SaveOptions();
	}
	if (TestHandPointerOn)
		options.Dreamcast.handPointer.SetValue(true);
	// (the Steady 30 switch of earlier discs is now one of the Frame Pacing choices)
	if (*options.Dreamcast.steady30) {
		options.Dreamcast.steady30.SetValue(false);
		options.Dreamcast.framePacing.SetValue(DcFramePacing::Steady30);
	}
	if (TestSteady30On)
		options.Dreamcast.framePacing.SetValue(DcFramePacing::Steady30);
	else if (TestPacingOff)
		options.Dreamcast.framePacing.SetValue(DcFramePacing::Off);
	if (TestZoomOn)
		options.Dreamcast.zoom.SetValue(true);
	options.Graphics.zoom.SetValue(*options.Dreamcast.zoom);
	// a measurement that was cut short by switching off must not start again by itself
	options.Dreamcast.speedReport.SetValue(false);
	// The buttons held at start-up (X, Y) have already had their say; the settings add to them.
	// Nothing has been allocated in video memory or shown through the page flip yet.
	if (!*options.Dreamcast.videoMemory)
		DisableVramHeap = true;
	if (!*options.Dreamcast.pageFlipping)
		DisablePageFlip = true;
	if (*options.Dreamcast.hardwareReport && !StartupReportShown)
		ShowStartupReport(LastVideoMemoryTest, /*wait=*/true);
	UseVideoChip = *options.Dreamcast.videoChip || TestVideoChipOn;
#ifdef DC_MEMTRACK
	UseVideoChip = false; // the tracker's tables sit where the chip's buffers go
#endif
	// Now that it is settled whether video memory is used: the first things to go into it.
	// (With the video chip the heap moves first, once the display is set up: StartVideoChip.)
	if (!UseVideoChip)
		InitStreamBuffers();
}

void RumbleForDamage(int damage, int maxLife)
{
	if (!*GetOptions().Dreamcast.rumble || maxLife <= 0)
		return;
	const uint64_t now = timer_ms_gettime64();
	if (now - LastRumbleMs < 150)
		return;
	maple_device_t *pack = maple_enum_type(0, MAPLE_FUNC_PURUPURU);
	if (pack == nullptr)
		return;
	// 1 (a scratch) to 7 (a fifth of his life or more in one blow)
	int power = 1 + static_cast<int>(static_cast<int64_t>(damage) * 30 / maxLife);
	if (power > 7)
		power = 7;
	purupuru_effect_t effect {};
	effect.motor = 1;
	effect.fpow = static_cast<uint32_t>(power);
	effect.freq = 26;
	effect.inc = power >= 5 ? 2 : 1;
	if (purupuru_rumble(pack, &effect) == MAPLE_EOK) {
		LastRumbleMs = now;
		RumblesSent++;
	}
}

extern "C" void SDL_DC_SetMouseSpeed(int percent);

namespace {
/** The "Play Hellfire" setting was changed: switch the Hellfire mod with it. */
void ApplyGameChoice()
{
	Options &options = GetOptions();
	if (options.Mods.IsHellfireEnabled() == *options.Dreamcast.hellfire)
		return;
	options.Mods.SetHellfireEnabled(*options.Dreamcast.hellfire);
	// The mod entry reloads the game data by itself only if it existed when the scripting
	// started; do it here in any case. The settings menu rebuilds its pictures afterwards.
	LuaReloadActiveMods();
	std::printf("GAME %s\n", gbIsHellfire ? "Hellfire" : "Diablo");
}

/** The "Mouse Speed" setting, handed to the mouse driver. */
void ApplyMouseSpeed()
{
	SDL_DC_SetMouseSpeed(*GetOptions().Dreamcast.mouseSpeed);
	std::printf("MOUSE speed %d\n", *GetOptions().Dreamcast.mouseSpeed);
}
} // namespace

void SyncGameChoice()
{
	Options &options = GetOptions();
	options.Dreamcast.hellfire.SetValue(options.Mods.IsHellfireEnabled());
	// (the callback is kept by reference: it has to be a function that stays around)
	options.Dreamcast.hellfire.SetValueChangedCallback(ApplyGameChoice);
	ApplyMouseSpeed();
	options.Dreamcast.mouseSpeed.SetValueChangedCallback(ApplyMouseSpeed);
}

void TestSetPicture(int rows, int shift)
{
	Options &options = GetOptions();
	options.Dreamcast.pictureHeight.SetValue(rows);
	options.Dreamcast.picturePosition.SetValue(shift);
	options.Dreamcast.performanceMeter.SetValue(true);
}

void TestSetChipLighting(bool on, bool smooth)
{
	GetOptions().Dreamcast.chipLighting.SetValue(on);
	GetOptions().Dreamcast.smoothLighting.SetValue(smooth);
}

void TestSetPictureSide(int cols, int shift)
{
	Options &options = GetOptions();
	options.Dreamcast.pictureWidth.SetValue(cols);
	options.Dreamcast.pictureSide.SetValue(shift);
}

void TestCycleAutomap(int times)
{
	for (int i = 0; i < times; i++)
		CycleAutomapType();
}

void TestSetFlickerFilter(int mode)
{
	GetOptions().Dreamcast.flickerFilter.SetValue(static_cast<DcFlickerFilter>(mode));
}

namespace {
bool SpeedReportFromScript = false;

/** The Speed Report setting: start measuring once a game is running, show the result, switch off. */
void RunSpeedReport()
{
	Options &options = GetOptions();
	if (!*options.Dreamcast.speedReport)
		return;
	if (SpeedReportReady()) {
		SpeedReportShow(/*wait=*/!SpeedReportFromScript);
		SpeedReportFromScript = false;
		options.Dreamcast.speedReport.SetValue(false);
		InvalidateScreen();
		return;
	}
	if (!SpeedReportRunning() && gbRunGame && MyPlayer != nullptr && MyPlayer->plractive)
		SpeedReportStart(SpeedReportFromScript ? 6000 : 20000);
	SpeedReportFrame();
}
} // namespace

void TestSpeedReport()
{
	SpeedReportFromScript = true;
	GetOptions().Dreamcast.speedReport.SetValue(true);
}

namespace {
/**
 * How many display refreshes (60 a second) each frame stays up for, at least. Frames that take
 * 30 ms to make come out for 2 refreshes most of the time and for 1 now and then, and that one
 * is seen as a jerk: Auto holds every frame for 2 there (30 a second), and for 3 from about
 * 43 ms (20 a second, the rate the game itself runs at and Diablo was drawn at originally).
 * Only there: where frames are ready well before the held time is over, holding them costs more
 * than the evenness is worth. (It used to hold from 16 ms on, so a scene the console could show
 * 55 times a second was shown 30 times, and one it could show 27 times, 20 times: players in
 * co-op, where frames take longer, found the game much smoother with Frame Pacing off.)
 * With these numbers Auto never costs more than about one frame in six.
 */
int FramePacing(DcFramePacing setting)
{
	static int refreshes = 1;
	// Only the game is paced. Menus, loading screens and videos show their pictures as they
	// come: a pointer that moves 20 times a second feels broken.
	static uint32_t gameFramesSeen = 0;
	const uint32_t gameFrames = PerfGameFrames();
	if (gameFrames == gameFramesSeen)
		return 1;
	gameFramesSeen = gameFrames;
	switch (setting) {
	case DcFramePacing::Off:
		refreshes = 1;
		break;
	case DcFramePacing::Steady30:
		refreshes = 2;
		break;
	case DcFramePacing::Steady20:
		refreshes = 3;
		break;
	case DcFramePacing::Auto: {
		static uint32_t average = 0; // over about a second: one frame costs quite another than the next
		static int counted = 0;
		static uint64_t changedMs = 0;
		uint32_t work = PerfWorkUs();
		// (not measured yet, or afresh: PerfRestartWork)
		if (work == 0) {
			refreshes = 1;
			average = 0;
			counted = 0;
			break;
		}
		// The first frames of a level are slow ones: nothing is decided before some have been seen,
		// and until then the average moves quickly to what the frames cost now.
		const uint32_t weight = counted < 60 ? 3 : 31;
		// (one long wait, as when a player joins, says little about the frames after it)
		if (average != 0)
			work = std::min(work, average + average / 8);
		average = average == 0 ? work : (average * weight + work) / (weight + 1);
		if (counted < 60) {
			counted++;
			break;
		}
		const int before = refreshes;
		// (the gaps between the numbers keep it from going back and forth)
		if (refreshes == 1 && average > 29000)
			refreshes = 2;
		else if (refreshes == 2 && average > 43000)
			refreshes = 3;
		else if (refreshes == 3 && average < 41500)
			refreshes = 2;
		else if (refreshes == 2 && average < 27500)
			refreshes = 1;
		if (refreshes == before)
			break;
		// A change of step is seen too: each is kept for some seconds, unless the frames have
		// become so quick that holding them any longer would be the greater loss.
		const uint64_t now = timer_ms_gettime64();
		if (now - changedMs < 4000 && average > (before == 3 ? 39500 : 25500)) {
			refreshes = before;
			break;
		}
		changedMs = now;
		printf("PACING %d -> %d refreshes a frame, work %u us\n", before, refreshes, static_cast<unsigned>(average));
		break;
	}
	}
	return refreshes;
}
} // namespace

void UpdateVmuScreen()
{
	// (also the once-a-frame place for the settings that act at once)
	const DreamcastOptions &settings = GetOptions().Dreamcast;
	MinRefreshesPerFrame = FramePacing(*settings.steady30 ? DcFramePacing::Steady30 : *settings.framePacing);
	SetPictureFit(*settings.pictureHeight, *settings.picturePosition, *settings.pictureWidth, *settings.pictureSide);
	SetFlickerFilter(static_cast<int>(*settings.flickerFilter), TestFilterOnVga);
	SetTextCare(!movie_playing);
	// The Zoom setting here and the engine's own switch (which a key can also flip) are one.
	{
		static bool lastZoom = *settings.zoom;
		Options &options = GetOptions();
		if (*settings.zoom != lastZoom) {
			options.Graphics.zoom.SetValue(*settings.zoom);
			CalcViewportGeometry();
		} else if (*options.Graphics.zoom != *settings.zoom) {
			options.Dreamcast.zoom.SetValue(*options.Graphics.zoom);
		}
		lastZoom = *settings.zoom;
	}
	RunSpeedReport();
	static bool meterSetting = false;
	if (*settings.performanceMeter != meterSetting) {
		meterSetting = *settings.performanceMeter;
		PerfSetShown(meterSetting);
	}
	const uint64_t now = timer_ms_gettime64();
	if (now - LastLcdMs < 250)
		return;
	const bool show = *GetOptions().Dreamcast.vmuScreen && MyPlayer != nullptr && MyPlayer->_pMaxHP > 0 && MyPlayer->plractive;
	if (!show && LcdCleared)
		return;
	const int life = show ? BarColumns(MyPlayer->_pHitPoints, MyPlayer->_pMaxHP) : -1;
	const int mana = show ? BarColumns(MyPlayer->_pMana, MyPlayer->_pMaxMana) : -1;
	if (show && life == ShownLife && mana == ShownMana)
		return;
	maple_device_t *card = maple_enum_type(0, MAPLE_FUNC_LCD);
	if (card == nullptr)
		return;
	uint8_t bitmap[LcdWidth / 8 * LcdHeight];
	std::memset(bitmap, 0, sizeof(bitmap));
	if (show) {
		DrawBar(bitmap, LifeTop, life);
		DrawBar(bitmap, ManaTop, mana);
	}
	LastLcdMs = now;
	// the card sits upside down in the controller; this call takes the picture as the player sees it
	if (vmu_draw_lcd_rotated(card, bitmap) != MAPLE_EOK)
		return; // the bus was busy: try again in a quarter of a second
	ShownLife = life;
	ShownMana = mana;
	LcdCleared = !show;
}

} // namespace dc
} // namespace devilution

#endif
