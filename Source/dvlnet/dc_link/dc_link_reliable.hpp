/**
 * @file dvlnet/dc_link/dc_link_reliable.hpp
 * @brief A reliable byte stream over a raw serial line (link cable, modem)
 *
 * Neither the serial port nor the modem's data mode delivers bytes reliably: a byte can be lost
 * while the other console is busy, a modem line flips bits, and plugging a cable produces
 * garbage. This class turns such a line into what TCP gives the Ethernet backend: every byte
 * arrives once, in order, or the link is declared lost.
 *
 * It is a protocol engine only. It never touches hardware and never blocks: received bytes are
 * pushed in with Input(), bytes to transmit are pulled out with Output(), and the time is
 * passed in. That keeps it testable on a PC (two engines joined by a simulated bad line) and
 * lets the same code serve both backends.
 *
 * On the wire (see DESIGN.md, "Link layer"):
 *   frame   = 0x7E, body with 0x7E/0x7D escaped as 0x7D (byte ^ 0x20), 0x7E
 *   body    = type, fields, payload, CRC-32 (little-endian)
 *   DATA    = seq(2) ack(2) window(1) payload(0..maxPayload); seq and ack count stream bytes
 *   HELLO   = version role rateCeiling nonce(2) echo(2)
 *   CLOSE   = nonce(2)
 * Not thread safe: the owner serialises every call.
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace devilution::net::dc_link {

/** A growable ring of bytes: no allocation while it stays under its starting size. */
class ByteQueue {
public:
	ByteQueue() = default;
	~ByteQueue();
	ByteQueue(const ByteQueue &) = delete;
	ByteQueue &operator=(const ByteQueue &) = delete;

	/** @return false if the bytes would take it past maxSize, or memory ran out; nothing is added then. */
	bool Push(const uint8_t *data, size_t size, size_t maxSize);
	/** Copies size bytes starting offset bytes from the front; they stay queued. */
	void Peek(size_t offset, uint8_t *out, size_t size) const;
	/** Copies out and removes up to size bytes; returns how many. */
	size_t Pull(uint8_t *out, size_t size);
	void Drop(size_t size);
	/** Empties the queue and gives the memory back. */
	void Reset();

	[[nodiscard]] size_t size() const
	{
		return size_;
	}
	[[nodiscard]] size_t capacity() const
	{
		return capacity_;
	}

private:
	/** Memory is not taken below this, and is given back down to it once the queue runs empty. */
	static constexpr size_t StartCapacity = 4096;

	uint8_t *data_ = nullptr;
	size_t capacity_ = 0;
	size_t head_ = 0;
	size_t size_ = 0;

	bool Resize(size_t capacity);
};

class ReliableLink {
public:
	enum class State : uint8_t {
		/** Not opened, or closed by us. */
		Closed,
		/** Looking for the other console. */
		Hello,
		/** Both sides agreed on a faster line rate; waiting for the owner to switch the port. */
		Switching,
		/** Switched; waiting for the first good frame at the new rate. */
		Verify,
		/** Carrying data. */
		Up,
		/** Was up; the other side closed, restarted or went silent. Recv() drains what is left. */
		Lost,
	};

	struct Config {
		/** Payload bytes per frame. Smaller frames lose less to one bad bit and delay less. */
		uint16_t maxPayload = 128;
		/** Bytes that may be sent and not yet acknowledged. */
		uint16_t window = 1024;
		/** With nothing else to say, a frame goes out this often (it carries ack and window). */
		uint32_t keepAliveMs = 400;
		/** No valid frame for this long ends the link. */
		uint32_t deadMs = 6000;
		uint32_t helloMs = 250;
		/** Retransmission timer before the round trip has been measured, and its limits. */
		uint32_t initialRtoMs = 300;
		uint32_t minRtoMs = 60;
		uint32_t maxRtoMs = 3000;
		/** How long the first good frame may take after a rate switch. */
		uint32_t verifyMs = 1500;
		/** Bytes Send() may queue before it refuses (the game's join burst must fit). */
		size_t maxQueued = 256 * 1024;
		/** Highest line-rate index this side may use; 0 = stay at the base rate. */
		uint8_t rateCeiling = 0;
	};

	struct Stats {
		uint32_t framesIn = 0;
		uint32_t framesOut = 0;
		/** Frames thrown away: bad CRC, bad length, or noise between frames. */
		uint32_t badFrames = 0;
		uint32_t retransmits = 0;
		uint32_t bytesIn = 0;
		uint32_t bytesOut = 0;
	};

	static constexpr size_t MaxPayload = 256;
	/** Largest number of bytes one Output() frame can take; the owner's buffer must hold it. */
	static constexpr size_t MaxWireFrame = 2 + 2 * (6 + MaxPayload + 4);

	/**
	 * Starts looking for the other console.
	 * @param host the two ends must differ in this; it decides who is player 1
	 * @param nonce any number that differs from boot to boot (the clock will do)
	 */
	void Open(const Config &config, bool host, uint16_t nonce, uint32_t now);

	/** Tells the other side and stops. Bytes still queued are discarded. */
	void Close(uint32_t now);

	/** The line under the link is gone (the modem lost its carrier). */
	void Abort(const char *problem);

	/** Bytes that arrived on the line. */
	void Input(const uint8_t *data, size_t size, uint32_t now);

	/**
	 * Bytes to put on the line now. Only whole frames are produced.
	 *
	 * A frame is started only if it fits `space` with every byte escaped, which is twice what
	 * it normally takes. An owner that paces the line therefore passes about twice what the
	 * line can take now and charges what was really written (see StreamTransport).
	 * @param space room in out
	 * @return bytes written to out
	 */
	size_t Output(uint8_t *out, size_t space, uint32_t now);

	/** Queues bytes for the other side; all or nothing. False if the link is not up or the queue is full. */
	bool Send(const uint8_t *data, size_t size);

	/** @return bytes copied, 0 if none have arrived, -1 once the link is lost and drained. */
	int Recv(uint8_t *out, size_t size);

	[[nodiscard]] State state() const
	{
		return state_;
	}
	[[nodiscard]] bool IsUp() const
	{
		return state_ == State::Up;
	}
	/** Why the link is not coming up or was lost, for the player; empty if there is nothing to say. */
	[[nodiscard]] const char *Problem() const
	{
		return problem_;
	}

	/**
	 * In state Switching: the rate index the owner must set on the port, once everything
	 * handed out by Output() has left the wire. -1 otherwise.
	 */
	[[nodiscard]] int PendingRate() const
	{
		return state_ == State::Switching && wireHellos_ == 0 ? pendingRate_ : -1;
	}
	/** The owner has set the port to PendingRate(). */
	void RateApplied(uint32_t now);
	/** The rate index in use. */
	[[nodiscard]] int Rate() const
	{
		return rate_;
	}

	/** Bytes queued by Send() that the other side has not acknowledged. */
	[[nodiscard]] size_t QueuedBytes() const
	{
		return txQueue_.size();
	}
	[[nodiscard]] const Stats &stats() const
	{
		return stats_;
	}

private:
	/** Received stream bytes waiting for Recv(). The advertised window keeps the sender inside it. */
	static constexpr size_t RxRingSize = 8192;
	static constexpr uint8_t Version = 1;
	static constexpr uint16_t MinPayload = 24;
	static constexpr size_t FramesInFlight = 6;

	Config config_;
	State state_ = State::Closed;
	const char *problem_ = "";
	bool host_ = false;
	Stats stats_;

	// Handshake
	uint16_t nonce_ = 0;
	uint16_t peerNonce_ = 0;
	bool sawPeer_ = false;
	uint8_t peerCeiling_ = 0;
	uint32_t lastHello_ = 0;
	/** HELLOs still owed after our side finished, so the other side can finish too. */
	uint8_t wireHellos_ = 0;
	uint8_t closesOwed_ = 0;
	int pendingRate_ = 0;
	int rate_ = 0;
	uint32_t verifyDeadline_ = 0;
	/** In Verify: a good frame has arrived at the new rate. */
	bool heardAtRate_ = false;
	/** Lowered each time a faster rate fails, so the same rate is not tried twice. */
	uint8_t ceiling_ = 0;

	// Sender. Sequence numbers count bytes of the stream, modulo 65536.
	ByteQueue txQueue_;
	uint16_t sndUna_ = 0;
	uint16_t sndNxt_ = 0;
	uint16_t sndMax_ = 0;
	/** The other side has room up to (not including) this stream byte. */
	uint16_t peerEdge_ = 0;
	uint32_t rto_ = 0;
	uint32_t rtoDeadline_ = 0;
	uint32_t srtt_ = 0;
	uint32_t rttVar_ = 0;
	bool timing_ = false;
	uint16_t timingEnd_ = 0;
	uint32_t timingStart_ = 0;
	uint32_t lastFastRetransmit_ = 0;
	uint32_t lastSent_ = 0;
	/** Payload per frame right now: halved when frames are lost, restored when they get through. */
	uint16_t payload_ = 0;
	uint8_t cleanAcks_ = 0;

	// Receiver
	uint16_t rcvNxt_ = 0;
	uint8_t rxRing_[RxRingSize];
	size_t rxHead_ = 0;
	size_t rxSize_ = 0;
	bool ackOwed_ = false;
	bool nakOwed_ = false;
	uint32_t lastHeard_ = 0;

	// Deframer
	uint8_t frame_[6 + MaxPayload + 4];
	size_t frameSize_ = 0;
	bool frameEscape_ = false;
	bool frameOverrun_ = false;

	void ResetStream();
	void StartHello(uint32_t now);
	void HelloDone(uint32_t now);
	void Lose(const char *problem);
	void HandleFrame(uint32_t now);
	void HandleHello(const uint8_t *body, uint32_t now);
	void HandleData(const uint8_t *body, size_t size, uint32_t now);
	void HandleAck(uint16_t ack, uint8_t window, bool nak, uint32_t now);
	[[nodiscard]] uint32_t SessionKey() const;
	void NoteLoss();
	[[nodiscard]] size_t RxFree() const
	{
		return RxRingSize - rxSize_;
	}
	size_t EmitHello(uint8_t *out);
	size_t EmitClose(uint8_t *out);
	size_t EmitData(uint8_t *out, uint16_t seq, size_t payloadOffset, size_t payloadSize);
};

} // namespace devilution::net::dc_link
