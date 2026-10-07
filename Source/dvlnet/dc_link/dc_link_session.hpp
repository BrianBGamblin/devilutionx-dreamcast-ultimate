/**
 * @file dvlnet/dc_link/dc_link_session.hpp
 * @brief Which system-link hardware is in use, and bringing it up without freezing the menus
 *
 * Getting a line up can take a minute (a phone call) and must be shown and cancellable. The
 * provider object cannot do that: the engine calls its create() and join() once and expects an
 * answer. So the menus do the slow part first, here, on a worker thread they can watch; the
 * provider then picks up a transport that is already hosting, or a link that is already
 * connected. A provider called without that preparation does it itself, blocking.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "dvlnet/dc_link/dc_link_transport.hpp"

namespace devilution::net::dc_link {

enum class Backend : uint8_t {
	Ethernet,
	Serial,
	Modem,
};

enum class TaskState : uint8_t {
	/** Nothing asked for. */
	Idle,
	Running,
	Succeeded,
	Failed,
};

/** Chooses the hardware for the next game. Anything open on another backend is closed. */
void SelectBackend(Backend backend);
[[nodiscard]] Backend SelectedBackend();
/** The selected backend's transport; never null once SelectBackend() has been called. */
[[nodiscard]] Transport *ActiveTransport();

/**
 * Start one of the slow steps on the worker thread: find the hardware; that and start hosting;
 * that and connect to a host. See Transport::Host() and Transport::Join() for the argument.
 * A step still running from an earlier request (one that was cancelled) is waited for first.
 */
void BeginPrepare();
void BeginHost(std::string_view option);
void BeginJoin(std::string_view address);

/** How the step is doing, and a line of text for the screen. */
TaskState PollTask(char *status, size_t size);
/** Asks the running step to give up. It ends as Failed, soon but not at once. */
void CancelTask();
/** True while the worker thread is using the transport: nobody else may touch it. */
[[nodiscard]] bool TaskBusy();
/** Why the last step failed. */
[[nodiscard]] const char *TaskError();

/** True if the transport is hosting (BeginHost() succeeded, or HostNow()). */
[[nodiscard]] bool IsHosting();
/** The link BeginJoin() made, once; NoLink if there is none. */
link_t TakeJoinedLink();

/** For a provider called without the menus: the same steps, blocking. Error text in TaskError(). */
bool HostNow(std::string_view option);
link_t JoinNow(std::string_view address);

/** The game is over: close every link and stop hosting. */
void EndSession();

} // namespace devilution::net::dc_link
