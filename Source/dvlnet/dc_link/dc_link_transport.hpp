/**
 * @file dvlnet/dc_link/dc_link_transport.hpp
 * @brief The byte carrier under the Dreamcast system-link provider
 *
 * DRAFT. Not compiled by any build; see DESIGN.md in this folder.
 *
 * A transport moves bytes between consoles and knows nothing about the game. The provider above
 * it (a class derived from net::base, not written yet) cuts the byte stream into frames with
 * frame_queue and turns frames into packets with packet_factory, exactly as tcp_client does.
 *
 * Rules every transport keeps:
 *  - Nothing blocks, except Start() and Connect(), which are called from a menu and say so.
 *  - No exceptions and no RTTI: the Dreamcast build has both turned off.
 *  - Send() takes the whole buffer or fails; bytes it cannot put on the wire at once wait in a
 *    queue that Poll() drains. The caller never sees a partial write.
 *  - A link that fails is closed by the transport. The provider learns of it from IsOpen() or
 *    from Recv() returning RecvClosed, and tells the game (PT_DISCONNECT).
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace devilution::net::dc_link {

/** The port upstream's TCP provider uses (tcp_client.cpp, "6112"), so a PC can be the other end. */
constexpr uint16_t DefaultPort = 6112;

/**
 * A host talks to MAX_PLRS - 1 joiners, and one more link may be open while a newcomer is still
 * being answered (accepted or turned away because the game is full).
 */
constexpr int MaxLinks = 4;

/** Index of a connection inside a transport, 0 to MaxLinks - 1. */
using link_t = int;
constexpr link_t NoLink = -1;

/** Recv() result when the link is closed (by the other side, by an error, or by Close()). */
constexpr int RecvClosed = -1;

class Transport {
public:
	virtual ~Transport() = default;

	/**
	 * Brings the hardware up. May block for seconds (waiting for an address from a router).
	 * Safe to call again once it has succeeded.
	 * @return false if there is no adapter or no address; LastError() says which.
	 */
	virtual bool Start() = 0;

	/** Closes every link and stops listening. The hardware stays up. */
	virtual void Shutdown() = 0;

	/** Text for the player, in English, for the last call that failed. */
	[[nodiscard]] virtual std::string_view LastError() const = 0;

	/** This console's address as the other player must enter it ("192.168.1.23"), or empty. */
	[[nodiscard]] virtual std::string LocalAddress() const = 0;

	/** Host: start taking connections. */
	virtual bool Listen(uint16_t port) = 0;

	/** Host: the next newly connected console, or NoLink if nobody is waiting. Never blocks. */
	virtual link_t Accept() = 0;

	/**
	 * Joiner: connect to a host. Blocks for at most timeoutMs.
	 * @param address what the host's LocalAddress() returned
	 * @return the link, or NoLink; LastError() says why.
	 */
	virtual link_t Connect(std::string_view address, uint16_t port, uint32_t timeoutMs) = 0;

	/**
	 * Queues size bytes for the other side. Never blocks.
	 * @return false if the link is closed, or was closed just now because its queue was full
	 * (the other side has stopped reading).
	 */
	virtual bool Send(link_t link, const uint8_t *data, size_t size) = 0;

	/**
	 * Takes bytes that have arrived. Never blocks.
	 * @return how many bytes were written to buffer (0 if none yet), or RecvClosed.
	 */
	virtual int Recv(link_t link, uint8_t *buffer, size_t size) = 0;

	/** Call often (every provider poll): pushes queued output, notices dead links. */
	virtual void Poll() = 0;

	[[nodiscard]] virtual bool IsOpen(link_t link) const = 0;

	/** Closes one link. Queued output that has not left yet is given a last chance first. */
	virtual void Close(link_t link) = 0;
};

/** Broadband Adapter or LAN adapter through the KallistiOS network stack (dc_link_tcp.cpp). */
std::unique_ptr<Transport> MakeTcpTransport();

} // namespace devilution::net::dc_link
