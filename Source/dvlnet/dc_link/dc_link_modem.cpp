/**
 * @file dvlnet/dc_link/dc_link_modem.cpp
 * @brief System-link transport over the built-in modem: one console calls the other
 *
 * Never run on hardware, and no emulator has two modems that can call each other. Everything
 * marked TODO(hardware) is read from the KallistiOS driver
 * (kernel/arch/dreamcast/hardware/modem), not from a test.
 *
 * No internet provider and no DreamPi: the two modems talk to each other, over a real phone
 * line (one console dials the other's number) or over one phone cable between the consoles.
 * The driver gives a raw 8-bit byte stream with no error correction (it does not do V.42), so
 * the reliable link layer runs on top, exactly as on the serial cable.
 *
 * One phone cable between two consoles is not a phone line: there is no dial tone and nothing
 * ever rings. So the joiner dials without waiting for a tone, and the host has a mode that
 * answers at once and keeps answering ("direct"). TODO(hardware): modems that take their power
 * from the line (reported for some models) also need a line-voltage adapter in that cable.
 */
#ifdef __DREAMCAST__

#include "dvlnet/dc_link/dc_link_stream.hpp"

#include <cstdio>
#include <cstring>

#include <kos/thread.h>
#include <kos/timer.h>

extern "C" {
// The header has no C++ guard of its own.
#include <dc/modem/modem.h>

/**
 * Internal to the KallistiOS driver (mintr.c): what its interrupt handler does when the phone
 * rings - take the line and start the answering handshake. Called from here to answer a call
 * that never rings.
 */
void modemConnectionAnswerCallback(void *unused);
}

namespace devilution::net::dc_link {

namespace {

/** How long a joiner waits for a dial tone before dialling without one. */
constexpr int DialToneMs = 4000;
/** How long a call may take from the last digit to a connection: ringing, answer, handshake. */
constexpr uint32_t ConnectMs = 75000;
/** A host waits this long after a failed or ended call before listening again. */
constexpr uint32_t RearmMs = 1500;
/**
 * Assumed while there is no call. A host starts its game before anybody has called, and the
 * game's message size and rhythm are fixed then, so this is also the rate every modem game is
 * planned for, however fast the modems later connect.
 */
constexpr uint32_t DefaultBitsPerSecond = 14400;

uint32_t Now()
{
	return static_cast<uint32_t>(timer_ms_gettime64());
}

/** Set by the driver's event handler, which runs inside an interrupt: flags only. */
volatile bool EventConnected;
volatile bool EventEnded;

void ModemEvent(modemEvent_t event)
{
	switch (event) {
	case MODEM_EVENT_CONNECTED:
		EventConnected = true;
		break;
	case MODEM_EVENT_CONNECTION_FAILED:
	case MODEM_EVENT_DISCONNECTED:
		EventEnded = true;
		break;
	default:
		// A receive overflow empties the driver's buffer; the link layer resends.
		break;
	}
}

class ModemDevice final : public ByteDevice {
public:
	~ModemDevice() override
	{
		Close();
	}

	bool Detect(Progress &progress) override
	{
		if (initialised_)
			return true;
		progress.Say("Looking for the modem...");
		// Resets the modem and runs its self test: about half a second, or less than a
		// second to give up when the Broadband Adapter sits in the expansion port instead.
		if (modem_init() == 0) {
			error_ = "No modem found.";
			return false;
		}
		initialised_ = true;
		modem_set_event_handler(&ModemEvent);
		return true;
	}

	bool Open(bool host, std::string_view option, Progress &progress) override
	{
		if (!Detect(progress))
			return false;
		host_ = host;
		EventConnected = false;
		EventEnded = false;
		rearmPending_ = false;

		if (host) {
			direct_ = option == "direct";
			progress.Say(direct_ ? "Answering..." : "Waiting for a call...");
			Arm();
			return true;
		}

		// Digits only: a pad cannot enter anything else, and the driver has no pause symbol.
		char number[32];
		size_t length = 0;
		for (const char c : option) {
			if (length + 1 < sizeof(number) && ((c >= '0' && c <= '9') || c == '*' || c == '#'))
				number[length++] = c;
		}
		number[length] = '\0';
		const bool cable = length == 0;

		progress.Say("Starting the modem...");
		modem_set_mode(MODEM_MODE_REMOTE, MODEM_SPEED_V8_AUTO);

		if (!cable) {
			progress.Say("Waiting for a dial tone...");
			bool tone = false;
			for (int waited = 0; waited < DialToneMs && !tone; waited += 100) {
				if (progress.cancel)
					return Fail("Cancelled.");
				tone = modem_wait_dialtone(100) == 0;
			}
			// Not an error: a private exchange, or a line simulator, may give none.
			if (!tone)
				progress.Say("No dial tone. Dialling anyway...");
		}

		// The driver starts looking for the answer tone only once something has been dialled,
		// so on a bare cable one digit is sent to nobody.
		if (modem_dial(cable ? "1" : number) == 0)
			return Fail("The modem would not dial.");

		char message[sizeof(progress.text)];
		if (cable)
			std::snprintf(message, sizeof(message), "Calling the other console...");
		else
			std::snprintf(message, sizeof(message), "Dialling %s...", number);
		progress.Say(message);

		const uint32_t start = Now();
		while (modem_is_connecting() != 0) {
			if (progress.cancel)
				return Fail("Cancelled.");
			if (Now() - start > ConnectMs)
				return Fail("No answer.");
			thd_sleep(50);
		}
		if (modem_is_connected() == 0)
			return Fail(cable ? "The other console did not answer. Is it hosting on a direct cable?"
			                  : "The call did not connect.");

		progress.Say("Connected at %d bits per second.", static_cast<int>(modem_get_connection_rate()));
		return true;
	}

	void Close() override
	{
		if (!initialised_)
			return;
		// Not modem_disconnect(): it can wait five seconds for the other modem to agree. The
		// link layer has said goodbye already; dropping the line is all that is left.
		modem_set_event_handler(nullptr);
		modem_shutdown();
		initialised_ = false;
	}

	bool Ready() override
	{
		return initialised_ && modem_is_connected() != 0;
	}

	void Service(uint32_t now) override
	{
		if (!initialised_)
			return;

		if (EventConnected) {
			EventConnected = false;
			const int rate = static_cast<int>(modem_get_connection_rate());
			char text[sizeof(notice_)];
			// The game's traffic is planned for DefaultBitsPerSecond before the call exists
			// (DESIGN.md, "Bandwidth"); a slower line cannot keep up in a fight.
			std::snprintf(text, sizeof(text), rate < static_cast<int>(DefaultBitsPerSecond) ? "Modem connected at %d bits per second: a slow line, expect lag." : "Modem connected at %d bits per second.", rate);
			Note(text);
		}
		if (EventEnded) {
			EventEnded = false;
			if (host_) {
				if (!direct_)
					Note("The call ended. Waiting for another call...");
				rearmAt_ = now + RearmMs;
				rearmPending_ = true;
			} else {
				Note("The call ended.");
			}
		}
		// Also covers an answering attempt the driver gave up on without telling us.
		if (host_ && !rearmPending_ && modem_is_connecting() == 0 && modem_is_connected() == 0) {
			rearmAt_ = now + RearmMs;
			rearmPending_ = true;
		}
		if (rearmPending_ && static_cast<int32_t>(now - rearmAt_) >= 0) {
			rearmPending_ = false;
			Arm();
		}
	}

	size_t Read(uint8_t *out, size_t size) override
	{
		return static_cast<size_t>(modem_read_data(out, static_cast<int>(size)));
	}

	size_t Write(const uint8_t *data, size_t size) override
	{
		// The driver wants a non-const pointer and does not write through it. It can wait
		// here while the modems retrain; only the link thread is held up by that.
		return static_cast<size_t>(modem_write_data(const_cast<unsigned char *>(data), static_cast<int>(size)));
	}

	bool TxIdle() override
	{
		return true;
	}

	[[nodiscard]] uint32_t BytesPerSecond() const override
	{
		// Asynchronous framing: start bit, eight data bits, stop bit.
		const uint32_t bits = initialised_ && modem_is_connected() != 0 ? static_cast<uint32_t>(modem_get_connection_rate()) : 0;
		return (bits != 0 ? bits : DefaultBitsPerSecond) / 10;
	}

	[[nodiscard]] ReliableLink::Config LinkConfig() const override
	{
		ReliableLink::Config config;
		// At 3.3 KB/s a 96-byte frame is 33 ms of line: short enough that one hit costs
		// little and that a waiting acknowledgement is never far behind.
		config.maxPayload = 96;
		config.window = 768;
		config.keepAliveMs = 1000;
		// The modems retrain by themselves when the line degrades, and are silent for
		// seconds while they do. (The game drops a silent player after 10 s on its own.)
		config.deadMs = 20000;
		config.helloMs = 500;
		config.initialRtoMs = 1000;
		config.minRtoMs = 250;
		config.maxRtoMs = 4000;
		config.rateCeiling = 0;
		return config;
	}

	[[nodiscard]] const char *LastError() const override
	{
		return error_;
	}

	bool TakeNotice(char *text, size_t size) override
	{
		if (!noticePending_)
			return false;
		noticePending_ = false;
		std::snprintf(text, size, "%s", notice_);
		return true;
	}

private:
	bool initialised_ = false;
	bool host_ = false;
	/** Host on one phone cable: answer without waiting for a ring. */
	bool direct_ = false;
	bool rearmPending_ = false;
	uint32_t rearmAt_ = 0;
	const char *error_ = "";
	volatile bool noticePending_ = false;
	char notice_[80] = "";

	bool Fail(const char *error)
	{
		error_ = error;
		Close();
		return false;
	}

	void Note(const char *text)
	{
		std::snprintf(notice_, sizeof(notice_), "%s", text);
		noticePending_ = true;
	}

	/** Host: listen for the next call. */
	void Arm()
	{
		// Resets the modem and leaves it waiting for the ring signal, at the best speed
		// the two modems can agree on (V.34, up to 33,600 bits per second).
		modem_set_mode(MODEM_MODE_ANSWER, MODEM_SPEED_V8_AUTO);
		if (direct_) {
			// TODO(hardware): check that answering without a ring works. This calls into the
			// driver from a thread where the driver calls it from its interrupt; the driver
			// gives up after 25 seconds without a caller, Service() then arms it again, so a
			// host on a cable answers in a loop until somebody calls.
			modemConnectionAnswerCallback(nullptr);
		}
	}
};

} // namespace

std::unique_ptr<Transport> MakeModemTransport()
{
	return MakeStreamTransport(std::make_unique<ModemDevice>(), "modem");
}

} // namespace devilution::net::dc_link

#endif // __DREAMCAST__
