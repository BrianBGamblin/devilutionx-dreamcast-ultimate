/**
 * @file dvlnet/dc_link/dc_link_tcp.cpp
 * @brief System-link transport over Ethernet: TCP on KallistiOS sockets, with LAN discovery
 *
 * Never run. Every "TODO(hardware)" marks something taken from reading KallistiOS, not from a
 * test; the Ethernet path can be tried on two emulators first (DESIGN.md, "Testing").
 *
 * Lessons carried over from the HoMM3 netplay work (HoMM3-Ultimate\goda\net.c, NETPLAY.md):
 *  - The adapter drivers are started here, on demand, not with INIT_NET at boot: a console with
 *    no adapter, or no router, must not wait for an address every time the game starts.
 *  - The receive buffer is raised before the connection is made. KallistiOS's default window is
 *    8 KB; it shut during bursts and the emulator's stack then lost a segment for good.
 *  - This file needs the patched TCP (platform/dreamcast/kos_net_tcp.c) linked in place of the
 *    stock net_tcp.o. Stock KallistiOS appends out-of-order segments to the stream: with it, a
 *    single lost packet corrupts the game stream silently.
 *
 * Addresses. Two consoles on one cable have no router to hand out addresses, and KallistiOS
 * would wait a minute for one. So the adapter is first given a link-local address made from
 * its hardware address (169.254.x.y), which lets the stack start at once; then a router is
 * asked in the background and, if one answers within a few seconds, its address replaces the
 * first. Hosts are found by broadcast either way, so nobody has to know which case applies.
 *
 * The same code runs unchanged over a dial-up internet connection (PPP): if a network device
 * with an address is already up when Prepare() is called, it is used as it is.
 */
#ifdef __DREAMCAST__

#include "dvlnet/dc_link/dc_link_transport.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <dc/net/broadband_adapter.h>
#include <dc/net/lan_adapter.h>
#include <kos/net.h>
#include <kos/thread.h>
#include <kos/timer.h>
#include <kos/dbglog.h>

#include "platform/dreamcast/dc_input_script.hpp"

extern "C" {
/** KallistiOS, kernel/net/net_dhcp.h (not installed): asks for an address, waits up to 60 s. */
int net_dhcp_request(uint32_t required_address);
}

namespace devilution::net::dc_link {

namespace {

/**
 * Receive buffer per connection, allocated by KallistiOS from the heap (256 to 65535). The
 * largest thing that arrives at once is the level state sent to a joiner; with the window
 * update in our TCP a full buffer only slows the sender down, it loses nothing.
 */
constexpr uint32_t ReceiveBufferSize = 16 * 1024;
/** Send buffer per connection inside KallistiOS; what does not fit waits in our own queue. */
constexpr uint32_t SendBufferSize = 8 * 1024;

/**
 * Bytes that may wait for one connection before it is given up as dead. The largest honest
 * backlog is the level state sent to a joiner in one game tick (DESIGN.md, "Bandwidth").
 */
constexpr size_t MaxQueuedBytes = 256 * 1024;

/** How long Prepare() waits for a router before going on with the link-local address. */
constexpr uint32_t RouterWaitMs = 6000;
constexpr uint32_t ConnectTimeoutMs = 8000;

// Discovery: one UDP datagram each way on the game's port number.
constexpr uint8_t SearchMagic[4] = { 'D', 'V', 'L', '?' };
constexpr uint8_t AnswerMagic[4] = { 'D', 'V', 'L', '!' };
constexpr uint8_t DiscoveryVersion = 1;
/** magic, version, size of what follows */
constexpr size_t DiscoveryHeader = 6;
constexpr int MaxFound = 6;
/** A host that has not answered for this long is off the list. */
constexpr uint32_t FoundLifetimeMs = 7000;

uint32_t Now()
{
	return static_cast<uint32_t>(timer_ms_gettime64());
}

bool WouldBlock(int error)
{
	return error == EWOULDBLOCK || error == EAGAIN;
}

/** Set once the background request to the router has returned. */
volatile bool RouterAnswered;
volatile bool RouterAsked;

void *AskRouter(void * /*unused*/)
{
	// TODO(hardware): asks with a link-local address already set. Read from net_dhcp.c: the
	// request does not use the current address, and on success net_dhcp_bind() overwrites
	// address, mask, gateway and broadcast. On failure they are left alone.
	net_dhcp_request(0);
	RouterAnswered = true;
	return nullptr;
}

/** Output that the socket did not take at once: a plain block, grown on demand. */
struct OutputQueue {
	uint8_t *data = nullptr;
	size_t capacity = 0;
	size_t size = 0;
	size_t sent = 0;

	bool Append(const uint8_t *bytes, size_t count)
	{
		if (size - sent + count > MaxQueuedBytes)
			return false;
		if (sent != 0) {
			std::memmove(data, data + sent, size - sent);
			size -= sent;
			sent = 0;
		}
		if (size + count > capacity) {
			size_t wanted = capacity != 0 ? capacity : 4096;
			while (wanted < size + count)
				wanted *= 2;
			auto *grown = static_cast<uint8_t *>(std::realloc(data, wanted));
			if (grown == nullptr)
				return false;
			data = grown;
			capacity = wanted;
		}
		std::memcpy(data + size, bytes, count);
		size += count;
		return true;
	}

	void Free()
	{
		std::free(data);
		data = nullptr;
		capacity = size = sent = 0;
	}
};

class TcpTransport final : public Transport {
public:
	~TcpTransport() override
	{
		Shutdown();
		CloseSocket(searchFd_);
	}

	[[nodiscard]] const char *Name() const override
	{
		return "Ethernet";
	}

	bool Prepare(Progress &progress) override
	{
		if (started_)
			return true;

		if (net_default_dev == nullptr || net_default_dev->ip_addr[0] == 0) {
			progress.Say("Looking for the network adapter...");
			// test runs: the adapter driver's own reports (receive overruns, bad frames)
			if (dc::TestScriptOnDisc())
				dbglog_set_level(DBG_KDEBUG);
			// Both calls only register a driver; they fail quietly when the adapter is absent.
			bba_init();
			la_init();

			netif_t *device = nullptr;
			netif_t *each;
			LIST_FOREACH(each, net_get_if_list(), if_list)
			{
				if ((each->flags & NETIF_REGISTERED) != 0)
					device = each;
			}
			if (device == nullptr) {
				error_ = "No Broadband Adapter or LAN adapter found.";
				return false;
			}
			// With an address already set, net_init() does not wait for a router (net_core.c).
			if (device->ip_addr[0] == 0)
				SetLinkLocalAddress(*device);
			if (net_init(0) < 0 || net_default_dev == nullptr) {
				error_ = "The network adapter did not start.";
				return false;
			}

			if (!RouterAsked) {
				RouterAsked = true;
				// Detached and never stopped: the wait inside is up to a minute and cannot
				// be interrupted, and it touches nothing of ours.
				if (thd_create(true, &AskRouter, nullptr) == nullptr)
					RouterAnswered = true;
			}
			progress.Say("Asking the router for an address...");
			const uint32_t start = Now();
			while (!RouterAnswered && Now() - start < RouterWaitMs && !progress.cancel)
				thd_sleep(50);
		}

		if (net_default_dev->ip_addr[0] == 0) {
			error_ = "The network gave this console no address.";
			return false;
		}
		started_ = true;
		OpenSearchSocket();
		return true;
	}

	bool Host(std::string_view /*option*/, Progress &progress) override
	{
		if (!Prepare(progress))
			return false;
		if (listenFd_ >= 0)
			return true;

		const int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (fd < 0) {
			error_ = "Could not open a network socket.";
			return false;
		}

		// Accepted connections copy the listening socket's buffer sizes (net_tcp.c, accept),
		// so they are set here, and before listen(): a socket keeps its buffers and its list of
		// waiting connections in the same memory.
		SetBufferSizes(fd);

		sockaddr_in address {};
		address.sin_family = AF_INET;
		address.sin_port = htons(DefaultPort);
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

	link_t Join(std::string_view address, Progress &progress) override
	{
		if (!Prepare(progress))
			return NoLink;

		const link_t link = FreeLink();
		if (link == NoLink) {
			error_ = "Too many connections.";
			return NoLink;
		}

		// "a.b.c.d", or for the online relay "name[:port]"
		char addressText[72];
		std::snprintf(addressText, sizeof(addressText), "%.*s", static_cast<int>(address.size()), address.data());
		uint16_t port = DefaultPort;
		if (char *colon = std::strchr(addressText, ':'); colon != nullptr) {
			port = static_cast<uint16_t>(std::atoi(colon + 1));
			*colon = '\0';
		}
		sockaddr_in target {};
		target.sin_family = AF_INET;
		target.sin_port = htons(port);
		if (inet_pton(AF_INET, addressText, &target.sin_addr) != 1) {
			// Only the relay's setting can be a name: a pad types numbers.
			progress.Say("Looking up the online server...");
			addrinfo hints {};
			hints.ai_family = AF_INET;
			hints.ai_socktype = SOCK_STREAM;
			addrinfo *found = nullptr;
			if (getaddrinfo(addressText, nullptr, &hints, &found) != 0 || found == nullptr) {
				error_ = "Could not find the online server. Check the network settings.";
				return NoLink;
			}
			target.sin_addr = reinterpret_cast<const sockaddr_in *>(found->ai_addr)->sin_addr;
			freeaddrinfo(found);
		}

		const int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (fd < 0) {
			error_ = "Could not open a network socket.";
			return NoLink;
		}
		SetBufferSizes(fd);

		// TODO(hardware): HoMM3 connected with a blocking connect() on its own thread. The
		// non-blocking form is read from net_tcp.c (it returns -1 with EINPROGRESS, and poll()
		// reports the socket writable once the handshake is done) but has not been run. It is
		// used because the blocking call cannot be cancelled and waits 30 s on a wrong address.
		if (!SetNonBlocking(fd)) {
			error_ = "Could not open a network socket.";
			close(fd);
			return NoLink;
		}
		char message[sizeof(progress.text)];
		std::snprintf(message, sizeof(message), "Connecting to %s...", addressText);
		progress.Say(message);
		if (connect(fd, reinterpret_cast<const sockaddr *>(&target), sizeof(target)) < 0
		    && errno != EINPROGRESS) {
			error_ = "Could not reach the other console. Check the address and the cable.";
			close(fd);
			return NoLink;
		}

		const uint32_t start = Now();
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
			if (progress.cancel) {
				error_ = "Cancelled.";
				close(fd);
				return NoLink;
			}
			if (Now() - start >= ConnectTimeoutMs) {
				error_ = "No answer from the other console. Check the address and the cable.";
				close(fd);
				return NoLink;
			}
		}

		SetNoDelay(fd);
		links_[link].fd = fd;
		return link;
	}

	void Shutdown() override
	{
		for (link_t i = 0; i < MaxLinks; i++)
			Close(i);
		CloseSocket(listenFd_);
		announceSize_ = 0;
		// The network stack is left running: stopping and restarting it is untested, and the
		// drivers' memory is static anyway. The search socket stays for the next visit to the menu.
	}

	[[nodiscard]] const char *LastError() const override
	{
		return error_;
	}

	void LocalAddress(char *text, size_t size) const override
	{
		if (size == 0)
			return;
		text[0] = '\0';
		if (!started_ || net_default_dev == nullptr)
			return;
		const uint8_t *ip = net_default_dev->ip_addr;
		std::snprintf(text, size, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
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
		links_[link].fd = fd;
		return link;
	}

	bool Send(link_t link, const uint8_t *data, size_t size) override
	{
		if (!IsOpen(link))
			return false;
		Link &l = links_[link];

		// Nothing waiting: try the wire first and queue only what did not fit.
		if (l.queue.size == l.queue.sent) {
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

		if (!l.queue.Append(data, size)) {
			// The other side has stopped reading (or memory ran out). Better a clean "player
			// dropped" than a game that eats the heap.
			Drop(link);
			return false;
		}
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
		PollSearchSocket();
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
		// TODO(hardware): whether close() on a KallistiOS socket still delivers what is in its
		// send buffer has not been checked. tcp_client polls once before closing for the same
		// reason (tcp_client.cpp, SNetLeaveGame).
		Flush(link);
		Drop(link);
	}

	[[nodiscard]] int MaxPlayers() const override
	{
		return 4;
	}

	[[nodiscard]] uint32_t BytesPerSecond() const override
	{
		return 0;
	}

	void Announce(const uint8_t *info, size_t size) override
	{
		announceSize_ = static_cast<uint8_t>(std::min(size, sizeof(announce_)));
		std::memcpy(announce_, info, announceSize_);
	}

	void Search() override
	{
		if (searchFd_ < 0)
			return;
		uint8_t packet[DiscoveryHeader];
		std::memcpy(packet, SearchMagic, 4);
		packet[4] = DiscoveryVersion;
		packet[5] = 0;
		Broadcast(packet, sizeof(packet));
	}

	int Found(FoundHost *hosts, int max) override
	{
		PollSearchSocket();
		const uint32_t now = Now();
		int count = 0;
		for (const FoundEntry &entry : found_) {
			if (entry.host.address[0] == '\0' || now - entry.heard > FoundLifetimeMs)
				continue;
			if (count < max)
				hosts[count++] = entry.host;
		}
		return count;
	}

private:
	struct Link {
		int fd = -1;
		OutputQueue queue;
	};
	struct FoundEntry {
		FoundHost host {};
		uint32_t heard = 0;
	};

	std::array<Link, MaxLinks> links_;
	int listenFd_ = -1;
	int searchFd_ = -1;
	bool started_ = false;
	const char *error_ = "";
	uint8_t announce_[sizeof(FoundHost::info)];
	uint8_t announceSize_ = 0;
	std::array<FoundEntry, MaxFound> found_;

	/** 169.254.x.y from the adapter's hardware address (the last two of its six bytes). */
	static void SetLinkLocalAddress(netif_t &device)
	{
		device.ip_addr[0] = 169;
		device.ip_addr[1] = 254;
		// 1 to 254: the first and last 256 addresses of the range are reserved.
		device.ip_addr[2] = static_cast<uint8_t>(1 + device.mac_addr[4] % 254);
		device.ip_addr[3] = device.mac_addr[5];
		const uint8_t mask[4] = { 255, 255, 0, 0 };
		const uint8_t broadcast[4] = { 169, 254, 255, 255 };
		std::memcpy(device.netmask, mask, 4);
		std::memcpy(device.broadcast, broadcast, 4);
		std::memset(device.gateway, 0, 4);
	}

	[[nodiscard]] link_t FreeLink() const
	{
		for (link_t i = 0; i < MaxLinks; i++) {
			if (links_[i].fd < 0)
				return i;
		}
		return NoLink;
	}

	static void CloseSocket(int &fd)
	{
		if (fd >= 0)
			close(fd);
		fd = -1;
	}

	/** Closes the socket and forgets the queue, without trying to send anything more. */
	void Drop(link_t link)
	{
		Link &l = links_[link];
		CloseSocket(l.fd);
		l.queue.Free();
	}

	void Flush(link_t link)
	{
		Link &l = links_[link];
		while (l.queue.sent < l.queue.size) {
			const ssize_t sent = send(l.fd, l.queue.data + l.queue.sent, l.queue.size - l.queue.sent, MSG_DONTWAIT);
			if (sent < 0) {
				if (!WouldBlock(errno))
					Drop(link);
				return;
			}
			if (sent == 0)
				return;
			l.queue.sent += static_cast<size_t>(sent);
		}
		// Empty again: give a burst's memory back, keep an ordinary block.
		if (l.queue.capacity > 16 * 1024)
			l.queue.Free();
		else
			l.queue.size = l.queue.sent = 0;
	}

	static bool SetNonBlocking(int fd)
	{
		// KallistiOS routes fcntl() on a socket to the protocol (net_tcp.c, F_SETFL/O_NONBLOCK).
		// accept() and connect() look at this flag only; send() and recv() also take
		// MSG_DONTWAIT, which the calls above pass as well.
		const int flags = fcntl(fd, F_GETFL, 0);
		return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) >= 0;
	}

	static void SetBufferSizes(int fd)
	{
		// Each option is exactly a uint32_t (net_tcp.c rejects any other size). Our copy of
		// net_tcp.c only notes the sizes for a socket that is not connected yet; the stock one
		// allocates here and again in connect(), losing the first block.
		uint32_t size = ReceiveBufferSize;
		setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
		size = SendBufferSize;
		setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
	}

	static void SetNoDelay(int fd)
	{
		// KallistiOS accepts the option and does nothing with it: it never delays small
		// segments. Set anyway, so the code stays right if this is ever built for another stack.
		int on = 1;
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
	}

	void OpenSearchSocket()
	{
		if (searchFd_ >= 0)
			return;
		const int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (fd < 0)
			return; // no discovery; the address can still be entered by hand
		sockaddr_in address {};
		address.sin_family = AF_INET;
		address.sin_port = htons(DefaultPort);
		address.sin_addr.s_addr = htonl(INADDR_ANY);
		if (bind(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) < 0 || !SetNonBlocking(fd)) {
			close(fd);
			return;
		}
		searchFd_ = fd;
	}

	void Broadcast(const uint8_t *packet, size_t size)
	{
		// To everybody on the cable, whatever their address: a console still on its
		// link-local address and one that has the router's hear each other this way.
		// KallistiOS sends 255.255.255.255 to the Ethernet broadcast address and does not ask
		// for SO_BROADCAST (net_ipv4.c, net_udp.c). TODO(hardware): check on a real switch.
		sockaddr_in everybody {};
		everybody.sin_family = AF_INET;
		everybody.sin_port = htons(DefaultPort);
		everybody.sin_addr.s_addr = htonl(INADDR_BROADCAST);
		sendto(searchFd_, packet, size, MSG_DONTWAIT, reinterpret_cast<const sockaddr *>(&everybody), sizeof(everybody));
	}

	void PollSearchSocket()
	{
		if (searchFd_ < 0)
			return;
		// A few per call: enough for a full list of hosts, and a flood cannot hold the game up.
		for (int i = 0; i < 8; i++) {
			uint8_t packet[DiscoveryHeader + sizeof(FoundHost::info)];
			sockaddr_in from {};
			socklen_t fromSize = sizeof(from);
			const ssize_t size = recvfrom(searchFd_, packet, sizeof(packet), MSG_DONTWAIT, reinterpret_cast<sockaddr *>(&from), &fromSize);
			if (size < static_cast<ssize_t>(DiscoveryHeader))
				return;
			if (packet[4] != DiscoveryVersion)
				continue;

			if (std::memcmp(packet, SearchMagic, 4) == 0) {
				if (listenFd_ < 0 || announceSize_ == 0)
					continue;
				uint8_t answer[DiscoveryHeader + sizeof(announce_)];
				std::memcpy(answer, AnswerMagic, 4);
				answer[4] = DiscoveryVersion;
				answer[5] = announceSize_;
				std::memcpy(answer + DiscoveryHeader, announce_, announceSize_);
				// Broadcast too: a direct answer needs the asker's address to be reachable
				// from ours, which it is not while one of the two is still link-local.
				Broadcast(answer, DiscoveryHeader + announceSize_);
			} else if (std::memcmp(packet, AnswerMagic, 4) == 0) {
				const size_t infoSize = packet[5];
				if (infoSize > sizeof(FoundHost::info) || static_cast<size_t>(size) < DiscoveryHeader + infoSize)
					continue;
				if (listenFd_ >= 0)
					continue; // our own answer, or another host's: a host is not looking
				Remember(from, packet + DiscoveryHeader, infoSize);
			}
		}
	}

	void Remember(const sockaddr_in &from, const uint8_t *info, size_t infoSize)
	{
		char address[sizeof(FoundHost::address)];
		const auto *ip = reinterpret_cast<const uint8_t *>(&from.sin_addr.s_addr);
		std::snprintf(address, sizeof(address), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);

		const uint32_t now = Now();
		FoundEntry *slot = nullptr;
		for (FoundEntry &entry : found_) {
			if (std::strcmp(entry.host.address, address) == 0) {
				slot = &entry;
				break;
			}
			// Otherwise the first free or expired place.
			if (slot == nullptr && (entry.host.address[0] == '\0' || now - entry.heard > FoundLifetimeMs))
				slot = &entry;
		}
		if (slot == nullptr)
			return;
		std::memcpy(slot->host.address, address, sizeof(address));
		std::memcpy(slot->host.info, info, infoSize);
		slot->host.infoSize = static_cast<uint8_t>(infoSize);
		slot->heard = now;
	}
};

} // namespace

std::unique_ptr<Transport> MakeTcpTransport()
{
	return std::make_unique<TcpTransport>();
}

} // namespace devilution::net::dc_link

#endif // __DREAMCAST__
