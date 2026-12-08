#pragma once

#include <string>

#include <expected.hpp>

#include "engine/clx_sprite.hpp"
#include "engine/surface.hpp"

namespace devilution {

tl::expected<void, std::string> InitSpellBook();
void FreeSpellBook();
void CheckSBook();
void DrawSpellBook(const Surface &out);
/**
 * With a controller: the spell book's picked line (framed on the page) moves up (-1) or down (+1)
 * to the next spell the hero has; 0 picks afresh, the readied spell's line if it is on this page,
 * else the first spell on it.
 */
void SpellBookPadMove(int step);
/** With a controller: readies the spell on the picked line, as a click on its icon does. False if no line is picked. */
bool SpellBookPadSelect();

} // namespace devilution
