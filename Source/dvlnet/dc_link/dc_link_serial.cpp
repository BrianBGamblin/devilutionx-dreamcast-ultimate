/**
 * @file dvlnet/dc_link/dc_link_serial.cpp
 * @brief System-link transport over the console-to-console serial cable (the SH4's SCIF port)
 *
 * Never run on hardware. Everything marked TODO(hardware) is read from the SH7750 manual and
 * from KallistiOS (kernel/arch/dreamcast/hardware/scif.c), not from a test.
 *
 * The port is driven here directly and not through KallistiOS's scif_* calls, for three reasons:
 *  - its interrupt receive buffer holds 1 KB and wraps silently when it is full;
 *  - its error interrupt prints, which with the debug console on this very port puts text into
 *    the game's byte stream;
 *  - scif_write() waits in a loop for room in the 16-byte hardware queue, so writing a 500-byte
 *    game message would hold its caller for 40 ms.
 * So: our own receive and transmit rings, both filled and drained by interrupts, and a link
 * layer on top (dc_link_reliable.hpp) that resends whatever is lost anyway.
 *
 * The cable has no flow-control lines we can rely on (KallistiOS also runs it without), so a
 * byte that arrives while the 16-byte hardware queue is full is gone. The receive interrupt
 * fires at 4 bytes, which leaves 12 bytes of time: 1 ms at the base rate, 0.25 ms at the top
 * one. TODO(hardware): measure how often that is missed (Stats::badFrames) at each rate.
 */
#ifdef __DREAMCAST__

#include "dvlnet/dc_link/dc_link_stream.hpp"

#include <cstring>

#include <arch/irq.h>
#include <dc/fs_dcload.h>
#include <dc/scif.h>
#include <kos/dbgio.h>
#include <kos/thread.h>

namespace devilution::net::dc_link {

namespace {

// SCIF registers (SH7750 hardware manual, section 16).
#define DC_LINK_REG8(address) (*reinterpret_cast<volatile uint8_t *>(address))
#define DC_LINK_REG16(address) (*reinterpret_cast<volatile uint16_t *>(address))
#define SCSMR2 DC_LINK_REG16(0xffe80000)
#define SCBRR2 DC_LINK_REG8(0xffe80004)
#define SCSCR2 DC_LINK_REG16(0xffe80008)
#define SCFTDR2 DC_LINK_REG8(0xffe8000c)
#define SCFSR2 DC_LINK_REG16(0xffe80010)
#define SCFRDR2 DC_LINK_REG8(0xffe80014)
#define SCFCR2 DC_LINK_REG16(0xffe80018)
#define SCFDR2 DC_LINK_REG16(0xffe8001c)
#define SCSPTR2 DC_LINK_REG16(0xffe80020)
#define SCLSR2 DC_LINK_REG16(0xffe80024)

constexpr uint16_t ControlTransmitInterrupt = 0x80;
constexpr uint16_t ControlReceiveInterrupt = 0x40;
constexpr uint16_t ControlTransmit = 0x20;
constexpr uint16_t ControlReceive = 0x10;
constexpr uint16_t ControlErrorInterrupt = 0x08;

constexpr uint16_t StatusErrors = 0x9c; // ER, BRK, FER, PER
constexpr uint16_t StatusTransmitEnd = 0x40;
constexpr uint16_t StatusTransmitRoom = 0x20;
constexpr uint16_t StatusReceived = 0x03; // RDF, DR

constexpr unsigned HardwareQueue = 16;

/**
 * The bit rate is 50 MHz / (32 * (divisor + 1)). Both consoles divide the same clock, so any
 * divisor matches exactly between them; the first is the one KallistiOS uses for "115200".
 * TODO(hardware): which of the faster ones the cable and the interrupt latency really hold.
 * The link layer tries the fastest allowed and falls back by itself.
 */
struct LineRate {
	uint8_t divisor;
	uint32_t bitsPerSecond;
};
constexpr LineRate Rates[] = {
	{ 12, 120192 },
	{ 5, 260416 },
	{ 2, 520833 },
};
constexpr int RateCountValue = static_cast<int>(sizeof(Rates) / sizeof(Rates[0]));

/**
 * The fastest entry of Rates the link may try. 1 and not 2: at 520,833 bits per second the
 * hardware queue overflows after 0.25 ms without service, and nobody has measured how long
 * this game keeps interrupts off. TODO(hardware): try 2 on two consoles.
 */
constexpr uint8_t RateCeiling = 1;

/** A ring written from one side and read from the other, one of them an interrupt handler. */
template <size_t Size>
struct Ring {
	// The index arithmetic below wraps through 2^32, which only works for a power of two.
	static_assert((Size & (Size - 1)) == 0, "ring size must be a power of two");
	uint8_t data[Size];
	volatile uint32_t head = 0; // next byte to read
	volatile uint32_t tail = 0; // next free place

	[[nodiscard]] uint32_t used() const
	{
		return (tail - head) % Size;
	}
	[[nodiscard]] bool full() const
	{
		return used() == Size - 1;
	}
	void push(uint8_t byte)
	{
		data[tail] = byte;
		tail = (tail + 1) % Size;
	}
	uint8_t pop()
	{
		const uint8_t byte = data[head];
		head = (head + 1) % Size;
		return byte;
	}
	void clear()
	{
		head = 0;
		tail = 0;
	}
};

class SerialDevice final : public ByteDevice {
public:
	~SerialDevice() override
	{
		Close();
	}

	bool Detect(Progress & /*progress*/) override
	{
		if (dcload_type == DCLOAD_TYPE_SER) {
			error_ = "The serial port is in use by the debug loader (dcload-serial).";
			return false;
		}
		// A cable cannot be detected: nothing answers until the other console is listening.
		return true;
	}

	bool Open(bool /*host*/, std::string_view /*option*/, Progress &progress) override
	{
		if (!Detect(progress))
			return false;
		if (open_)
			return true;

		// KallistiOS writes its debug text to this port when no debug loader is attached, and
		// so does every printf of the game. One stray line corrupts a frame; a steady stream of
		// them makes the link useless. Silence it for as long as the port is ours.
		const char *console = dbgio_dev_get();
		consoleWasSerial_ = console != nullptr && std::strcmp(console, "scif") == 0;
		if (consoleWasSerial_)
			dbgio_dev_select("null");
		scif_set_irq_usage(0);

		receive_.clear();
		transmit_.clear();
		overruns_ = 0;

		irq_set_handler(EXC_SCIF_ERI, &SerialDevice::ErrorInterrupt, this);
		irq_set_handler(EXC_SCIF_BRI, &SerialDevice::ErrorInterrupt, this);
		irq_set_handler(EXC_SCIF_RXI, &SerialDevice::ReceiveInterrupt, this);
		irq_set_handler(EXC_SCIF_TXI, &SerialDevice::TransmitInterrupt, this);
		open_ = true;
		SetRate(0);
		// The priority KallistiOS gives this port in its own interrupt mode: above the
		// timer and the video interrupts, because the hardware queue is so short.
		irq_set_priority(IRQ_SRC_SCIF, 14);
		return true;
	}

	void Close() override
	{
		if (!open_)
			return;
		open_ = false;
		SCSCR2 = 0;
		irq_set_priority(IRQ_SRC_SCIF, IRQ_PRIO_MASKED);
		irq_set_handler(EXC_SCIF_ERI, nullptr, nullptr);
		irq_set_handler(EXC_SCIF_BRI, nullptr, nullptr);
		irq_set_handler(EXC_SCIF_RXI, nullptr, nullptr);
		irq_set_handler(EXC_SCIF_TXI, nullptr, nullptr);

		// Hand the port back the way KallistiOS set it up at boot.
		scif_set_parameters(DEFAULT_SERIAL_BAUD, DEFAULT_SERIAL_FIFO);
		scif_init();
		if (consoleWasSerial_)
			dbgio_dev_select("scif");
	}

	bool Ready() override
	{
		return open_;
	}

	size_t Read(uint8_t *out, size_t size) override
	{
		// Only this side moves head and only the interrupt moves tail, so no lock is needed.
		size_t count = 0;
		while (count < size && receive_.used() != 0)
			out[count++] = receive_.pop();
		return count;
	}

	size_t Write(const uint8_t *data, size_t size) override
	{
		if (!open_)
			return 0;
		size_t count = 0;
		while (count < size && !transmit_.full())
			transmit_.push(data[count++]);
		if (count != 0) {
			// The control register is also written by the transmit interrupt (to switch
			// itself off), so it is changed with interrupts held.
			const irq_mask_t state = irq_disable();
			SCSCR2 |= ControlTransmitInterrupt;
			irq_restore(state);
		}
		return count;
	}

	bool TxIdle() override
	{
		return transmit_.used() == 0 && ((SCFDR2 >> 8) & 0x1f) == 0 && (SCFSR2 & StatusTransmitEnd) != 0;
	}

	[[nodiscard]] uint32_t BytesPerSecond() const override
	{
		// Start bit, eight data bits, stop bit.
		return Rates[rate_].bitsPerSecond / 10;
	}

	[[nodiscard]] int RateCount() const override
	{
		return RateCountValue;
	}

	void SetRate(int index) override
	{
		if (!open_ || index < 0 || index >= RateCountValue)
			return;
		rate_ = index;

		// The order KallistiOS's scif_init() uses: everything off, queues in reset, rate, a
		// pause of at least one bit time, queues released, flags cleared, everything on.
		SCSCR2 = 0;
		SCFCR2 = 0x06;
		SCSMR2 = 0; // 8 bits, no parity, 1 stop bit, undivided clock
		SCBRR2 = Rates[index].divisor;
		thd_sleep(2);
		receive_.clear();
		// Receive interrupt at 4 bytes (it also fires when fewer have waited 15 bit times),
		// transmit interrupt when 8 or fewer are left, no hardware flow control.
		SCFCR2 = 0x40;
		SCSPTR2 = 0;
		(void)SCFSR2;
		SCFSR2 = 0x60;
		(void)SCLSR2;
		SCLSR2 = 0;
		SCSCR2 = ControlTransmit | ControlReceive | ControlReceiveInterrupt | ControlErrorInterrupt
		    | (transmit_.used() != 0 ? ControlTransmitInterrupt : 0);
	}

	[[nodiscard]] ReliableLink::Config LinkConfig() const override
	{
		ReliableLink::Config config;
		// A cable is clean, so frames can be long: 12 bytes of overhead on 192 is 6%.
		config.maxPayload = 192;
		config.window = 2048;
		config.keepAliveMs = 250;
		config.deadMs = 5000;
		config.helloMs = 200;
		config.initialRtoMs = 150;
		config.minRtoMs = 40;
		config.rateCeiling = RateCeiling;
		return config;
	}

	[[nodiscard]] const char *LastError() const override
	{
		return error_;
	}

private:
	bool open_ = false;
	bool consoleWasSerial_ = false;
	int rate_ = 0;
	const char *error_ = "";
	volatile uint32_t overruns_ = 0;
	// 4 KB is 340 ms of line at the base rate and 80 ms at the top one; the link thread
	// empties it every 10 to 20 ms.
	Ring<4096> receive_;
	Ring<1024> transmit_;

	static void ReceiveInterrupt(irq_t /*code*/, irq_context_t * /*context*/, void *data)
	{
		auto *self = static_cast<SerialDevice *>(data);
		while ((SCFDR2 & 0x1f) != 0) {
			const uint8_t byte = SCFRDR2;
			if (!self->receive_.full())
				self->receive_.push(byte);
			else
				self->overruns_ = self->overruns_ + 1;
		}
		// Flags are cleared by reading them set and writing them back as 0.
		SCFSR2 &= ~StatusReceived;
	}

	static void TransmitInterrupt(irq_t /*code*/, irq_context_t * /*context*/, void *data)
	{
		auto *self = static_cast<SerialDevice *>(data);
		while (self->transmit_.used() != 0 && ((SCFDR2 >> 8) & 0x1f) < HardwareQueue)
			SCFTDR2 = self->transmit_.pop();
		SCFSR2 &= ~(StatusTransmitRoom | StatusTransmitEnd);
		if (self->transmit_.used() == 0)
			SCSCR2 &= ~ControlTransmitInterrupt;
	}

	static void ErrorInterrupt(irq_t /*code*/, irq_context_t * /*context*/, void *data)
	{
		auto *self = static_cast<SerialDevice *>(data);
		// A framing error or break (a cable being plugged) leaves reception running; the
		// damaged byte is read like any other and the link layer's CRC rejects its frame.
		if ((SCFSR2 & StatusErrors) != 0)
			SCFSR2 &= ~StatusErrors;
		// An overrun stops reception until it is acknowledged.
		if ((SCLSR2 & 0x01) != 0) {
			SCLSR2 = 0;
			self->overruns_ = self->overruns_ + 1;
		}
	}
};

} // namespace

std::unique_ptr<Transport> MakeSerialTransport()
{
	return MakeStreamTransport(std::make_unique<SerialDevice>(), "serial cable");
}

} // namespace devilution::net::dc_link

#endif // __DREAMCAST__
