/**
 * @file dvlnet/dc_link/dc_link_session.cpp
 * @brief Which system-link hardware is in use, and bringing it up without freezing the menus
 */
#ifdef __DREAMCAST__

#include "dvlnet/dc_link/dc_link_session.hpp"

#include <cstdio>
#include <cstring>
#include <memory>

#include <kos/mutex.h>
#include <kos/thread.h>

namespace devilution::net::dc_link {

void Progress::Say(const char *message)
{
	// The last byte is never written, so a reader on another thread always finds an end.
	std::strncpy(text, message, sizeof(text) - 1);
}

void Progress::Say(const char *format, int value)
{
	char message[sizeof(text)];
	std::snprintf(message, sizeof(message), format, value);
	Say(message);
}

namespace {

enum class Step : uint8_t {
	None,
	Prepare,
	Host,
	Join,
};

struct Request {
	Step step = Step::None;
	char argument[72] = ""; // an address, a phone number, or the relay's "name:port"
};

// The transports live for the rest of the run once made: a few kilobytes each, and the
// Ethernet one owns sockets that are not worth reopening for every visit to the menu.
std::unique_ptr<Transport> Transports[3];
Backend Selected = Backend::Ethernet;
Transport *Active = nullptr;

mutex_t SessionMutex = MUTEX_INITIALIZER;
/** Guarded by SessionMutex. */
Request Pending;
bool WorkerAlive = false;
TaskState State = TaskState::Idle;

Progress TaskProgress;
const char *Error = "";
bool Hosting = false;
link_t JoinedLink = NoLink;

void CopyArgument(Request &request, std::string_view argument)
{
	std::snprintf(request.argument, sizeof(request.argument), "%.*s", static_cast<int>(argument.size()), argument.data());
}

/** One step, on whichever thread; returns whether it worked. */
bool Run(const Request &request, Progress &progress)
{
	Transport &transport = *Active;
	// A link nobody collected (a join that finished just as it was cancelled) must not linger.
	if (JoinedLink != NoLink) {
		transport.Close(JoinedLink);
		JoinedLink = NoLink;
	}

	bool ok = transport.Prepare(progress);
	if (ok && request.step == Step::Host) {
		ok = transport.Host(request.argument, progress);
		Hosting = ok;
	} else if (ok && request.step == Step::Join) {
		Hosting = false;
		JoinedLink = transport.Join(request.argument, progress);
		ok = JoinedLink != NoLink;
	}
	Error = ok ? "" : transport.LastError();
	return ok;
}

void *Worker(void * /*unused*/)
{
	while (true) {
		Request request;
		mutex_lock(&SessionMutex);
		request = Pending;
		Pending.step = Step::None;
		if (request.step == Step::None) {
			WorkerAlive = false;
			mutex_unlock(&SessionMutex);
			return nullptr;
		}
		// Only now: the cancel flag belonged to the step that has just ended.
		TaskProgress.cancel = false;
		mutex_unlock(&SessionMutex);

		const bool ok = Run(request, TaskProgress);

		mutex_lock(&SessionMutex);
		// With another request waiting, this result is of no interest to anybody.
		if (Pending.step == Step::None)
			State = ok ? TaskState::Succeeded : TaskState::Failed;
		mutex_unlock(&SessionMutex);
	}
}

void Begin(Step step, std::string_view argument)
{
	mutex_lock(&SessionMutex);
	Pending.step = step;
	CopyArgument(Pending, argument);
	State = TaskState::Running;
	const bool start = !WorkerAlive;
	if (start) {
		WorkerAlive = true;
		TaskProgress.Say("");
	}
	mutex_unlock(&SessionMutex);

	if (start && thd_create(true, &Worker, nullptr) == nullptr) {
		mutex_lock(&SessionMutex);
		WorkerAlive = false;
		Pending.step = Step::None;
		State = TaskState::Failed;
		Error = "Out of memory.";
		mutex_unlock(&SessionMutex);
	}
}

} // namespace

void SelectBackend(Backend backend)
{
	// Called from the menus between games; a step left running would be using the transport.
	while (TaskBusy()) {
		CancelTask();
		thd_sleep(20);
	}

	const auto index = static_cast<size_t>(backend);
	if (Transports[index] == nullptr) {
		switch (backend) {
		case Backend::Ethernet:
			Transports[index] = MakeTcpTransport();
			break;
		case Backend::Serial:
			Transports[index] = MakeSerialTransport();
			break;
		case Backend::Modem:
			Transports[index] = MakeModemTransport();
			break;
		}
	}
	if (Active != nullptr && Active != Transports[index].get())
		EndSession();
	Selected = backend;
	Active = Transports[index].get();
}

Backend SelectedBackend()
{
	return Selected;
}

Transport *ActiveTransport()
{
	return Active;
}

void BeginPrepare()
{
	Begin(Step::Prepare, {});
}

void BeginHost(std::string_view option)
{
	Begin(Step::Host, option);
}

void BeginJoin(std::string_view address)
{
	Begin(Step::Join, address);
}

TaskState PollTask(char *status, size_t size)
{
	mutex_lock(&SessionMutex);
	const TaskState state = State;
	mutex_unlock(&SessionMutex);
	if (size != 0)
		std::snprintf(status, size, "%s", TaskProgress.text);
	return state;
}

void CancelTask()
{
	TaskProgress.cancel = true;
}

bool TaskBusy()
{
	mutex_lock(&SessionMutex);
	const bool busy = WorkerAlive;
	mutex_unlock(&SessionMutex);
	return busy;
}

const char *TaskError()
{
	return Error;
}

bool IsHosting()
{
	return Hosting;
}

link_t TakeJoinedLink()
{
	const link_t link = JoinedLink;
	JoinedLink = NoLink;
	return link;
}

bool HostNow(std::string_view option)
{
	if (Active == nullptr || TaskBusy())
		return false;
	Request request;
	request.step = Step::Host;
	CopyArgument(request, option);
	Progress progress;
	return Run(request, progress);
}

link_t JoinNow(std::string_view address)
{
	if (Active == nullptr || TaskBusy())
		return NoLink;
	Request request;
	request.step = Step::Join;
	CopyArgument(request, address);
	Progress progress;
	if (!Run(request, progress))
		return NoLink;
	return TakeJoinedLink();
}

void EndSession()
{
	while (TaskBusy()) {
		CancelTask();
		thd_sleep(20);
	}
	if (Active != nullptr)
		Active->Shutdown();
	Hosting = false;
	JoinedLink = NoLink;
	mutex_lock(&SessionMutex);
	State = TaskState::Idle;
	mutex_unlock(&SessionMutex);
}

} // namespace devilution::net::dc_link

#endif // __DREAMCAST__
