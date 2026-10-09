/**
 * @file dc_stream_buffer.hpp
 * @brief Read-ahead for audio that is streamed from the disc
 *
 * Music and speech are decoded in the audio thread, which had been reading the disc itself.
 * The sound chip holds less than a tenth of a second, so whenever the drive was busy with
 * something else (the first use of a sound or an animation moves the head away, and it has
 * to come back) the audio thread waited for it and the sound stuttered: heard on a real
 * console, never in an emulator, whose drive answers at once.
 *
 * Here a thread of its own keeps a ring of the file filled, a few seconds ahead, and the
 * audio thread only ever copies out of the ring.
 */
#pragma once

#ifdef __DREAMCAST__

#include <SDL.h>

namespace devilution {
namespace dc {

/**
 * Takes over `inner` and returns a stream that reads it through a read-ahead ring. Returns
 * `inner` itself when no ring is free (two streams of a kind at once) or memory is short.
 */
SDL_RWops *WrapWithReadAhead(SDL_RWops *inner);

/**
 * Sets the rings up. Call at start-up, before anything else is put in video memory: taken
 * later they would land in the middle of it and split the room the levels' sprites need.
 */
void InitStreamBuffers();

/** Test scripts: play videos without the read-ahead (to compare). */
extern bool TestNoVideoReadAhead;

/** How often the audio thread still had to wait for the drive (a ring ran dry). */
unsigned StreamBufferWaits();

} // namespace dc
} // namespace devilution

#endif
