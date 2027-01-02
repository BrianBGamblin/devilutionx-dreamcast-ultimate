#ifdef __DREAMCAST__

#include "dc_input_script.hpp"
// the serial port's own recovery (dc_init.cpp), reported at m
extern "C" unsigned DcSerialResets;
// the end of the program, where KOS's heap starts (`m 2`'s heap map)
extern "C" unsigned long end;
extern "C" uint16_t DcSerialBefore[6];
namespace devilution {
// (scrollrt.cpp: the tiles with anything on them found once a frame)
extern bool DcBusyMapWanted;
} // namespace devilution

#include "dc_aica_voices.hpp"
#include "dc_diag.hpp"
#include "dc_extras.hpp"
#include "controls/local_coop.hpp"
#include "dc_init.hpp"
#include "dc_perf.hpp"
#include "dc_video.h"
#include "dc_save_store.hpp"
#include "dc_stream_buffer.hpp"
#include "dc_vram_heap.hpp"
#include "engine/dx.h"
#include "engine/render/dun_render.hpp"
#include "utils/language.h"

namespace devilution {
// effects.h (which this directory's include path cannot take in whole)
void DcBackgroundSoundStats(unsigned *loads, unsigned *late, unsigned *stackPeak);
unsigned DcAlwaysLoadedMissing();
void DcMenuSoundRecords(const void **move, const void **select);
} // namespace devilution

#include <algorithm>
#include <assert.h>
#include <exception>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <unistd.h>
#include <vector>

#include <SDL.h>
#include <arch/irq.h>
#include <arch/timer.h>
#include <kos/mutex.h>
#include <kos/fs.h>
#include <kos/thread.h>
#include <sys/reent.h>
#include <dc/maple.h>
#include <dc/maple/controller.h>

extern "C" {
// the end of the program's code (linker)
extern char _etext;
// kos_fs_iso9660.c
const void *dc_iso_lock(int which);
void dc_cdlog_start(void);
void dc_cdlog_dump(void);
// dc_memtrack.c
void dc_memtrack_dump(void);
extern int dc_sim_slow_drive;
extern int dc_cdlog_live;
extern unsigned dc_path_hits, dc_path_misses;
extern int dc_index_verify;
extern unsigned dc_index_wrong;
unsigned dc_index_entries(void);
extern unsigned dc_sim_seeks;
unsigned int SDL_DC_AudioLateBuffers(unsigned int *worst_gap_ms);
// dc_aligncheck.c
void dc_aligncheck_dump(void);
}

namespace devilution {
// storm_svid.cpp
extern int dc_sim_slow_video_ms;
extern bool DcReencodeCheck; // levels/reencode_dun_cels.cpp
extern bool DcPreloadRegardless; // player.cpp
namespace dc {

namespace {

constexpr Uint32 TapMs = 120;

struct ScriptEntry {
	Uint32 ms;
	char type;
	int code;
	Uint32 hold;
	bool pressed;
	bool done;
};

std::vector<ScriptEntry> Script;
bool Loaded = false;
Uint32 StartTicks = 0;
volatile uint64_t LastPollMs = 0;
bool TestHeapProbe = false;
// what the frame shows, stamped on it for screenshots (TestMarks): the spot the hero was last
// placed at (script `i -2..`), and the chip parts given by the last `X`
int MarkSpot = 0;
int MarkParts = 0;
uint32_t TestSeed = 0;
char TestLinkHostBuf[64] = "";
char TestRelayBuf[64] = "";
// `f` command in progress: frame count and time at its start, and when it ends (0 = none)
uint32_t FpsStartFrames = 0;
uint64_t FpsStartMs = 0;
uint64_t FpsEndMs = 0;

// Prints every thread (with its program counter) and the heap whenever the main loop has not
// polled events for a while. The input script cannot report a hang: it runs from that loop.
void *WatchdogThread(void *)
{
	constexpr uint64_t QuietMs = 10000;
	for (;;) {
		thd_sleep(5000);
		const uint64_t now = timer_ms_gettime64();
		if (now - LastPollMs < QuietMs)
			continue;
		const struct mallinfo mi = mallinfo();
		std::printf("WATCHDOG main loop quiet for %u ms; heap arena=%d used=%d free=%d\n",
		    static_cast<unsigned>(now - LastPollMs), mi.arena, mi.uordblks, mi.fordblks);
		thd_pslist(std::printf);
	}
	return nullptr;
}

// On a console: when the game has not come round its main loop for a minute and a half (the
// longest load is a third of that), every thread and where it stands goes on the screen, and
// the console stays that way. Runs ahead of everything, so a thread that spins cannot keep it
// from waking; it sleeps otherwise.
int ShowThreadLine(kthread_t *thread, void *)
{
	static const char *const States[] = { "zombie", "RUNNING", "ready", "waiting", "finished" };
	const unsigned state = static_cast<unsigned>(thread->state);
	ScreenReportLine("%-10.10s %-8s pc %08lx pr %08lx", thread->label, state < 5 ? States[state] : "?",
	    static_cast<unsigned long>(thread->context.pc), static_cast<unsigned long>(thread->context.pr));
	return 0;
}

// Stalls in play, for the FPS line (a console has no log to show them): the game away from its
// loop for over a second, and where its thread stood a second in: its place, where that was
// called from, and the code addresses found further up its stack (tools/addr.py names them).
constexpr uint64_t StallShownMs = 1000;
constexpr int StallPlaces = 6;
kthread_t *volatile StallGameThread = nullptr;
volatile bool StallTaken = false;
uint32_t StallAt[StallPlaces];
uint32_t LastStallMs = 0;
uint32_t LastStallTicks = 0;
uint32_t LastStallAt[StallPlaces];
/**
 * What the game's thread was waiting for, in words (a phone's picture of a television does not
 * keep six small numbers readable: Brian's of disc 15 kept one): the kind of wait as KallistiOS
 * names it, what it waits on (NameWaitObject, a thread's label, or its address), and who holds
 * it when it is a lock.
 */
char StallWait[48];
char LastStallWait[48];
struct WaitName {
	const void *obj;
	const char *name;
};
WaitName WaitNames[24];
int NumWaitNames = 0;

const char *WaitObjectName(const void *obj)
{
	for (int i = 0; i < NumWaitNames; i++) {
		if (WaitNames[i].obj == obj)
			return WaitNames[i].name;
	}
	return nullptr;
}
/** When the game was last seen out of play (a menu, a level loading): a stall within 5 seconds of it is that load's end (a new level's music and first picture), not shown. */
volatile uint64_t LastOutOfPlayMs = 0;
constexpr uint64_t AfterLoadMs = 5000;

/** Call with interrupts off. */
void TakeStallPlace(const kthread_t *thread)
{
	// the wait, in words
	const char *kind = thread->wait_msg != nullptr ? thread->wait_msg : (thread->state == STATE_READY || thread->state == STATE_RUNNING ? "busy" : "?");
	const void *obj = thread->wait_obj;
	char what[24] = "";
	if (const char *name = WaitObjectName(obj)) {
		std::snprintf(what, sizeof(what), "%s", name);
	} else if (obj != nullptr && std::strcmp(kind, "thd_join") == 0) {
		std::snprintf(what, sizeof(what), "%s", static_cast<const kthread_t *>(obj)->label);
	} else if (obj != nullptr && obj != reinterpret_cast<const void *>(0xffffffff)) {
		std::snprintf(what, sizeof(what), "%06lx", static_cast<unsigned long>(reinterpret_cast<uintptr_t>(obj) & 0xffffff));
	}
	char holder[20] = "";
	if (obj != nullptr && std::strncmp(kind, "mutex_lock", 10) == 0) {
		const kthread_t *by = static_cast<const mutex_t *>(obj)->holder;
		if (by != nullptr)
			std::snprintf(holder, sizeof(holder), " held by %s", by->label);
	}
	std::snprintf(StallWait, sizeof(StallWait), "%s %s%s", kind, what, holder);
	// where: its place, then the code addresses up its stack (a thread switched out waiting
	// has the same place and return address: one of them)
	StallAt[0] = thread->context.pc;
	int depth = 1;
	if (thread->context.pr != thread->context.pc)
		StallAt[depth++] = thread->context.pr;
	const uintptr_t sp = static_cast<uintptr_t>(thread->context.r[15]) & ~3U;
	uintptr_t top = sp + 2048;
	if (thread->stack != nullptr && reinterpret_cast<uintptr_t>(thread->stack) + thread->stack_size < top)
		top = reinterpret_cast<uintptr_t>(thread->stack) + thread->stack_size;
	if (sp >= 0x8c000000U && top <= 0x8d000000U) {
		for (uintptr_t p = sp; p < top && depth < StallPlaces; p += 4) {
			const uint32_t v = *reinterpret_cast<const uint32_t *>(p);
			if (v >= 0x8c010000U && v < reinterpret_cast<uintptr_t>(&_etext) && (v & 1) == 0 && v != StallAt[depth - 1])
				StallAt[depth++] = v;
		}
	}
	for (; depth < StallPlaces; depth++)
		StallAt[depth] = 0;
}

void *ConsoleWatchdogThread(void *)
{
	constexpr uint64_t QuietMs = 90000;
	for (;;) {
		thd_sleep(250);
		const uint64_t last = LastPollMs;
		const uint64_t now = timer_ms_gettime64();
		if (!TestInPlay())
			LastOutOfPlayMs = now;
		if (last != 0 && now - last >= StallShownMs && !StallTaken && StallGameThread != nullptr && last >= LastOutOfPlayMs + AfterLoadMs) {
			const int irq = irq_disable();
			TakeStallPlace(StallGameThread);
			irq_restore(irq);
			StallTaken = true;
		}
		if (last == 0 || now - last < QuietMs)
			continue;
		const int irq = irq_disable();
		const struct mallinfo mi = mallinfo();
		ScreenReportBegin();
		ScreenReportLine("Diablo for Dreamcast stopped (no progress)");
		ScreenReportLine("heap %d KB used, %d KB free", mi.uordblks / 1024, mi.fordblks / 1024);
		thd_each(ShowThreadLine, nullptr);
		ScreenReportLine("Please photograph this screen.");
		for (;;) {
		}
		irq_restore(irq);
	}
	return nullptr;
}

void StartConsoleWatchdog()
{
	NameWaitObject(dc_iso_lock(0), "disc cache");
	NameWaitObject(dc_iso_lock(1), "disc files");
	NameWaitObject(dc_iso_lock(2), "disc names");
	NameWaitObject(reinterpret_cast<const void *>(0xffffffff), "sleep");
	LastPollMs = timer_ms_gettime64();
	kthread_attr_t attr {};
	attr.stack_size = 16 * 1024;
	attr.prio = PRIO_DEFAULT - 8;
	attr.label = "watchscrn";
	attr.create_detached = true;
	thd_create_ex(&attr, ConsoleWatchdogThread, nullptr);
}

// Sampling profiler: every 10 ms, records where each thread is - program counter, return address,
// run state and the first few code addresses on its stack (the callers; for a blocked thread they
// say what it is waiting for). Identical samples are counted on the console so the report stays
// short; tools/profile.py names the addresses.
constexpr size_t ProfStackDepth = 6;

struct ProfSample {
	uint32_t pc;
	uint32_t pr;
	uint32_t stack[ProfStackDepth];
	uint32_t count;
	uint8_t tid;
	uint8_t state;
};

constexpr size_t ProfMaxSamples = 1500;
ProfSample *ProfBuf = nullptr;
size_t ProfCount = 0;
uint32_t ProfTicks = 0;
uint32_t ProfDropped = 0;
uint32_t ProfDurationMs = 0;
kthread_t *ProfSelf = nullptr;

int ProfVisit(kthread_t *thd, void *)
{
	// Skip ourselves, the main thread (parked joining the game thread), the idle thread, the reaper.
	if (thd == ProfSelf || thd->tid <= 3)
		return 0;
	ProfSample s {};
	s.pc = thd->context.pc;
	s.pr = thd->context.pr;
	s.tid = static_cast<uint8_t>(thd->tid);
	s.state = static_cast<uint8_t>(thd->state);
	const uintptr_t sp = thd->context.r[15] & ~3U;
	const uintptr_t top = thd->stack != nullptr ? reinterpret_cast<uintptr_t>(thd->stack) + thd->stack_size : sp;
	size_t depth = 0;
	for (uintptr_t p = sp; p < top && p < sp + 1024 && depth < ProfStackDepth; p += 4) {
		const uint32_t v = *reinterpret_cast<const uint32_t *>(p);
		if (v >= 0x8c010000 && v < 0x8c300000 && (v & 1) == 0)
			s.stack[depth++] = v;
	}
	for (size_t i = 0; i < ProfCount; i++) {
		ProfSample &o = ProfBuf[i];
		if (o.pc == s.pc && o.pr == s.pr && o.tid == s.tid && o.state == s.state
		    && std::memcmp(o.stack, s.stack, sizeof(s.stack)) == 0) {
			o.count++;
			return 0;
		}
	}
	if (ProfCount < ProfMaxSamples) {
		s.count = 1;
		ProfBuf[ProfCount++] = s;
	} else {
		ProfDropped++;
	}
	return 0;
}

void *ProfilerThread(void *)
{
	ProfSelf = thd_get_current();
	const uint64_t end = timer_ms_gettime64() + ProfDurationMs;
	while (timer_ms_gettime64() < end) {
		thd_each(ProfVisit, nullptr);
		ProfTicks++;
		// (7 to 13 ms apart, not a fixed 10: a fixed step keeps landing on the same few places of
		// a 16.7 ms frame, so the samples showed some parts of the frame and never others)
		thd_sleep(7 + static_cast<int>((ProfTicks * 2654435761U) >> 29) % 7);
	}
	std::printf("PROF begin ticks=%u unique=%u dropped=%u\n", static_cast<unsigned>(ProfTicks),
	    static_cast<unsigned>(ProfCount), static_cast<unsigned>(ProfDropped));
	for (size_t i = 0; i < ProfCount; i++) {
		const ProfSample &s = ProfBuf[i];
		std::printf("P %u %u %u %08lx %08lx", s.tid, s.state, static_cast<unsigned>(s.count),
		    static_cast<unsigned long>(s.pc), static_cast<unsigned long>(s.pr));
		for (const uint32_t v : s.stack)
			std::printf(" %08lx", static_cast<unsigned long>(v));
		std::printf("\n");
	}
	std::printf("PROF end\n");
	std::free(ProfBuf);
	ProfBuf = nullptr;
	return nullptr;
}

void StartProfiler(uint32_t durationMs)
{
	if (ProfBuf != nullptr)
		return;
	ProfBuf = static_cast<ProfSample *>(std::malloc(ProfMaxSamples * sizeof(ProfSample)));
	if (ProfBuf == nullptr)
		return;
	ProfCount = 0;
	ProfTicks = 0;
	ProfDropped = 0;
	ProfDurationMs = durationMs;
	kthread_attr_t attr {};
	attr.stack_size = 16 * 1024;
	attr.prio = PRIO_DEFAULT;
	attr.label = "profiler";
	attr.create_detached = true;
	thd_create_ex(&attr, ProfilerThread, nullptr);
}

void Push(const ScriptEntry &entry, bool down)
{
	SDL_Event e {};
	switch (entry.type) {
	case 'k':
		e.type = down ? SDL_KEYDOWN : SDL_KEYUP;
		e.key.state = down ? SDL_PRESSED : SDL_RELEASED;
		e.key.keysym.sym = static_cast<SDLKey>(entry.code);
		break;
	case 'j':
		e.type = down ? SDL_JOYBUTTONDOWN : SDL_JOYBUTTONUP;
		e.jbutton.which = 0;
		e.jbutton.button = static_cast<Uint8>(entry.code);
		e.jbutton.state = down ? SDL_PRESSED : SDL_RELEASED;
		break;
	case 'h':
		e.type = SDL_JOYHATMOTION;
		e.jhat.which = 0;
		e.jhat.hat = 0;
		e.jhat.value = down ? static_cast<Uint8>(entry.code) : SDL_HAT_CENTERED;
		break;
	case 'c':
	case 'r': {
		// left (c) or right (r) click at (code, hold): the second number is y here, not a hold time
		const auto x = static_cast<Uint16>(entry.code);
		const auto y = static_cast<Uint16>(entry.hold);
		if (down) {
			SDL_Event move {};
			move.type = SDL_MOUSEMOTION;
			move.motion.x = x;
			move.motion.y = y;
			SDL_PushEvent(&move);
		}
		e.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
		e.button.button = entry.type == 'c' ? SDL_BUTTON_LEFT : SDL_BUTTON_RIGHT;
		e.button.state = down ? SDL_PRESSED : SDL_RELEASED;
		e.button.x = x;
		e.button.y = y;
		break;
	}
	case 'w':
		// one turn of the wheel, up (1) or down (-1): a button pressed and let go, as SDL 1 has it
		e.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
		e.button.button = entry.code > 0 ? SDL_BUTTON_WHEELUP : SDL_BUTTON_WHEELDOWN;
		e.button.state = down ? SDL_PRESSED : SDL_RELEASED;
		break;
	case 'd':
		// the mouse moves by (code, hold - 1000): what a real mouse reports, how far and not where to
		if (!down)
			return;
		e.type = SDL_MOUSEMOTION;
		e.motion.xrel = static_cast<Sint16>(entry.code);
		e.motion.yrel = static_cast<Sint16>(static_cast<int>(entry.hold) - 1000);
		break;
	default:
		return;
	}
	SDL_PushEvent(&e);
}

void Load()
{
	Loaded = true;
	FILE *f = std::fopen("/cd/input.txt", "r");
	if (f == nullptr)
		return;
	char line[96];
	while (std::fgets(line, sizeof(line), f) != nullptr) {
		unsigned ms;
		unsigned hold = TapMs;
		char type;
		int code;
		// "0 p <ms>", "0 a 1" and "0 s <seed>" already ran at startup (StartHangWatchdog).
		if (std::sscanf(line, "%u %c %i %u", &ms, &type, &code, &hold) >= 3 && !(ms == 0 && (type == 'p' || type == 'a' || type == 's' || type == 'y' || type == 'n')))
			Script.push_back({ ms, type, code, hold, false, false });
	}
	std::fclose(f);
	StartTicks = SDL_GetTicks();
	std::printf("INPUT script: %u entries\n", static_cast<unsigned>(Script.size()));
	PerfTimePartsForScript();
	SetChipTestRun();
}

} // namespace

void TestNextSpot()
{
	MarkSpot++;
}

bool TestMarks(int &spot, int &parts)
{
	if (Script.empty() || MarkSpot == 0)
		return false;
	spot = MarkSpot;
	parts = MarkParts;
	return true;
}

bool LastStall(uint32_t &ms, uint32_t &agoMs, const uint32_t *&at, const char *&wait)
{
	if (LastStallMs == 0)
		return false;
	agoMs = SDL_GetTicks() - LastStallTicks;
	if (agoMs > 60000)
		return false;
	ms = LastStallMs;
	at = LastStallAt;
	wait = LastStallWait;
	return true;
}

void NameWaitObject(const void *obj, const char *name)
{
	for (int i = 0; i < NumWaitNames; i++) {
		if (WaitNames[i].obj == obj) {
			WaitNames[i].name = name;
			return;
		}
	}
	if (NumWaitNames < static_cast<int>(sizeof(WaitNames) / sizeof(WaitNames[0])))
		WaitNames[NumWaitNames++] = { obj, name };
}

uint32_t TestGameSeed()
{
	return TestSeed;
}

const char *TestLinkHost()
{
	return TestLinkHostBuf;
}

const char *TestRelay()
{
	return TestRelayBuf;
}

namespace {
bool ScriptOnDisc = false;
} // namespace

bool TestScriptOnDisc()
{
	return ScriptOnDisc;
}

extern "C" int dc_test_script_on_disc(void)
{
	return ScriptOnDisc ? 1 : 0;
}

bool TestPadState(int pad, uint32_t &buttons, int &stickX, int &stickY, bool &leftTrigger, bool &rightTrigger)
{
	// `Q` and `U` are `P` and `T` for the second controller, `W` and `V` for the third, `O` and `o` for the fourth.
	const char buttonsType = pad == 0 ? 'P' : (pad == 1 ? 'Q' : (pad == 2 ? 'W' : (pad == 3 ? 'O' : '\0')));
	const char analogType = pad == 0 ? 'T' : (pad == 1 ? 'U' : (pad == 2 ? 'V' : (pad == 3 ? 'o' : '\0')));
	bool any = false;
	for (const ScriptEntry &entry : Script) {
		if (buttonsType == '\0' || (entry.type != buttonsType && entry.type != analogType))
			continue;
		any = true;
		if (!entry.pressed || entry.done)
			continue;
		if (entry.type == buttonsType) {
			buttons |= static_cast<uint32_t>(entry.code);
		} else {
			switch (entry.code) {
			case 0: leftTrigger = true; break;
			case 1: rightTrigger = true; break;
			case 2: stickX = 127; break;
			case 3: stickX = -128; break;
			case 4: stickY = 127; break;
			case 5: stickY = -128; break;
			default: break;
			}
		}
	}
	return any;
}

void StartHangWatchdog()
{
	StartConsoleWatchdog();
	FILE *f = std::fopen("/cd/input.txt", "r");
	if (f == nullptr)
		return;
	// Time-0 profiler and disc-log entries start here, before the game initialises: the rest
	// of the script only begins at the first event poll, which is after boot.
	// Scripts are timed from the main menu, so the intro videos are skipped unless the script
	// asks for them with "0 y 1".
	TestSetShowIntro(false);
	TestPacingOff = true;
	ScriptOnDisc = true;
	dc_index_verify = 1;
	char line[96];
	while (std::fgets(line, sizeof(line), f) != nullptr) {
		unsigned ms;
		char type;
		int code;
		if (std::sscanf(line, "%u %c", &ms, &type) == 2 && ms == 0 && (type == 'J' || type == 'Y')) {
			// "0 J 192.168.1.23" or "0 J TEST": the address "Join by address" starts from, or the
			// online game code, so a run joins by pad; "0 Y 192.168.1.23:6113": the online relay
			char *text = type == 'J' ? TestLinkHostBuf : TestRelayBuf;
			std::sscanf(line, "%u %c %63s", &ms, &type, text);
			std::printf("LINK %s %s\n", type == 'J' ? "join address" : "relay", text);
			continue;
		}
		if (std::sscanf(line, "%u %c %i", &ms, &type, &code) != 3 || ms != 0)
			continue;
		if (type == 'y')
			TestSetShowIntro(code != 0);
		if (type == 'n') {
			// the hold-a-button fallbacks of dc_init.hpp: 1 = no video-memory heap, 2 = no page flipping
			DisableVramHeap = (code & 1) != 0;
			DisablePageFlip = (code & 2) != 0;
			ShowHardwareReport = (code & 4) != 0;
			TestHandPointerOn = (code & 8) != 0;
			TestSteady30On = (code & 16) != 0;
			TestPacingOff = (code & 4096) == 0; // 4096: Frame Pacing as the settings have it (Auto)
			dc_sim_slow_drive = (code & 32) != 0 ? 1 : 0;
			dc_sim_slow_video_ms = (code & 64) != 0 ? 90 : 0;
			TestZoomOn = (code & 128) != 0;
			TestFilterOnVga = (code & 256) != 0;
			TestFailVideoMemoryStep = (code & 512) != 0 ? 4 : 0;
			// loading-time runs: use the disc's index as a console does, without checking it
			if ((code & 1024) != 0)
				dc_index_verify = 0;
			TestNoVideoReadAhead = (code & 2048) != 0;
			TestVideoChipOn = (code & 8192) != 0;
			PaceSetPlainClock((code & 33554432) != 0);
			// 16384: the chip shows the frame but the processor still draws the floor (step 1)
			SetChipFloorWanted((code & 16384) == 0);
			// 131072: the chip draws the floor but the processor still draws the walls
			SetChipWallsWanted((code & 131072) == 0);
			TestHeapProbe = (code & 32768) != 0;
			// 65536: tile sets re-encoded both ways and compared (TILESET lines)
			DcReencodeCheck = (code & 65536) != 0;
			// 262144: every hero's used animations load with the level whatever room there is
			// (as before; runs the deepest levels out of memory, to test what happens then)
			DcPreloadRegardless = (code & 262144) != 0;
			// 524288: every decoded video frame folded into a checksum (VIDEO line), to compare decoders
			VideoChecksumWanted = (code & 524288) != 0;
			// 1048576: every sound effect mixed by the processor, none on the sound chip's own voices (as before)
			ChipVoicesDisabled = (code & 1048576) != 0;
			// 2097152: the game in Spanish (the language a player reported with)
			if ((code & 2097152) != 0)
				forceLocale = "es";
			// 4194304: every CLX file comes off the disc damaged the first time (the second read
			// cures it); 8388608: the title art is damaged at every read (it is left out)
			TestDamageClx = (code & 4194304) != 0 ? 1 : (code & 8388608) != 0 ? 2 : 0;
			std::printf("SAFE MODE from script: vram heap %s, page flip %s\n", DisableVramHeap ? "off" : "on", DisablePageFlip ? "off" : "on");
		}
		if (type == 'p') {
			std::printf("PROF start at boot for %d ms\n", code);
			StartProfiler(static_cast<uint32_t>(code));
		} else if (type == 'a' && code == 2) {
			// every file open printed as it happens: the input of tools/disc_order.py
			dc_cdlog_live = 1;
		} else if (type == 'a' && code != 0) {
			std::printf("CDLOG start at boot\n");
			dc_cdlog_start();
		} else if (type == 's') {
			std::printf("SEED fixed game seed %d\n", code);
			TestSeed = static_cast<uint32_t>(code);
		}
	}
	std::fclose(f);
	LastPollMs = timer_ms_gettime64();
	kthread_attr_t attr {};
	attr.stack_size = 16 * 1024;
	attr.prio = PRIO_DEFAULT;
	attr.label = "watchdog";
	attr.create_detached = true;
	thd_create_ex(&attr, WatchdogThread, nullptr);
}

void PumpInputScript()
{
	// once per event poll, i.e. at least once a frame, with or without a script
	UpdateVmuScreen();
	{
		// how long the game was away from its main loop (a load): the wait a player sits through
		const uint64_t nowMs = timer_ms_gettime64();
		StallGameThread = thd_get_current();
		if (!TestInPlay())
			LastOutOfPlayMs = nowMs;
		if (StallTaken) {
			if (TestInPlay() && LastPollMs >= LastOutOfPlayMs + AfterLoadMs) {
				LastStallMs = static_cast<uint32_t>(nowMs - LastPollMs);
				LastStallTicks = SDL_GetTicks();
				std::memcpy(LastStallAt, StallAt, sizeof(LastStallAt));
				std::memcpy(LastStallWait, StallWait, sizeof(LastStallWait));
				std::printf("STALLWAIT %s\n", StallWait);
				std::printf("STALLAT %u ms: %08lx %08lx %08lx %08lx %08lx %08lx\n", static_cast<unsigned>(LastStallMs), static_cast<unsigned long>(StallAt[0]),
				    static_cast<unsigned long>(StallAt[1]), static_cast<unsigned long>(StallAt[2]), static_cast<unsigned long>(StallAt[3]),
				    static_cast<unsigned long>(StallAt[4]), static_cast<unsigned long>(StallAt[5]));
			}
			StallTaken = false;
		}
		if (!Script.empty() && LastPollMs != 0 && nowMs - LastPollMs > 1500)
			std::printf("STALL %u ms, back at t=%u\n", static_cast<unsigned>(nowMs - LastPollMs), static_cast<unsigned>(SDL_GetTicks() - StartTicks));
		// and the short ones in play: a frame that waited for the drive
		else if (!Script.empty() && LastPollMs != 0 && nowMs - LastPollMs > 110)
			std::printf("HITCH %u ms at t=%u\n", static_cast<unsigned>(nowMs - LastPollMs), static_cast<unsigned>(SDL_GetTicks() - StartTicks));
	}
	LastPollMs = timer_ms_gettime64();
	if (!Loaded)
		Load();
	if (!Script.empty()) {
		// every break in the sound as it happens, so a run shows where they fall
		static unsigned lateSeen = 0;
		static unsigned drySeen = 0;
		const unsigned late = SDL_DC_AudioLateBuffers(nullptr);
		const unsigned dry = StreamBufferWaits();
		if (late != lateSeen || dry != drySeen) {
			std::printf("SOUNDBREAK at t=%u: late buffers +%u, read-ahead dry +%u\n", static_cast<unsigned>(SDL_GetTicks() - StartTicks), late - lateSeen, dry - drySeen);
			lateSeen = late;
			drySeen = dry;
		}
	}
	if (Script.empty())
		return;
	const Uint32 now = SDL_GetTicks() - StartTicks;
	if (FpsEndMs != 0 && LastPollMs >= FpsEndMs) {
		const uint32_t frames = FramesPresented - FpsStartFrames;
		const auto ms = static_cast<uint32_t>(LastPollMs - FpsStartMs);
		std::printf("FPS t=%u %u frames in %u ms = %u.%02u fps\n", static_cast<unsigned>(now), static_cast<unsigned>(frames),
		    static_cast<unsigned>(ms), static_cast<unsigned>(frames * 1000 / ms), static_cast<unsigned>(frames * 100000ULL / ms % 100));
		FpsEndMs = 0;
	}
	for (ScriptEntry &entry : Script) {
		if (entry.done || now < entry.ms)
			continue;
		if (entry.type == 'm') {
			if (TestHeapProbe) {
				// Is anything writing into the video-memory heap? A large block of it holds a pattern.
				static uint32_t *probe = nullptr;
				static size_t words = 0;
				if (probe == nullptr) {
					const VramHeapStats stats = GetVramHeapStats();
					words = (stats.largestFree - 65536) / 4;
					probe = static_cast<uint32_t *>(VramAlloc(words * 4));
					for (size_t i = 0; probe != nullptr && i < words; i++)
						probe[i] = static_cast<uint32_t>(i) * 2654435761U;
					std::printf("PROBE set at %p, %u KB\n", static_cast<void *>(probe), static_cast<unsigned>(words * 4 / 1024));
				} else {
					size_t bad = 0, first = 0, last = 0;
					for (size_t i = 0; i < words; i++) {
						if (probe[i] != static_cast<uint32_t>(i) * 2654435761U) {
							if (bad == 0)
								first = i;
							last = i;
							bad++;
						}
					}
					std::printf("PROBE %u words changed, first at %p, last at %p\n", static_cast<unsigned>(bad), static_cast<void *>(probe + first), static_cast<void *>(probe + last));
				}
			}
			{
				unsigned quads = 0;
				unsigned uploads = 0;
				unsigned refused = 0;
				unsigned walls = 0;
				unsigned binRefused = 0;
				ChipFloorStats(&quads, &uploads, &refused);
				ChipWallStats(&walls, &binRefused);
				std::printf("FLOOR by the chip: %u triangles in this frame; since the last line %u tiles made, %u triangles refused; key-colour pixels in the frame %u\n",
				    quads - walls, uploads, refused, CountKeyPixels(GlobalBackBuffer().surface));
				{
					unsigned shown = 0;
					unsigned made = 0;
					unsigned spriteRefused = 0;
					unsigned why[5] {};
					ChipSpriteStats(&shown, &made, &spriteRefused, why);
					std::printf("SPRITES by the chip: %u in this frame; since the last line %u pictures made, %u sprites left to the processor (too large %u, over painted %u, square full %u, no cell %u); %u taken over painted pixels\n", shown, made, spriteRefused, why[0], why[1], why[2], why[3], why[4]);
				}
				std::printf("SOLID pieces on the chip's solid list: %u of the %u in this frame; game's frame drawn in %u of 300 screen squares (check: %u pixels wrongly left out)\n", ChipSolidCount(), quads, ChipFrameSquares(), ChipFrameSkipWrong());
				unsigned slotChanged = 0;
				unsigned textureChanged = 0;
				unsigned ditherFound = 0;
				ChipCheckStats(&slotChanged, &textureChanged, &ditherFound);
				std::printf("CHIPCHECK pieces whose slot changed %u, textures found changed %u, frames that found dithering on %u\n", slotChanged, textureChanged, ditherFound);
				unsigned copied = 0;
				unsigned skipped = 0;
				unsigned unlooked = 0;
				unsigned missed = 0;
				ChipUploadStats(&copied, &skipped, &unlooked, &missed);
				std::printf("FRAME to the chip since the last line: %u pieces copied, %u left out (key colour as before), %u not even looked at (not painted into); MARKMISS pieces so far %u\n", copied, skipped, unlooked, missed);
				std::printf("FRAME pieces not copied because nothing in them changed: %u\n", ChipUnchangedTaken());
				std::printf("WALLS by the chip: %u pieces in this frame, %u of them see-through, %u keyed out of the frame; %u half see-through (two pieces each); painted by the processor: %u dark; since the last line %u pieces refused where the screen square was full\n",
				    walls, ChipWallCounts[3], ChipWallCounts[2], ChipWallCounts[1], ChipWallCounts[0], binRefused);
			}
			const struct mallinfo mi = mallinfo();
			const VramHeapStats vram = GetVramHeapStats();
			std::printf("MEM t=%u arena=%d used=%d free=%d game_stack_peak=%u vram_used=%u vram_free=%u vram_largest=%u\n", static_cast<unsigned>(now), mi.arena, mi.uordblks, mi.fordblks,
			    static_cast<unsigned>(GameStackPeak()), static_cast<unsigned>(vram.used), static_cast<unsigned>(vram.free), static_cast<unsigned>(vram.largestFree));
			std::printf("DISC damaged CLX reads %u, files given up %u\n", DamagedClxReads, DamagedClxGivenUp);
			if (entry.code == 2 || entry.code == 3) {
				// (`m 2`) the largest block one allocation can get (what a big file load needs), found
				// by trying: KOS prints "Out of memory" for each try that does not fit, which the
				// verify scripts count as a failure, so only on request
				size_t lo = 0;
				size_t hi = MainMemorySpare() + 4096;
				while (hi - lo > 4096) {
					const size_t mid = lo + (hi - lo) / 2;
					if (void *p = std::malloc(mid); p != nullptr) {
						std::free(p);
						lo = mid;
					} else {
						hi = mid;
					}
				}
				std::printf("MEMPIECE largest %u KB, spare in all %u KB, heap top %p\n", static_cast<unsigned>(lo / 1024),
				    static_cast<unsigned>(MainMemorySpare() / 1024), sbrk(0));
				{
					const void *menuMove = nullptr;
					const void *menuSelect = nullptr;
					DcMenuSoundRecords(&menuMove, &menuSelect);
					std::printf("MENUSOUNDS records at %p and %p\n", menuMove, menuSelect);
				}
				// The heap's blocks in address order (KOS's malloc is dlmalloc 2.7 on one contiguous
				// heap starting just after the program, at `end` rounded as KOS's sbrk does): every
				// block in use of 16 KB or more, and every one in the top megabyte, which is what
				// keeps the heap from shrinking (what is in use there splits what is free)
				const uintptr_t heapTop = reinterpret_cast<uintptr_t>(sbrk(0));
				uintptr_t chunk = ((reinterpret_cast<uintptr_t>(&::end) / 4) * 4 + 4 + 7) & ~uintptr_t { 7 };
				unsigned listed = 0;
				unsigned smallAtTop = 0;
				unsigned afterFree = 0; // (in-use blocks just above a large free one: what splits the room)
				uintptr_t topBlocks[12] = {};
				while (chunk + 16 <= heapTop && listed < 80) {
					const uint32_t size = *reinterpret_cast<const uint32_t *>(chunk + 4) & ~uint32_t { 7 };
					if (size < 16 || chunk + size > heapTop) {
						std::printf("HEAPMAP walk stopped at %p (size field %08x)\n", reinterpret_cast<void *>(chunk), static_cast<unsigned>(size));
						break;
					}
					const uintptr_t next = chunk + size;
					const bool inUse = next + 8 <= heapTop && (*reinterpret_cast<const uint32_t *>(next + 4) & 1) != 0;
					const bool atTop = chunk + 1024 * 1024 >= heapTop;
					// (who a block is: its first bytes, often a name or a path; for a block that
					// starts with a std::string, the text it holds; code addresses in it name its type)
					const auto describe = [&](const char *what) {
						const uint8_t *data = reinterpret_cast<const uint8_t *>(chunk + 8);
						const auto *words = reinterpret_cast<const uint32_t *>(data);
						char text[33];
						for (int i = 0; i < 32; i++)
							text[i] = data[i] >= 32 && data[i] < 127 ? static_cast<char>(data[i]) : '.';
						text[32] = '\0';
						std::printf("HEAPMAP %p %u %s: %08x %08x %08x %08x %08x %08x %08x %08x \"%s\"\n", reinterpret_cast<void *>(chunk + 8), static_cast<unsigned>(size - 8), what,
						    static_cast<unsigned>(words[0]), static_cast<unsigned>(words[1]), static_cast<unsigned>(words[2]), static_cast<unsigned>(words[3]),
						    static_cast<unsigned>(words[4]), static_cast<unsigned>(words[5]), static_cast<unsigned>(words[6]), static_cast<unsigned>(words[7]), text);
						const uintptr_t heapStart = ((reinterpret_cast<uintptr_t>(&::end) / 4) * 4 + 4 + 7) & ~uintptr_t { 7 };
						if (words[0] >= heapStart && words[0] < heapTop && words[1] > 0 && words[1] < 200) {
							char held[64];
							const auto *chars = reinterpret_cast<const char *>(words[0]);
							const unsigned n = std::min<unsigned>(words[1], sizeof(held) - 1);
							for (unsigned i = 0; i < n; i++)
								held[i] = chars[i] >= 32 && chars[i] < 127 ? chars[i] : '.';
							held[n] = '\0';
							std::printf("HEAPMAP   its first string: \"%s\"\n", held);
						}
					};
					if (inUse && size >= 16 * 1024) {
						if (atTop)
							describe("used at top");
						else
							std::printf("HEAPMAP %p %u used\n", reinterpret_cast<void *>(chunk + 8), static_cast<unsigned>(size - 8));
						listed++;
					} else if (inUse && atTop) {
						topBlocks[smallAtTop % 12] = chunk + 8; // (the highest twelve)
						if (smallAtTop++ < 12) {
							describe("small at top");
							// (a block of up to 2 KB: all of it, 16 words a line, to know it by its pattern)
							if (size - 8 <= 2048) {
								const auto *words = reinterpret_cast<const uint32_t *>(chunk + 8);
								for (unsigned row = 0; row < (size - 8) / 64; row++) {
									std::printf("HEAPMAP   +%03x:", row * 64);
									for (unsigned w = 0; w < 16; w++)
										std::printf(" %08x", static_cast<unsigned>(words[row * 16 + w]));
									std::printf("\n");
								}
							}
						}
					} else if (inUse && afterFree > 0) {
						afterFree--;
						describe("above free room");
					} else if (!inUse && size >= 256 * 1024) {
						std::printf("HEAPMAP %p %u free\n", reinterpret_cast<void *>(chunk + 8), static_cast<unsigned>(size));
						afterFree = 8;
					}
					chunk = next;
				}
				std::printf("HEAPMAP end: %u small blocks in use in the top megabyte\n", smallAtTop);
				// Who holds each of them: every word in the program's data and the heap that is the
				// block's address (the linker map names a place in the data; in the heap, the words
				// around it say what kind of thing the holder is). Only for `m 3`: the search takes
				// seconds, which makes a script's next presses late.
				for (unsigned i = 0; entry.code == 3 && i < smallAtTop && i < 12; i++) {
					unsigned shown = 0;
					for (uintptr_t at = 0x8c010000; at + 4 <= heapTop && shown < 4; at += 4) {
						if (*reinterpret_cast<const uint32_t *>(at) != topBlocks[i] || at == reinterpret_cast<uintptr_t>(&topBlocks[i]))
							continue;
						const auto *w = reinterpret_cast<const uint32_t *>(at);
						std::printf("HEAPMAP   %p is held at %p: %08x %08x %08x [%08x] %08x %08x %08x\n", reinterpret_cast<void *>(topBlocks[i]), reinterpret_cast<void *>(at),
						    static_cast<unsigned>(w[-3]), static_cast<unsigned>(w[-2]), static_cast<unsigned>(w[-1]), static_cast<unsigned>(w[0]), static_cast<unsigned>(w[1]), static_cast<unsigned>(w[2]), static_cast<unsigned>(w[3]));
						shown++;
					}
				}
				// Every open stdio file (SDL opens the game's files through it): its 1 KB buffer is a
				// block in the heap for as long as the file stays open. Its size names it (OPEN lines).
				for (struct _glue *glue = &__sglue; glue != nullptr; glue = glue->_next) {
					for (int i = 0; i < glue->_niobs; i++) {
						const __FILE *fp = &glue->_iobs[i];
						if (fp->_flags == 0 || fp->_file < 3)
							continue;
						std::printf("STDIO open file %d, buffer %p (%d bytes), file of %u bytes\n", fp->_file, static_cast<void *>(fp->_bf._base), fp->_bf._size,
						    static_cast<unsigned>(fs_total(static_cast<file_t>(fp->_file))));
					}
				}
			}
			if (DcSerialResets != 0)
				std::printf("SERIAL port set up again after it stopped taking characters: %u times; the last time smr %x brr %x scr %x fsr %x fcr %x fdr %x\n", DcSerialResets,
				    DcSerialBefore[0], DcSerialBefore[1], DcSerialBefore[2], DcSerialBefore[3], DcSerialBefore[4], DcSerialBefore[5]);
			std::printf("READERS stack peak %u\n", static_cast<unsigned>(StreamReaderStackPeak()));
			std::printf("LITTILES hits=%u misses=%u\n", static_cast<unsigned>(LitTileStats.hits), static_cast<unsigned>(LitTileStats.misses));
			LitTileStats = {};
			std::printf("RUMBLES %u\n", RumblesSent);
			LocalCoopTestDump();
			{
				unsigned worstGapMs = 0;
				const unsigned late = SDL_DC_AudioLateBuffers(&worstGapMs);
				std::printf("AUDIO late_buffers=%u worst_gap_ms=%u seeks=%u stream_waits=%u\n", late, worstGapMs, dc_sim_seeks, StreamBufferWaits());
				{
					unsigned loads = 0;
					unsigned lateLoads = 0;
					unsigned stackPeak = 0;
					DcBackgroundSoundStats(&loads, &lateLoads, &stackPeak);
					std::printf("SFXBG sounds loaded in the background %u, of them too late to play %u, loader stack peak %u, always-loaded missing %u\n", loads, lateLoads, stackPeak, DcAlwaysLoadedMissing());
					unsigned busy = 0;
					unsigned plays = 0;
					unsigned stolen = 0;
					unsigned chipLoaded = 0;
					unsigned chipRefused = 0;
					unsigned usedKb = 0;
					unsigned freeKb = 0;
					ChipVoicesStats(&busy, &plays, &stolen, &chipLoaded, &chipRefused, &usedKb, &freeKb);
					std::printf("VOICES on the sound chip: %u sounding, %u plays and %u voices taken over since the last line; sounds put there %u, refused %u; sound memory %u KB used, %u KB free\n",
					    busy, plays, stolen, chipLoaded, chipRefused, usedKb, freeKb);
				}
				PacePrint();
				std::printf("PERF t=%u logic %u draw %u show %u wait %u frame %u us, text blocks %u\n", static_cast<unsigned>(now), static_cast<unsigned>(PerfShownUs(0)),
				    static_cast<unsigned>(PerfShownUs(1)), static_cast<unsigned>(PerfShownUs(2)), static_cast<unsigned>(PerfShownUs(3)), static_cast<unsigned>(PerfShownUs(4)), static_cast<unsigned>(LastTextBlocks));
				{
					uint32_t parts[static_cast<size_t>(DrawPart::Count)];
					uint32_t frames = 0;
					DrawPartsTaken(parts, &frames);
					std::printf("PARTS us a frame over %u frames: clear %u floor %u cells %u monsters %u players %u items %u missiles %u objects %u view-rest %u (wall paint %u, wall key %u, tile make %u) panel %u blit %u present %u (frame copied to the chip %u)\n", frames,
					    parts[0], parts[1], parts[2], parts[3], parts[4], parts[5], parts[6], parts[7], parts[8], parts[9], parts[10], parts[11], parts[12], parts[13], parts[14], parts[15]);
				}
				std::printf("VIDEO frames drawn %u of %u, %u ms of work in all (decoding %u ms, showing %u ms), sound thread %u ms, late %u ms, checksum %08x\n", VideoFramesDrawn, VideoFramesDecoded, VideoMs,
				    static_cast<unsigned>(VideoDecodeUs / 1000), static_cast<unsigned>(VideoShowUs / 1000), static_cast<unsigned>(VideoSoundUs / 1000),
				    static_cast<unsigned>(VideoLateUs / 1000), static_cast<unsigned>(VideoChecksum));
				std::printf("PATHS known %u, looked up on the disc %u; disc index %u entries, wrong %u\n", dc_path_hits, dc_path_misses, dc_index_entries(), dc_index_wrong);
				if (VideoChipRunning()) {
					unsigned lost;
					const unsigned most = ChipListRoomSinceStart(&lost);
					std::printf("LISTROOM since start: most spare list blocks in a frame %u, out of room %u\n", most, lost);
				}
			}
			dc_aligncheck_dump();
			if (entry.code != 0)
				dc_memtrack_dump();
			entry.done = true;
		} else if (entry.type == 'l') {
			// Same call the stairs make: change to dungeon level `code`.
			std::printf("LEVEL t=%u -> %d\n", static_cast<unsigned>(now), entry.code);
			TestGotoLevel(entry.code);
			entry.done = true;
		} else if (entry.type == 'g') {
			TestSpawnMonsters(entry.code);
			entry.done = true;
		} else if (entry.type == 'F') {
			// picture fit: rows, and the shift in the second number minus 100 (so it can be negative)
			TestSetPicture(entry.code, static_cast<int>(entry.hold) - 100);
			entry.done = true;
		} else if (entry.type == 'G') {
			// picture width, and the side shift in the second number minus 100
			TestSetPictureSide(entry.code, static_cast<int>(entry.hold) - 100);
			entry.done = true;
		} else if (entry.type == 'A') {
			TestCycleAutomap(entry.code);
			entry.done = true;
		} else if (entry.type == 'L') {
			// every game frame costs this many microseconds more from here on
			PaceSetExtraWork(entry.code);
			entry.done = true;
		} else if (entry.type == 'K') {
			TestSetFlickerFilter(entry.code);
			entry.done = true;
		} else if (entry.type == 'R') {
			std::printf("SPEEDREPORT requested t=%u\n", static_cast<unsigned>(now));
			TestSpeedReport();
			entry.done = true;
		} else if (entry.type == 'D') {
			// the drive takes as long as a real one from here on (kos_fs_iso9660.c)
			dc_sim_slow_drive = entry.code != 0 ? 1 : 0;
			entry.done = true;
		} else if (entry.type == 'x') {
			TestKillMonsters(entry.code != 0);
			entry.done = true;
		} else if (entry.type == 'f') {
			FpsStartFrames = FramesPresented;
			FpsStartMs = LastPollMs;
			FpsEndMs = LastPollMs + static_cast<uint32_t>(entry.code);
			entry.done = true;
		} else if (entry.type == 'v') {
			const bool wasPlaying = TestPlaySfx(entry.code);
			std::printf("SFX t=%u %d %s\n", static_cast<unsigned>(now), entry.code, wasPlaying ? "still playing" : "started");
			entry.done = true;
		} else if (entry.type == 'z') {
			// what a failed internal check looks like on screen
			if (entry.code == 1)
				std::terminate();
			if (entry.code == 2) {
				// a misaligned 32-bit read: the DC_ALIGNCHECK build must report it (it is
				// only attempted there; on a console it would be an address error)
#ifdef DC_ALIGNCHECK_SELFTEST
				static uint8_t bytes[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
				const volatile uint32_t *odd = reinterpret_cast<const volatile uint32_t *>(bytes + 1);
				std::printf("ALIGNTEST read %08lx\n", static_cast<unsigned long>(*odd));
#endif
				entry.done = true;
				continue;
			}
			if (entry.code == 4) {
				// what a game that hangs looks like after a minute and a half
				for (volatile uint32_t spin = 0;; spin = spin + 1) {
				}
			}
			if (entry.code == 3) {
				// what a processor fault looks like on screen: an instruction that does not exist
				__asm__ volatile(".word 0xfffd");
				entry.done = true;
				continue;
			}
			__assert(__FILE__, __LINE__, "test of the error screen", "requested by the input script", __func__);
			entry.done = true;
		} else if (entry.type == 'b') {
			SaveStoreTestLimitBlocks(entry.code);
			entry.done = true;
		} else if (entry.type == 'i') {
			TestToughHero(entry.code);
			entry.done = true;
		} else if (entry.type == 'V') {
			TestRevealMap(entry.code);
			entry.done = true;
		} else if (entry.type == 'X') {
			MarkParts = entry.code;
			// chip parts while playing (not `W`: that is the third controller): 1 walls by the processor, 2 floor too, 4 the frame copied whole, 32 videos the old way, 64 fitted pictures placed as on disc 10, 128 no solid list (everything punch-through), 256 the frame over the whole picture, 512 sprites by the processor, 1024 lighting through the tables
			SetChipWallsWanted((entry.code & 1) == 0);
			SetChipFloorWanted((entry.code & 2) == 0);
			SetChipWholeUpload((entry.code & 4) != 0);
			SetChipCheckTextures((entry.code & 8) != 0);
			SetChipFewWays((entry.code & 16) != 0);
			SetChipVideoWanted((entry.code & 32) == 0);
			SetChipFitUnnudged((entry.code & 64) != 0);
			SetChipSolidWanted((entry.code & 128) == 0);
			SetChipWholeFrame((entry.code & 256) != 0);
			SetChipSpritesWanted((entry.code & 512) == 0);
			// 1024: lit through the light tables, not by the chip (the Lighting by Video Chip setting off)
			TestSetChipLighting((entry.code & 1024) == 0, (entry.code & 2048) == 0);
			TestOutlineAll = (entry.code & 4096) != 0;
			SetChipFloorSolidWanted((entry.code & 8192) == 0);
			DcBusyMapWanted = (entry.code & 16384) == 0;
			// 32768: smooth lighting for the floor only, the walls by whole levels (as up to disc 17)
			SetChipSmoothWalls((entry.code & 32768) == 0);
			std::printf("CHIPPARTS t=%u %d\n", static_cast<unsigned>(now), entry.code);
			entry.done = true;
		} else if (entry.type == 'E') {
			// take main memory until only that many KB are spare; 0 gives it all back
			static void *taken[512];
			static size_t count = 0;
			if (entry.code == 0) {
				while (count > 0)
					std::free(taken[--count]);
			} else {
				while (count < 512 && MainMemorySpare() > static_cast<size_t>(entry.code) * 1024 + 32 * 1024) {
					void *block = std::malloc(32 * 1024);
					if (block == nullptr)
						break;
					taken[count++] = block;
				}
			}
			std::printf("EAT t=%u: %u KB taken, %u KB spare\n", static_cast<unsigned>(now), static_cast<unsigned>(count * 32), static_cast<unsigned>(MainMemorySpare() / 1024));
			entry.done = true;
		} else if (entry.type == 'a') {
			std::printf("CDLOG %s t=%u\n", entry.code != 0 ? "start" : "dump", static_cast<unsigned>(now));
			if (entry.code != 0)
				dc_cdlog_start();
			else
				dc_cdlog_dump();
			entry.done = true;
		} else if (entry.type == 'p') {
			std::printf("PROF start t=%u for %d ms\n", static_cast<unsigned>(now), entry.code);
			StartProfiler(static_cast<uint32_t>(entry.code));
			entry.done = true;
		} else if (entry.type == 't') {
			std::printf("THREADS t=%u\n", static_cast<unsigned>(now));
			thd_pslist(std::printf);
			entry.done = true;
		} else if (!entry.pressed) {
			std::printf("INPUT t=%u %c %d\n", static_cast<unsigned>(now), entry.type, entry.code);
			Push(entry, true);
			entry.pressed = true;
		} else if (now >= entry.ms + (entry.type == 'c' || entry.type == 'r' || entry.type == 'd' ? TapMs : entry.hold)) {
			Push(entry, false);
			entry.done = true;
		}
	}

	// `P` and `T` hold real controller state rather than posting events: the bits are set in the
	// controller's status as the pad driver is about to read it (SDL polls right after this), so
	// the driver's button table and the game's mapping are exercised as with a real pad.
	uint32_t padButtons = 0;
	bool leftTrigger = false;
	bool rightTrigger = false;
	int stickX = 0;
	int stickY = 0;
	for (const ScriptEntry &entry : Script) {
		if (!entry.pressed || entry.done)
			continue;
		if (entry.type == 'P') {
			padButtons |= static_cast<uint32_t>(entry.code);
		} else if (entry.type == 'T') {
			switch (entry.code) {
			case 0: leftTrigger = true; break;
			case 1: rightTrigger = true; break;
			case 2: stickX = 127; break;
			case 3: stickX = -128; break;
			case 4: stickY = 127; break;
			case 5: stickY = -128; break;
			default: break;
			}
		}
	}
	for (int other = 1; other <= 2; other++) {
		uint32_t buttons = 0;
		int x = 0;
		int y = 0;
		bool lt = false;
		bool rt = false;
		if (!TestPadState(other, buttons, x, y, lt, rt) || (buttons == 0 && x == 0 && y == 0 && !lt && !rt))
			continue;
		if (maple_device_t *pad = maple_enum_type(other, MAPLE_FUNC_CONTROLLER); pad != nullptr) {
			if (auto *state = static_cast<cont_state_t *>(maple_dev_status(pad)); state != nullptr) {
				state->buttons |= buttons;
				if (lt)
					state->ltrig = 255;
				if (rt)
					state->rtrig = 255;
				if (x != 0)
					state->joyx = x;
				if (y != 0)
					state->joyy = y;
			}
		}
	}
	if (padButtons != 0 || leftTrigger || rightTrigger || stickX != 0 || stickY != 0) {
		if (maple_device_t *pad = maple_enum_type(0, MAPLE_FUNC_CONTROLLER); pad != nullptr) {
			if (auto *state = static_cast<cont_state_t *>(maple_dev_status(pad)); state != nullptr) {
				state->buttons |= padButtons;
				if (leftTrigger)
					state->ltrig = 255;
				if (rightTrigger)
					state->rtrig = 255;
				if (stickX != 0)
					state->joyx = stickX;
				if (stickY != 0)
					state->joyy = stickY;
			}
		}
	}
}

} // namespace dc
} // namespace devilution

#endif
