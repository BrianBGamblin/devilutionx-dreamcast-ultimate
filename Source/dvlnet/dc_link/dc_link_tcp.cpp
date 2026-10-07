/**
 * @file dvlnet/dc_link/dc_link_tcp.cpp
 * @brief System-link transport over Ethernet: TCP on KallistiOS sockets
 *
 * DRAFT. Never compiled, never run. Not in any CMake file; see DESIGN.md in this folder.
 * Every "TODO(unverified)" marks something taken from reading KallistiOS, not from a test.
 *
 * Lessons carried over from the HoMM3 netplay work (HoMM3-Ultimate\goda\net.c, NETPLAY.md):
 *  - The adapter drivers are started here, on demand, not with INIT_NET at boot: a console with
 *    no adapter, or no router, must not wait for an address every time the game starts.
 *  - The receive buffer is raised before the connection is made. KallistiOS's default window is
 *    8 KB; it shut during bursts and the emulator's stack then lost a segment for good.
 *  - This file assumes the patched TCP (HoMM3's kos_net_tcp.c) is linked in place of the stock
 *    net_tcp.o. Stock KallistiOS appends out-of-order segments to the stream: with it, a single
 *    lost packet corrupts the game stream silently.
 */
#ifdef __DREAMCAST__

#include "dvlnet/dc_link/dc_link_transport.hpp"

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <arch/timer.h>
#include <dc/net/broadband_adapter.h>
#include <dc/net/lan_adapter.h>
#include <kos/net.h>

namespace devilution::net::dc_link {

namespace {

/**
 * Receive buffer per connection, allocated by KallistiOS from the heap (range 256 to 65535,
 * net_tcp.c SO_RCVBUF). HoMM3 used 64 KB. Here a host holds up to three of them.
 * TODO(unverified): measure the largest burst a joiner receives (the level deltas, msg.cpp
 * DeltaExportData) and choose from that.
 */
constexpr uint32_t ReceiveBufferSize = 32 * 1024;

/**
 * Bytes that may wait for one connection before it is given up as dead. The largest honest
 * backlog is the level deltas sent to a joiner in one game tick.
 * TODO(unverified): 256 KB is a guess that covers uncompressed deltas of a 24-level game; it is
 * also a quarter of the spare heap. Lower it once delta compression is on (DESIGN.md section 4).
 */
constexpr size_t MaxQueuedBytes = 256 * 1024;

/** Stop compacting the queue below this many sent bytes: not worth the copy. */
constexpr size_t CompactThreshold = 4096;

bool WouldBlock(int error)
{
	return error == EWOULDBLOCK || error == EAGAIN;
}

class TcpTransport final : public Transport {
public:
	~TcpTransport() override
	{
		Shutdown();
	}

	bool Start() override
	{
		if (started_)
			return true;

		// Both calls only register a driver; they fail quietly when the adapter is absent.
		bba_init();
		la_init();

		// TODO(unverified): net_init(0) asks a router for an address and waits up to 60 seconds
		// (net_dhcp.c) when nobody answers, as on a direct cable between two consoles. Before
		// this ships: run it on a thread with a "Looking for the network..." screen, and give
		// the direct-cable case fixed addresses (net_core.c skips the request if the device
		// already has one).
		if (net_init(0) < 0 || net_default_dev == nullptr) {
			error_ = "No network adapter found.";
			return false;
		}
		if (net_default_dev->ip_addr[0] == 0) {
			error_ = "The network gave this console no address.";
			return false;
		}
		started_ = true;
		return true;
	}

	void Shutdown() override
	{
		for (link_t i = 0; i < MaxLinks; i++)
			Close(i);
		if (listenFd_ >= 0) {
			close(listenFd_);
			listenFd_ = -1;
		}
		// The network stack is left running: stopping and restarting it is untested, and the
		// drivers' memory is static anyway.
	}

	[[nodiscard]] std::string_view LastError() const override
	{
		return error_;
	}

	[[nodiscard]] std::string LocalAddress() const override
	{
		if (!started_ || net_default_dev == nullptr)
			return {};
		const uint8_t *ip = net_default_dev->ip_addr;
		char text[16];
		std::snprintf(text, sizeof(text), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
		return text;
	}

	bool Listen(uint16_t port) override
	{
		if (!Start())
			return false;
		if (listenFd_ >= 0)
			return true;

		const int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (fd < 0) {
			error_ = "Could not open a network socket.";
			return false;
		}

		// Accepted connections copy the listening socket's buffer sizes (net_tcp.c, accept), so
		// the size is set here, and before listen(): the socket keeps its buffers and its
		// waiting-connections list in one union, and setting the size afterwards would hand
		// realloc() a pointer that is not a buffer.
		// TODO(unverified): for the same reason the buffer allocated by this call appears to be
		// lost when listen() takes the union over (32 KB leaked per hosted game). Check, and if
		// so set rcvbuf_sz without allocating in our copy of net_tcp.c.
		SetReceiveBuffer(fd);

		sockaddr_in address {};
		address.sin_family = AF_INET;
		address.sin_port = htons(port);
		address.sin_addr.s_addr = htonl(INADDR_ANY);
		if (bind(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) < 0
		    || listen(fd, MaxLinks) < 0
		    || !SetNonBlocking(fd)) {
			error_ = "Could not start hosting on the network.";
			close(fd);
			return false;
		}
		listenFd_ = fd;
		return true;
	}

	link_t Accept() override
	{
		if (listenFd_ < 0)
			return NoLink;

		// With the socket non-blocking, accept() returns at once with EWOULDBLOCK when nobody
		// is waiting (net_tcp.c, net_tcp_accept).
		const int fd = accept(listenFd_, nullptr, nullptr);
		if (fd < 0)
			return NoLink;

		const link_t link = FreeLink();
		if (link == NoLink || !SetNonBlocking(fd)) {
			close(fd);
			return NoLink;
		}
		SetNoDelay(fd);
		Open(link, fd);
		return link;
	}

	link_t Connect(std::string_view address, uint16_t port, uint32_t timeoutMs) override
	{
		if (!Start())
			return NoLink;

		const link_t link = FreeLink();
		if (link == NoLink) {
			error_ = "Too many connections.";
			return NoLink;
		}

		sockaddr_in target {};
		target.sin_family = AF_INET;
		target.sin_port = htons(port);
		const std::string addressText(address); // inet_pton wants a terminated string
		if (inet_pton(AF_INET, addressText.c_str(), &target.sin_addr) != 1) {
			// Names are not looked up: a pad cannot type one, and it keeps getaddrinfo out.
			error_ = "That is not an address. It has four numbers, like 192.168.1.23.";
			return NoLink;
		}

		const int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (fd < 0) {
			error_ = "Could not open a network socket.";
			return NoLink;
		}
		SetReceiveBuffer(fd);

		// TODO(unverified): HoMM3 connected with a blocking connect() on its own thread. A
		// non-blocking connect() is read from net_tcp.c (it returns -1 with EINPROGRESS, and
		// poll() reports the socket writable once the handshake is done) but has not been run.
		// The blocking call would freeze the menu for 30 seconds on a wrong address.
		if (!SetNonBlocking(fd)) {
			error_ = "Could not open a network socket.";
			close(fd);
			return NoLink;
		}
		if (connect(fd, reinterpret_cast<const sockaddr *>(&target), sizeof(target)) < 0
		    && errno != EINPROGRESS) {
			error_ = "Could not reach the other console.";
			close(fd);
			return NoLink;
		}

		const uint64_t deadline = timer_ms_gettime64() + timeoutMs;
		while (true) {
			pollfd waiting {};
			waiting.fd = fd;
			waiting.events = POLLOUT;
			const int ready = poll(&waiting, 1, 50);
			if (ready > 0 && (waiting.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
				error_ = "The other console refused the connection. Is it hosting a game?";
				close(fd);
				return NoLink;
			}
			if (ready > 0 && (waiting.revents & POLLOUT) != 0)
				break;
			if (timer_ms_gettime64() >= deadline) {
				error_ = "No answer from the other console. Check the address and the cable.";
				close(fd);
				return NoLink;
			}
		}

		SetNoDelay(fd);
		Open(link, fd);
		return link;
	}

	bool Send(link_t link, const uint8_t *data, size_t size) override
	{
		if (!IsOpen(link))
			return false;
		Link &l = links_[link];

		// Nothing waiting: try the wire first and queue only what did not fit.
		if (l.queue.empty()) {
			const ssize_t sent = send(l.fd, data, size, MSG_DONTWAIT);
			if (sent < 0 && !WouldBlock(errno)) {
				Drop(link);
				return false;
			}
			if (sent > 0) {
				data += sent;
				size -= static_cast<size_t>(sent);
			}
			if (size == 0)
				return true;
		}

		if (l.queue.size() - l.sent + size > MaxQueuedBytes) {
			// The other side has stopped reading. Better a clean "player dropped" than a game
			// that eats the heap.
			Drop(link);
			return false;
		}
		l.queue.insert(l.queue.end(), data, data + size);
		return true;
	}

	int Recv(link_t link, uint8_t *buffer, size_t size) override
	{
		if (!IsOpen(link))
			return RecvClosed;
		Link &l = links_[link];

		const ssize_t received = recv(l.fd, buffer, size, MSG_DONTWAIT);
		if (received > 0)
			return static_cast<int>(received);
		if (received < 0 && WouldBlock(errno))
			return 0;

		// 0 = the other side closed (net_tcp.c returns 0 once the connection is closing and
		// the buffer is empty); anything else is a reset.
		Drop(link);
		return RecvClosed;
	}

	void Poll() override
	{
		for (link_t i = 0; i < MaxLinks; i++) {
			if (IsOpen(i))
				Flush(i);
		}
	}

	[[nodiscard]] bool IsOpen(link_t link) const override
	{
		return link >= 0 && link < MaxLinks && links_[link].fd >= 0;
	}

	void Close(link_t link) override
	{
		if (!IsOpen(link))
			return;
		// One last push, so a "you were dropped" or "leaving" packet has a chance to go out.
		// TODO(unverified): whether close() on a KallistiOS socket still delivers what is in
		// its send buffer has not been checked. tcp_client polls once before closing for the
		// same reason (tcp_client.cpp, SNetLeaveGame).
		Flush(link);
		Drop(link);
	}

private:
	struct Link {
		int fd = -1;
		/** Bytes accepted by Send() that the socket has not taken yet; the first `sent` are gone. */
		std::vector<uint8_t> queue;
		size_t sent = 0;
	};

	std::array<Link, MaxLinks> links_;
	int listenFd_ = -1;
	bool started_ = false;
	const char *error_ = "";

	[[nodiscard]] link_t FreeLink() const
	{
		for (link_t i = 0; i < MaxLinks; i++) {
			if (links_[i].fd < 0)
				return i;
		}
		return NoLink;
	}

	void Open(link_t link, int fd)
	{
		Link &l = links_[link];
		l.fd = fd;
		l.queue.clear();
		l.sent = 0;
	}

	/** Closes the socket and forgets the queue, without trying to send anything more. */
	void Drop(link_t link)
	{
		Link &l = links_[link];
		if (l.fd >= 0)
			close(l.fd);
		l.fd = -1;
		l.sent = 0;
		// Give the memory back, not just the length: a delta burst can leave this at 100 KB.
		std::vector<uint8_t>().swap(l.queue);
	}

	void Flush(link_t link)
	{
		Link &l = links_[link];
		while (l.sent < l.queue.size()) {
			const ssize_t sent = send(l.fd, l.queue.data() + l.sent, l.queue.size() - l.sent, MSG_DONTWAIT);
			if (sent < 0) {
				if (!WouldBlock(errno))
					Drop(link);
				return;
			}
			if (sent == 0)
				return;
			l.sent += static_cast<size_t>(sent);
		}

		if (l.sent == l.queue.size()) {
			l.queue.clear();
			l.sent = 0;
		} else if (l.sent >= CompactThreshold) {
			l.queue.erase(l.queue.begin(), l.queue.begin() + static_cast<std::ptrdiff_t>(l.sent));
			l.sent = 0;
		}
	}

	static bool SetNonBlocking(int fd)
	{
		// KallistiOS routes fcntl() on a socket to the protocol (net_tcp.c, F_SETFL/O_NONBLOCK).
		// accept() and connect() look at this flag only; send() and recv() also take
		// MSG_DONTWAIT, which the calls above pass as well.
		const int flags = fcntl(fd, F_GETFL, 0);
		return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) >= 0;
	}

	static void SetReceiveBuffer(int fd)
	{
		// The option is exactly a uint32_t (net_tcp.c rejects any other size).
		uint32_t size = ReceiveBufferSize;
		setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
	}

	static void SetNoDelay(int fd)
	{
		// KallistiOS accepts the option and does nothing with it: it never delays small
		// segments. Set anyway, so the code stays right if this is ever built for another stack.
		int on = 1;
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
	}
};

} // namespace

std::unique_ptr<Transport> MakeTcpTransport()
{
	return std::make_unique<TcpTransport>();
}

} // namespace devilution::net::dc_link

#endif // __DREAMCAST__
