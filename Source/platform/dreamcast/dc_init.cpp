#ifdef __DREAMCAST__

#include "dc_init.hpp"
#include "dc_diag.hpp"
#include "dc_input_script.hpp"
#include "dc_video.h"
#include "utils/paths.h"
#include <cassert>
#include <csetjmp>
#include <exception>
#include <new>
#include <cstdlib>
#include <malloc.h>
#include <unistd.h>
#include <cstdint>
#include <cstdio>
#include <dc/maple.h>
#include <cstring>
#include <dc/maple/vmu.h>
#include <dc/vmufs.h>
#include <kos/fs.h>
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

/**
 * A processor exception nobody handles (an address error from a misaligned access, which no
 * emulator raises; a wild pointer; an illegal instruction). KOS writes the registers to the
 * serial port and halts: on a console the picture and the sound simply stop. Put where it
 * happened on the screen first.
 */
static void DcExceptionHandler(irq_t code, irq_context_t *context, void *)
{
	const kthread_t *thd = thd_get_current();
	const char *label = thd != nullptr ? thd->label : "?";
	const uint32_t sp = context->r[15];
	printf("EXCEPTION %04x pc=%08lx pr=%08lx sp=%08lx thread %s\n", (unsigned)code,
	    (unsigned long)context->pc, (unsigned long)context->pr, (unsigned long)sp, label);
	using devilution::dc::ScreenReportLine;
	devilution::dc::ScreenReportBegin();
	ScreenReportLine("Diablo for Dreamcast stopped (processor fault)");
	ScreenReportLine(" ");
	ScreenReportLine("fault %04x  thread %.12s", (unsigned)code, label);
	ScreenReportLine("pc %08lx  pr %08lx", (unsigned long)context->pc, (unsigned long)context->pr);
	ScreenReportLine("r0 %08lx %08lx %08lx %08lx", (unsigned long)context->r[0], (unsigned long)context->r[1], (unsigned long)context->r[2], (unsigned long)context->r[3]);
	ScreenReportLine("r4 %08lx %08lx %08lx %08lx", (unsigned long)context->r[4], (unsigned long)context->r[5], (unsigned long)context->r[6], (unsigned long)context->r[7]);
	ScreenReportLine("r8 %08lx %08lx %08lx %08lx", (unsigned long)context->r[8], (unsigned long)context->r[9], (unsigned long)context->r[10], (unsigned long)context->r[11]);
	ScreenReportLine("rc %08lx %08lx %08lx %08lx", (unsigned long)context->r[12], (unsigned long)context->r[13], (unsigned long)context->r[14], (unsigned long)sp);
	int shown = 0;
	uint32_t found[8] = {};
	if (sp >= 0x8c010000 && sp < 0x8d000000) {
		for (const uint32_t *p = reinterpret_cast<const uint32_t *>(sp & ~3U); shown < 8 && reinterpret_cast<uintptr_t>(p) < 0x8d000000; p++) {
			if (*p >= 0x8c010000 && *p < 0x8c300000 && (*p & 1) == 0)
				found[shown++] = *p;
		}
	}
	ScreenReportLine("stack %08lx %08lx %08lx %08lx", (unsigned long)found[0], (unsigned long)found[1], (unsigned long)found[2], (unsigned long)found[3]);
	ScreenReportLine("      %08lx %08lx %08lx %08lx", (unsigned long)found[4], (unsigned long)found[5], (unsigned long)found[6], (unsigned long)found[7]);
	ScreenReportLine(" ");
	ScreenReportLine("Please photograph this screen.");
	for (volatile uint32_t spin = 0; spin < 900000000U; spin = spin + 1) {
	}
	// (KOS halts the console when this returns)
}

/**
 * Replaces KOS's abort(), which halts the console without a word. The heap's own checks end
 * here (a block freed twice, a damaged block header), and so does the C++ runtime.
 */
void abort(void)
{
	static char from[48];
	const uint32_t local = 0;
	const auto *sp = &local;
	uint32_t callers[3] = {};
	int found = 0;
	for (const uint32_t *p = sp; found < 3 && reinterpret_cast<uintptr_t>(p) < 0x8d000000 && p < sp + 256; p++) {
		if (*p >= 0x8c010000 && *p < 0x8c300000 && (*p & 1) == 0)
			callers[found++] = *p;
	}
	snprintf(from, sizeof(from), "from %08lx %08lx %08lx %08lx", (unsigned long)(uintptr_t)__builtin_return_address(0),
	    (unsigned long)callers[0], (unsigned long)callers[1], (unsigned long)callers[2]);
	if (devilution::dc::OutOfMemoryNoted) {
		// (a failed `new` ends here too: the game is built without exceptions)
		static char what[56];
		snprintf(what, sizeof(what), "no room for %u KB (%u KB spare in all)",
		    static_cast<unsigned>(devilution::dc::FailedRequestBytes / 1024), static_cast<unsigned>(devilution::dc::MainMemorySpare() / 1024));
		DcAssertHandler("out of memory", 0, what, from, "");
	} else {
		DcAssertHandler("abort", 0, "abort() called: damaged heap or a library's check", from, "");
	}
	arch_abort();
	for (;;) {
	}
}

/*
 * Serial output (the emulator's log) without KallistiOS's flush. scif_flush clears the
 * "transmission ended" flag and waits for it to come back; a thread switched out between its last
 * character and the flush finds the line already idle, the flag never returns, the wait times out
 * and KallistiOS turns serial output off for good (test runs went silent at one point, the game
 * playing on). Here the hardware queue's count is waited on instead, and a timeout drops a
 * character, never the port.
 */
#define DC_SCFTDR2 (*reinterpret_cast<volatile uint8_t *>(0xffe8000c))
#define DC_SCFSR2 (*reinterpret_cast<volatile uint16_t *>(0xffe80010))
#define DC_SCFDR2 (*reinterpret_cast<volatile uint16_t *>(0xffe8001c))

unsigned DcSerialResets = 0;
uint16_t DcSerialBefore[6];

static int SerialWrite(int c)
{
	for (int timeout = 800000; ((DC_SCFDR2 >> 8) & 0x1f) >= 16; timeout--) {
		if (timeout == 0) {
			DcSerialBefore[0] = *reinterpret_cast<volatile uint16_t *>(0xffe80000);
			DcSerialBefore[1] = *reinterpret_cast<volatile uint8_t *>(0xffe80004);
			DcSerialBefore[2] = *reinterpret_cast<volatile uint16_t *>(0xffe80008);
			DcSerialBefore[3] = DC_SCFSR2;
			DcSerialBefore[4] = *reinterpret_cast<volatile uint16_t *>(0xffe80018);
			DcSerialBefore[5] = DC_SCFDR2;
			DcSerialResets++;
			scif_init();
			break;
		}
	}
	DC_SCFTDR2 = static_cast<uint8_t>(c);
	DC_SCFSR2 &= 0xff9f;
	return 1;
}

static int SerialFlush()
{
	for (int timeout = 800000; ((DC_SCFDR2 >> 8) & 0x1f) != 0; timeout--) {
		if (timeout == 0)
			return -1;
	}
	return 0;
}

static int SerialWriteBuffer(const uint8_t *data, int len, int xlat)
{
	int written = 0;
	while (len-- > 0) {
		const int c = *data++;
		if (xlat && c == '\n' && SerialWrite('\r') > 0)
			written++;
		if (SerialWrite(c) > 0)
			written++;
	}
	SerialFlush();
	return written;
}

static void DcEarlyInit()
{
	assert_set_handler(DcAssertHandler);
	dbgio_scif.write = SerialWrite;
	dbgio_scif.flush = SerialFlush;
	dbgio_scif.write_buffer = SerialWriteBuffer;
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

static VmuCard g_vmuCard = { 0, 1 };

int ListVmuCards(VmuCard *cards, int max)
{
	int count = 0;
	for (int i = 0; count < max; i++) {
		const maple_device_t *vmu = maple_enum_type(i, MAPLE_FUNC_MEMCARD);
		if (vmu == nullptr)
			break;
		cards[count++] = { vmu->port, vmu->unit };
	}
	return count;
}

VmuCard CurrentVmuCard()
{
	return g_vmuCard;
}

bool UseVmuCard(VmuCard card)
{
	const maple_device_t *vmu = maple_enum_dev(card.port, card.unit);
	if (vmu == nullptr || (vmu->info.functions & MAPLE_FUNC_MEMCARD) == 0)
		return false;
	g_vmuCard = card;
	snprintf(g_vmuPath, sizeof(g_vmuPath), "/vmu/%c%d/", 'a' + card.port, card.unit);
	g_vmuAvailable = true;
	return true;
}

int VmuFreeBlocks()
{
	return g_vmuAvailable ? VmuFreeBlocksOf(g_vmuCard) : 0;
}

int VmuFreeBlocksOf(VmuCard card)
{
	maple_device_t *vmu = maple_enum_dev(card.port, card.unit);
	if (vmu == nullptr || (vmu->info.functions & MAPLE_FUNC_MEMCARD) == 0)
		return 0;
	const int blocks = vmufs_free_blocks(vmu);
	return blocks > 0 ? blocks : 0;
}

/** What a card holds of ours: 2 the settings file (the card chosen for the game), 1 a save, 0 nothing. */
static int VmuCardHolds(VmuCard card)
{
	char dir[16];
	snprintf(dir, sizeof(dir), "/vmu/%c%d", 'a' + card.port, card.unit);
	const file_t fd = fs_open(dir, O_RDONLY | O_DIR);
	if (fd == FILEHND_INVALID)
		return 0;
	int holds = 0;
	while (const dirent_t *entry = fs_readdir(fd)) {
		if (strcmp(entry->name, VmuSettingsFile) == 0) {
			holds = 2;
			break;
		}
		if (strncmp(entry->name, "dvx_", 4) == 0)
			holds = 1;
	}
	fs_close(fd);
	return holds;
}

/**
 * The card the game uses: the one that holds its settings (a card kept for the game is found
 * in whatever slot it is, whatever else is plugged in), else the first with a save of ours,
 * else the first card. The Memory Card setting moves the settings file, and so this choice.
 */
static bool CheckVmuAvailable()
{
	VmuCard cards[8];
	const int count = ListVmuCards(cards, 8);
	g_vmuAvailable = false;
	if (count == 0)
		return false;
	int best = 0;
	int bestHolds = -1;
	for (int i = 0; i < count; i++) {
		const int holds = count > 1 ? VmuCardHolds(cards[i]) : 0;
		if (holds > bestHolds) {
			best = i;
			bestHolds = holds;
		}
	}
	printf("MEMCARD %d found, using port %c slot %d\n", count, 'A' + cards[best].port, cards[best].unit);
	return UseVmuCard(cards[best]);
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
	// Until the game's own handler (InitPlayerGFX: it lets go of what can be loaded again) is in
	// place, a failed `new` gives up at once; the error screen names it.
	std::set_new_handler([]() {
		OutOfMemoryNoted = true;
		std::set_new_handler(nullptr);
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
	irq_set_handler(EXC_UNHANDLED_EXC, DcExceptionHandler, nullptr);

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

namespace {
const kthread_t *LoaderThread = nullptr;
} // namespace

void SetLoaderThread(bool running)
{
	LoaderThread = running ? thd_get_current() : nullptr;
}

bool OnGameThread()
{
	const kthread_t *thread = thd_get_current();
	return LoaderThread != nullptr ? thread == LoaderThread : thread == GameThread;
}

bool OnLoaderThread()
{
	return LoaderThread != nullptr && thd_get_current() == LoaderThread;
}

bool OutOfMemoryNoted = false;
size_t FailedRequestBytes = 0;
bool TestFileLoadTooLarge = false;

namespace {
jmp_buf LoaderExit;
bool LoaderExitArmed = false;
bool LoaderGaveUp = false;
} // namespace

jmp_buf &LoaderExitPoint()
{
	return LoaderExit;
}

void ArmLoaderExit(bool armed)
{
	if (armed)
		LoaderGaveUp = false;
	LoaderExitArmed = armed;
}

void LeaveLoad()
{
	if (!LoaderExitArmed || !OnLoaderThread())
		return;
	LoaderExitArmed = false;
	LoaderGaveUp = true;
	longjmp(LoaderExit, 1);
}

bool LoadGaveUp()
{
	return LoaderGaveUp;
}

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

/*
 * The C++ library's operator new throws when it finds no room, and this build has no exceptions:
 * the throw ended in the unwinder's abort, with nothing known about the request. This one follows
 * the same protocol (the new-handler lets something go and the request is tried again) and, with
 * no handler left, notes how much was asked for: the error screen shows it. A size far beyond
 * the console's memory means the size itself was read from damaged data.
 */
void *operator new(std::size_t size)
{
	if (size == 0)
		size = 1;
	for (;;) {
		if (void *block = std::malloc(size); block != nullptr)
			return block;
		const std::new_handler handler = std::get_new_handler();
		if (handler == nullptr) {
			devilution::dc::FailedRequestBytes = size;
			devilution::dc::OutOfMemoryNoted = true;
			abort();
		}
		handler();
	}
}

#endif
