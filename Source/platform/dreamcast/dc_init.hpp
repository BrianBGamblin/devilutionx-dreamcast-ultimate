/**
 * @file dc_init.hpp
 * @brief Dreamcast-specific initialization API
 */
#pragma once

#include <cstddef>

#ifdef __DREAMCAST__

#include <csetjmp>

namespace devilution {
namespace dc {

/**
 * Initialize Dreamcast subsystems (video, VMU, etc.)
 * Call from main() before game initialization.
 * @return true on success
 */
bool InitDreamcast();

/**
 * Shutdown Dreamcast subsystems.
 * Call before program exit.
 */
void ShutdownDreamcast();

/**
 * Check if VMU (Visual Memory Unit) is available for saves.
 * VMU is the Dreamcast's memory card, accessed via /vmu/[port][unit]/
 *
 * @return true if a VMU was detected
 */
bool IsVmuAvailable();

/**
 * Get the VMU filesystem path (e.g., "/vmu/a1/")
 * Only valid if IsVmuAvailable() returns true.
 *
 * @return Path string to VMU root
 */
const char *GetVmuPath();

/** A memory card in a controller: port 0 to 3 (A to D), slot 1 or 2. */
struct VmuCard {
	int port;
	int unit;
};
/** The memory cards plugged in now, in the order of the ports. Returns how many (at most `max`). */
int ListVmuCards(VmuCard *cards, int max);
/** The card the saves and settings are on (IsVmuAvailable() false: none). */
VmuCard CurrentVmuCard();
/**
 * Saves and settings go to this card from now on. False, and nothing changes, if no card is
 * there. The caller drops what the save store holds of the old card (SaveStoreCardChanged).
 */
bool UseVmuCard(VmuCard card);
/** Blocks free on the card in use (0 without one). */
int VmuFreeBlocks();
/** Blocks free on a card (0 if it is not there). */
int VmuFreeBlocksOf(VmuCard card);
/** Name of the settings file on a card: the card that holds it is the one the game uses. */
constexpr const char *VmuSettingsFile = "dvx_cfg.he";

/**
 * Fallbacks chosen by holding a button on controller A while the game starts, for finding out
 * on a real console which of the hardware tricks misbehaves:
 *   X  no heap in video memory (everything in main RAM; the deepest levels will not fit)
 *   Y  no page flipping (frames are written straight to the visible buffer, as on 10/05)
 */
extern bool DisableVramHeap;
extern bool DisablePageFlip;
/**
 * The video chip (PowerVR) shows the picture instead of the processor writing it to the
 * screen (dc_video.h, StartVideoChip). From the Video Chip setting; decided once, at start-up,
 * because the chip takes video memory for itself and the heap there has to move.
 */
extern bool UseVideoChip;
/** Test scripts: as if the Video Chip setting were on. */
extern bool TestVideoChipOn;
/**
 * Hold B at start-up for a hardware report on screen (press A to go on). It also appears by
 * itself, for six seconds, when the video-memory test fails and the heap there is turned off.
 */
extern bool ShowHardwareReport;
/** The report was on screen during this start-up (so the setting need not show it again). */
extern bool StartupReportShown;
/** L+R+Start held at start-up: put the Dreamcast settings back to their defaults (dc_extras.hpp). */
extern bool SafeDefaultsRequested;
/** Test scripts: turn the Hand Pointer setting on for this run. */
extern bool TestHandPointerOn;
/** Test scripts: turn the Steady 30 FPS setting on for this run. */
extern bool TestSteady30On;
/** Test scripts: Frame Pacing off, so a benchmark measures what the console can do. */
extern bool TestPacingOff;
/** Test scripts: turn the Zoom setting on; apply the flicker filter on a VGA display too. */
extern bool TestZoomOn;
extern bool TestFilterOnVga;
/** The game's own thread, as a kthread_t pointer (the speed report samples it). */
extern void *GameThread;

/** The loader thread says so while it loads a level (the game's own thread only waits then). */
void SetLoaderThread(bool running);
/** Whether the caller is the thread that runs the game now: its own, or the loader while it loads. */
bool OnGameThread();
/** Whether the caller is the loader thread, loading a level. */
bool OnLoaderThread();

/**
 * The loader thread's way out when a large file finds no room even after everything that can
 * be loaded again was let go (memory in pieces): the load is given up and the game goes back to
 * the menu instead of stopping. ShowProgress marks the point (setjmp on LoaderExitPoint, then
 * ArmLoaderExit(true)); LeaveLoad jumps back to it and returns only when that is not possible
 * (another thread, no load running). The skipped code holds no lock: only large file loads
 * leave this way, between opening the file and reading it.
 */
jmp_buf &LoaderExitPoint();
void ArmLoaderExit(bool armed);
void LeaveLoad();
/** Whether the last load was given up (until the next load starts). */
bool LoadGaveUp();
/** Set when an allocation failed for good: the error screen then says so. */
extern bool OutOfMemoryNoted;
/** The size of that allocation in bytes: the error screen shows it (a size far beyond the console's memory was read from damaged data). */
extern size_t FailedRequestBytes;
/**
 * Test scripts: CLX files come off the disc damaged. 1: at the first read of each (the second
 * read cures it), 2: the title art at every read (it is left out). Defined in engine/load_clx.cpp.
 */
extern int TestDamageClx;
/** Reads of a CLX file that gave damaged data, and files given up after the last attempt. */
extern unsigned DamagedClxReads;
extern unsigned DamagedClxGivenUp;
/** Test scripts: the next large file of a level load asks for more than the console has. */
extern bool TestFileLoadTooLarge;

/** Main RAM not in use, in bytes (what the performance meter shows as spare). */
size_t MainMemorySpare();

/** Deepest the game thread's stack has been so far, in bytes (0 if unknown). */
size_t GameStackPeak();

/**
 * Run the game's main function on its own thread with a larger stack and wait for it.
 * KOS fixes the main thread's stack at 64 KB.
 *
 * @return The value returned by fn
 */
int RunWithGameStack(int (*fn)(int, char **), int argc, char **argv);

} // namespace dc
} // namespace devilution

#endif // __DREAMCAST__
