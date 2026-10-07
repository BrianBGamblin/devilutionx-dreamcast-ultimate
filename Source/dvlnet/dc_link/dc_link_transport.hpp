/**
 * @file dvlnet/dc_link/dc_link_transport.hpp
 * @brief The byte carrier under the Dreamcast system-link provider
 *
 * A transport moves bytes between consoles and knows nothing about the game. The provider above
 * it (dc_link.h) cuts each connection's byte stream into frames and the frames into packets.
 * Three exist: Ethernet (TCP on KallistiOS sockets), the serial link cable and the modem; the
 * last two share a reliable link layer (dc_link_reliable.hpp), because neither delivers bytes
 * reliably on its own.
 *
 * Rules every transport keeps:
 *  - Prepare(), Host() and Join() may block for a long time (an address from a router, a phone
 *    call). They take a Progress to say what they are doing and to be told to give up; the
 *    menus run them on a worker thread (dc_link_session.hpp). Nothing else blocks, except
 *    Close(), which gives queued output about a second to leave.
 *  - No exceptions and no RTTI: the Dreamcast build has both turned off.
 *  - Send() takes the whole buffer or fails; bytes it cannot put on the wire at once wait in a
 *    queue that Poll() (or the transport's own thread) drains. No partial writes.
 *  - A link that fails is closed by the transport. The provider learns of it from Recv()
 *    returning RecvClosed, and tells the game (PT_DISCONNECT).
 *  - Calls come from one thread at a time: the provider is entered under the storm_net mutex.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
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

/**
 * What a blocking transport call is doing, for the screen, and the way to stop it.
 * Written by the worker thread, read by the menu: one writer, and a reader that only shows the
 * text, so a line caught half-written is at worst wrong for one frame.
 */
struct Progress {
	char text[96] = "";
	volatile bool cancel = false;

	void Say(const char *message);
	/** Text with one number, e.g. "Connected at %d bits per second." */
	void Say(const char *format, int value);
};

/** A game found on the local network. */
struct FoundHost {
	/** As Join() takes it: "192.168.1.23". */
	char address[20];
	/** What the host passed to Announce(). */
	uint8_t info[64];
	uint8_t infoSize;
};

class Transport {
public:
	virtual ~Transport() = default;

	/** For log lines and the menus: "Ethernet", "serial cable", "modem". */
	[[nodiscard]] virtual const char *Name() const = 0;

	/**
	 * Brings the hardware up and reports what is missing. Safe to call again.
	 * @return false if this console cannot use the transport; LastError() says why.
	 */
	virtual bool Prepare(Progress &progress) = 0;

	/**
	 * Host: start taking connections.
	 * @param option Ethernet: unused. Serial: unused. Modem: "" answers when the phone rings,
	 * "direct" answers at once and keeps answering (two consoles joined by one phone cable).
	 */
	virtual bool Host(std::string_view option, Progress &progress) = 0;

	/**
	 * Joiner: connect to a host. Blocks until connected, failed or cancelled.
	 * @param address Ethernet: the host's LocalAddress(). Serial: unused. Modem: the number to
	 * dial; empty for two consoles joined by one phone cable.
	 * @return the link, or NoLink; LastError() says why.
	 */
	virtual link_t Join(std::string_view address, Progress &progress) = 0;

	/** Closes every link and stops hosting. The hardware may stay up. */
	virtual void Shutdown() = 0;

	/** Text for the player, in English, for the last call that failed. */
	[[nodiscard]] virtual const char *LastError() const = 0;

	/** This console's address as the other player must enter it ("192.168.1.23"), or "". */
	virtual void LocalAddress(char *text, size_t size) const = 0;

	/** Host: the next newly connected console, or NoLink if nobody is waiting. */
	virtual link_t Accept() = 0;

	/**
	 * Queues size bytes for the other side.
	 * @return false if the link is closed, or was closed just now because its queue was full
	 * (the other side has stopped reading).
	 */
	virtual bool Send(link_t link, const uint8_t *data, size_t size) = 0;

	/** @return how many bytes were written to buffer (0 if none yet), or RecvClosed. */
	virtual int Recv(link_t link, uint8_t *buffer, size_t size) = 0;

	/** Call often (every provider poll): pushes queued output, answers discovery. */
	virtual void Poll() = 0;

	[[nodiscard]] virtual bool IsOpen(link_t link) const = 0;

	/** Closes one link. Queued output that has not left yet is given a last chance first. */
	virtual void Close(link_t link) = 0;

	/** Players a game on this transport can have: 4 on Ethernet, 2 on a cable or a phone line. */
	[[nodiscard]] virtual int MaxPlayers() const = 0;

	/**
	 * Bytes per second one direction of the slowest link carries for the game, after the
	 * transport's own overhead; 0 if the game need not hold back (Ethernet).
	 */
	[[nodiscard]] virtual uint32_t BytesPerSecond() const = 0;

	/**
	 * Something the player should be told while the game runs ("The phone is ringing").
	 * @return true if text was filled in; each notice is given once.
	 */
	virtual bool TakeNotice(char *text, size_t size)
	{
		return false;
	}

	/** Host: answer searches from other consoles with this description of the game. */
	virtual void Announce(const uint8_t *info, size_t size)
	{
	}

	/** Joiner: ask the local network who is hosting. Answers are collected by Poll(). */
	virtual void Search()
	{
	}

	/** Joiner: the hosts that have answered since the search before last. */
	virtual int Found(FoundHost *hosts, int max)
	{
		return 0;
	}
};

/** Broadband Adapter or LAN adapter through the KallistiOS network stack (dc_link_tcp.cpp). */
std::unique_ptr<Transport> MakeTcpTransport();
/** Console-to-console serial cable on the SH4's SCIF port (dc_link_serial.cpp). */
std::unique_ptr<Transport> MakeSerialTransport();
/** The built-in modem calling another console's modem (dc_link_modem.cpp). */
std::unique_ptr<Transport> MakeModemTransport();

} // namespace devilution::net::dc_link
