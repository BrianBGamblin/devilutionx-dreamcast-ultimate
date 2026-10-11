#ifdef __DREAMCAST__

#include "dc_init.hpp"
#include "dc_diag.hpp"
#include "dc_input_script.hpp"
#include "dc_video.h"
#include "utils/paths.h"
#include <cassert>
#include <exception>
#include <malloc.h>
#include <unistd.h>
#include <cstdint>
#include <cstdio>
#include <dc/maple.h>
#include <dc/maple/vmu.h>
#include <kos.h>

// KOS asserts print no registers. Report where the current thread was plus the code addresses on
// its stack, so a crash can be looked up in the linker map (tools/stackscan.py loads it).
// Installed from KOS's early-init hook, which runs before the C++ static constructors.
extern "C" {
static void DcAssertHandler(const char *file, int line, const char *expr, const char *msg, const char *func)
{
	const kthread_t *thd = thd_get_current();
	const uint32_t sp = thd->context.r[15];
	printf("ASSERT %s:%d %s (%s) in %s\n", file, line, expr, msg != nullptr ? msg : "", func);
	printf("  thread %s pc=%08lx pr=%08lx sp=%08lx stack=%p size=%u\n", thd->label,
	    (unsigned long)thd->context.pc, (unsigned long)thd->context.pr, (unsigned long)sp,
	    thd->stack, (unsigned)thd->stack_size);
	int shown = 0;
	for (const uint32_t *p = reinterpret_cast<const uint32_t *>(sp & ~3U); shown < 96 && reinterpret_cast<uintptr_t>(p) < 0x8d000000; p++) {
		if (*p >= 0x8c010000 && *p < 0x8c300000 && (*p & 1) == 0) {
			printf("  [sp+%05x] %08lx\n", (unsigned)(reinterpret_cast<uintptr_t>(p) - sp), (unsigned long)*p);
			shown++;
		}
	}
	// On a console nobody reads the serial port: put the essentials on the screen and leave
	// them there long enough to photograph.
	using devilution::dc::ScreenReportLine;
	devilution::dc::ScreenReportBegin();
	ScreenReportLine("Diablo for Dreamcast stopped (internal error)");
	ScreenReportLine(" ");
	ScreenReportLine("%.50s", expr != nullptr ? expr : "");
	ScreenReportLine("%.50s", msg != nullptr ? msg : "");
	const char *name = file;
	for (const char *c = file; *c != 0; c++) {
		if (*c == '/' || *c == 92)
			name = c + 1;
	}
	ScreenReportLine("%.40s:%d", name, line);
	ScreenReportLine("thread %.12s pc %08lx pr %08lx", thd->label, (unsigned long)thd->context.pc, (unsigned long)thd->context.pr);
	shown = 0;
	uint32_t found[8] = {};
	for (const uint32_t *p = reinterpret_cast<const uint32_t *>(sp & ~3U); shown < 8 && reinterpret_cast<uintptr_t>(p) < 0x8d000000; p++) {
		if (*p >= 0x8c010000 && *p < 0x8c300000 && (*p & 1) == 0)
			found[shown++] = *p;
	}
	ScreenReportLine("stack %08lx %08lx %08lx %08lx", (unsigned long)found[0], (unsigned long)found[1], (unsigned long)found[2], (unsigned long)found[3]);
	ScreenReportLine("      %08lx %08lx %08lx %08lx", (unsigned long)found[4], (unsigned long)found[5], (unsigned long)found[6], (unsigned long)found[7]);
	ScreenReportLine(" ");
	ScreenReportLine("Please photograph this screen.");
	for (volatile uint32_t spin = 0; spin < 900000000U; spin = spin + 1) {
	}
	arch_abort();
}

static void DcEarlyInit()
{
	assert_set_handler(DcAssertHandler);
}
}

KOS_INIT_EARLY(DcEarlyInit);

namespace devilution {
namespace dc {

bool DisableVramHeap = false;
bool DisablePageFlip = false;
bool UseVideoChip = false;
bool TestVideoChipOn = false;
bool ShowHardwareReport = false;
bool StartupReportShown = false;
bool SafeDefaultsRequested = false;
bool TestHandPointerOn = false;
bool TestSteady30On = false;
bool TestPacingOff = false;
bool TestZoomOn = false;
bool TestFilterOnVga = false;
void *GameThread = nullptr;

static bool g_vmuAvailable = false;
static char g_vmuPath[32] = "/vmu/a1/";

static bool CheckVmuAvailable()
{
	maple_device_t *vmu = maple_enum_type(0, MAPLE_FUNC_MEMCARD);
	if (vmu) {
		snprintf(g_vmuPath, sizeof(g_vmuPath), "/vmu/%c%d/",
		    'a' + vmu->port, vmu->unit);
		g_vmuAvailable = true;
		return true;
	}
	g_vmuAvailable = false;
	return false;
}

bool IsVmuAvailable()
{
	return g_vmuAvailable;
}

const char *GetVmuPath()
{
	return g_vmuPath;
}

bool InitDreamcast()
{
	paths::SetBasePath("/cd/");
	CheckVmuAvailable();
	// Running out of memory ends in std::terminate (a failed `new`): show that on screen too.
	std::set_terminate([]() {
		const struct mallinfo mi = mallinfo();
		char detail[48];
		snprintf(detail, sizeof(detail), "heap %d KB used, %d KB free", mi.uordblks / 1024, mi.fordblks / 1024);
		__assert("terminate", 0, "out of memory, or an error nobody handled", detail, "");
	});
	bool reportFromPad = false;
	if (maple_device_t *pad = maple_enum_type(0, MAPLE_FUNC_CONTROLLER); pad != nullptr) {
		if (const auto *state = static_cast<const cont_state_t *>(maple_dev_status(pad)); state != nullptr) {
			DisableVramHeap = (state->buttons & CONT_X) != 0;
			DisablePageFlip = (state->buttons & CONT_Y) != 0;
			reportFromPad = (state->buttons & CONT_B) != 0;
			SafeDefaultsRequested = (state->buttons & CONT_START) != 0 && state->ltrig > 128 && state->rtrig > 128;
		}
	}
	if (DisableVramHeap)
		printf("SAFE MODE: X held at start, no heap in video memory\n");
	if (DisablePageFlip)
		printf("SAFE MODE: Y held at start, no page flipping\n");
	// Saves use /ram/ for fast in-session access.
	// Save entries are mirrored to VMU and restored on demand at load time.
	paths::SetPrefPath("/ram/");
	paths::SetConfigPath("/ram/");
	StartHangWatchdog();

	// Video memory is about to hold sounds and animations: check first that this console
	// really reads back what is written there, and fall back to main RAM alone if not.
	const VideoMemoryTest test = TestVideoMemory();
	const bool failed = !test.ok && !DisableVramHeap;
	if (failed)
		DisableVramHeap = true;
	if (reportFromPad || ShowHardwareReport || failed) {
		ShowStartupReport(test, /*wait=*/reportFromPad);
		StartupReportShown = true;
	}

	return true;
}

void ShutdownDreamcast()
{
}

namespace {

// Measured peak through boot, menus, town, a dungeon level and a save: see the MEM line of the input script.
constexpr size_t GameStackSize = 192 * 1024;
constexpr uint32_t StackFill = 0xA5A5A5A5;
uint32_t *GameStack = nullptr;

struct GameMainArgs {
	int (*fn)(int, char **);
	int argc;
	char **argv;
	int result;
};

void *GameMainThread(void *param)
{
	auto *args = static_cast<GameMainArgs *>(param);
	GameThread = thd_get_current();
	args->result = args->fn(args->argc, args->argv);
	return nullptr;
}

} // namespace

size_t MainMemorySpare()
{
	// free blocks inside the heap, plus what the heap can still grow by (the top of RAM, less
	// the kernel's own stack there)
	constexpr uintptr_t HeapLimit = 0x8d000000 - 64 * 1024;
	const struct mallinfo mi = mallinfo();
	const auto heapTop = reinterpret_cast<uintptr_t>(sbrk(0));
	return (heapTop < HeapLimit ? HeapLimit - heapTop : 0) + static_cast<size_t>(mi.fordblks);
}

size_t GameStackPeak()
{
	if (GameStack == nullptr)
		return 0;
	size_t untouched = 0;
	while (untouched < GameStackSize / 4 && GameStack[untouched] == StackFill)
		untouched++;
	return GameStackSize - untouched * 4;
}

int RunWithGameStack(int (*fn)(int, char **), int argc, char **argv)
{
	GameMainArgs args { fn, argc, argv, 1 };
	kthread_attr_t attr {};
	attr.stack_size = GameStackSize;
	// Our own block, filled with a pattern, so GameStackPeak can see how deep the stack ever got.
	GameStack = static_cast<uint32_t *>(malloc(GameStackSize));
	if (GameStack != nullptr) {
		for (size_t i = 0; i < GameStackSize / 4; i++)
			GameStack[i] = StackFill;
		attr.stack_ptr = GameStack;
	}
	attr.prio = PRIO_DEFAULT;
	attr.label = "game";
	kthread_t *thread = thd_create_ex(&attr, GameMainThread, &args);
	if (thread == nullptr)
		return fn(argc, argv);
	thd_join(thread, nullptr);
	return args.result;
}

} // namespace dc
} // namespace devilution

#endif
