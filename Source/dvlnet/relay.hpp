#pragma once
/**
 * @file dvlnet/relay.hpp
 * @brief Games through the internet relay (tools/dvl_relay.py): every player connects out to
 * it, so nobody opens a port on a router. Creating a game there gives a room code that the
 * others type into "Join Game" in place of an address.
 */
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "options.h"
#ifdef __DREAMCAST__
#include "platform/dreamcast/dc_input_script.hpp"
#endif

namespace devilution::net::relay {

/** Frame flags of the first frame each way on a relay connection (upstream sends 0 or 0x8000). */
constexpr uint16_t Flags = 0x4C52;
constexpr size_t CodeLength = 4;
/** The letters the relay makes room codes of: no I or O, which read as 1 and 0. */
constexpr char CodeLetters[] = "ABCDEFGHJKLMNPQRSTUVWXYZ";
/** How long to wait for the relay's answer to the first frame. */
constexpr uint32_t AnswerMs = 8000;
/** While nobody has joined, the host is reminded of the code this often. */
constexpr uint32_t CodeReminderMs = 30000;
/** The relay's port when the setting names none. */
constexpr uint16_t DefaultPort = 6112;

/** The relay server from the settings, "host" or "host:port", or empty for none. */
inline std::string_view Server()
{
#ifdef __DREAMCAST__
	if (*dc::TestRelay() != '\0')
		return dc::TestRelay();
#endif
	return GetOptions().Network.szRelay;
}

/** Whether an online game (through the relay) can be hosted or joined. */
inline bool Available()
{
	return !Server().empty();
}

/** Whether text typed into "Join Game" is a room code (four letters) rather than an address. */
inline bool IsRoomCode(std::string_view text)
{
	if (text.size() != CodeLength)
		return false;
	for (const char c : text) {
		if (!std::isalpha(static_cast<unsigned char>(c)))
			return false;
	}
	return true;
}

/** First frame to the relay: create a room ('C'), or join the room with that code ('J'). */
inline size_t MakeHello(uint8_t *out, std::string_view code)
{
	size_t size = 0;
	out[size++] = code.empty() ? 'C' : 'J';
	for (const char c : code)
		out[size++] = static_cast<uint8_t>(std::toupper(static_cast<unsigned char>(c)));
	return size;
}

} // namespace devilution::net::relay
