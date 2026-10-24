/**
 * @file dvlnet/dc_link/dc_link.h
 * @brief Network provider for Dreamcast system link: Ethernet, serial cable or modem
 *
 * One console hosts and the others join it, as with upstream's TCP provider, and with the same
 * packets in the same frames, so on Ethernet a PC running DevilutionX can be the other end.
 * Unlike upstream, the host is not a server that the hosting player also connects to: the host
 * role (handing out player numbers, passing packets on, noticing who is gone) lives here, next
 * to the client role that net::base supplies. See DESIGN.md in this folder.
 */
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "dvlnet/base.h"
#include "dvlnet/dc_link/dc_link_transport.hpp"

namespace devilution::net {

class dc_link_provider final : public base {
public:
	~dc_link_provider() override;

	int create(std::string_view addrstr) override;
	int join(std::string_view addrstr) override;
	tl::expected<void, PacketError> poll() override;
	tl::expected<void, PacketError> send(packet &pkt) override;
	void DisconnectNet(plr_t plr) override;

	bool SNetReceiveMessage(uint8_t *sender, void **data, size_t *size) override;
	bool SNetLeaveGame(net::leaveinfo_t type) override;
	void SNetGetProviderCaps(struct _SNETCAPS *caps) override;

	std::string make_default_gamename() override;
	bool send_info_request() override;
	void clear_gamelist() override;
	std::vector<GameInfo> get_gamelist() override;

protected:
	bool IsGameHost() override;

private:
	/**
	 * The largest packet either side sends is a game message of 512 bytes with its 3-byte
	 * header; anything longer is a broken or hostile stream and ends the connection.
	 */
	static constexpr size_t MaxPacketSize = 1024;
	static constexpr size_t FrameHeaderSize = 4;

	/** One connection: the host has up to dc_link::MaxLinks, a joiner has one (to the host). */
	struct Peer {
		dc_link::link_t link = dc_link::NoLink;
		/** PLR_BROADCAST until the host has answered its join request. */
		plr_t plr = PLR_BROADCAST;
		uint32_t openedAt = 0;
		/** Bytes received and not yet cut into frames. */
		uint16_t buffered = 0;
		uint8_t buffer[FrameHeaderSize + MaxPacketSize];
	};

	dc_link::Transport *transport_ = nullptr;
	bool host_ = false;
	/** This object made or joined a game and has not left it: it owns the session. */
	bool active_ = false;
	std::array<Peer, dc_link::MaxLinks> peers_;
	uint32_t lastAnnounce_ = 0;

	// Online games through the relay (dvlnet/relay.hpp): this console made the game there
	bool relayCreator_ = false;
	char relayCode_[8] = "";
	char relayAnswer_[96] = "";
	uint32_t codeShownAt_ = 0;

	/** Joins over a connection made already, to a host or (viaRelay) to the relay. */
	int JoinOver(dc_link::link_t link, bool viaRelay, std::string_view code);
	/** First frame to the relay: create a game (no code) or join the game with that code. */
	bool RelayHello(std::string_view code);
	void RemindCode();

	void ReadPeer(Peer &peer);
	/** @return false if the peer was closed while handling the frame */
	bool HandleFrame(Peer &peer, const uint8_t *data, size_t size, uint16_t flags);
	void HandleJoinRequest(Peer &peer, packet &pkt);
	void Deliver(const uint8_t *data, size_t size);
	bool SendRaw(Peer &peer, const uint8_t *data, size_t size);
	void SendToPlayers(plr_t dest, plr_t except, const uint8_t *data, size_t size);
	/** Closes a connection and tells the game and the other consoles who went with it. */
	void PeerGone(Peer &peer);
	Peer *PeerOf(plr_t plr);
	void Announce();
	void ShowNotices();
	void LeaveSession();
};

} // namespace devilution::net
