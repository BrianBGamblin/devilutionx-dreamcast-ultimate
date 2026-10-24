#pragma once
/**
 * @file dvlnet/link_trace.hpp
 * @brief Whether the link's test traces (LINK, TURNS, NTHREAD lines) are printed: on the
 * Dreamcast only in test runs (a disc with an input script), never on a player's disc; on a PC
 * build made with -DLINK_TRACE, always.
 */
#ifdef __DREAMCAST__
#include "platform/dreamcast/dc_input_script.hpp"
#endif

namespace devilution::net {

inline bool LinkTraceOn()
{
#ifdef __DREAMCAST__
	return dc::TestScriptOnDisc();
#else
	return true;
#endif
}

} // namespace devilution::net
