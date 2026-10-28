/**
 * @file DiabloUI/multi/dc_link_menu.hpp
 * @brief Menu screens of the Dreamcast system link: progress of a connection, pad entry of numbers
 */
#pragma once

#include <cstddef>

namespace devilution {

/** True for the three system-link entries of the connection list. */
bool IsDcLinkProvider(int provider);

/**
 * Shows what a step started with dc_link::BeginPrepare(), BeginHost() or BeginJoin() is doing
 * until it ends or the player cancels it. The caller's list is gone afterwards and must be set
 * up again.
 * @return true if the step succeeded; if not, and it was not cancelled, dc_link::TaskError() says why.
 */
bool UiDcLinkProgress(const char *title);
/** True if the last UiDcLinkProgress() ended because the player cancelled. */
bool UiDcLinkCancelled();

/**
 * Entry of an address with the pad: four numbers, left/right to choose one, up/down to change
 * it, the triggers to change it by ten.
 * @param address in: the address to start from (anything else starts from this console's own
 * network); out: the address entered
 * @return false if the player backed out
 */
bool UiDcLinkEnterAddress(char *address, size_t size);

/** The same for a phone number: up to twenty places of 0-9, * and #. */
bool UiDcLinkEnterNumber(char *number, size_t size);

/** The same for an online game's code: four letters (dvlnet/relay.hpp). */
bool UiDcLinkEnterCode(char *code, size_t size);

/**
 * The same for the online relay's address (port 6112). 0.0.0.0 means none: out comes "".
 * @param server in: the relay set now; out: the one entered
 */
bool UiDcLinkEnterServer(char *server, size_t size);

} // namespace devilution
