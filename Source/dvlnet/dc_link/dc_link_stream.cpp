/**
 * @file dvlnet/dc_link/dc_link_stream.cpp
 * @brief A transport made of a raw serial line and the reliable link layer
 *
 * The link layer runs on a thread of its own, every scheduler tick. The game cannot be trusted
 * to call in often enough: it spends seconds in a level load, and a link that is not answered
 * for that long would be declared dead, or (on the cable) lose bytes it never read. So the
 * thread moves bytes between the device and the link layer, and the game's Send() and Recv()
 * only touch the link layer's queues, under a mutex.
 */
#ifdef __DREAMCAST__

#include "dvlnet/dc_link/dc_link_stream.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <kos/mutex.h>
#include <kos/thread.h>
#include <kos/timer.h>

namespace devilution::net::dc_link {

namespace {

/** How long a joiner waits for the other console once the line itself is up. */
constexpr uint32_t JoinTimeoutMs = 60000;
/** Close(): how long queued output gets to leave before the link is shut. */
constexpr uint32_t CloseDrainMs = 1500;
/** A host starts listening again this long after a link ended, so the farewell frames get out. */
constexpr uint32_t ReopenDelayMs = 500;
/** Tenths of the line rate left to the game after framing, acknowledgements and resends. */
constexpr uint32_t GameShareTenths = 8;

uint32_t Now()
{
	return static_cast<uint32_t>(timer_ms_gettime64());
}

class Lock {
public:
	explicit Lock(mutex_t &mutex)
	    : mutex_(mutex)
	{
		mutex_lock(&mutex_);
	}
	~Lock()
	{
		mutex_unlock(&mutex_);
	}
	Lock(const Lock &) = delete;
	Lock &operator=(const Lock &) = delete;

private:
	mutex_t &mutex_;
};

class StreamTransport final : public Transport {
public:
	StreamTransport(std::unique_ptr<ByteDevice> device, const char *name)
	    : device_(std::move(device))
	    , name_(name)
	{
		mutex_init(&mutex_, MUTEX_TYPE_NORMAL);
	}

	~StreamTransport() override
	{
		Shutdown();
		mutex_destroy(&mutex_);
	}

	[[nodiscard]] const char *Name() const override
	{
		return name_;
	}

	bool Prepare(Progress &progress) override
	{
		if (thread_ != nullptr)
			return true; // in use, so it is there
		if (device_->Detect(progress))
			return true;
		error_ = device_->LastError();
		return false;
	}

	bool Host(std::string_view option, Progress &progress) override
	{
		Shutdown();
		if (!device_->Open(true, option, progress)) {
			error_ = device_->LastError();
			return false;
		}
		host_ = true;
		return StartThread();
	}

	link_t Join(std::string_view address, Progress &progress) override
	{
		Shutdown();
		if (!device_->Open(false, address, progress)) {
			error_ = device_->LastError();
			return NoLink;
		}
		host_ = false;
		if (!StartThread())
			return NoLink;

		const uint32_t start = Now();
		while (true) {
			const char *problem = "";
			bool up = false;
			bool lost = false;
			{
				const Lock lock(mutex_);
				up = link_.IsUp();
				lost = link_.state() == ReliableLink::State::Lost;
				problem = link_.Problem();
			}
			if (up)
				break;
			const char *failure = nullptr;
			if (progress.cancel)
				failure = "Cancelled.";
			else if (lost)
				failure = problem;
			else if (!device_->Ready() && everReady_)
				failure = "The connection was cut.";
			else if (Now() - start > JoinTimeoutMs)
				failure = problem[0] != '\0' ? problem : "The other console did not answer. Is it hosting a game?";
			if (failure != nullptr) {
				Shutdown();
				error_ = failure;
				return NoLink;
			}
			progress.Say(problem[0] != '\0' ? problem : "Looking for the other console...");
			thd_sleep(20);
		}

		const Lock lock(mutex_);
		handedOut_ = true;
		return 0;
	}

	void Shutdown() override
	{
		if (thread_ != nullptr) {
			{
				const Lock lock(mutex_);
				closing_ = true;
				link_.Close(Now());
			}
			// Three farewell frames, one per turn of the thread, and time for a slow line to
			// carry them before the device is shut under them.
			thd_sleep(150);
			running_ = false;
			thd_join(thread_, nullptr);
			thread_ = nullptr;
		}
		if (deviceOpen_) {
			device_->Close();
			deviceOpen_ = false;
		}
		handedOut_ = false;
		noticePending_ = false;
	}

	[[nodiscard]] const char *LastError() const override
	{
		return error_;
	}

	void LocalAddress(char *text, size_t size) const override
	{
		if (size != 0)
			text[0] = '\0';
	}

	link_t Accept() override
	{
		if (thread_ == nullptr || !host_)
			return NoLink;
		const Lock lock(mutex_);
		if (handedOut_ || !link_.IsUp())
			return NoLink;
		handedOut_ = true;
		return 0;
	}

	bool Send(link_t link, const uint8_t *data, size_t size) override
	{
		if (link != 0 || thread_ == nullptr)
			return false;
		const Lock lock(mutex_);
		if (!handedOut_)
			return false;
		if (link_.Send(data, size))
			return true;
		// Up and still refused: the queue is full, so the other side stopped taking bytes long
		// ago. Better a clean "player dropped" than a game that eats the heap.
		link_.Abort("The other console stopped reading.");
		return false;
	}

	int Recv(link_t link, uint8_t *buffer, size_t size) override
	{
		if (link != 0 || thread_ == nullptr)
			return RecvClosed;
		const Lock lock(mutex_);
		if (!handedOut_)
			return RecvClosed;
		return link_.Recv(buffer, size);
	}

	void Poll() override
	{
		// The thread does the work.
	}

	[[nodiscard]] bool IsOpen(link_t link) const override
	{
		if (link != 0 || thread_ == nullptr)
			return false;
		const Lock lock(mutex_);
		return handedOut_ && link_.IsUp();
	}

	void Close(link_t link) override
	{
		if (link != 0 || thread_ == nullptr)
			return;
		const uint32_t start = Now();
		while (Now() - start < CloseDrainMs) {
			{
				const Lock lock(mutex_);
				if (!handedOut_)
					return;
				if (!link_.IsUp() || link_.QueuedBytes() == 0)
					break;
			}
			thd_sleep(10);
		}
		const Lock lock(mutex_);
		link_.Close(Now());
		handedOut_ = false;
		reopenAt_ = Now() + ReopenDelayMs;
	}

	[[nodiscard]] int MaxPlayers() const override
	{
		return 2;
	}

	[[nodiscard]] uint32_t BytesPerSecond() const override
	{
		return std::max<uint32_t>(device_->BytesPerSecond() * GameShareTenths / 10, 1);
	}

	bool TakeNotice(char *text, size_t size) override
	{
		if (thread_ == nullptr)
			return false;
		if (device_->TakeNotice(text, size))
			return true;
		const Lock lock(mutex_);
		if (!noticePending_)
			return false;
		noticePending_ = false;
		std::snprintf(text, size, "%s", notice_);
		return true;
	}

private:
	std::unique_ptr<ByteDevice> device_;
	const char *name_;
	const char *error_ = "";

	/** Guards link_ and the flags below it. Never held across a device call or a sleep. */
	mutable mutex_t mutex_;
	ReliableLink link_;
	/** The provider holds link 0 (it came out of Accept() or Join()). */
	bool handedOut_ = false;
	/** Shutting down: a host must not start listening again. */
	bool closing_ = false;
	bool noticePending_ = false;
	char notice_[80] = "";
	uint32_t reopenAt_ = 0;

	bool host_ = false;
	bool deviceOpen_ = false;
	kthread_t *thread_ = nullptr;
	volatile bool running_ = false;
	volatile bool everReady_ = false;
	uint16_t nonceCounter_ = 0;

	// Used by the thread only.
	uint8_t input_[512];
	uint8_t staged_[2 * ReliableLink::MaxWireFrame];
	size_t stagedSize_ = 0;
	size_t stagedSent_ = 0;

	bool StartThread()
	{
		deviceOpen_ = true;
		closing_ = false;
		running_ = true;
		everReady_ = false;
		kthread_attr_t attributes {};
		attributes.stack_size = 16 * 1024;
		// Above the game: it runs for well under a millisecond per tick and must not wait
		// for a frame to finish drawing.
		attributes.prio = PRIO_DEFAULT - 1;
		attributes.label = "dc_link";
		thread_ = thd_create_ex(&attributes, &StreamTransport::ThreadEntry, this);
		if (thread_ == nullptr) {
			running_ = false;
			device_->Close();
			deviceOpen_ = false;
			error_ = "Out of memory.";
			return false;
		}
		return true;
	}

	static void *ThreadEntry(void *self)
	{
		static_cast<StreamTransport *>(self)->ThreadLoop();
		return nullptr;
	}

	void Note(const char *text)
	{
		std::snprintf(notice_, sizeof(notice_), "%s", text);
		noticePending_ = true;
	}

	/** Starts the handshake on a line that has just come up (or is to be listened on again). */
	void OpenLink(uint32_t now)
	{
		// Something that differs between the two consoles and from one attempt to the next:
		// the microsecond the line came up.
		const uint64_t micros = timer_us_gettime64();
		const auto nonce = static_cast<uint16_t>(micros ^ (micros >> 16) ^ (++nonceCounter_ * 40503U) ^ (host_ ? 0x8000U : 0U));
		ReliableLink::Config config = device_->LinkConfig();
		config.rateCeiling = static_cast<uint8_t>(std::min<int>(config.rateCeiling, device_->RateCount() - 1));
		device_->SetRate(0);
		link_.Open(config, host_, nonce, now);
		stagedSize_ = stagedSent_ = 0;
	}

	void ThreadLoop()
	{
		bool wasReady = false;
		bool needOpen = false;
		bool wasUp = false;
		uint32_t last = Now();
		// Bytes the line can take now. Goes below zero when a frame took more than was left.
		int32_t budget = 0;

		while (running_) {
			const uint32_t now = Now();
			const uint32_t elapsed = now - last;
			last = now;

			device_->Service(now);
			const bool ready = device_->Ready();
			if (ready != wasReady) {
				const Lock lock(mutex_);
				if (ready)
					needOpen = true;
				else
					link_.Abort("The connection was cut.");
				wasReady = ready;
				budget = 0;
			}
			if (needOpen) {
				// Not while the provider still holds the link of the call before this one:
				// it must see that one end first.
				const Lock lock(mutex_);
				if (!handedOut_) {
					OpenLink(now);
					needOpen = false;
				}
			}
			if (ready)
				everReady_ = true;

			if (ready && !needOpen) {
				const uint32_t rate = std::max<uint32_t>(device_->BytesPerSecond(), 100);
				// Never more than a tenth of a second of line queued in the device: what is
				// queued there cannot be reordered behind a fresher acknowledgement.
				const auto cap = static_cast<int32_t>(rate / 10);
				budget = std::min(budget + static_cast<int32_t>(rate * std::min<uint32_t>(elapsed, 100) / 1000), cap);

				// A few rounds, so a fast cable's bytes do not wait for the next tick.
				for (int round = 0; round < 8; round++) {
					const size_t received = device_->Read(input_, sizeof(input_));
					if (received == 0)
						break;
					const Lock lock(mutex_);
					link_.Input(input_, received, now);
				}

				int pendingRate = -1;
				{
					const Lock lock(mutex_);
					if (stagedSize_ == stagedSent_ && budget >= std::min<int32_t>(cap / 2, 128)) {
						// The link layer assumes every byte may need escaping, which is twice
						// what frames normally take: offer twice the budget, charge what it used.
						const size_t space = std::min<size_t>(sizeof(staged_), 2 * static_cast<size_t>(budget) + 64);
						stagedSize_ = link_.Output(staged_, space, now);
						stagedSent_ = 0;
						budget -= static_cast<int32_t>(stagedSize_);
					}
					pendingRate = link_.PendingRate();

					const bool up = link_.IsUp();
					if (up != wasUp) {
						if (up)
							Note("The other console is connected.");
						else if (link_.Problem()[0] != '\0')
							Note(link_.Problem());
						wasUp = up;
					}

					// A host listens again once the provider has let go of a finished link.
					const ReliableLink::State state = link_.state();
					if (host_ && !handedOut_ && !closing_ && (state == ReliableLink::State::Closed || state == ReliableLink::State::Lost)
					    && static_cast<int32_t>(now - reopenAt_) >= 0 && stagedSize_ == stagedSent_) {
						OpenLink(now);
					}
				}

				if (stagedSent_ < stagedSize_)
					stagedSent_ += device_->Write(staged_ + stagedSent_, stagedSize_ - stagedSent_);

				if (pendingRate >= 0 && stagedSent_ == stagedSize_ && device_->TxIdle()) {
					device_->SetRate(pendingRate);
					const Lock lock(mutex_);
					link_.RateApplied(Now());
				}
			}

			// One scheduler tick (10 ms) is the shortest sleep KallistiOS gives.
			thd_sleep(5);
		}
	}
};

} // namespace

std::unique_ptr<Transport> MakeStreamTransport(std::unique_ptr<ByteDevice> device, const char *name)
{
	return std::make_unique<StreamTransport>(std::move(device), name);
}

} // namespace devilution::net::dc_link

#endif // __DREAMCAST__
