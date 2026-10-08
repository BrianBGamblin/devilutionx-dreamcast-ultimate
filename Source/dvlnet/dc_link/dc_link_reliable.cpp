/**
 * @file dvlnet/dc_link/dc_link_reliable.cpp
 * @brief A reliable byte stream over a raw serial line (link cable, modem)
 *
 * Plain C++ with no console or game dependency on purpose: tools/ in DESIGN.md describes the PC
 * test that runs two of these against each other over a simulated bad line.
 */
#include "dvlnet/dc_link/dc_link_reliable.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace devilution::net::dc_link {

namespace {

constexpr uint8_t FrameFlag = 0x7E;
constexpr uint8_t FrameEscape = 0x7D;
constexpr uint8_t EscapeXor = 0x20;

constexpr uint8_t TypeData = 1;
constexpr uint8_t TypeHello = 2;
constexpr uint8_t TypeClose = 3;
constexpr uint8_t TypeMask = 0x0F;
/** DATA: something arrived out of order; resend from the acknowledged byte. */
constexpr uint8_t FlagNak = 0x80;
/** DATA: the sender has received a good frame at the present line rate. */
constexpr uint8_t FlagHeard = 0x40;

constexpr size_t CrcSize = 4;
constexpr size_t DataHeaderSize = 6;
constexpr size_t HelloBodySize = 8;
constexpr size_t CloseBodySize = 3;
/** Room an empty DATA frame or a HELLO needs in the worst case (every byte escaped). */
constexpr size_t SmallFrameSpace = 2 + 2 * (HelloBodySize + CrcSize);

/** The receive window travels in one byte, in these units. */
constexpr size_t WindowUnit = 64;

constexpr uint32_t HandshakeCrcSeed = 0xFFFFFFFF;

/**
 * CRC-32 (the Ethernet polynomial), a nibble at a time: 64 bytes of table instead of 1 KB.
 * 32 bits and not 16 because a damaged frame that slips through puts wrong bytes into a
 * lock-step game, and a poor phone line can damage thousands of frames in an evening.
 */
uint32_t Crc32(uint32_t crc, const uint8_t *data, size_t size)
{
	static const uint32_t Table[16] = {
		0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC, 0x76DC4190, 0x6B6B51F4, 0x4DB26158, 0x5005713C,
		0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C, 0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C
	};
	for (size_t i = 0; i < size; i++) {
		crc ^= data[i];
		crc = (crc >> 4) ^ Table[crc & 0x0F];
		crc = (crc >> 4) ^ Table[crc & 0x0F];
	}
	return crc;
}

uint32_t Load32(const uint8_t *data)
{
	return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8)
	    | (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
}

void Store32(uint8_t *data, uint32_t value)
{
	data[0] = static_cast<uint8_t>(value);
	data[1] = static_cast<uint8_t>(value >> 8);
	data[2] = static_cast<uint8_t>(value >> 16);
	data[3] = static_cast<uint8_t>(value >> 24);
}

uint16_t Load16(const uint8_t *data)
{
	return static_cast<uint16_t>(data[0] | (data[1] << 8));
}

void Store16(uint8_t *data, uint16_t value)
{
	data[0] = static_cast<uint8_t>(value);
	data[1] = static_cast<uint8_t>(value >> 8);
}

/** True if sequence number a is before b. */
bool SeqBefore(uint16_t a, uint16_t b)
{
	return static_cast<uint16_t>(a - b) >= 0x8000;
}

/** Appends the CRC to body (which has room for it) and writes the escaped frame. */
size_t WriteFrame(uint8_t *out, uint8_t *body, size_t size, uint32_t crcSeed)
{
	Store32(body + size, Crc32(crcSeed, body, size));
	size += CrcSize;

	uint8_t *p = out;
	*p++ = FrameFlag;
	for (size_t i = 0; i < size; i++) {
		const uint8_t byte = body[i];
		if (byte == FrameFlag || byte == FrameEscape) {
			*p++ = FrameEscape;
			*p++ = byte ^ EscapeXor;
		} else {
			*p++ = byte;
		}
	}
	*p++ = FrameFlag;
	return static_cast<size_t>(p - out);
}

} // namespace

ByteQueue::~ByteQueue()
{
	std::free(data_);
}

bool ByteQueue::Resize(size_t capacity)
{
	// malloc, not new: with exceptions off a failed new ends the game, and running out of
	// memory during a join burst should only end the link.
	auto *data = static_cast<uint8_t *>(std::malloc(capacity));
	if (data == nullptr)
		return false;
	if (size_ != 0)
		Peek(0, data, size_);
	std::free(data_);
	data_ = data;
	capacity_ = capacity;
	head_ = 0;
	return true;
}

bool ByteQueue::Push(const uint8_t *data, size_t size, size_t maxSize)
{
	if (size_ + size > maxSize)
		return false;
	if (size_ + size > capacity_) {
		size_t capacity = std::max(capacity_, StartCapacity);
		while (capacity < size_ + size)
			capacity *= 2;
		if (!Resize(capacity))
			return false;
	}
	const size_t tail = (head_ + size_) % capacity_;
	const size_t first = std::min(size, capacity_ - tail);
	std::memcpy(data_ + tail, data, first);
	std::memcpy(data_, data + first, size - first);
	size_ += size;
	return true;
}

void ByteQueue::Peek(size_t offset, uint8_t *out, size_t size) const
{
	const size_t start = (head_ + offset) % capacity_;
	const size_t first = std::min(size, capacity_ - start);
	std::memcpy(out, data_ + start, first);
	std::memcpy(out + first, data_, size - first);
}

size_t ByteQueue::Pull(uint8_t *out, size_t size)
{
	size = std::min(size, size_);
	if (size == 0)
		return 0;
	Peek(0, out, size);
	Drop(size);
	return size;
}

void ByteQueue::Drop(size_t size)
{
	size = std::min(size, size_);
	size_ -= size;
	if (size_ == 0) {
		head_ = 0;
		// After a burst, give the big block back; in ordinary play this never runs.
		if (capacity_ > StartCapacity)
			Resize(StartCapacity);
		return;
	}
	head_ = (head_ + size) % capacity_;
}

void ByteQueue::Reset()
{
	std::free(data_);
	data_ = nullptr;
	capacity_ = 0;
	head_ = 0;
	size_ = 0;
}

void ReliableLink::Open(const Config &config, bool host, uint16_t nonce, uint32_t now)
{
	config_ = config;
	config_.maxPayload = std::clamp<uint16_t>(config_.maxPayload, MinPayload, MaxPayload);
	// Sequence numbers are 16 bits; keeping the window far below half their range is what makes
	// "before" and "after" unambiguous.
	config_.window = std::clamp<uint16_t>(config_.window, config_.maxPayload, 8192);
	host_ = host;
	nonce_ = nonce;
	ceiling_ = config_.rateCeiling;
	rate_ = 0;
	stats_ = {};
	closesOwed_ = 0;
	StartHello(now);
}

void ReliableLink::StartHello(uint32_t now)
{
	// 0 means "I have not heard you yet" in a HELLO's echo field.
	if (nonce_ == 0)
		nonce_ = 1;
	state_ = State::Hello;
	problem_ = "";
	sawPeer_ = false;
	peerNonce_ = 0;
	peerCeiling_ = 0;
	wireHellos_ = 0;
	pendingRate_ = 0;
	lastHello_ = now - config_.helloMs;
	frameSize_ = 0;
	frameEscape_ = false;
	frameOverrun_ = false;
	ResetStream();
}

void ReliableLink::ResetStream()
{
	txQueue_.Reset();
	sndUna_ = sndNxt_ = sndMax_ = 0;
	peerEdge_ = config_.window;
	rto_ = config_.initialRtoMs;
	rtoDeadline_ = 0;
	srtt_ = rttVar_ = 0;
	timing_ = false;
	lastFastRetransmit_ = 0;
	rcvNxt_ = 0;
	rxHead_ = rxSize_ = 0;
	ackOwed_ = nakOwed_ = false;
	payload_ = config_.maxPayload;
	cleanAcks_ = 0;
}

void ReliableLink::NoteLoss()
{
	// On a noisy line a short frame gets through where a long one never does: at one bad
	// byte in fifty, a 137-byte frame survives 6 times in 100 and a 25-byte one 60 times.
	payload_ = std::max<uint16_t>(payload_ * 3 / 4, MinPayload);
	cleanAcks_ = 0;
	timing_ = false; // a resent byte's round trip cannot be told from the original's
	stats_.retransmits++;
}

void ReliableLink::HelloDone(uint32_t now)
{
	ResetStream();
	// The other side finishes only when it hears a HELLO that echoes its number. One was just
	// answered; a few more cover a lost one.
	wireHellos_ = 3;
	lastHeard_ = now;
	lastSent_ = now;
	const int target = std::min(ceiling_, peerCeiling_);
	if (target > 0) {
		pendingRate_ = target;
		state_ = State::Switching;
	} else {
		state_ = State::Up;
	}
}

void ReliableLink::RateApplied(uint32_t now)
{
	if (state_ != State::Switching)
		return;
	rate_ = pendingRate_;
	frameSize_ = 0;
	frameEscape_ = false;
	frameOverrun_ = false;
	if (rate_ == 0) {
		// Back at the base rate after a faster one failed: look for the other console again,
		// as a new session so nothing of the failed one is mistaken for it.
		nonce_ = static_cast<uint16_t>(nonce_ + 0x9E37);
		StartHello(now);
		return;
	}
	state_ = State::Verify;
	verifyDeadline_ = now + config_.verifyMs;
	heardAtRate_ = false;
	lastSent_ = now - config_.keepAliveMs;
}

void ReliableLink::Lose(const char *problem)
{
	state_ = State::Lost;
	problem_ = problem;
	txQueue_.Reset();
}

void ReliableLink::Close(uint32_t now)
{
	if (state_ == State::Up || state_ == State::Verify)
		closesOwed_ = 3;
	state_ = State::Closed;
	txQueue_.Reset();
	rxHead_ = rxSize_ = 0;
	lastSent_ = now;
}

void ReliableLink::Abort(const char *problem)
{
	if (state_ == State::Closed || state_ == State::Lost)
		return;
	if (state_ == State::Hello) {
		state_ = State::Closed;
		return;
	}
	closesOwed_ = 0;
	Lose(problem);
}

uint32_t ReliableLink::SessionKey() const
{
	// Frames of another session (a console that was restarted, a failed rate switch) fail the
	// CRC instead of being taken for this one's. Costs no bytes on the wire. Both ends must
	// arrive at the same number, hence host first.
	const uint16_t hostNonce = host_ ? nonce_ : peerNonce_;
	const uint16_t joinerNonce = host_ ? peerNonce_ : nonce_;
	return ~((static_cast<uint32_t>(hostNonce) << 16) | joinerNonce);
}

void ReliableLink::Input(const uint8_t *data, size_t size, uint32_t now)
{
	for (size_t i = 0; i < size; i++) {
		uint8_t byte = data[i];
		if (byte == FrameFlag) {
			if (frameSize_ != 0 || frameOverrun_) {
				if (frameOverrun_ || frameEscape_)
					stats_.badFrames++;
				else
					HandleFrame(now);
			}
			frameSize_ = 0;
			frameEscape_ = false;
			frameOverrun_ = false;
			continue;
		}
		if (byte == FrameEscape) {
			frameEscape_ = true;
			continue;
		}
		if (frameEscape_) {
			byte ^= EscapeXor;
			frameEscape_ = false;
		}
		if (frameSize_ < sizeof(frame_))
			frame_[frameSize_++] = byte;
		else
			frameOverrun_ = true; // noise, or a frame longer than any we send: skip to the next flag
	}
}

void ReliableLink::HandleFrame(uint32_t now)
{
	if (frameSize_ < 1 + CrcSize) {
		stats_.badFrames++;
		return;
	}
	const size_t size = frameSize_ - CrcSize;
	const uint32_t received = Load32(frame_ + size);
	const uint8_t type = frame_[0] & TypeMask;

	if (type == TypeHello || type == TypeClose) {
		const size_t expected = type == TypeHello ? HelloBodySize : CloseBodySize;
		if (size != expected || Crc32(HandshakeCrcSeed, frame_, size) != received) {
			stats_.badFrames++;
			return;
		}
		stats_.framesIn++;
		if (type == TypeHello) {
			HandleHello(frame_, now);
		} else if (sawPeer_ && Load16(frame_ + 1) == peerNonce_
		    && (state_ == State::Up || state_ == State::Verify || state_ == State::Switching)) {
			Lose("The other console left the game.");
		}
		return;
	}

	if (type != TypeData || size < DataHeaderSize || !sawPeer_
	    || Crc32(SessionKey(), frame_, size) != received) {
		stats_.badFrames++;
		return;
	}
	if (state_ == State::Hello) {
		// Only a console that has finished the handshake with us can make this CRC come out
		// right, so our last HELLO reached it even though its answer did not reach us.
		HelloDone(now);
	}
	if (state_ != State::Up && state_ != State::Verify)
		return;
	stats_.framesIn++;
	HandleData(frame_, size, now);
}

void ReliableLink::HandleHello(const uint8_t *body, uint32_t now)
{
	const uint8_t version = body[1];
	const bool peerIsHost = body[2] != 0;
	const uint8_t ceiling = body[3];
	const uint16_t nonce = Load16(body + 4);
	const uint16_t echo = Load16(body + 6);

	if (state_ == State::Closed || state_ == State::Lost)
		return;
	if (version != Version) {
		problem_ = "The other console runs a different version of the game.";
		return;
	}
	if (peerIsHost == host_) {
		problem_ = host_ ? "Both consoles are hosting. One of them must join."
		                 : "Both consoles are joining. One of them must host.";
		return;
	}

	if (state_ == State::Hello) {
		problem_ = "";
		if (!sawPeer_ || peerNonce_ != nonce) {
			sawPeer_ = true;
			peerNonce_ = nonce;
			lastHello_ = now - config_.helloMs; // answer at once
		}
		peerCeiling_ = ceiling;
		if (echo == nonce_)
			HelloDone(now);
		return;
	}

	if (nonce != peerNonce_) {
		Lose("The other console was restarted.");
		return;
	}
	// The same console, still asking: our answer was lost. (An echo of our number is a late
	// duplicate and needs nothing.)
	if (echo != nonce_ && wireHellos_ == 0)
		wireHellos_ = 1;
}

void ReliableLink::HandleAck(uint16_t ack, uint8_t window, bool nak, uint32_t now)
{
	const uint16_t outstanding = static_cast<uint16_t>(sndMax_ - sndUna_);
	const uint16_t acked = static_cast<uint16_t>(ack - sndUna_);
	if (acked > outstanding)
		return; // acknowledges bytes never sent: a damaged frame that passed the CRC, or stale

	// The window counts from the acknowledged byte, so bytes already on their way are not
	// counted twice.
	peerEdge_ = static_cast<uint16_t>(ack + window * WindowUnit);

	if (acked != 0) {
		txQueue_.Drop(acked);
		sndUna_ = ack;
		// After a go-back the resend pointer can be behind what the other side already has.
		if (SeqBefore(sndNxt_, sndUna_))
			sndNxt_ = sndUna_;
		if (timing_ && !SeqBefore(ack, timingEnd_)) {
			timing_ = false;
			const uint32_t rtt = std::max<uint32_t>(now - timingStart_, 1);
			if (srtt_ == 0) {
				srtt_ = rtt;
				rttVar_ = rtt / 2;
			} else {
				const uint32_t diff = srtt_ > rtt ? srtt_ - rtt : rtt - srtt_;
				rttVar_ = (3 * rttVar_ + diff) / 4;
				srtt_ = (7 * srtt_ + rtt) / 8;
			}
		}
		// Progress cancels any back-off. The margin covers the caller's polling interval.
		rto_ = srtt_ == 0 ? config_.initialRtoMs
		                  : std::clamp(srtt_ + 4 * rttVar_ + 20, config_.minRtoMs, config_.maxRtoMs);
		rtoDeadline_ = now + rto_;
		if (payload_ < config_.maxPayload && ++cleanAcks_ >= 4) {
			payload_ = std::min<uint16_t>(payload_ + payload_ / 4, config_.maxPayload);
			cleanAcks_ = 0;
		}
		return;
	}

	if (nak && outstanding != 0 && now - lastFastRetransmit_ >= rto_ / 2) {
		// The other side has a gap. Resend from the gap now instead of waiting for the timer,
		// but not for every frame that follows the gap.
		sndNxt_ = sndUna_;
		lastFastRetransmit_ = now;
		rtoDeadline_ = now + rto_;
		NoteLoss();
	}
}

void ReliableLink::HandleData(const uint8_t *body, size_t size, uint32_t now)
{
	const uint8_t flags = body[0];
	const uint16_t seq = Load16(body + 1);
	const uint16_t ack = Load16(body + 3);
	const uint8_t *payload = body + DataHeaderSize;
	size_t payloadSize = size - DataHeaderSize;

	lastHeard_ = now;
	if (state_ == State::Verify) {
		if (!heardAtRate_) {
			// First good frame at the new rate: the other side gets a little longer to hear
			// that we heard it.
			heardAtRate_ = true;
			verifyDeadline_ = now + config_.verifyMs;
		}
		// Up only when the line works in both directions: we hear the other side, and it
		// says it hears us. Otherwise one side could stay at a rate the other gave up on.
		if ((flags & FlagHeard) != 0) {
			state_ = State::Up;
			ackOwed_ = true;
		}
	}

	HandleAck(ack, body[5], (flags & FlagNak) != 0, now);

	if (payloadSize == 0 || state_ != State::Up)
		return;

	ackOwed_ = true;
	if (seq != rcvNxt_) {
		if (!SeqBefore(seq, rcvNxt_)) {
			nakOwed_ = true; // a frame before this one was lost
			return;
		}
		// A resend that starts before what we have; keep only the part that is new.
		const uint16_t duplicate = static_cast<uint16_t>(rcvNxt_ - seq);
		if (duplicate >= payloadSize)
			return;
		payload += duplicate;
		payloadSize -= duplicate;
	}
	// A whole frame or nothing. The sender respects the advertised window, so this only
	// drops frames sent before it learned the window had shrunk.
	if (payloadSize > RxFree())
		return;
	const size_t tail = (rxHead_ + rxSize_) % RxRingSize;
	const size_t first = std::min(payloadSize, RxRingSize - tail);
	std::memcpy(rxRing_ + tail, payload, first);
	std::memcpy(rxRing_, payload + first, payloadSize - first);
	rxSize_ += payloadSize;
	rcvNxt_ = static_cast<uint16_t>(rcvNxt_ + payloadSize);
	stats_.bytesIn += static_cast<uint32_t>(payloadSize);
}

size_t ReliableLink::EmitHello(uint8_t *out)
{
	uint8_t body[HelloBodySize + CrcSize];
	body[0] = TypeHello;
	body[1] = Version;
	body[2] = host_ ? 1 : 0;
	body[3] = ceiling_;
	Store16(body + 4, nonce_);
	Store16(body + 6, sawPeer_ ? peerNonce_ : 0);
	stats_.framesOut++;
	return WriteFrame(out, body, HelloBodySize, HandshakeCrcSeed);
}

size_t ReliableLink::EmitClose(uint8_t *out)
{
	uint8_t body[CloseBodySize + CrcSize];
	body[0] = TypeClose;
	Store16(body + 1, nonce_);
	stats_.framesOut++;
	return WriteFrame(out, body, CloseBodySize, HandshakeCrcSeed);
}

size_t ReliableLink::EmitData(uint8_t *out, uint16_t seq, size_t payloadOffset, size_t payloadSize)
{
	uint8_t body[DataHeaderSize + MaxPayload + CrcSize];
	uint8_t flags = TypeData;
	if (nakOwed_)
		flags |= FlagNak;
	if (state_ == State::Up || heardAtRate_)
		flags |= FlagHeard;
	body[0] = flags;
	Store16(body + 1, seq);
	Store16(body + 3, rcvNxt_);
	body[5] = static_cast<uint8_t>(std::min<size_t>(RxFree() / WindowUnit, 255));
	if (payloadSize != 0)
		txQueue_.Peek(payloadOffset, body + DataHeaderSize, payloadSize);
	if (state_ == State::Up) {
		ackOwed_ = false;
		nakOwed_ = false;
	}
	stats_.framesOut++;
	stats_.bytesOut += static_cast<uint32_t>(payloadSize);
	return WriteFrame(out, body, DataHeaderSize + payloadSize, SessionKey());
}

size_t ReliableLink::Output(uint8_t *out, size_t space, uint32_t now)
{
	size_t used = 0;

	if (closesOwed_ > 0) {
		if (space < SmallFrameSpace)
			return 0;
		closesOwed_--;
		return EmitClose(out);
	}

	switch (state_) {
	case State::Closed:
	case State::Lost:
		return 0;

	case State::Hello:
		if (now - lastHello_ < config_.helloMs || space < SmallFrameSpace)
			return 0;
		lastHello_ = now;
		return EmitHello(out);

	case State::Switching:
		// The owner switches the port once these are out (PendingRate()).
		if (wireHellos_ == 0 || space < SmallFrameSpace)
			return 0;
		wireHellos_--;
		return EmitHello(out);

	case State::Verify:
		if (static_cast<int32_t>(now - verifyDeadline_) >= 0) {
			// The faster rate does not work on this cable. Never try it again in this
			// session; the owner puts the port back and the handshake starts over.
			ceiling_ = static_cast<uint8_t>(rate_ - 1);
			pendingRate_ = 0;
			wireHellos_ = 0;
			state_ = State::Switching;
			return 0;
		}
		if (now - lastSent_ < 50 || space < SmallFrameSpace)
			return 0;
		lastSent_ = now;
		return EmitData(out, sndNxt_, 0, 0);

	case State::Up:
		break;
	}

	if (wireHellos_ > 0 && space - used >= SmallFrameSpace) {
		wireHellos_--;
		used += EmitHello(out + used);
	}

	if (now - lastHeard_ > config_.deadMs) {
		Lose("The other console stopped answering.");
		return used;
	}

	if (sndMax_ != sndUna_ && static_cast<int32_t>(now - rtoDeadline_) >= 0) {
		// Nothing acknowledged in time: go back and resend everything outstanding, and wait
		// longer before doing it again.
		sndNxt_ = sndUna_;
		rto_ = std::min(rto_ * 2, config_.maxRtoMs);
		rtoDeadline_ = now + rto_;
		NoteLoss();
	}

	bool sent = false;
	while (true) {
		const size_t inFlight = static_cast<uint16_t>(sndNxt_ - sndUna_);
		const size_t unsent = txQueue_.size() - inFlight;
		if (unsent == 0)
			break;
		// A lost frame costs a resend of everything sent after it, so no more than a few
		// frames are ever under way.
		const size_t window = std::min<size_t>(config_.window, FramesInFlight * payload_);
		if (inFlight >= window)
			break;
		size_t allowed = SeqBefore(sndNxt_, peerEdge_) ? static_cast<uint16_t>(peerEdge_ - sndNxt_) : 0;
		// A closed window is probed with a single byte, so a lost window update cannot
		// stall the stream for good.
		if (allowed == 0 && inFlight == 0)
			allowed = 1;
		if (allowed == 0)
			break;
		size_t payloadSize = std::min({ unsent, static_cast<size_t>(payload_), window - inFlight, allowed });
		const size_t room = space - used;
		if (room < 2 + 2 * (DataHeaderSize + CrcSize + payloadSize)) {
			if (room < SmallFrameSpace + 2)
				break;
			payloadSize = std::min(payloadSize, (room - 2) / 2 - DataHeaderSize - CrcSize);
			if (payloadSize == 0)
				break;
		}

		const bool wasIdle = sndMax_ == sndUna_;
		used += EmitData(out + used, sndNxt_, inFlight, payloadSize);
		sndNxt_ = static_cast<uint16_t>(sndNxt_ + payloadSize);
		if (SeqBefore(sndMax_, sndNxt_)) {
			sndMax_ = sndNxt_;
			if (!timing_) {
				timing_ = true;
				timingEnd_ = sndNxt_;
				timingStart_ = now;
			}
		}
		if (wasIdle)
			rtoDeadline_ = now + rto_;
		sent = true;
	}

	if (!sent && (ackOwed_ || nakOwed_ || now - lastSent_ >= config_.keepAliveMs) && space - used >= SmallFrameSpace) {
		used += EmitData(out + used, sndNxt_, 0, 0);
		sent = true;
	}
	if (sent)
		lastSent_ = now;
	return used;
}

bool ReliableLink::Send(const uint8_t *data, size_t size)
{
	if (state_ != State::Up)
		return false;
	return txQueue_.Push(data, size, config_.maxQueued);
}

int ReliableLink::Recv(uint8_t *out, size_t size)
{
	size = std::min(size, rxSize_);
	if (size == 0)
		return state_ == State::Lost || state_ == State::Closed ? -1 : 0;

	const bool wasTight = RxFree() < RxRingSize / 4;
	const size_t first = std::min(size, RxRingSize - rxHead_);
	std::memcpy(out, rxRing_ + rxHead_, first);
	std::memcpy(out + first, rxRing_, size - first);
	rxHead_ = (rxHead_ + size) % RxRingSize;
	rxSize_ -= size;
	// The sender may be waiting for room: tell it without waiting for the next keep-alive.
	if (wasTight && RxFree() >= RxRingSize / 4 && state_ == State::Up)
		ackOwed_ = true;
	return static_cast<int>(size);
}

} // namespace devilution::net::dc_link
