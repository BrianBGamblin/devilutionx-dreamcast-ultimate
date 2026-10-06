#pragma once

#ifdef USE_SDL3
#include <SDL3/SDL_events.h>
#else
#include <SDL.h>
#endif

#include "controls/controller.h"
#include "controls/controller_motion.h"
#ifdef __DREAMCAST__
#include "platform/dreamcast/dc_input_script.hpp"
#endif

namespace devilution {

inline bool PollEvent(SDL_Event *event)
{
#ifdef __DREAMCAST__
	dc::PumpInputScript();
#endif
#ifdef USE_SDL3
	const bool result = SDL_PollEvent(event);
#else
	const bool result = SDL_PollEvent(event) != 0;
#endif
	if (result) {
		UnlockControllerState(*event);
		ProcessControllerMotion(*event);
	}

	return result;
}

} // namespace devilution
