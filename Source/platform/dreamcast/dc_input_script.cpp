#ifdef __DREAMCAST__

#include "dc_input_script.hpp"

#include <cstdint>
#include <cstdio>
#include <malloc.h>
#include <vector>

#include <SDL.h>
#include <arch/timer.h>
#include <kos/thread.h>

namespace devilution {
namespace dc {

namespace {

constexpr Uint32 TapMs = 120;

struct ScriptEntry {
	Uint32 ms;
	char type;
	int code;
	bool pressed;
	bool done;
};

std::vector<ScriptEntry> Script;
bool Loaded = false;
Uint32 StartTicks = 0;
volatile uint64_t LastPollMs = 0;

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
		char type;
		int code;
		if (std::sscanf(line, "%u %c %i", &ms, &type, &code) == 3)
			Script.push_back({ ms, type, code, false, false });
	}
	std::fclose(f);
	StartTicks = SDL_GetTicks();
	std::printf("INPUT script: %u entries\n", static_cast<unsigned>(Script.size()));
}

} // namespace

void StartHangWatchdog()
{
	FILE *f = std::fopen("/cd/input.txt", "r");
	if (f == nullptr)
		return;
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
	LastPollMs = timer_ms_gettime64();
	if (!Loaded)
		Load();
	if (Script.empty())
		return;
	const Uint32 now = SDL_GetTicks() - StartTicks;
	for (ScriptEntry &entry : Script) {
		if (entry.done || now < entry.ms)
			continue;
		if (entry.type == 'm') {
			const struct mallinfo mi = mallinfo();
			std::printf("MEM t=%u arena=%d used=%d free=%d\n", static_cast<unsigned>(now), mi.arena, mi.uordblks, mi.fordblks);
			entry.done = true;
		} else if (entry.type == 't') {
			std::printf("THREADS t=%u\n", static_cast<unsigned>(now));
			thd_pslist(std::printf);
			entry.done = true;
		} else if (!entry.pressed) {
			std::printf("INPUT t=%u %c %d\n", static_cast<unsigned>(now), entry.type, entry.code);
			Push(entry, true);
			entry.pressed = true;
		} else if (now >= entry.ms + TapMs) {
			Push(entry, false);
			entry.done = true;
		}
	}
}

} // namespace dc
} // namespace devilution

#endif
