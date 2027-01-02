/**
 * @file scrollrt.cpp
 *
 * Implementation of functionality for rendering the dungeons, monsters and calling other render routines.
 */
#include "engine/render/scrollrt.h"

#include <cmath>
#include <cstddef>
#include <cstdint>

#ifdef USE_SDL3
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_rect.h>
#include <SDL3/SDL_timer.h>
#else
#include <SDL.h>
#endif

#include <ankerl/unordered_dense.h>

#include "DiabloUI/ui_flags.hpp"
#include "automap.h"
#include "controls/control_mode.hpp"
#include "controls/local_coop.hpp"
#include "controls/plrctrls.h"
#include "cursor.h"
#include "dead.h"
#include "diablo_msg.hpp"
#include "doom.h"
#include "engine/backbuffer_state.hpp"
#include "engine/displacement.hpp"
#include "engine/dx.h"
#include "engine/point.hpp"
#include "engine/render/clx_render.hpp"
#include "engine/render/dun_render.hpp"
#ifdef __DREAMCAST__
#include "engine/render/primitive_render.hpp"
#include "platform/dreamcast/dc_input_script.hpp"
#include "platform/dreamcast/dc_perf.hpp"
#include "platform/dreamcast/dc_video.h"
#include "utils/palette_blending.hpp"
#endif
#include "engine/render/light_render.hpp"
#include "engine/render/text_render.hpp"
#include "engine/trn.hpp"
#include "engine/world_tile.hpp"
#include "game_mode.hpp"
#include "gmenu.h"
#include "headless_mode.hpp"
#include "help.h"
#include "hwcursor.hpp"
#include "init.hpp"
#include "inv.h"
#include "levels/dun_tile.hpp"
#include "levels/gendung.h"
#include "levels/tile_properties.hpp"
#include "lighting.h"
#include "lua/lua_global.hpp"
#include "minitext.h"
#include "missiles.h"
#include "nthread.h"
#include "options.h"
#include "panels/charpanel.hpp"
#include "panels/console.hpp"
#include "panels/partypanel.hpp"
#include "panels/spell_list.hpp"
#include "plrmsg.h"
#include "qol/chatlog.h"
#include "qol/floatingnumbers.h"
#include "qol/itemlabels.h"
#include "qol/monhealthbar.h"
#include "qol/stash.h"
#include "qol/xpbar.h"
#include "stores.h"
#include "towners.h"
#include "utils/attributes.h"
#include "utils/display.h"
#include "utils/is_of.hpp"
#include "utils/log.hpp"
#include "utils/sdl_compat.h"
#include "utils/str_cat.hpp"

#ifndef USE_SDL1
#include "controls/touch/renderers.h"
#endif

#ifdef _DEBUG
#include "debug.h"
#endif

#ifdef DUN_RENDER_STATS
#include "utils/format_int.hpp"
#endif

namespace devilution {

#ifdef __DREAMCAST__
// times a part of drawing a frame (dc_perf.hpp; script `m` prints where the time goes)
#define DC_DRAW_PART(part) const dc::DrawPartTimer dcDrawPart(dc::DrawPart::part)
#else
#define DC_DRAW_PART(part)
#endif

enum OutlineColors : uint8_t {
	OutlineColorsPlayer1 = (PAL16_ORANGE + 7),
	OutlineColorsPlayer2 = (PAL16_YELLOW + 7),
	OutlineColorsPlayer3 = (PAL16_RED + 7),
	OutlineColorsPlayer4 = (PAL16_BLUE + 7),
	OutlineColorsObject = (PAL16_YELLOW + 2),
	OutlineColorsTowner = (PAL16_BEIGE + 6),
	OutlineColorsMonster = (PAL16_RED + 9),
};

bool AutoMapShowItems;

// DevilutionX extension.
extern void DrawControllerModifierHints(const Surface &out);

bool frameflag;

namespace {

constexpr auto RightFrameDisplacement = Displacement { DunFrameWidth, 0 };

[[nodiscard]] DVL_ALWAYS_INLINE bool IsFloor(Point tilePosition)
{
	return !TileHasAny(tilePosition, TileProperties::Solid | TileProperties::BlockMissile);
}

[[nodiscard]] DVL_ALWAYS_INLINE bool IsWall(Point tilePosition)
{
	return !IsFloor(tilePosition) || dSpecial[tilePosition.x][tilePosition.y] != 0;
}

/**
 * @brief Contains all Missile at rendering position
 */
ankerl::unordered_dense::map<WorldTilePosition, std::vector<Missile *>> MissilesAtRenderingTile;

#ifdef __DREAMCAST__
/**
 * A bit per tile: some missile is drawn there (MissilesAtRenderingTile has it). Every tile in view
 * asks twice a frame; the map's own look-up hashes with 64-bit multiplies, which this processor
 * does in software (about 800 look-ups a frame, nearly all finding nothing).
 */
uint8_t MissileTileBits[MAXDUNX][(MAXDUNY + 7) / 8];
#endif

/**
 * @brief Could the missile (at the next game tick) collide? This method is a simplified version of CheckMissileCol (for example without random).
 */
bool CouldMissileCollide(Point tile, bool checkPlayerAndMonster)
{
	if (!InDungeonBounds(tile))
		return true;
	if (checkPlayerAndMonster) {
		if (dMonster[tile.x][tile.y] > 0)
			return true;
		if (dPlayer[tile.x][tile.y] > 0)
			return true;
	}

	return IsMissileBlockedByTile(tile);
}

void UpdateMissilePositionForRendering(Missile &m, int progress)
{
	DisplacementOf<int64_t> velocity = m.position.velocity;
	velocity *= progress;
	velocity /= AnimationInfo::baseValueFraction;
	const Displacement pixelsTravelled = (m.position.traveled + Displacement { static_cast<int>(velocity.deltaX), static_cast<int>(velocity.deltaY) }) >> 16;
	const Displacement tileOffset = pixelsTravelled.screenToMissile();

	// calculate the future missile position
	m.position.tileForRendering = m.position.start + tileOffset;
	m.position.offsetForRendering = pixelsTravelled + tileOffset.worldToScreen();
}

void UpdateMissileRendererData(Missile &m)
{
	m.position.tileForRendering = m.position.tile;
	m.position.offsetForRendering = m.position.offset;

	const MissileMovementDistribution missileMovement = GetMissileData(m._mitype).movementDistribution;
	// don't calculate missile position if they don't move
	if (missileMovement == MissileMovementDistribution::Disabled || m.position.velocity == Displacement {})
		return;

	int progress = ProgressToNextGameTick;
	UpdateMissilePositionForRendering(m, progress);

	// In some cases this calculated position is invalid.
	// For example a missile shouldn't move inside a wall.
	// In this case the game logic don't advance the missile position and removes the missile or shows an explosion animation at the old position.
	// For the animation distribution logic this means we are not allowed to move to a tile where the missile could collide, because this could be a invalid position.

	// If we are still at the current tile, this tile was already checked and is a valid tile
	if (m.position.tileForRendering == m.position.tile)
		return;

	// If no collision can happen at the new tile we can advance
	if (!CouldMissileCollide(m.position.tileForRendering, missileMovement == MissileMovementDistribution::Blockable))
		return;

	// The new tile could be invalid, so don't advance to it.
	// We search the last offset that is in the old (valid) tile.
	// Implementation note: If someone knows the correct math to calculate this without the loop, I would really appreciate it.
	while (m.position.tile != m.position.tileForRendering) {
		progress -= 1;

		if (progress <= 0) {
			m.position.tileForRendering = m.position.tile;
			m.position.offsetForRendering = m.position.offset;
			return;
		}

		UpdateMissilePositionForRendering(m, progress);
	}
}

void UpdateMissilesRendererData()
{
	MissilesAtRenderingTile.clear();
#ifdef __DREAMCAST__
	std::memset(MissileTileBits, 0, sizeof(MissileTileBits));
#endif

	for (auto &m : Missiles) {
		UpdateMissileRendererData(m);
		MissilesAtRenderingTile[m.position.tileForRendering].push_back(&m);
#ifdef __DREAMCAST__
		const Point tile = m.position.tileForRendering;
		if (InDungeonBounds(tile))
			MissileTileBits[tile.x][tile.y >> 3] |= static_cast<uint8_t>(1U << (tile.y & 7));
#endif
	}
}

uint32_t lastFpsUpdateInMs;

Rectangle PrevCursorRect;

void BlitCursor(uint8_t *dst, uint32_t dstPitch, uint8_t *src, uint32_t srcPitch, uint32_t srcWidth, uint32_t srcHeight)
{
	for (std::uint32_t i = 0; i < srcHeight; ++i, src += srcPitch, dst += dstPitch) {
		memcpy(dst, src, srcWidth);
	}
}

/**
 * @brief Remove the cursor from the buffer
 */
void UndrawCursor(const Surface &out)
{
	DrawnCursor &cursor = GetDrawnCursor();
	BlitCursor(&out[cursor.rect.position], out.pitch(), cursor.behindBuffer, cursor.rect.size.width, cursor.rect.size.width, cursor.rect.size.height);
	PrevCursorRect = cursor.rect;
}

bool ShouldShowCursor()
{
	if (ControlMode == ControlTypes::KeyboardAndMouse)
		return true;
	if (pcurs == CURSOR_TELEPORT)
		return true;
	if (invflag)
		return true;
	if (CharFlag && MyPlayer->_pStatPts > 0)
		return true;

	return false;
}

/**
 * @brief Blit CL2 sprite, and apply lighting, to the given buffer at the given coordinates
 * @param out Output buffer
 * @param position Target buffer coordinate
 * @param clx CLX frame
 */
inline void ClxDrawLight(const Surface &out, Point position, ClxSprite clx, int lightTableIndex)
{
	if (lightTableIndex != 0) {
		ClxDrawTRN(out, position, clx, LightTables[lightTableIndex].data());
	} else {
		ClxDraw(out, position, clx);
	}
}

/**
 * @brief Draws a sprite of a monster type whose colour table is applied at draw time
 * (CMonster::colorTranslation), followed by an optional second table: a light level,
 * infravision, stone, or a unique monster's colours.
 */
void ClxDrawWithTypeTrn(const Surface &out, Point position, ClxSprite clx, const uint8_t *typeTrn, const uint8_t *outer)
{
	if (outer == nullptr) {
		ClxDrawTRN(out, position, clx, typeTrn);
		return;
	}
	uint8_t composed[256];
	for (unsigned i = 0; i < 256; i++)
		composed[i] = outer[typeTrn[i]];
#ifdef __DREAMCAST__
	// (the chip keeps its picture by the two tables, not by `composed`, whose address names nothing)
	dc::ChipSpriteFirstTable = typeTrn;
	dc::ChipSpriteSecondTable = outer;
#endif
	ClxDrawTRN(out, position, clx, composed);
#ifdef __DREAMCAST__
	dc::ChipSpriteFirstTable = nullptr;
	dc::ChipSpriteSecondTable = nullptr;
#endif
}

const uint8_t *TypeTrnOf(const CMonster &type)
{
	return type.colorTranslation != nullptr ? type.colorTranslation->data() : nullptr;
}

/**
 * @brief Blit CL2 sprite, and apply lighting and transparency blending, to the given buffer at the given coordinates
 * @param out Output buffer
 * @param position Target buffer coordinate
 * @param clx CLX frame
 */
inline void ClxDrawLightBlended(const Surface &out, Point position, ClxSprite clx, int lightTableIndex)
{
	if (lightTableIndex != 0) {
		ClxDrawBlendedTRN(out, position, clx, LightTables[lightTableIndex].data());
	} else {
		ClxDrawBlended(out, position, clx);
	}
}

/**
 * @brief Save the content behind the cursor to a temporary buffer, then draw the cursor.
 */
void DrawCursor(const Surface &out)
{
	DrawnCursor &cursor = GetDrawnCursor();
	if (IsHardwareCursor()) {
		SetHardwareCursorVisible(ShouldShowCursor());
		cursor.rect.size = { 0, 0 };
		return;
	}

	if (pcurs <= CURSOR_NONE || !ShouldShowCursor()) {
		cursor.rect.size = { 0, 0 };
		return;
	}

	const Size cursSize = GetInvItemSize(pcurs);
	if (cursSize.width == 0 || cursSize.height == 0) {
		cursor.rect.size = { 0, 0 };
		return;
	}

	constexpr auto Clip = [](int &pos, int &length, int posEnd) {
		if (pos + length <= 0 || pos >= posEnd) {
			pos = 0;
			length = 0;
		} else if (pos < 0) {
			length += pos;
			pos = 0;
		} else if (pos + length > posEnd) {
			length = posEnd - pos;
		}
	};

	// Copy the buffer before the item cursor and its 1px outline are drawn to a temporary buffer.
	const int outlineWidth = !MyPlayer->HoldItem.isEmpty() ? 1 : 0;
	const Displacement offset = !MyPlayer->HoldItem.isEmpty() ? Displacement { cursSize / 2 } : Displacement { 0 };
	const Point cursPosition = MousePosition - offset;

	Rectangle &rect = cursor.rect;
	rect.position.x = cursPosition.x - outlineWidth;
	rect.size.width = cursSize.width + 2 * outlineWidth;
	Clip(rect.position.x, rect.size.width, out.w());

	rect.position.y = cursPosition.y - outlineWidth;
	rect.size.height = cursSize.height + 2 * outlineWidth;
	Clip(rect.position.y, rect.size.height, out.h());

	if (rect.size.width == 0 || rect.size.height == 0)
		return;

	BlitCursor(cursor.behindBuffer, rect.size.width, &out[rect.position], out.pitch(), rect.size.width, rect.size.height);
	DrawSoftwareCursor(out, cursPosition + Displacement { 0, cursSize.height - 1 }, pcurs);
}

/**
 * @brief Render a missile sprite
 * @param out Output buffer
 * @param missile Pointer to Missile struct
 * @param targetBufferPosition Output buffer coordinate
 * @param pre Is the sprite in the background
 */
#ifdef __DREAMCAST__
/** The colour of the light a missile's picture gives off (spell light), or 0: none (arrows, blood, bone). */
uint32_t SpellLightColour(MissileGraphicID graphic)
{
	switch (graphic) {
	case MissileGraphicID::Fireball:
	case MissileGraphicID::Guardian:
	case MissileGraphicID::FireWall:
	case MissileGraphicID::MagmaBall:
	case MissileGraphicID::MagmaBallExplosion:
	case MissileGraphicID::FireArrow:
	case MissileGraphicID::FireArrowExplosion:
	case MissileGraphicID::BigExplosion:
	case MissileGraphicID::Inferno:
	case MissileGraphicID::Elemental:
	case MissileGraphicID::ApocalypseBoom:
	case MissileGraphicID::DiabloApocalypseBoom:
	case MissileGraphicID::OrangeFlare:
	case MissileGraphicID::OrangeFlareExplosion:
		return 0xFF8C30;
	case MissileGraphicID::Lightning:
	case MissileGraphicID::ThinLightning:
	case MissileGraphicID::ChargedBolt:
	case MissileGraphicID::LightningArrow:
	case MissileGraphicID::ManaShield:
	case MissileGraphicID::TownPortal:
	case MissileGraphicID::BlueFlare:
	case MissileGraphicID::BlueFlare2:
	case MissileGraphicID::BlueFlareExplosion:
	case MissileGraphicID::BlueFlareExplosion2:
	case MissileGraphicID::BloodStarBlue:
	case MissileGraphicID::BloodStarBlueExplosion:
		return 0x70A8FF;
	case MissileGraphicID::FlashBottom:
	case MissileGraphicID::FlashTop:
	case MissileGraphicID::HolyBolt:
	case MissileGraphicID::HolyBoltExplosion:
	case MissileGraphicID::YellowFlare:
	case MissileGraphicID::YellowFlareExplosion:
	case MissileGraphicID::BloodStarYellow:
	case MissileGraphicID::BloodStarYellowExplosion:
		return 0xFFE8A0;
	case MissileGraphicID::BloodStar:
	case MissileGraphicID::BloodStarExplosion:
	case MissileGraphicID::BloodStarRed:
	case MissileGraphicID::BloodStarRedExplosion:
	case MissileGraphicID::RedFlare:
	case MissileGraphicID::RedFlareExplosion:
	case MissileGraphicID::RedPortal:
		return 0xFF3020;
	case MissileGraphicID::BoneSpirit:
	case MissileGraphicID::Etherealize:
	case MissileGraphicID::Resurrect:
		return 0xC0FFC8;
	default:
		return 0;
	}
}
#endif

void DrawMissilePrivate(const Surface &out, const Missile &missile, Point targetBufferPosition, bool pre, int lightTableIndex)
{
	if (missile._miPreFlag != pre || !missile._miDrawFlag)
		return;

	const Point missileRenderPosition { targetBufferPosition + missile.position.offsetForRendering - Displacement { missile._miAnimWidth2, 0 } };
	const ClxSprite sprite = (*missile._miAnimData)[missile._miAnimFrame - 1];
	// A charging monster is drawn as a missile with the monster's own sprites.
	if (const uint8_t *typeTrn = missile._mitype == MissileID::Rhino ? TypeTrnOf(Monsters[missile._misource].type()) : nullptr; typeTrn != nullptr) {
		const uint8_t *outer = nullptr;
		if (missile._miUniqTrans != 0)
			outer = Monsters[missile._misource].uniqueMonsterTRN.get();
		else if (missile._miLightFlag && lightTableIndex != 0)
			outer = LightTables[lightTableIndex].data();
		ClxDrawWithTypeTrn(out, missileRenderPosition, sprite, typeTrn, outer);
		return;
	}
	if (missile._miUniqTrans != 0) {
		ClxDrawTRN(out, missileRenderPosition, sprite, Monsters[missile._misource].uniqueMonsterTRN.get());
	} else if (missile._miLightFlag) {
		ClxDrawLight(out, missileRenderPosition, sprite, lightTableIndex);
	} else {
		ClxDraw(out, missileRenderPosition, sprite);
#ifdef __DREAMCAST__
		// Spell light: what burns or crackles lights the floor and walls round it in its own colour.
		if (dc::ChipSpritesNow && *GetOptions().Dreamcast.spellLight) {
			const uint32_t rgb = SpellLightColour(missile._miAnimType);
			if (rgb != 0) {
				const int lightRadius = missile._mlid >= 0 ? Lights[missile._mlid].radius : 3;
				const int radius = std::min(16 * (lightRadius + 2), 140);
				const Point ground = targetBufferPosition + missile.position.offsetForRendering + Displacement { TILE_WIDTH / 2, -TILE_HEIGHT / 2 };
				dc::ChipGlow(out.region.x + ground.x, out.region.y + ground.y, radius, rgb, 0x78);
			}
		}
#endif
	}
}

/**
 * @brief Render a missile sprites for a given tile
 * @param out Output buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Output buffer coordinates
 * @param pre Is the sprite in the background
 */
void DrawMissile(const Surface &out, WorldTilePosition tilePosition, Point targetBufferPosition, bool pre, int lightTableIndex)
{
#ifdef __DREAMCAST__
	// (out of bounds: the map would find nothing there either)
	if (!InDungeonBounds(tilePosition) || ((MissileTileBits[tilePosition.x][tilePosition.y >> 3] >> (tilePosition.y & 7)) & 1) == 0)
		return;
#endif
	DC_DRAW_PART(Missiles);
	const auto it = MissilesAtRenderingTile.find(tilePosition);
	if (it == MissilesAtRenderingTile.end()) return;
	for (Missile *missile : it->second) {
		DrawMissilePrivate(out, *missile, targetBufferPosition, pre, lightTableIndex);
	}
}

/**
 * @brief Render a monster sprite
 * @param out Output buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Output buffer coordinates
 * @param monster Monster reference
 */
void DrawMonster(const Surface &out, Point tilePosition, Point targetBufferPosition, const Monster &monster, int lightTableIndex)
{
	if (!monster.animInfo.sprites) {
		Log("Draw Monster \"{}\": NULL Cel Buffer", monster.name());
		return;
	}

	const ClxSprite sprite = monster.animInfo.currentSprite();
	const uint8_t *typeTrn = TypeTrnOf(monster.type());

	if (!IsTileLit(tilePosition)) {
		if (typeTrn != nullptr)
			ClxDrawWithTypeTrn(out, targetBufferPosition, sprite, typeTrn, GetInfravisionTRN());
		else
			ClxDrawTRN(out, targetBufferPosition, sprite, GetInfravisionTRN());
		return;
	}
	uint8_t *trn = nullptr;
	if (monster.isUnique())
		trn = monster.uniqueMonsterTRN.get();
	if (monster.mode == MonsterMode::Petrified)
		trn = GetStoneTRN();
	if (MyPlayer->_pInfraFlag && lightTableIndex > 8)
		trn = GetInfravisionTRN();
	if (typeTrn != nullptr) {
		if (trn == nullptr && lightTableIndex != 0)
			trn = LightTables[lightTableIndex].data();
		ClxDrawWithTypeTrn(out, targetBufferPosition, sprite, typeTrn, trn);
	} else if (trn != nullptr) {
		ClxDrawTRN(out, targetBufferPosition, sprite, trn);
	} else {
		ClxDrawLight(out, targetBufferPosition, sprite, lightTableIndex);
	}
}

/**
 * @brief Helper for rendering a specific player icon (Mana Shield or Reflect)
 */
void DrawPlayerIconHelper(const Surface &out, MissileGraphicID missileGraphicId, Point position, const Player &player, bool infraVision, int lightTableIndex)
{
	const bool lighting = &player != MyPlayer;

	if (player.isWalking())
		position += GetOffsetForWalking(player.AnimInfo, player._pdir);

	position.x -= GetMissileSpriteData(missileGraphicId).animWidth2;

	const ClxSprite sprite = (*GetMissileSpriteData(missileGraphicId).sprites).list()[0];

	if (!lighting) {
		ClxDraw(out, position, sprite);
		return;
	}

	if (infraVision) {
		ClxDrawTRN(out, position, sprite, GetInfravisionTRN());
		return;
	}

	ClxDrawLight(out, position, sprite, lightTableIndex);
}

/**
 * @brief Helper for rendering player icons (Mana Shield and Reflect)
 * @param out Output buffer
 * @param player Player reference
 * @param position Output buffer coordinates
 * @param infraVision Should infravision be applied
 */
void DrawPlayerIcons(const Surface &out, const Player &player, Point position, bool infraVision, int lightTableIndex)
{
	if (player.pManaShield)
		DrawPlayerIconHelper(out, MissileGraphicID::ManaShield, position, player, infraVision, lightTableIndex);
	if (player.wReflections > 0)
		DrawPlayerIconHelper(out, MissileGraphicID::Reflect, position + Displacement { 0, 16 }, player, infraVision, lightTableIndex);
}

uint8_t GetPlayerOutlineColor(int id)
{
	static constexpr uint8_t PlayerOutlineColors[] = {
		OutlineColorsPlayer1,
		OutlineColorsPlayer2,
		OutlineColorsPlayer3,
		OutlineColorsPlayer4,
	};

	if (id < 0 || id >= static_cast<int>(SDL_arraysize(PlayerOutlineColors)))
		return OutlineColorsPlayer1;

	return PlayerOutlineColors[id];
}

/**
 * @brief Render a player sprite
 * @param out Output buffer
 * @param player Player reference
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Output buffer coordinates
 */
void DrawPlayer(const Surface &out, const Player &player, Point tilePosition, Point targetBufferPosition, int lightTableIndex)
{
	DC_DRAW_PART(Players);
	if (!IsTileLit(tilePosition) && !MyPlayer->_pInfraFlag && !MyPlayer->isOnArenaLevel() && leveltype != DTYPE_TOWN) {
		return;
	}

	const ClxSprite sprite = player.currentSprite();
	const Point spriteBufferPosition = targetBufferPosition + player.getRenderingOffset(sprite);

	if (&player == PlayerUnderCursor)
		ClxDrawOutlineSkipColorZero(out, GetPlayerOutlineColor(player.getId()), spriteBufferPosition, sprite);

	if (&player == MyPlayer && IsNoneOf(leveltype, DTYPE_NEST, DTYPE_CRYPT)) {
		ClxDraw(out, spriteBufferPosition, sprite);
		DrawPlayerIcons(out, player, targetBufferPosition, /*infraVision=*/false, lightTableIndex);
		return;
	}

	if (!IsTileLit(tilePosition) || ((MyPlayer->_pInfraFlag || MyPlayer->isOnArenaLevel()) && lightTableIndex > 8)) {
		ClxDrawTRN(out, spriteBufferPosition, sprite, GetInfravisionTRN());
		DrawPlayerIcons(out, player, targetBufferPosition, /*infraVision=*/true, lightTableIndex);
		return;
	}

	lightTableIndex = std::max(lightTableIndex - 5, 0);
	ClxDrawLight(out, spriteBufferPosition, sprite, lightTableIndex);
	DrawPlayerIcons(out, player, targetBufferPosition, /*infraVision=*/false, lightTableIndex);
}

/**
 * @brief Render a player sprite
 * @param out Output buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Output buffer coordinates
 */
void DrawDeadPlayer(const Surface &out, Point tilePosition, Point targetBufferPosition, int lightTableIndex)
{
	DC_DRAW_PART(Players);
	dFlags[tilePosition.x][tilePosition.y] &= ~DungeonFlag::DeadPlayer;

	for (const Player &player : Players) {
		if (player.plractive && player.hasNoLife() && player.isOnActiveLevel() && player.position.tile == tilePosition) {
			dFlags[tilePosition.x][tilePosition.y] |= DungeonFlag::DeadPlayer;
			const Point playerRenderPosition { targetBufferPosition };
			DrawPlayer(out, player, tilePosition, playerRenderPosition, lightTableIndex);
		}
	}
}

/**
 * @brief Render an object sprite
 * @param out Output buffer
 * @param objectToDraw Dungeone object to draw
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Output buffer coordinates
 * @param pre Is the sprite in the background
 */
void DrawObject(const Surface &out, const Object &objectToDraw, Point tilePosition, Point targetBufferPosition, int lightTableIndex)
{
	DC_DRAW_PART(Objects);
	const ClxSprite sprite = objectToDraw.currentSprite();

	const Point screenPosition = targetBufferPosition + objectToDraw.getRenderingOffset(sprite, tilePosition);

#ifdef __DREAMCAST__
	if (&objectToDraw == ObjectUnderCursor || dc::TestOutlineAll) {
#else
	if (&objectToDraw == ObjectUnderCursor) {
#endif
		ClxDrawOutlineSkipColorZero(out, OutlineColorsObject, screenPosition, sprite);
	}
	if (objectToDraw.applyLighting) {
		ClxDrawLight(out, screenPosition, sprite, lightTableIndex);
	} else {
		ClxDraw(out, screenPosition, sprite);
	}
}

static void DrawDungeon(const Surface & /*out*/, const Lightmap & /*lightmap*/, Point /*tilePosition*/, Point /*targetBufferPosition*/);

#ifdef __DREAMCAST__
/** This frame's floor goes to the video chip. */
bool ChipFloorNow = false;
/** This frame's solid wall pieces go to the video chip. */
bool ChipWallNow = false;
/**
 * Smooth lighting: the light of the cell being drawn (DrawCell) in quarters of a level, for its
 * wall pieces; -1: its own level. The mean of the light at the tile's four points as the floor
 * has it (DrawFloorTile), so a wall changes by a fraction of a level as the light moves, in step
 * with the floor next to it, where its tile's own level steps a whole one at once. Worked out
 * for the first piece the cell hands over (most cells have none): ChipWallShadeUnknown until then.
 */
constexpr int ChipWallShadeUnknown = -2;
int ChipWallShade = -1;
Point ChipWallTilePosition;

int ChipWallShadeNow()
{
	if (ChipWallShade == ChipWallShadeUnknown) {
		const int x = ChipWallTilePosition.x;
		const int y = ChipWallTilePosition.y;
		if (!dc::ChipSmoothLight() || x <= 0 || y <= 0 || x >= MAXDUNX - 1 || y >= MAXDUNY - 1)
			return ChipWallShade = -1;
		// (the four points' sums added up: the tile four times, its sides twice, its corners once)
		const int sum = 4 * dLight[x][y] + 2 * (dLight[x - 1][y] + dLight[x + 1][y] + dLight[x][y - 1] + dLight[x][y + 1])
		    + dLight[x - 1][y - 1] + dLight[x + 1][y - 1] + dLight[x - 1][y + 1] + dLight[x + 1][y + 1];
		ChipWallShade = (sum + 2) / 4;
	}
	return ChipWallShade;
}

/** Which pixels of a tile a texture holds: all, or one of the two parts of a piece that is half see-through. */
enum ChipTilePart : uint8_t {
	ChipWhole,
	ChipSolidPart,
	ChipSeeThroughPart,
};

/**
 * A floor triangle's texture for the chip's solid list (dc::ChipFloorSolidAdd): every key-colour
 * texel round the shape takes the colour of the nearest one of the shape in its row (rows with
 * none, the nearest row's), so that a pixel at the shape's edge never reads the key colour.
 */
void PadTileShape(OwnedSurface &tile)
{
	int firstFull = -1;
	for (int y = 0; y < 32; y++) {
		uint8_t *row = tile.at(0, y);
		int first = 0;
		while (first < 32 && row[first] == dc::ChipKeyColour)
			first++;
		if (first == 32)
			continue;
		int last = 31;
		while (row[last] == dc::ChipKeyColour)
			last--;
		std::memset(row, row[first], first);
		std::memset(row + last + 1, row[last], 31 - last);
		if (firstFull < 0)
			firstFull = y;
		// (empty rows above this one: copies of it)
		for (int above = y - 1; above >= 0 && *tile.at(0, above) == dc::ChipKeyColour && *tile.at(31, above) == dc::ChipKeyColour; above--)
			std::memcpy(tile.at(0, above), row, 32);
	}
	if (firstFull < 0)
		return;
	// (empty rows below the last one with pixels: copies of it)
	for (int y = 1; y < 32; y++) {
		if (*tile.at(0, y) == dc::ChipKeyColour && *tile.at(31, y) == dc::ChipKeyColour)
			std::memcpy(tile.at(0, y), tile.at(0, y - 1), 32);
	}
}

/**
 * The texture slot of a tile in a light, its pixels made if the chip does not have them. -1: no room.
 * @param maskType Left or Right with a part other than ChipWhole: which half is the see-through one
 * @param padded for the chip's solid list: the texels round the shape coloured too (PadTileShape)
 */
int ChipTileSlot(const Lightmap &lightmap, TileType type, const uint8_t *src, int_fast16_t height, int bottomRow, const uint8_t *tbl,
    ChipTilePart part = ChipWhole, MaskType maskType = MaskType::Solid, bool padded = false)
{
	bool needsPixels = false;
	// (light tables are 256 bytes each: a table's address plus 1 to 5 names nothing else)
	const int slot = dc::ChipFloorSlot(src, tbl + (padded ? 5 : (part == ChipWhole ? 0 : (maskType == MaskType::Left ? 0 : 2) + part)), &needsPixels);
	if (slot >= 0 && needsPixels) {
		DC_DRAW_PART(TileMake);
		static OwnedSurface tile { 32, 32 };
		for (int y = 0; y < 32; y++)
			std::memset(tile.at(0, y), dc::ChipKeyColour, 32);
		// (painted into a buffer of its own, not into the view)
		const bool marking = dc::ChipMarkOn;
		dc::ChipMarkOn = false;
		RenderTileFrame(tile, lightmap, Point { 0, bottomRow }, type, src, height, MaskType::Solid, tbl);
		dc::ChipMarkOn = marking;
		if (part != ChipWhole) {
			// From the 17th row up (counted from the bottom) the see-through part grows by two
			// pixels a row: from the left edge (Left) or from the right edge (Right). See
			// PrefixIncrement in dun_render.cpp.
			for (int y = 0; y < 32; y++) {
				const int seeThrough = y > 16 ? 2 * (y - 16) : 0;
				uint8_t *row = tile.at(0, 31 - y);
				int from = 0;
				int to = 32;
				if ((maskType == MaskType::Left) == (part == ChipSolidPart))
					to = maskType == MaskType::Left ? seeThrough : 32 - seeThrough;
				else
					from = maskType == MaskType::Left ? seeThrough : 32 - seeThrough;
				// (from..to is what this texture does not hold)
				if (to > from)
					std::memset(row + from, dc::ChipKeyColour, to - from);
			}
		}
		if (padded)
			PadTileShape(tile);
		dc::ChipFloorStore(slot, tile.at(0, 0), tile.pitch());
	}
	return slot;
}

/**
 * One floor triangle to the video chip instead of into the frame (dc_video.h).
 * @return false: the chip has no room for it this frame, paint it as usual
 */
bool ChipFloorTriangle(const Surface &out, const Lightmap &lightmap, Point position, TileType type, const uint8_t *src, const uint8_t *tbl, const uint8_t *corners = nullptr)
{
	// a tile in full darkness is black: nothing to draw, the background shows
	if (lightmap.isFullyDarkLightTable(tbl))
		return true;
	// (lit by the chip: the tile at full light, darkened by the chip)
	const int light = dc::ChipLightLevel(tbl);
	const uint8_t *const table = light >= 0 ? LightTables[0].data() : tbl;
	// as its own shape on the chip's solid list where there is room (dc::ChipFloorSolidAdd)
	if (dc::ChipFloorSolidWanted()) {
		const int slot = ChipTileSlot(lightmap, type, src, DunFrameTriangleHeight, 31, table, ChipWhole, MaskType::Solid, /*padded=*/true);
		if (slot >= 0 && dc::ChipFloorSolidAdd(slot, out.region.x + position.x, out.region.y + position.y - 31, type == TileType::RightTriangle, std::max(light, 0), light >= 0 ? corners : nullptr))
			return true;
	}
	const int slot = ChipTileSlot(lightmap, type, src, DunFrameTriangleHeight, 31, table);
	if (slot < 0)
		return false;
	return dc::ChipFloorAdd(slot, out.region.x + position.x, out.region.y + position.y - 31, std::max(light, 0), light >= 0 ? corners : nullptr);
}

/**
 * One solid wall piece to the video chip instead of into the frame. Where something was painted
 * into the frame before (a monster further back, a piece the processor had to paint), the
 * piece's shape is filled with the key colour there: that lies behind this piece and must not
 * show through it.
 * @param position of its bottom row, as for RenderTileFrame
 * @param seeThrough the chip mixes it half and half with the tiles behind it. What the processor
 * painted there earlier stays as it is, in front (a monster behind a see-through wall is not
 * dimmed by it, as it is when the processor does the mixing).
 * @return false: paint it as usual (no room, or in full darkness, where painting is a plain fill)
 */
bool ChipWallTile(const Surface &out, const Lightmap &lightmap, Point position, TileType type, const uint8_t *src, int_fast16_t height, const uint8_t *tbl,
    bool seeThrough = false, ChipTilePart part = ChipWhole, MaskType maskType = MaskType::Solid)
{
	// (a 16-row piece, foliage, sits in the upper half of its texture)
	const int bottomRow = height <= 16 ? 15 : 31;
	const int top = position.y - bottomRow;
	if (position.x + 32 <= 0 || position.x >= out.w() || position.y < 0 || top >= out.h())
		return true; // out of view: nothing to paint either
	if (lightmap.isFullyDarkLightTable(tbl)) {
		dc::ChipWallCounts[0]++;
		return false;
	}
	const int light = dc::ChipLightLevel(tbl);
	const int slot = ChipTileSlot(lightmap, type, src, height, bottomRow, light >= 0 ? LightTables[0].data() : tbl, part, maskType);
	if (slot < 0)
		return false;
	const int x = out.region.x + position.x;
	const int y = out.region.y + top;
	if (!dc::ChipWallAdd(slot, x, y, seeThrough, std::max(light, 0), light >= 0 ? ChipWallShadeNow() : -1))
		return false;
	if (seeThrough) {
		dc::ChipWallCounts[3]++;
	} else if (dc::ChipIsTouched(x, y, x + 31, y + 31)) {
		dc::ChipWallCounts[2]++;
		DC_DRAW_PART(WallKey);
		RenderTileShape(out, lightmap, position, type, src, height, dc::ChipKeyColour, maskType);
	}
	return true;
}

/** A wall piece of a cell (see RenderTile). */
bool ChipWallPiece(const Surface &out, const Lightmap &lightmap, Point position, LevelCelBlock levelCelBlock, MaskType maskType, const uint8_t *tbl)
{
	if (!ChipWallNow)
		return false;
	const TileType tileType = levelCelBlock.type();
	const uint8_t *src = GetDunFrame(pDungeonCels.get(), levelCelBlock.frame());
	const int_fast16_t height = (tileType == TileType::LeftTriangle || tileType == TileType::RightTriangle) ? DunFrameTriangleHeight : DunFrameHeight;
	if (maskType == MaskType::Left || maskType == MaskType::Right) {
		// half see-through: its solid part as a solid piece, the rest as a see-through one
		// (in full darkness the processor paints it, as it does every dark piece)
		if (lightmap.isFullyDarkLightTable(tbl) || position.y < 0 || position.y - 31 >= out.h() || position.x + 32 <= 0 || position.x >= out.w())
			return false;
		dc::ChipWallCounts[1]++;
		return ChipWallTile(out, lightmap, position, tileType, src, height, tbl, /*seeThrough=*/false, ChipSolidPart, maskType)
		    && ChipWallTile(out, lightmap, position, tileType, src, height, tbl, /*seeThrough=*/true, ChipSeeThroughPart, maskType);
	}
	return ChipWallTile(out, lightmap, position, tileType, src, height, tbl, maskType == MaskType::Transparent);
}

/** The foliage of a floor tile (see RenderTileFoliage). */
bool ChipWallFoliage(const Surface &out, const Lightmap &lightmap, Point position, LevelCelBlock levelCelBlock, const uint8_t *tbl)
{
	if (!ChipWallNow)
		return false;
	return ChipWallTile(out, lightmap, Point { position.x, position.y - 16 }, TileType::TransparentSquare,
	    GetDunFrameFoliage(pDungeonCels.get(), levelCelBlock.frame()), /*height=*/16, tbl);
}
#endif

/**
 * @brief Render a cell
 * @param out Target buffer
 * @param lightmap Per-pixel light buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Target buffer coordinates
 */
void DrawCell(const Surface &out, const Lightmap lightmap, Point tilePosition, Point targetBufferPosition, int lightTableIndex)
{
	const uint16_t levelPieceId = dPiece[tilePosition.x][tilePosition.y];
	const MICROS *pMap = &DPieceMicros[levelPieceId];

	const uint8_t *tbl = LightTables[lightTableIndex].data();
	const uint8_t *foliageTbl = tbl;
#ifdef __DREAMCAST__
	// (two stores a cell: anything more here is paid by every cell, wall or not)
	ChipWallShade = ChipWallShadeUnknown;
	ChipWallTilePosition = tilePosition;
#endif
#ifdef _DEBUG
	int walkpathIdx = -1;
	Point originalTargetBufferPosition;
	if (DebugPath) {
		walkpathIdx = MyPlayer->GetPositionPathIndex(tilePosition);
		if (walkpathIdx != -1) {
			originalTargetBufferPosition = targetBufferPosition;
			tbl = GetPauseTRN();
		}
	}
#endif

	bool transparency = TileHasAny(tilePosition, TileProperties::Transparent) && TransList[dTransVal[tilePosition.x][tilePosition.y]];
#ifdef _DEBUG
	if ((SDL_GetModState() & SDL_KMOD_ALT) != 0) {
		transparency = false;
	}
#endif

	const auto getFirstTileMaskLeft = [=](TileType tile) -> MaskType {
		if (transparency) {
			switch (tile) {
			case TileType::LeftTrapezoid:
			case TileType::TransparentSquare:
				return TileHasAny(tilePosition, TileProperties::TransparentLeft)
				    ? MaskType::Left
				    : MaskType::Solid;
			case TileType::LeftTriangle:
				return MaskType::Solid;
			default:
				return MaskType::Transparent;
			}
		}
		return MaskType::Solid;
	};

	const auto getFirstTileMaskRight = [=](TileType tile) -> MaskType {
		if (transparency) {
			switch (tile) {
			case TileType::RightTrapezoid:
			case TileType::TransparentSquare:
				return TileHasAny(tilePosition, TileProperties::TransparentRight)
				    ? MaskType::Right
				    : MaskType::Solid;
			case TileType::RightTriangle:
				return MaskType::Solid;
			default:
				return MaskType::Transparent;
			}
		}
		return MaskType::Solid;
	};

	// Create a special lightmap buffer to bleed light up walls
	uint8_t lightmapBuffer[TILE_WIDTH * TILE_HEIGHT];
	const Lightmap bleedLightmap = Lightmap::bleedUp(*GetOptions().Graphics.perPixelLighting, lightmap, targetBufferPosition, lightmapBuffer);

	// If the first micro tile is a floor tile, it may be followed
	// by foliage which should be rendered now.
	const bool isFloor = IsFloor(tilePosition);
	if (const LevelCelBlock levelCelBlock { pMap->mt[0] }; levelCelBlock.hasValue()) {
		const TileType tileType = levelCelBlock.type();
		if (!isFloor || tileType == TileType::TransparentSquare) {
			if (isFloor && tileType == TileType::TransparentSquare) {
#ifdef __DREAMCAST__
				if (!ChipWallFoliage(out, bleedLightmap, targetBufferPosition, levelCelBlock, foliageTbl))
#endif
				{
					DC_DRAW_PART(WallPaint);
					RenderTileFoliage(out, bleedLightmap, targetBufferPosition,
					    pDungeonCels.get(), levelCelBlock, foliageTbl);
				}
			} else {
#ifdef __DREAMCAST__
				if (!ChipWallPiece(out, bleedLightmap, targetBufferPosition, levelCelBlock, getFirstTileMaskLeft(tileType), tbl))
#endif
				{
					DC_DRAW_PART(WallPaint);
					RenderTile(out, bleedLightmap, targetBufferPosition,
					    pDungeonCels.get(), levelCelBlock, getFirstTileMaskLeft(tileType), tbl);
				}
			}
		}
	}
	if (const LevelCelBlock levelCelBlock { pMap->mt[1] }; levelCelBlock.hasValue()) {
		const TileType tileType = levelCelBlock.type();
		if (!isFloor || tileType == TileType::TransparentSquare) {
			if (isFloor && tileType == TileType::TransparentSquare) {
#ifdef __DREAMCAST__
				if (!ChipWallFoliage(out, bleedLightmap, targetBufferPosition + RightFrameDisplacement, levelCelBlock, foliageTbl))
#endif
				{
					DC_DRAW_PART(WallPaint);
					RenderTileFoliage(out, bleedLightmap, targetBufferPosition + RightFrameDisplacement,
					    pDungeonCels.get(), levelCelBlock, foliageTbl);
				}
			} else {
#ifdef __DREAMCAST__
				if (!ChipWallPiece(out, bleedLightmap, targetBufferPosition + RightFrameDisplacement, levelCelBlock, getFirstTileMaskRight(tileType), tbl))
#endif
				{
					DC_DRAW_PART(WallPaint);
					RenderTile(out, bleedLightmap, targetBufferPosition + RightFrameDisplacement,
					    pDungeonCels.get(), levelCelBlock, getFirstTileMaskRight(tileType), tbl);
				}
			}
		}
	}
	targetBufferPosition.y -= TILE_HEIGHT;

	for (uint_fast8_t i = 2, n = MicroTileLen; i < n; i += 2) {
#ifdef __DREAMCAST__
		// A piece wholly above the view shows nothing, nor does any above it; one wholly below the
		// view shows nothing either (the rows past the bottom are walked for their tall walls).
		if (targetBufferPosition.y < 0)
			break;
		if (targetBufferPosition.y - (TILE_HEIGHT - 1) >= out.h()) {
			targetBufferPosition.y -= TILE_HEIGHT;
			continue;
		}
#endif
		{
			const LevelCelBlock levelCelBlock { pMap->mt[i] };
			if (levelCelBlock.hasValue()) {
#ifdef __DREAMCAST__
				if (!ChipWallPiece(out, bleedLightmap, targetBufferPosition, levelCelBlock, transparency ? MaskType::Transparent : MaskType::Solid, foliageTbl))
#endif
				{
					DC_DRAW_PART(WallPaint);
					RenderTile(out, bleedLightmap, targetBufferPosition,
					    pDungeonCels.get(), levelCelBlock,
					    transparency ? MaskType::Transparent : MaskType::Solid, foliageTbl);
				}
			}
		}
		{
			const LevelCelBlock levelCelBlock { pMap->mt[i + 1] };
			if (levelCelBlock.hasValue()) {
#ifdef __DREAMCAST__
				if (!ChipWallPiece(out, bleedLightmap, targetBufferPosition + RightFrameDisplacement, levelCelBlock, transparency ? MaskType::Transparent : MaskType::Solid, foliageTbl))
#endif
				{
					DC_DRAW_PART(WallPaint);
					RenderTile(out, bleedLightmap, targetBufferPosition + RightFrameDisplacement,
					    pDungeonCels.get(), levelCelBlock,
					    transparency ? MaskType::Transparent : MaskType::Solid, foliageTbl);
				}
			}
		}
		targetBufferPosition.y -= TILE_HEIGHT;
	}

#ifdef _DEBUG
	if (DebugPath && walkpathIdx != -1) {
		DrawString(out, StrCat(walkpathIdx),
		    Rectangle(originalTargetBufferPosition + Displacement { 0, -TILE_HEIGHT }, Size { TILE_WIDTH, TILE_HEIGHT }),
		    TextRenderOptions {
		        .flags = UiFlags::AlignCenter | UiFlags::VerticalCenter
		            | (IsTileSolid(tilePosition) ? UiFlags::ColorYellow : UiFlags::ColorWhite) });
	}
#endif
}

/**
 * @brief Render a floor tile.
 * @param out Target buffer
 * @param lightmap Per-pixel light buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Target buffer coordinate
 */
void DrawFloorTile(const Surface &out, const Lightmap &lightmap, Point tilePosition, Point targetBufferPosition)
{
	const int lightTableIndex = dLight[tilePosition.x][tilePosition.y];

	const uint8_t *tbl = LightTables[lightTableIndex].data();
#ifdef _DEBUG
	if (DebugPath && MyPlayer->GetPositionPathIndex(tilePosition) != -1)
		tbl = GetPauseTRN();
#endif

	const uint16_t levelPieceId = dPiece[tilePosition.x][tilePosition.y];
#ifdef __DREAMCAST__
	// Smooth lighting: the light at the tile's four points, each where four tiles meet (the sum of
	// their levels). The left piece runs from the west point to the top and bottom ones, the right
	// piece from those to the east point (its outer corners take the side point's light).
	uint8_t leftCorners[4];
	uint8_t rightCorners[4];
	const bool smooth = ChipFloorNow && dc::ChipSmoothLight();
	if (smooth) {
		// the 3x3 tiles round it, read once (n[dx + 1][dy + 1])
		int n[3][3];
		const bool inside = tilePosition.x > 0 && tilePosition.y > 0 && tilePosition.x < MAXDUNX - 1 && tilePosition.y < MAXDUNY - 1;
		for (int dx = -1; dx <= 1; dx++) {
			for (int dy = -1; dy <= 1; dy++) {
				const int x = inside ? tilePosition.x + dx : std::clamp(tilePosition.x + dx, 0, MAXDUNX - 1);
				const int y = inside ? tilePosition.y + dy : std::clamp(tilePosition.y + dy, 0, MAXDUNY - 1);
				n[dx + 1][dy + 1] = dLight[x][y];
			}
		}
		const int here = n[1][1];
		const auto top = static_cast<uint8_t>(here + n[0][1] + n[1][0] + n[0][0]);
		const auto west = static_cast<uint8_t>(here + n[0][1] + n[1][2] + n[0][2]);
		const auto bottom = static_cast<uint8_t>(here + n[2][1] + n[1][2] + n[2][2]);
		const auto east = static_cast<uint8_t>(here + n[2][1] + n[1][0] + n[2][0]);
		leftCorners[0] = west;
		leftCorners[1] = top;
		leftCorners[2] = west;
		leftCorners[3] = bottom;
		rightCorners[0] = top;
		rightCorners[1] = east;
		rightCorners[2] = bottom;
		rightCorners[3] = east;
	}
#endif
	{
		const LevelCelBlock levelCelBlock { DPieceMicros[levelPieceId].mt[0] };
		if (levelCelBlock.hasValue()) {
#ifdef __DREAMCAST__
			if (!ChipFloorNow || !ChipFloorTriangle(out, lightmap, targetBufferPosition, TileType::LeftTriangle, GetDunFrame(pDungeonCels.get(), levelCelBlock.frame()), tbl, smooth ? leftCorners : nullptr))
#endif
			RenderTileFrame(out, lightmap, targetBufferPosition, TileType::LeftTriangle,
			    GetDunFrame(pDungeonCels.get(), levelCelBlock.frame()), DunFrameTriangleHeight, MaskType::Solid, tbl);
		}
	}
	{
		const LevelCelBlock levelCelBlock { DPieceMicros[levelPieceId].mt[1] };
		if (levelCelBlock.hasValue()) {
#ifdef __DREAMCAST__
			if (!ChipFloorNow || !ChipFloorTriangle(out, lightmap, targetBufferPosition + RightFrameDisplacement, TileType::RightTriangle, GetDunFrame(pDungeonCels.get(), levelCelBlock.frame()), tbl, smooth ? rightCorners : nullptr))
#endif
			RenderTileFrame(out, lightmap, targetBufferPosition + RightFrameDisplacement, TileType::RightTriangle,
			    GetDunFrame(pDungeonCels.get(), levelCelBlock.frame()), DunFrameTriangleHeight, MaskType::Solid, tbl);
		}
	}
}

/**
 * @brief Draw item for a given tile
 * @param out Output buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Output buffer coordinates
 * @param pre Is the sprite in the background
 */
void DrawItem(const Surface &out, int8_t itemIndex, Point targetBufferPosition, int lightTableIndex)
{
	DC_DRAW_PART(Items);
	const Item &item = Items[itemIndex];
	const ClxSprite sprite = item.AnimInfo.currentSprite();
	const Point position = targetBufferPosition + item.getRenderingOffset(sprite);
	if (!IsPlayerInStore() && (itemIndex == pcursitem || AutoMapShowItems)) {
		ClxDrawOutlineSkipColorZero(out, GetOutlineColor(item, false), position, sprite);
	}
	ClxDrawLight(out, position, sprite, lightTableIndex);
	if (item.AnimInfo.isLastFrame() || item._iCurs == ICURS_MAGIC_ROCK)
		AddItemToLabelQueue(itemIndex, position);
}

/**
 * @brief Check if and how a monster should be rendered
 * @param out Output buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Output buffer coordinates
 */
void DrawMonsterHelper(const Surface &out, Point tilePosition, Point targetBufferPosition, int lightTableIndex)
{
	DC_DRAW_PART(Monsters);
	int mi = dMonster[tilePosition.x][tilePosition.y];

	mi = std::abs(mi) - 1;

	if (leveltype == DTYPE_TOWN) {
		auto &towner = Towners[mi];
		const Point position = targetBufferPosition + towner.getRenderingOffset();
		const ClxSprite sprite = towner.currentSprite();
		if (mi == pcursmonst) {
			ClxDrawOutlineSkipColorZero(out, OutlineColorsTowner, position, sprite);
		}
		ClxDraw(out, position, sprite);
		return;
	}

	if (!IsTileLit(tilePosition) && !(MyPlayer->_pInfraFlag && IsFloor(tilePosition))) {
		return;
	}

	if (static_cast<size_t>(mi) >= MaxMonsters) {
		Log("Draw Monster: tried to draw illegal monster {}", mi);
		return;
	}

	const auto &monster = Monsters[mi];
	if ((monster.flags & MFLAG_HIDDEN) != 0) {
		return;
	}

	const ClxSprite sprite = monster.animInfo.currentSprite();
	const Displacement offset = monster.getRenderingOffset(sprite);

	const Point monsterRenderPosition = targetBufferPosition + offset;
	if (mi == pcursmonst) {
		ClxDrawOutlineSkipColorZero(out, OutlineColorsMonster, monsterRenderPosition, sprite);
	}
	DrawMonster(out, tilePosition, monsterRenderPosition, monster, lightTableIndex);
}

/**
 * @brief Render object sprites
 * @param out Target buffer
 * @param lightmap Per-pixel light buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Target buffer coordinates
 */
#ifdef __DREAMCAST__
/**
 * This frame's tiles with anything on them besides their cell (DrawDungeon): a corpse, an item,
 * an object, a hero, a monster, a missile, an arch. Each tile in view used to ask each of those
 * tables in turn; the view walks them a tile across and up at a time, 112 bytes apart, so on the
 * console nearly every one of those reads waited for memory (the cells' "mem wait"). Here each
 * table is read once a frame, a row at a time, over the area the view walks (MarkBusyTiles).
 */
uint8_t TileBusyBits[MAXDUNX][(MAXDUNY + 7) / 8];
bool TileBusyKnown = false;
} // namespace
/** Test switch (script `X 16384` turns it off): every tile asks every table, as before. */
bool DcBusyMapWanted = true;
namespace {

/** The area DrawTileContent walks from `tilePosition`, `rows` rows (its own count) of `columns`. */
void MarkBusyTiles(Point tilePosition, int rows, int columns)
{
	int x0 = MAXDUNX;
	int x1 = -1;
	int y0 = MAXDUNY;
	int y1 = -1;
	for (int i = 0; i < rows; i++) {
		x0 = std::min(x0, tilePosition.x);
		x1 = std::max(x1, tilePosition.x + columns - 1);
		y0 = std::min(y0, tilePosition.y - (columns - 1));
		y1 = std::max(y1, tilePosition.y);
		if ((i & 1) != 0) {
			tilePosition.x++;
			columns--;
		} else {
			tilePosition.y++;
			columns++;
		}
	}
	// (and the tile east of each, drawn first behind a wall)
	x1++;
	y0--;
	x0 = std::max(x0, 0);
	y0 = std::max(y0, 0);
	x1 = std::min(x1, MAXDUNX - 1);
	y1 = std::min(y1, MAXDUNY - 1);
	std::memset(TileBusyBits, 0, sizeof(TileBusyBits));
	TileBusyKnown = DcBusyMapWanted;
	if (x0 > x1 || y0 > y1)
		return;
	const auto mark = [&](int x, int y) { TileBusyBits[x][y >> 3] |= static_cast<uint8_t>(1U << (y & 7)); };
	// one table at a time (read together, tables a multiple of the cache apart would take turns
	// throwing each other out of it)
	const auto scan = [&](const auto &table) {
		for (int x = x0; x <= x1; x++) {
			const auto *row = table[x];
			for (int y = y0; y <= y1; y++) {
				if (row[y] != 0)
					mark(x, y);
			}
		}
	};
	scan(dCorpse);
	scan(dItem);
	scan(dObject);
	scan(dPlayer);
	scan(dMonster);
	for (int x = x0; x <= x1; x++) {
		for (int y = y0; y <= y1; y++) {
			if (HasAnyOf(dFlags[x][y], DungeonFlag::DeadPlayer))
				mark(x, y);
		}
	}
	// arches: in town a tree's leaves are drawn at the tile one down and right of theirs
	const int shift = leveltype == DTYPE_TOWN ? 1 : 0;
	for (int x = x0; x <= x1; x++) {
		for (int y = y0; y <= y1; y++) {
			if (dSpecial[x][y] != 0 && x + shift < MAXDUNX && y + shift < MAXDUNY)
				mark(x + shift, y + shift);
		}
	}
	for (int x = x0; x <= x1; x++) {
		for (int i = 0; i < (MAXDUNY + 7) / 8; i++)
			TileBusyBits[x][i] |= MissileTileBits[x][i];
	}
}
#endif

void DrawDungeon(const Surface &out, const Lightmap &lightmap, Point tilePosition, Point targetBufferPosition)
{
	assert(InDungeonBounds(tilePosition));
	const int lightTableIndex = dLight[tilePosition.x][tilePosition.y];

	DrawCell(out, lightmap, tilePosition, targetBufferPosition, lightTableIndex);
#ifdef __DREAMCAST__
	if (TileBusyKnown && ((TileBusyBits[tilePosition.x][tilePosition.y >> 3] >> (tilePosition.y & 7)) & 1) == 0)
		return;
#endif

	const int8_t bDead = dCorpse[tilePosition.x][tilePosition.y];
	const int8_t bMap = dTransVal[tilePosition.x][tilePosition.y];

#ifdef _DEBUG
	if (DebugVision && IsTileLit(tilePosition)) {
		ClxDraw(out, targetBufferPosition, (*pSquareCel)[0]);
	}
#endif

	if (MissilePreFlag) {
		DrawMissile(out, tilePosition, targetBufferPosition, true, lightTableIndex);
	}

	if (lightTableIndex < LightsMax && bDead != 0) {
		const Corpse &corpse = Corpses[(bDead & 0x1F) - 1];
		const Point position { targetBufferPosition.x - CalculateSpriteTileCenterX(corpse.width), targetBufferPosition.y };
		const ClxSprite sprite = corpse.spritesForDirection(static_cast<Direction>((bDead >> 5) & 7))[corpse.frame];
		if (corpse.typeTrn != nullptr) {
			const uint8_t *outer = nullptr;
			if (corpse.translationPaletteIndex != 0)
				outer = Monsters[corpse.translationPaletteIndex - 1].uniqueMonsterTRN.get();
			else if (lightTableIndex != 0)
				outer = LightTables[lightTableIndex].data();
			ClxDrawWithTypeTrn(out, position, sprite, corpse.typeTrn, outer);
		} else if (corpse.translationPaletteIndex != 0) {
			const uint8_t *trn = Monsters[corpse.translationPaletteIndex - 1].uniqueMonsterTRN.get();
			ClxDrawTRN(out, position, sprite, trn);
		} else {
			ClxDrawLight(out, position, sprite, lightTableIndex);
		}
	}

	const int8_t bItem = dItem[tilePosition.x][tilePosition.y];
	const Object *object = lightTableIndex < LightsMax
	    ? FindObjectAtPosition(tilePosition)
	    : nullptr;
	if (object != nullptr && object->_oPreFlag) {
		DrawObject(out, *object, tilePosition, targetBufferPosition, lightTableIndex);
	}
	if (bItem > 0 && !Items[bItem - 1]._iPostDraw) {
		DrawItem(out, static_cast<int8_t>(bItem - 1), targetBufferPosition, lightTableIndex);
	}

	if (TileContainsDeadPlayer(tilePosition)) {
		DrawDeadPlayer(out, tilePosition, targetBufferPosition, lightTableIndex);
	}
	Player *player = PlayerAtPosition(tilePosition);
	if (player != nullptr) {
		const uint8_t pid = player->getId();
		assert(pid < MAX_PLRS);
		int playerId = static_cast<int>(pid) + 1;
		// If sprite is moving southwards or east, we want to draw it offset from the tile it's moving to, so we need negative ID
		// This respests the order that tiles are drawn. By using the negative id, we ensure that the sprite is drawn with priority
		if (player->_pmode == PM_WALK_SOUTHWARDS || (player->_pmode == PM_WALK_SIDEWAYS && player->_pdir == Direction::East))
			playerId = -playerId;
		if (dPlayer[tilePosition.x][tilePosition.y] == playerId) {
			auto tempTilePosition = tilePosition;
			auto tempTargetBufferPosition = targetBufferPosition;

			// Offset the sprite to the tile it's moving from
			if (player->_pmode == PM_WALK_SOUTHWARDS) {
				switch (player->_pdir) {
				case Direction::SouthWest:
					tempTargetBufferPosition += { TILE_WIDTH / 2, -TILE_HEIGHT / 2 };
					break;
				case Direction::South:
					tempTargetBufferPosition += { 0, -TILE_HEIGHT };
					break;
				case Direction::SouthEast:
					tempTargetBufferPosition += { -TILE_WIDTH / 2, -TILE_HEIGHT / 2 };
					break;
				default:
					DVL_UNREACHABLE();
				}
				tempTilePosition += Opposite(player->_pdir);
			} else if (player->_pmode == PM_WALK_SIDEWAYS && player->_pdir == Direction::East) {
				tempTargetBufferPosition += { -TILE_WIDTH, 0 };
				tempTilePosition += Opposite(player->_pdir);
			}
			DrawPlayer(out, *player, tempTilePosition, tempTargetBufferPosition, lightTableIndex);
		}
	}

	Monster *monster = FindMonsterAtPosition(tilePosition);
	if (monster != nullptr) {
		auto mid = monster->getId();
		assert(mid < MaxMonsters);
		int monsterId = static_cast<int>(mid) + 1;
		// If sprite is moving southwards or east, we want to draw it offset from the tile it's moving to, so we need negative ID
		// This respests the order that tiles are drawn. By using the negative id, we ensure that the sprite is drawn with priority
		if (monster->mode == MonsterMode::MoveSouthwards || (monster->mode == MonsterMode::MoveSideways && monster->direction == Direction::East))
			monsterId = -monsterId;
		if (dMonster[tilePosition.x][tilePosition.y] == monsterId) {
			auto tempTilePosition = tilePosition;
			auto tempTargetBufferPosition = targetBufferPosition;

			// Offset the sprite to the tile it's moving from
			if (monster->mode == MonsterMode::MoveSouthwards) {
				switch (monster->direction) {
				case Direction::SouthWest:
					tempTargetBufferPosition += { TILE_WIDTH / 2, -TILE_HEIGHT / 2 };
					break;
				case Direction::South:
					tempTargetBufferPosition += { 0, -TILE_HEIGHT };
					break;
				case Direction::SouthEast:
					tempTargetBufferPosition += { -TILE_WIDTH / 2, -TILE_HEIGHT / 2 };
					break;
				default:
					DVL_UNREACHABLE();
				}
				tempTilePosition += Opposite(monster->direction);
			} else if (monster->mode == MonsterMode::MoveSideways && monster->direction == Direction::East) {
				tempTargetBufferPosition += { -TILE_WIDTH, 0 };
				tempTilePosition += Opposite(monster->direction);
			}
			DrawMonsterHelper(out, tempTilePosition, tempTargetBufferPosition, lightTableIndex);
		}
	}

	DrawMissile(out, tilePosition, targetBufferPosition, false, lightTableIndex);

	if (object != nullptr && !object->_oPreFlag) {
		DrawObject(out, *object, tilePosition, targetBufferPosition, lightTableIndex);
	}
	if (bItem > 0 && Items[bItem - 1]._iPostDraw) {
		DrawItem(out, static_cast<int8_t>(bItem - 1), targetBufferPosition, lightTableIndex);
	}

	if (leveltype != DTYPE_TOWN) {
		const bool perPixelLighting = *GetOptions().Graphics.perPixelLighting;
		const int8_t bArch = dSpecial[tilePosition.x][tilePosition.y] - 1;
		if (bArch >= 0) {
			bool transparency = TransList[bMap];
#ifdef _DEBUG
			// Turn transparency off here for debugging
			transparency = transparency && (SDL_GetModState() & SDL_KMOD_ALT) == 0;
#endif
			if (perPixelLighting) {
				// Create a special lightmap buffer to bleed light up walls
				uint8_t lightmapBuffer[TILE_WIDTH * TILE_HEIGHT];
				const Lightmap bleedLightmap = Lightmap::bleedUp(*GetOptions().Graphics.perPixelLighting, lightmap, targetBufferPosition, lightmapBuffer);

				if (transparency)
					ClxDrawBlendedWithLightmap(out, targetBufferPosition, (*pSpecialCels)[bArch], bleedLightmap);
				else
					ClxDrawWithLightmap(out, targetBufferPosition, (*pSpecialCels)[bArch], bleedLightmap);
			} else if (transparency) {
				ClxDrawLightBlended(out, targetBufferPosition, (*pSpecialCels)[bArch], lightTableIndex);
			} else {
				ClxDrawLight(out, targetBufferPosition, (*pSpecialCels)[bArch], lightTableIndex);
			}
		}
	} else {
		// Tree leaves should always cover player when entering or leaving the tile,
		// So delay the rendering until after the next row is being drawn.
		// This could probably have been better solved by sprites in screen space.
		if (tilePosition.x > 0 && tilePosition.y > 0 && targetBufferPosition.y > TILE_HEIGHT) {
			const int8_t bArch = dSpecial[tilePosition.x - 1][tilePosition.y - 1] - 1;
			if (bArch >= 0)
				ClxDraw(out, targetBufferPosition + Displacement { 0, -TILE_HEIGHT }, (*pSpecialCels)[bArch]);
		}
	}
}

/**
 * @brief Render a row of tiles
 * @param out Buffer to render to
 * @param lightmap Per-pixel light buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Target buffer coordinates
 * @param rows Number of rows
 * @param columns Tile in a row
 */
void DrawFloor(const Surface &out, const Lightmap &lightmap, Point tilePosition, Point targetBufferPosition, int rows, int columns)
{
	for (int i = 0; i < rows; i++) {
		for (int j = 0; j < columns; j++, tilePosition += Direction::East, targetBufferPosition.x += TILE_WIDTH) {
			if (!InDungeonBounds(tilePosition))
				continue;
			if (IsFloor(tilePosition)) {
				DrawFloorTile(out, lightmap, tilePosition, targetBufferPosition);
			}
		}
		// Return to start of row
		tilePosition += Displacement(Direction::West) * columns;
		targetBufferPosition.x -= columns * TILE_WIDTH;

		// Jump to next row
		targetBufferPosition.y += TILE_HEIGHT / 2;
		if ((i & 1) != 0) {
			tilePosition.x++;
			columns--;
			targetBufferPosition.x += TILE_WIDTH / 2;
		} else {
			tilePosition.y++;
			columns++;
			targetBufferPosition.x -= TILE_WIDTH / 2;
		}
	}
}

/**
 * @brief Renders the floor tiles
 * @param out Output buffer
 * @param lightmap Per-pixel light buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Buffer coordinates
 * @param rows Number of rows
 * @param columns Tile in a row
 */
void DrawTileContent(const Surface &out, const Lightmap &lightmap, Point tilePosition, Point targetBufferPosition, int rows, int columns)
{
	// Keep evaluating until MicroTiles can't affect screen
	rows += MicroTileLen;

#ifdef _DEBUG
	DebugCoordsMap.reserve(rows * columns);
#endif
#ifdef __DREAMCAST__
	MarkBusyTiles(tilePosition, rows, columns);
#endif

	for (int i = 0; i < rows; i++) {
		bool skip = false;
		for (int j = 0; j < columns; j++) {
			if (InDungeonBounds(tilePosition)) {
				bool skipNext = false;
#ifdef _DEBUG
				DebugCoordsMap[tilePosition.x + tilePosition.y * MAXDUNX] = targetBufferPosition;
#endif
				if (tilePosition.x + 1 < MAXDUNX && tilePosition.y - 1 >= 0 && targetBufferPosition.x + TILE_WIDTH <= gnScreenWidth) {
					// Render objects behind walls first to prevent sprites, that are moving
					// between tiles, from poking through the walls as they exceed the tile bounds.
					// A proper fix for this would probably be to layout the scene and render by
					// sprite screen position rather than tile position.
					if (IsWall(tilePosition) && (IsWall(tilePosition + Displacement { 1, 0 }) || (tilePosition.x > 0 && IsWall(tilePosition + Displacement { -1, 0 })))) { // Part of a wall aligned on the x-axis
						if (IsTileNotSolid(tilePosition + Displacement { 1, -1 }) && IsTileNotSolid(tilePosition + Displacement { 0, -1 })) {                              // Has walkable area behind it
							DrawDungeon(out, lightmap, tilePosition + Direction::East, { targetBufferPosition.x + TILE_WIDTH, targetBufferPosition.y });
							skipNext = true;
						}
					}
				}
				if (!skip) {
					DrawDungeon(out, lightmap, tilePosition, targetBufferPosition);
				}
				skip = skipNext;
			}
			tilePosition += Direction::East;
			targetBufferPosition.x += TILE_WIDTH;
		}
		// Return to start of row
		tilePosition += Displacement(Direction::West) * columns;
		targetBufferPosition.x -= columns * TILE_WIDTH;

		// Jump to next row
		targetBufferPosition.y += TILE_HEIGHT / 2;
		if ((i & 1) != 0) {
			tilePosition.x++;
			columns--;
			targetBufferPosition.x += TILE_WIDTH / 2;
		} else {
			tilePosition.y++;
			columns++;
			targetBufferPosition.x -= TILE_WIDTH / 2;
		}
	}
#ifdef __DREAMCAST__
	TileBusyKnown = false;
#endif
}

void DrawDirtTile(const Surface &out, const Lightmap &lightmap, Point tilePosition, Point targetBufferPosition)
{
	// This should be the *top-left* of the 2×2 dirt pattern in the actual dungeon.
	// You might need to tweak these to where your dirt patch actually lives.
	constexpr Point base { 0, 0 };

	// Decide which of the 4 tiles of the 2×2 block to use,
	// based on where this OOB tile is in the world grid.
	const int ox = (tilePosition.x & 1); // 0 or 1
	const int oy = (tilePosition.y & 1); // 0 or 1

	Point sample {
		base.x + ox,
		base.y + oy,
	};

	// Safety: clamp in case tilePosition is wildly outside and base+offset ever escapes
	sample.x = std::clamp(sample.x, 0, MAXDUNX - 1);
	sample.y = std::clamp(sample.y, 0, MAXDUNY - 1);

	if (!InDungeonBounds(sample) || dPiece[sample.x][sample.y] == 0) {
		// Failsafe: if our sample somehow isn't valid, fall back to black
		world_draw_black_tile(out, targetBufferPosition.x, targetBufferPosition.y);
		return;
	}

	const int lightTableIndex = dLight[sample.x][sample.y];

	// Let the normal dungeon tile renderer compose the full tile
	DrawCell(out, lightmap, sample, targetBufferPosition, lightTableIndex);
}

/**
 * @brief Render a row of tiles
 * @param out Buffer to render to
 * @param lightmap Per-pixel light buffer
 * @param tilePosition dPiece coordinates
 * @param targetBufferPosition Target buffer coordinates
 * @param rows Number of rows
 * @param columns Tile in a row
 */
void DrawOOB(const Surface &out, const Lightmap &lightmap, Point tilePosition, Point targetBufferPosition, int rows, int columns)
{
	for (int i = 0; i < rows + 5; i++) { // 5 extra rows needed to make sure everything gets rendered at the bottom half of the screen
		for (int j = 0; j < columns; j++, tilePosition += Direction::East, targetBufferPosition.x += TILE_WIDTH) {
			if (!InDungeonBounds(tilePosition)) {
				if (leveltype == DTYPE_TOWN) {
					world_draw_black_tile(out, targetBufferPosition.x, targetBufferPosition.y);
				} else {
					DrawDirtTile(out, lightmap, tilePosition, targetBufferPosition);
				}
			}
		}
		// Return to start of row
		tilePosition += Displacement(Direction::West) * columns;
		targetBufferPosition.x -= columns * TILE_WIDTH;

		// Jump to next row
		targetBufferPosition.y += TILE_HEIGHT / 2;
		if ((i & 1) != 0) {
			tilePosition.x++;
			columns--;
			targetBufferPosition.x += TILE_WIDTH / 2;
		} else {
			tilePosition.y++;
			columns++;
			targetBufferPosition.x -= TILE_WIDTH / 2;
		}
	}
}

/**
 * @brief Scale up the top left part of the buffer 2x.
 */
void Zoom(const Surface &out)
{
	int viewportWidth = out.w();
	int viewportOffsetX = 0;
	if (CanPanelsCoverView()) {
		if (IsLeftPanelOpen()) {
			viewportWidth -= SidePanelSize.width;
			viewportOffsetX = SidePanelSize.width;
		} else if (IsRightPanelOpen()) {
			viewportWidth -= SidePanelSize.width;
		}
	}

#ifdef __DREAMCAST__
	// The usual case (the whole 640-wide view, an even height, rows on a 4-byte boundary)
	// four source pixels at a time: two table look-ups and two 32-bit stores for eight
	// pixels, instead of a byte read and two byte writes for every pixel. Bottom row first
	// and right to left, so nothing is overwritten before it is read.
	if (viewportOffsetX == 0 && (viewportWidth & 7) == 0 && (out.h() & 1) == 0
	    && (reinterpret_cast<uintptr_t>(out.at(0, 0)) & 3) == 0 && (out.pitch() & 3) == 0) {
		static uint16_t doubled[256];
		if (doubled[1] == 0) {
			for (unsigned i = 0; i < 256; i++)
				doubled[i] = static_cast<uint16_t>(i | (i << 8));
		}
		const int halfWidth = viewportWidth / 2;
		for (int row = out.h() / 2 - 1; row >= 0; row--) {
			const auto *src = reinterpret_cast<const uint32_t *>(out.at(0, row)) + halfWidth / 4;
			auto *dst = reinterpret_cast<uint32_t *>(out.at(0, row * 2 + 1)) + viewportWidth / 4;
			for (int i = halfWidth / 4; i > 0; i--) {
				const uint32_t four = *--src;
				dst -= 2;
				// (little-endian: the lowest byte is the leftmost pixel)
				dst[0] = doubled[four & 0xFF] | (static_cast<uint32_t>(doubled[(four >> 8) & 0xFF]) << 16);
				dst[1] = doubled[(four >> 16) & 0xFF] | (static_cast<uint32_t>(doubled[four >> 24]) << 16);
			}
			memcpy(out.at(0, row * 2), out.at(0, row * 2 + 1), static_cast<size_t>(viewportWidth));
		}
		return;
	}
#endif

	// We round to even for the source width and height.
	// If the width / height was odd, we copy just one extra pixel / row later on.
	const int srcWidth = (viewportWidth + 1) / 2;
	const int doubleableWidth = viewportWidth / 2;
	const int srcHeight = (out.h() + 1) / 2;
	const int doubleableHeight = out.h() / 2;

	uint8_t *src = out.at(srcWidth - 1, srcHeight - 1);
	uint8_t *dst = out.at(viewportOffsetX + viewportWidth - 1, out.h() - 1);
	const bool oddViewportWidth = (viewportWidth % 2) == 1;

	for (int hgt = 0; hgt < doubleableHeight; hgt++) {
		// Double the pixels in the line.
		for (int i = 0; i < doubleableWidth; i++) {
			*dst-- = *src;
			*dst-- = *src;
			--src;
		}

		// Copy a single extra pixel if the output width is odd.
		if (oddViewportWidth) {
			*dst-- = *src;
			--src;
		}

		// Skip the rest of the source line.
		src -= (out.pitch() - srcWidth);

		// Double the line.
		memcpy(dst - out.pitch() + 1, dst + 1, viewportWidth);

		// Skip the rest of the destination line.
		dst -= 2 * out.pitch() - viewportWidth;
	}
	if ((out.h() % 2) == 1) {
		memcpy(dst - out.pitch() + 1, dst + 1, viewportWidth);
	}
}

Displacement tileOffset;
Displacement tileShift;
int tileColumns;
int tileRows;

void CalcFirstTilePosition(Point &position, Displacement &offset)
{
	// Local co-op: the view is centred between the heroes, not on one of them.
	if (Displacement coopOffset; LocalCoopView(ViewPosition, coopOffset)) {
		position = ViewPosition;
		offset = tileOffset + coopOffset;
		position += tileShift;
		if (CanPanelsCoverView() && (IsLeftPanelOpen() || IsRightPanelOpen())) {
			const int multiplier = (*GetOptions().Graphics.zoom) ? 1 : 2;
			position += Displacement(Direction::East) * multiplier;
			offset.deltaX += -TILE_WIDTH * multiplier / 2 / 2;
			if (IsLeftPanelOpen() && !*GetOptions().Graphics.zoom)
				offset.deltaX += SidePanelSize.width;
		}
		// The scene may be shifted either way by up to half a tile: start a tile early on
		// both axes (DrawGame adds the rows and columns to match).
		offset.deltaY -= TILE_HEIGHT;
		position += Direction::North;
		offset.deltaX -= TILE_WIDTH;
		position += Direction::West;
		return;
	}

	// Adjust by player offset and tile grid alignment
	const Player &myPlayer = *MyPlayer;
	offset = tileOffset;
	if (myPlayer.isWalking())
		offset += GetOffsetForWalking(myPlayer.AnimInfo, myPlayer._pdir, true);

	position += tileShift;

	// Skip rendering parts covered by the panels
	if (CanPanelsCoverView() && (IsLeftPanelOpen() || IsRightPanelOpen())) {
		const int multiplier = (*GetOptions().Graphics.zoom) ? 1 : 2;
		position += Displacement(Direction::East) * multiplier;
		offset.deltaX += -TILE_WIDTH * multiplier / 2 / 2;

		if (IsLeftPanelOpen() && !*GetOptions().Graphics.zoom) {
			offset.deltaX += SidePanelSize.width;
			// SidePanelSize.width accounted for in Zoom()
		}
	}

	// Draw areas moving in and out of the screen
	if (myPlayer.isWalking()) {
		switch (myPlayer._pdir) {
		case Direction::North:
		case Direction::NorthEast:
			offset.deltaY -= TILE_HEIGHT;
			position += Direction::North;
			break;
		case Direction::SouthWest:
		case Direction::West:
			offset.deltaX -= TILE_WIDTH;
			position += Direction::West;
			break;
		case Direction::NorthWest:
			offset.deltaX -= TILE_WIDTH / 2;
			offset.deltaY -= TILE_HEIGHT / 2;
			position += Direction::NorthWest;
		default:
			break;
		}
	}
}

/**
 * @brief Configure render and process screen rows
 * @param fullOut Buffer to render to
 * @param position First tile of view in dPiece coordinate
 * @param offset Amount to offset the rendering in screen space
 */
void DrawGame(const Surface &fullOut, Point position, Displacement offset)
{
	// Limit rendering to the view area
	const Surface &out = !*GetOptions().Graphics.zoom
	    ? fullOut.subregionY(0, gnViewportHeight)
	    : fullOut.subregionY(0, (gnViewportHeight + 1) / 2);

	int columns = tileColumns;
	int rows = tileRows;

	// Skip rendering parts covered by the panels
	if (CanPanelsCoverView() && (IsLeftPanelOpen() || IsRightPanelOpen())) {
		columns -= (*GetOptions().Graphics.zoom) ? 2 : 4;
	}

	UpdateMissilesRendererData();

	// Draw areas moving in and out of the screen
	if (IsLocalCoopActive()) {
		rows += 3;
		columns += 2;
	} else if (MyPlayer->isWalking()) {
		switch (MyPlayer->_pdir) {
		case Direction::NoDirection:
			break;
		case Direction::North:
		case Direction::South:
			rows += 2;
			break;
		case Direction::NorthEast:
			columns++;
			rows += 2;
			break;
		case Direction::East:
		case Direction::West:
			columns++;
			break;
		case Direction::SouthEast:
		case Direction::SouthWest:
		case Direction::NorthWest:
			columns++;
			rows++;
			break;
		}
	}

#ifdef DUN_RENDER_STATS
	DunRenderStats.clear();
#endif

	Lightmap lightmap = Lightmap::build(*GetOptions().Graphics.perPixelLighting, position, Point {} + offset,
	    gnScreenWidth, gnViewportHeight, rows, columns,
	    out.at(0, 0), out.pitch(), LightTables, FullyLitLightTable, FullyDarkLightTable,
	    dLight, MicroTileLen);

#ifdef __DREAMCAST__
	// The video chip draws the floor: the game's frame gets the key colour where the floor
	// would be, and everything else is painted over that as always. (Not with per-pixel
	// lighting, where a tile's pixels depend on where it stands.) With Zoom the view is drawn
	// at half size and enlarged, key colour and all, and the chip draws its tiles twice as large.
	ChipFloorNow = dc::ChipFloorActive() && !*GetOptions().Graphics.perPixelLighting;
	ChipWallNow = ChipFloorNow && dc::ChipWallsActive();
	dc::ChipFloorBegin(*GetOptions().Graphics.zoom ? 2 : 1,
	    *GetOptions().Graphics.zoom && CanPanelsCoverView() && IsLeftPanelOpen() ? SidePanelSize.width : 0,
	    ChipFloorNow ? fullOut.surface : nullptr);
	// Lighting by the chip where the light tables only move colours down their ramps (not in hell,
	// whose tables also light the blood walls, nor the crypt and nest, whose lava stays bright).
	dc::ChipSetLighting(ChipFloorNow && *GetOptions().Dreamcast.chipLighting && IsAnyOf(leveltype, DTYPE_CATHEDRAL, DTYPE_CATACOMBS, DTYPE_CAVES)
	        ? LightTables[0].data()
	        : nullptr);
	dc::SetChipSmoothLight(*GetOptions().Dreamcast.smoothLighting);
	if (ChipFloorNow) {
		DC_DRAW_PART(Clear);
		if (out.region.x == 0 && out.region.y == 0 && out.surface == fullOut.surface) {
			dc::ChipClearView(out.at(0, 0), out.pitch(), out.w(), out.h());
		} else {
			for (int y = 0; y < out.h(); y++)
				std::memset(out.at(0, y), dc::ChipKeyColour, out.w());
		}
		// What the game blends with the picture underneath (see-through walls, spells, the dark
		// boxes behind text) would blend with the key colour where the floor is. Over the key a
		// blended pixel is put down solid, and darkening the key leaves the key (the floor
		// shows undarkened there).
		const uint8_t key = dc::ChipKeyColour;
		for (unsigned i = 0; i < 256; i++) {
			paletteTransparencyLookup[key][i] = static_cast<uint8_t>(i);
			paletteTransparencyLookup[i][key] = static_cast<uint8_t>(i);
			const unsigned dark = paletteTransparencyLookup[0][i];
			paletteTransparencyLookupBlack16[key | (i << 8U)] = static_cast<uint16_t>(key | (dark << 8U));
			paletteTransparencyLookupBlack16[i | (static_cast<unsigned>(key) << 8U)] = static_cast<uint16_t>(dark | (static_cast<unsigned>(key) << 8U));
		}
		paletteTransparencyLookup[key][key] = key;
		paletteTransparencyLookupBlack16[key | (static_cast<unsigned>(key) << 8U)] = static_cast<uint16_t>(key | (static_cast<unsigned>(key) << 8U));
	}
#endif
#ifdef __DREAMCAST__
	dc::ChipMarkOn = ChipWallNow || dc::ChipViewMarking();
	dc::ChipSpritesNow = ChipWallNow && dc::ChipSpritesWanted();
	LitTilesInUse = true;
#endif
	{
		DC_DRAW_PART(Floor);
		DrawFloor(out, lightmap, position, Point {} + offset, rows, columns);
	}
	{
		DC_DRAW_PART(Cells);
		DrawTileContent(out, lightmap, position, Point {} + offset, rows, columns);
		DrawOOB(out, lightmap, position, Point {} + offset, rows, columns);
	}
#ifdef __DREAMCAST__
	// (what is painted into the view from here on marks its squares too: see ChipViewMarking)
	dc::ChipMarkOn = dc::ChipViewMarking();
	dc::ChipSpritesNow = false;
	LitTilesInUse = false;
#endif

	if (*GetOptions().Graphics.zoom) {
		Zoom(fullOut.subregionY(0, gnViewportHeight));
#ifdef __DREAMCAST__
		// (the enlarging paints the whole view)
		dc::ChipMarkTouched(0, 0, fullOut.w() - 1, gnViewportHeight - 1);
#endif
	}

#ifdef DUN_RENDER_STATS
	std::vector<std::pair<DunRenderType, size_t>> sortedStats(DunRenderStats.begin(), DunRenderStats.end());
	c_sort(sortedStats, [](const std::pair<DunRenderType, size_t> &a, const std::pair<DunRenderType, size_t> &b) {
		return a.first.maskType == b.first.maskType
		    ? static_cast<uint8_t>(a.first.tileType) < static_cast<uint8_t>(b.first.tileType)
		    : static_cast<uint8_t>(a.first.maskType) < static_cast<uint8_t>(b.first.maskType);
	});
	Point pos { 100, 20 };
	for (size_t i = 0; i < sortedStats.size(); ++i) {
		const auto &stat = sortedStats[i];
		DrawString(out, StrCat(i, "."), Rectangle(pos, Size { 20, 16 }), { .flags = UiFlags::AlignRight });
		DrawString(out, MaskTypeToString(stat.first.maskType), { pos.x + 24, pos.y });
		DrawString(out, TileTypeToString(stat.first.tileType), { pos.x + 184, pos.y });
		DrawString(out, FormatInteger(stat.second), Rectangle({ pos.x + 354, pos.y }, Size(40, 16)), { .flags = UiFlags::AlignRight });
		pos.y += 16;
	}
#endif
}

/**
 * @brief Start rendering of screen, town variation
 * @param out Buffer to render to
 * @param startPosition Center of view in dPiece coordinates
 */
void DrawView(const Surface &out, Point startPosition)
{
	DC_DRAW_PART(ViewRest);
#ifdef _DEBUG
	DebugCoordsMap.clear();
#endif
	Displacement offset = {};
	CalcFirstTilePosition(startPosition, offset);
	DrawGame(out, startPosition, offset);
	if (AutomapActive) {
		DrawAutomap(out.subregionY(0, gnViewportHeight));
	}
#ifdef _DEBUG
	bool debugGridTextNeeded = IsDebugGridTextNeeded();
	if (debugGridTextNeeded || DebugGrid) {
		// force redrawing or debug stuff stays on panel on 640x480 resolution
		RedrawEverything();
		std::string debugGridText;
		bool megaTiles = IsDebugGridInMegatiles();

		for (auto [dunCoordVal, pixelCoords] : DebugCoordsMap) {
			Point dunCoords = { dunCoordVal % MAXDUNX, dunCoordVal / MAXDUNX };
			if (megaTiles && (dunCoords.x % 2 == 1 || dunCoords.y % 2 == 1))
				continue;
			if (megaTiles)
				pixelCoords += Displacement { 0, TILE_HEIGHT / 2 };
			if (*GetOptions().Graphics.zoom)
				pixelCoords *= 2;
			if (debugGridTextNeeded && GetDebugGridText(dunCoords, debugGridText)) {
				Size tileSize = { TILE_WIDTH, TILE_HEIGHT };
				if (*GetOptions().Graphics.zoom)
					tileSize *= 2;
				DrawString(out, debugGridText, { pixelCoords - Displacement { 0, tileSize.height }, tileSize },
				    { .flags = UiFlags::ColorRed | UiFlags::AlignCenter | UiFlags::VerticalCenter });
			}
			if (DebugGrid) {
				int halfTileWidth = TILE_WIDTH / 2;
				int halfTileHeight = TILE_HEIGHT / 2;
				if (*GetOptions().Graphics.zoom) {
					halfTileWidth *= 2;
					halfTileHeight *= 2;
				}
				const Point center { pixelCoords.x + halfTileWidth, pixelCoords.y - halfTileHeight };

				if (megaTiles) {
					halfTileWidth *= 2;
					halfTileHeight *= 2;
				}

				const uint8_t col = PAL16_BEIGE;
				for (const auto &[originX, dx] : { std::pair(center.x - halfTileWidth, 1), std::pair(center.x + halfTileWidth, -1) }) {
					// We only need to draw half of the grid cell boundaries (one triangle).
					// The other triangle will be drawn when drawing the adjacent grid cells.
					const int dy = 1;
					Point from { originX, center.y };
					int height = halfTileHeight;
					if (out.InBounds(from) && out.InBounds(from + Displacement { 2 * dx * height, dy * height })) {
						uint8_t *dst = out.at(from.x, from.y);
						const int pitch = out.pitch();
						while (height-- > 0) {
							*dst = col;
							dst += dx;
							*dst = col;
							dst += dx;
							dst += static_cast<ptrdiff_t>(dy * pitch);
						}
					} else {
						while (height-- > 0) {
							out.SetPixel(from, col);
							from.x += dx;
							out.SetPixel(from, col);
							from.x += dx;
							from.y += dy;
						}
					}
				}
			}
		}
	}
#endif
	DrawItemNameLabels(out);
	DrawMonsterHealthBar(out);
	DrawFloatingNumbers(out, startPosition, offset);

	if (IsPlayerInStore() && !qtextflag)
		DrawSText(out);
	if (invflag) {
		DrawInv(out);
	} else if (SpellbookFlag) {
		DrawSpellBook(out);
	}

	DrawDurIcon(out);

	if (CharFlag) {
		DrawChr(out);
	} else if (QuestLogIsOpen) {
		DrawQuestLog(out);
	} else if (IsStashOpen) {
		DrawStash(out);
	}
	DrawLevelButton(out);
	if (ShowUniqueItemInfoBox) {
		DrawUniqueInfo(out);
	}
	if (qtextflag) {
		DrawQText(out);
	}
	if (SpellSelectFlag) {
		DrawSpellList(out);
	}
	if (DropGoldFlag) {
		DrawGoldSplit(out);
	}
	DrawGoldWithdraw(out);
	if (HelpFlag) {
		DrawHelp(out);
	}
	if (ChatLogFlag) {
		DrawChatLog(out);
	}
	if (MyPlayerIsDead) {
		RedBack(out);
		DrawDeathText(out);
	} else if (PauseMode != 0) {
		gmenu_draw_pause(out);
	}
	if (IsDiabloMsgAvailable()) {
		DrawDiabloMsg(out.subregionY(0, out.h() - GetMainPanel().size.height));
	}

	DrawControllerModifierHints(out);
	DrawPlrMsg(out);
	gmenu_draw(out);
	doom_draw(out);
	if (LocalCoopSmallPanels())
		return; // no main panel on the screen: no text box in it, no globes
	DrawInfoBox(out);
	UpdateLifeManaPercent(); // Update life/mana totals before rendering any portion of the flask.
	DrawLifeFlaskUpper(out);
	DrawManaFlaskUpper(out);
}

/**
 * @brief Display the current average FPS over 1 sec
 */
void DrawFPS(const Surface &out)
{
	static int framesSinceLastUpdate = 0;
	static std::string_view formatted {};

	if (!frameflag || !gbActive) {
		return;
	}

	framesSinceLastUpdate++;
	const uint32_t runtimeInMs = SDL_GetTicks();
	const uint32_t msSinceLastUpdate = runtimeInMs - lastFpsUpdateInMs;
	if (msSinceLastUpdate >= 1000) {
		lastFpsUpdateInMs = runtimeInMs;
		constexpr int FpsPow10 = 10;
		const uint32_t fps = 1000 * FpsPow10 * framesSinceLastUpdate / msSinceLastUpdate;
		framesSinceLastUpdate = 0;

		static char buf[15] {};
		const char *end = fps >= 100 * FpsPow10
		    ? BufCopy(buf, fps / FpsPow10, " FPS")
		    : BufCopy(buf, fps / FpsPow10, ".", fps % FpsPow10, " FPS");
		formatted = { buf, static_cast<std::string_view::size_type>(end - buf) };
	};
	DrawString(out, formatted, Point { 8, 8 }, { .flags = UiFlags::ColorRed });
#ifdef __DREAMCAST__
	// a stall in the last minute: how long, and where the game stood (to photograph)
	uint32_t stallMs;
	uint32_t agoMs;
	const uint32_t *at;
	const char *wait;
	if (dc::LastStall(stallMs, agoMs, at, wait) && !BottomCornersCovered()) {
		// Above the panel on black, clear of the meter: what the game waited for in words, then
		// where (on disc 15 one line of small numbers under the figure, half under the meter,
		// was not readable in a phone's picture of the television).
		char line[2][80];
		std::snprintf(line[0], sizeof(line[0]), "stall %u ms: %s", static_cast<unsigned>(stallMs), wait);
		std::snprintf(line[1], sizeof(line[1]), "%06lx %06lx %06lx %06lx %06lx %06lx",
		    static_cast<unsigned long>(at[0] & 0xFFFFFF), static_cast<unsigned long>(at[1] & 0xFFFFFF), static_cast<unsigned long>(at[2] & 0xFFFFFF),
		    static_cast<unsigned long>(at[3] & 0xFFFFFF), static_cast<unsigned long>(at[4] & 0xFFFFFF), static_cast<unsigned long>(at[5] & 0xFFFFFF));
		// (and above the messages and whatever stands in the bottom corners)
		const int top = std::min(out.h() - 128 - 2 * 16 - 8, PlrMsgTop() - 2 * 16 - 2);
		for (int i = 0; i < 2; i++) {
			const int width = GetLineWidth(line[i]) + 8;
			FillRect(out, 8, top + i * 16, width, 16, 0);
			DrawString(out, line[i], Point { 12, top + i * 16 + 2 }, { .flags = UiFlags::ColorRed });
		}
	}
	// test runs: the spot's number in 8 squares (lowest bit right) and, right of them, the
	// processor drawing (white: 240, the first of the greys) or the chip (black); not 255, the
	// key colour, where the chip's picture shows through
	int spot;
	int parts;
	if (dc::TestMarks(spot, parts)) {
		const int right = out.w() - 12;
		static int told = 0;
		if (told != spot) {
			told = spot;
			std::printf("MARKS spot %d parts %d at x %d, frame %dx%d\n", spot, parts, right, out.w(), out.h());
		}
		FillRect(out, right - 9 * 10, 2, 10 * 10, 12, 0);
		for (int bit = 0; bit < 8; bit++)
			FillRect(out, right - (bit + 1) * 10 - 10, 4, 8, 8, (spot >> bit & 1) != 0 ? PAL16_GRAY : 0);
		FillRect(out, right, 4, 8, 8, parts != 0 ? PAL16_GRAY : 0);
	}
#endif
}

/**
 * @brief Update part of the screen from the back buffer
 */
#ifdef __DREAMCAST__
/**
 * Parts of the panel are redrawn far more often than they change: the description box in
 * every frame while something is targeted, which in a fight is all the time. A redrawn part
 * that looks as it did the last time is not shown again (each of the display's buffers has
 * already been told about the last change). A sum over the pixels decides; should two
 * different pictures ever give the same sum, the whole screen is shown once a second anyway.
 */
bool DcPanelPartUnchanged(const Rectangle &area)
{
	struct Seen {
		int16_t x, y, width, height;
		uint32_t sum;
	};
	static Seen seen[8];
	static unsigned next = 0;
	if (PalSurface == nullptr || PalSurface->pitch != 640 || area.size.width <= 0 || area.size.height <= 0)
		return false;
	const int left = std::max(area.position.x, 0) & ~3;
	const int right = std::min((area.position.x + area.size.width + 3) & ~3, 640);
	const int bottom = std::min(area.position.y + area.size.height, static_cast<int>(gnScreenHeight));
	if (left >= right)
		return false;
	uint32_t sum = 0;
	for (int y = area.position.y; y < bottom; y++) {
		const auto *words = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(PalSurface->pixels) + y * 640 + left);
		for (int i = (right - left) / 4; i > 0; i--)
			sum = ((sum << 5) | (sum >> 27)) + (*words++ ^ sum);
	}
	for (Seen &entry : seen) {
		if (entry.x == area.position.x && entry.y == area.position.y && entry.width == area.size.width && entry.height == area.size.height) {
			const bool unchanged = entry.sum == sum;
			entry.sum = sum;
			return unchanged;
		}
	}
	seen[next++ % 8] = { static_cast<int16_t>(area.position.x), static_cast<int16_t>(area.position.y),
		static_cast<int16_t>(area.size.width), static_cast<int16_t>(area.size.height), sum };
	return false;
}
#endif

void DoBlitScreen(Rectangle area)
{
#ifdef DEBUG_DO_BLIT_SCREEN
	const Surface &out = GlobalBackBuffer();
	const uint8_t debugColor = PAL8_RED;
	DrawHorizontalLine(out, area.position, area.size.width, debugColor);
	DrawHorizontalLine(out, area.position + Displacement { 0, area.size.height - 1 }, area.size.width, debugColor);
	DrawVerticalLine(out, area.position, area.size.height, debugColor);
	DrawVerticalLine(out, area.position + Displacement { area.size.width - 1, 0 }, area.size.height, debugColor);
#endif
#ifdef __DREAMCAST__
	// The frame is drawn straight into the output surface; the present step only has to
	// convert the rows that changed.
	if (RenderDirectlyToOutputSurface) {
		if (area.position.y >= gnViewportHeight && DcPanelPartUnchanged(area))
			return;
		dc::MarkRectForPresent(area.position.x, area.position.y, area.position.x + area.size.width, area.position.y + area.size.height);
		return;
	}
#endif
	SDL_Rect srcRect = MakeSdlRect(area);
	SDL_Rect dstRect = MakeSdlRect(area);
	BltFast(&srcRect, &dstRect);
}

/**
 * @brief Check render pipeline and update individual screen parts
 * @param out Output surface.
 * @param dwHgt Section of screen to update from top to bottom
 * @param drawDesc Render info box
 * @param drawHp Render health bar
 * @param drawMana Render mana bar
 * @param drawSbar Render belt
 * @param drawBtn Render panel buttons
 */
void DrawMain(int dwHgt, bool drawDesc, bool drawHp, bool drawMana, bool drawSbar, bool drawBtn)
{
	DC_DRAW_PART(Blit);
#ifdef __DREAMCAST__
	if (!gbActive)
		return;
	if (RenderDirectlyToOutputSurface)
		dc::BeginPartialPresent();
#else
	if (!gbActive || RenderDirectlyToOutputSurface) {
		return;
	}
#endif

	assert(dwHgt >= 0 && dwHgt <= gnScreenHeight);

	if (dwHgt > 0) {
		DoBlitScreen({ { 0, 0 }, { gnScreenWidth, dwHgt } });
	}
	if (dwHgt < gnScreenHeight) {
		const Point mainPanelPosition = GetMainPanel().position;
		if (LocalCoopSmallPanels())
			DoBlitScreen({ mainPanelPosition, { gnScreenWidth, LocalCoopPanelRowHeight } });
		if (drawSbar) {
			DoBlitScreen({ mainPanelPosition + Displacement { 204, 5 }, { 232, 28 } });
		}
		if (drawDesc) {
			if (ChatFlag) {
				// When chat input is displayed, the belt is hidden and the chat moves up.
				DoBlitScreen({ mainPanelPosition + Displacement { 171, 6 }, { 298, 116 } });
			} else {
				DoBlitScreen({ mainPanelPosition + Displacement { InfoBoxRect.position.x, InfoBoxRect.position.y }, { InfoBoxRect.size } });
			}
		}
		if (drawMana) {
			DoBlitScreen({ mainPanelPosition + Displacement { 460, 0 }, { 88, 72 } });
			DoBlitScreen({ mainPanelPosition + Displacement { 564, 64 }, { 56, 56 } });
		}
		if (drawHp) {
			DoBlitScreen({ mainPanelPosition + Displacement { 96, 0 }, { 88, 72 } });
		}
		if (drawBtn) {
			DoBlitScreen({ mainPanelPosition + Displacement { 8, 7 }, { 74, 114 } });
			DoBlitScreen({ mainPanelPosition + Displacement { 559, 7 }, { 74, 48 } });
			if (gbIsMultiplayer) {
				DoBlitScreen({ mainPanelPosition + Displacement { 86, 91 }, { 34, 32 } });
				DoBlitScreen({ mainPanelPosition + Displacement { 526, 91 }, { 34, 32 } });
			}
		}
		if (PrevCursorRect.size.width != 0 && PrevCursorRect.size.height != 0) {
			DoBlitScreen(PrevCursorRect);
		}
		const Rectangle &cursorRect = GetDrawnCursor().rect;
		if (cursorRect.size.width != 0 && cursorRect.size.height != 0) {
			DoBlitScreen(cursorRect);
		}
	}
}

void OptionShowFPSChanged()
{
	if (*GetOptions().Graphics.showFPS)
		EnableFrameCount();
	else
		frameflag = false;
}
const auto OptionChangeHandlerShowFPS = (GetOptions().Graphics.showFPS.SetValueChangedCallback(OptionShowFPSChanged), true);

} // namespace

Displacement GetOffsetForWalking(const AnimationInfo &animationInfo, const Direction dir, bool cameraMode /*= false*/)
{
	// clang-format off
	//                                           South,        SouthWest,    West,         NorthWest,    North,        NorthEast,     East,         SouthEast,
	constexpr Displacement MovingOffset[8]   = { {   0,  32 }, { -32,  16 }, { -64,   0 }, { -32, -16 }, {   0, -32 }, {  32, -16 },  {  64,   0 }, {  32,  16 } };
	// clang-format on

	const uint8_t animationProgress = animationInfo.getAnimationProgress();
	Displacement offset = MovingOffset[static_cast<size_t>(dir)];
	offset *= animationProgress;
	offset /= AnimationInfo::baseValueFraction;

	if (cameraMode) {
		offset = -offset;
	}

	return offset;
}

void ClearCursor() // CODE_FIX: this was supposed to be in cursor.cpp
{
	PrevCursorRect = {};
}

/**
 * The height the view is centred in, for turning screen positions into tiles: the viewport's,
 * or the one above the small panels' row while local co-op keeps the camera there (as CalcViewportGeometry).
 */
static uint16_t CameraViewportHeight()
{
	const int panelHeight = GetMainPanel().size.height;
	const int cameraPanelHeight = LocalCoopCameraPanelHeight(panelHeight);
	if (cameraPanelHeight == panelHeight || GetScreenWidth() > GetMainPanel().size.width)
		return GetViewportHeight();
	return static_cast<uint16_t>(GetScreenHeight() - cameraPanelHeight);
}

void ShiftGrid(Point *offset, int horizontal, int vertical)
{
	offset->x += vertical + horizontal;
	offset->y += vertical - horizontal;
}

int RowsCoveredByPanel()
{
	const auto &mainPanelSize = GetMainPanel().size;
	if (GetScreenWidth() <= mainPanelSize.width) {
		return 0;
	}

	int rows = mainPanelSize.height / TILE_HEIGHT;
	if (*GetOptions().Graphics.zoom) {
		rows /= 2;
	}

	return rows;
}

void CalcTileOffset(int *offsetX, int *offsetY)
{
	const uint16_t screenWidth = GetScreenWidth();
	const uint16_t viewportHeight = CameraViewportHeight();

	int x;
	int y;

	if (!*GetOptions().Graphics.zoom) {
		x = screenWidth % TILE_WIDTH;
		y = viewportHeight % TILE_HEIGHT;
	} else {
		x = (screenWidth / 2) % TILE_WIDTH;
		y = (viewportHeight / 2) % TILE_HEIGHT;
	}

	if (x != 0)
		x = (TILE_WIDTH - x) / 2;
	if (y != 0)
		y = (TILE_HEIGHT - y) / 2;

	*offsetX = x;
	*offsetY = y;
}

void TilesInView(int *rcolumns, int *rrows)
{
	const uint16_t screenWidth = GetScreenWidth();
	const uint16_t viewportHeight = CameraViewportHeight();

	int columns = screenWidth / TILE_WIDTH;
	if ((screenWidth % TILE_WIDTH) != 0) {
		columns++;
	}
	int rows = viewportHeight / TILE_HEIGHT;
	if ((viewportHeight % TILE_HEIGHT) != 0) {
		rows++;
	}

	if (*GetOptions().Graphics.zoom) {
		// Half the number of tiles, rounded up
		if ((columns & 1) != 0) {
			columns++;
		}
		columns /= 2;
		if ((rows & 1) != 0) {
			rows++;
		}
		rows /= 2;
	}

	*rcolumns = columns;
	*rrows = rows;
}

void CalcViewportGeometry()
{
	const int zoomFactor = *GetOptions().Graphics.zoom ? 2 : 1;
	const int screenWidth = GetScreenWidth() / zoomFactor;
	const int screenHeight = GetScreenHeight() / zoomFactor;
	// (in local co-op the camera can keep the small panels' row height while the main panel is up)
	const int panelHeight = LocalCoopCameraPanelHeight(GetMainPanel().size.height) / zoomFactor;
	const int pixelsToPanel = screenHeight - panelHeight;
	Point playerPosition { screenWidth / 2, pixelsToPanel / 2 };

	if (*GetOptions().Graphics.zoom)
		playerPosition.y += TILE_HEIGHT / 4;

	const int tilesToTop = (playerPosition.y + TILE_HEIGHT - 1) / TILE_HEIGHT;
	const int tilesToLeft = (playerPosition.x + TILE_WIDTH - 1) / TILE_WIDTH;

	// Location of the center of the tile from which to start rendering, relative to the viewport origin
	Point startPosition = playerPosition - Displacement { tilesToLeft * TILE_WIDTH, tilesToTop * TILE_HEIGHT };

	// Position of the tile from which to start rendering in tile space,
	// relative to the tile the player character occupies
	tileShift = { 0, 0 };
	tileShift += Displacement(Direction::North) * tilesToTop;
	tileShift += Displacement(Direction::West) * tilesToLeft;

	// The rendering loop expects to start on a row with fewer columns
	if (tilesToLeft * TILE_WIDTH >= playerPosition.x) {
		startPosition += Displacement { TILE_WIDTH / 2, -TILE_HEIGHT / 2 };
		tileShift += Displacement(Direction::NorthEast);
	} else if (tilesToTop * TILE_HEIGHT < playerPosition.y) {
		// There is one row above the current row that needs to be rendered,
		// but we skip to the row above it because it has too many columns
		startPosition += Displacement { 0, -TILE_HEIGHT };
		tileShift += Displacement(Direction::North);
	}

	// Location of the bottom-left corner of the bounding box around the
	// tile from which to start rendering, relative to the viewport origin
	tileOffset = { startPosition.x - TILE_WIDTH / 2, startPosition.y + TILE_HEIGHT / 2 - 1 };

	// Compute the number of rows to be rendered as well as
	// the number of columns to be rendered in the first row
	const int viewportHeight = GetViewportHeight() / zoomFactor;
	const Point renderStart = startPosition - Displacement { TILE_WIDTH / 2, TILE_HEIGHT / 2 };
	tileRows = (viewportHeight - renderStart.y + TILE_HEIGHT / 2 - 1) / (TILE_HEIGHT / 2);
	tileColumns = (screenWidth - renderStart.x + TILE_WIDTH - 1) / TILE_WIDTH;
}

Point GetScreenPosition(Point tile)
{
	Point firstTile = ViewPosition;
	Displacement offset = {};
	CalcFirstTilePosition(firstTile, offset);

	const Displacement delta = firstTile - tile;

	Point position {};
	position += delta.worldToScreen();
	position += offset;
	return position;
}

extern SDL_Surface *PalSurface;

void ClearScreenBuffer()
{
	if (HeadlessMode)
		return;

	assert(PalSurface != nullptr);
	SDL_FillSurfaceRect(PalSurface, nullptr, 0);
}

#ifdef _DEBUG
void ScrollView()
{
	if (!MyPlayer->HoldItem.isEmpty())
		return;

	if (MousePosition.x < 20) {
		if (dmaxPosition.y - 1 <= ViewPosition.y || dminPosition.x >= ViewPosition.x) {
			if (dmaxPosition.y - 1 > ViewPosition.y) {
				ViewPosition.y++;
			}
			if (dminPosition.x < ViewPosition.x) {
				ViewPosition.x--;
			}
		} else {
			ViewPosition.y++;
			ViewPosition.x--;
		}
	}
	if (MousePosition.x > gnScreenWidth - 20) {
		if (dmaxPosition.x - 1 <= ViewPosition.x || dminPosition.y >= ViewPosition.y) {
			if (dmaxPosition.x - 1 > ViewPosition.x) {
				ViewPosition.x++;
			}
			if (dminPosition.y < ViewPosition.y) {
				ViewPosition.y--;
			}
		} else {
			ViewPosition.y--;
			ViewPosition.x++;
		}
	}
	if (MousePosition.y < 20) {
		if (dminPosition.y >= ViewPosition.y || dminPosition.x >= ViewPosition.x) {
			if (dminPosition.y < ViewPosition.y) {
				ViewPosition.y--;
			}
			if (dminPosition.x < ViewPosition.x) {
				ViewPosition.x--;
			}
		} else {
			ViewPosition.x--;
			ViewPosition.y--;
		}
	}
	if (MousePosition.y > gnScreenHeight - 20) {
		if (dmaxPosition.y - 1 <= ViewPosition.y || dmaxPosition.x - 1 <= ViewPosition.x) {
			if (dmaxPosition.y - 1 > ViewPosition.y) {
				ViewPosition.y++;
			}
			if (dmaxPosition.x - 1 > ViewPosition.x) {
				ViewPosition.x++;
			}
		} else {
			ViewPosition.x++;
			ViewPosition.y++;
		}
	}
}
#endif

void EnableFrameCount()
{
	frameflag = true;
	lastFpsUpdateInMs = SDL_GetTicks();
}

void scrollrt_draw_game_screen()
{
	if (HeadlessMode)
		return;

	int hgt = 0;

	if (IsRedrawEverything()) {
		RedrawComplete();
		hgt = gnScreenHeight;
	}

	const Surface &out = GlobalBackBuffer();
	UndrawCursor(out);
	DrawCursor(out);
	DrawMain(hgt, false, false, false, false, false);

	RenderPresent();
}

void DrawAndBlit()
{
	if (!gbRunGame || HeadlessMode) {
		return;
	}

	LocalCoopUpdateLayout();
	LocalCoopMoveCamera();
	const bool smallPanels = LocalCoopSmallPanels();

	int hgt = 0;
	bool drawHealth = IsRedrawComponent(PanelDrawComponent::Health);
	bool drawMana = IsRedrawComponent(PanelDrawComponent::Mana);
	bool drawControlButtons = IsRedrawComponent(PanelDrawComponent::ControlButtons);
	bool drawBelt = IsRedrawComponent(PanelDrawComponent::Belt);
	const bool drawChatInput = ChatFlag;
	bool drawInfoBox = false;
	bool drawCtrlPan = false;

	const Rectangle &mainPanel = GetMainPanel();

	if (gnScreenWidth > mainPanel.size.width || IsRedrawEverything()) {
		drawHealth = true;
		drawMana = true;
		drawControlButtons = true;
		drawBelt = true;
		drawInfoBox = false;
		drawCtrlPan = true;
		hgt = gnScreenHeight;
	} else if (IsRedrawViewport()) {
		drawInfoBox = true;
		drawCtrlPan = false;
		hgt = gnViewportHeight;
	}

	if (smallPanels) {
		// every local hero has a small panel: nothing of the main panel is drawn
		drawHealth = drawMana = drawControlButtons = drawBelt = drawInfoBox = drawCtrlPan = false;
	}

#ifdef __DREAMCAST__
	const uint64_t perfDrawStart = dc::PerfNowUs();
	DC_DRAW_PART(Panel);
#endif
	const Surface &out = GlobalBackBuffer();
	UndrawCursor(out);

	nthread_UpdateProgressToNextGameTick();
#ifdef __DREAMCAST__
	{
		// the moment of the game this frame shows: now, or the tick that is due if the game is behind
		const uint32_t nowMs = dc::PaceFrameMsLast();
		dc::PaceDrawn(static_cast<int>(nowMs - static_cast<uint32_t>(last_tick)) > 0 ? static_cast<uint32_t>(last_tick) : nowMs);
		dc::PaceExtraWork();
	}
#endif

	DrawView(out, ViewPosition);
	LocalCoopDrawPanels(out);
	if (drawCtrlPan) {
		DrawMainPanel(out);
	}
	if (drawHealth) {
		DrawLifeFlaskLower(out, !drawCtrlPan);
	}
	if (drawMana) {
		DrawManaFlaskLower(out, !drawCtrlPan);

		DrawSpell(out);
	}
	if (drawControlButtons) {
		DrawMainPanelButtons(out);
	}
	if (drawBelt) {
		DrawInvBelt(out);
	}
	if (drawChatInput) {
		DrawChatBox(out);
	}
	if (!smallPanels)
		DrawXPBar(out);
	if (!smallPanels && *GetOptions().Gameplay.showHealthValues)
		DrawFlaskValues(out, { mainPanel.position.x + 134, mainPanel.position.y + 28 }, MyPlayer->_pHitPoints >> 6, MyPlayer->_pMaxHP >> 6);
	if (!smallPanels && *GetOptions().Gameplay.showManaValues)
		DrawFlaskValues(out, { mainPanel.position.x + mainPanel.size.width - 138, mainPanel.position.y + 28 },
		    (HasAnyOf(InspectPlayer->_pIFlags, ItemSpecialEffect::NoMana) || MyPlayer->hasNoMana()) ? 0 : MyPlayer->_pMana >> 6,
		    HasAnyOf(InspectPlayer->_pIFlags, ItemSpecialEffect::NoMana) ? 0 : MyPlayer->_pMaxMana >> 6);
	if (*GetOptions().Gameplay.floatingInfoBox)
		DrawFloatingInfoBox(out);

	if (*GetOptions().Gameplay.showMultiplayerPartyInfo && PartySidePanelOpen)
		DrawPartyMemberInfoPanel(out);

	DrawCursor(out);

	DrawFPS(out);
	LocalCoopDrawHud(out);
#ifdef __DREAMCAST__
	{
		DC_DRAW_PART(Blit);
		dc::DrawPerfMeter(out);
	}
#endif

	LuaEvent("GameDrawComplete");

	DrawMain(hgt, drawInfoBox, drawHealth, drawMana, drawBelt, drawControlButtons);

#ifdef _DEBUG
	DrawConsole(out);
#endif

	RedrawComplete();
	for (const PanelDrawComponent component : enum_values<PanelDrawComponent>()) {
		if (IsRedrawComponent(component)) {
			RedrawComponentComplete(component);
		}
	}

#ifdef __DREAMCAST__
	dc::PerfAdd(dc::PerfSection::Draw, dc::PerfNowUs() - perfDrawStart);
#endif
	{
		DC_DRAW_PART(Present);
		RenderPresent();
	}
#ifdef __DREAMCAST__
	dc::PerfAdd(dc::PerfSection::Show, dc::LastConvertUs);
	dc::PerfAdd(dc::PerfSection::Wait, dc::LastWaitUs);
	dc::PerfFrameDone();
#endif
}

} // namespace devilution
