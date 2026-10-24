/**
 * @file dvlnet/dc_link/dc_link.cpp
 * @brief Network provider for Dreamcast system link: Ethernet, serial cable or modem
 */
#ifdef __DREAMCAST__

#include "dvlnet/dc_link/dc_link.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>

#include <SDL.h>

#include "dvlnet/dc_link/dc_link_session.hpp"
#include "dvlnet/leaveinfo.hpp"
#include "dvlnet/link_trace.hpp"
#include "dvlnet/relay.hpp"
#include "multi.h"
#include "player.h"
#include "plrmsg.h"
#include "utils/endian_read.hpp"
#include "utils/endian_write.hpp"
#include "utils/log.hpp"

namespace devilution::net {

namespace {

/** A joiner waits this long for the host's answer; a modem line needs half a second a trip. */
constexpr uint32_t JoinAnswerMs = 8000;
/** A console that connects and does not ask to join within this time is let go. */
constexpr uint32_t JoinRequestMs = 10000;
constexpr uint32_t AnnounceMs = 3000;

// Where the host puts the line's budget in the game description it sends to a joiner. The
// engine leaves these four bytes unused and a PC peer ignores them (a PC host sends zeros,
// which reads as "no limit").
constexpr size_t BudgetOffset = offsetof(GameData, reserved);
constexpr size_t MaxPlayersOffset = offsetof(GameData, reserved) + 2;
constexpr size_t TickRateOffset = offsetof(GameData, nTickRate);

/**
 * What one game message costs on a slow line besides its own bytes: packet header (3), frame
 * header (4), link-layer frame (12) and escaping.
 */
constexpr uint32_t MessageOverhead = 22;
/** The same for a turn: an 8-byte packet. */
constexpr uint32_t TurnBytes = 26;

/** The size nthread_start() arrives at for ordinary messages, given these provider figures. */
uint32_t EngineMessageSize(uint32_t bytesPerSecond, uint32_t updateRate, uint32_t players)
{
	uint32_t size = bytesPerSecond * updateRate / 20;
	size *= 3;
	size >>= 2;
	return size / players;
}

} // namespace

dc_link_provider::~dc_link_provider()
{
	// cdwrap makes a fresh provider for every game and destroys the previous one afterwards:
	// only an object that is in a game may take the session down with it.
	if (active_)
		LeaveSession();
}

bool dc_link_provider::IsGameHost()
{
	return host_ || relayCreator_;
}

int dc_link_provider::create(std::string_view /*addrstr*/)
{
	transport_ = dc_link::ActiveTransport();
	if (transport_ == nullptr) {
		SDL_SetError("No link hardware selected.");
		return -1;
	}
	// An online game: the menus have connected to the relay already (dc_link::BeginJoin).
	const dc_link::link_t relayLink = dc_link::TakeJoinedLink();
	// The menus normally start hosting first, where it can be watched and cancelled.
	if (relayLink == dc_link::NoLink && !dc_link::IsHosting() && !dc_link::HostNow({})) {
		SDL_SetError("%s", dc_link::TaskError());
		return -1;
	}

	if (game_init_info.size() >= sizeof(GameData)) {
		const uint32_t budget = std::min<uint32_t>(transport_->BytesPerSecond(), 0xFFFF);
		game_init_info[BudgetOffset] = static_cast<unsigned char>(budget);
		game_init_info[BudgetOffset + 1] = static_cast<unsigned char>(budget >> 8);
		game_init_info[MaxPlayersOffset] = static_cast<unsigned char>(transport_->MaxPlayers());
	}

	if (relayLink != dc_link::NoLink) {
		// The relay hands out the player numbers; this game's description goes with the
		// first join request, and the relay gives it to everyone who joins.
		relayCreator_ = true;
		return JoinOver(relayLink, true, {});
	}

	host_ = true;
	active_ = true;
	plr_self = 0;
	Connect(plr_self);
	Announce();
	return plr_self;
}

int dc_link_provider::join(std::string_view addrstr)
{
	transport_ = dc_link::ActiveTransport();
	if (transport_ == nullptr) {
		SDL_SetError("No link hardware selected.");
		return -1;
	}
	// Four letters are an online game's code: the connection goes to the relay.
	const bool online = relay::Available() && relay::IsRoomCode(addrstr);
	dc_link::link_t link = dc_link::TakeJoinedLink();
	if (link == dc_link::NoLink)
		link = dc_link::JoinNow(online ? relay::Server() : addrstr);
	if (link == dc_link::NoLink) {
		SDL_SetError("%s", dc_link::TaskError());
		return -1;
	}
	return JoinOver(link, online, online ? addrstr : std::string_view {});
}

int dc_link_provider::JoinOver(dc_link::link_t link, bool viaRelay, std::string_view code)
{
	host_ = false;
	active_ = true;
	peers_[0].link = link;
	peers_[0].plr = PLR_MASTER;
	peers_[0].buffered = 0;

	if (viaRelay && !RelayHello(code)) {
		LeaveSession();
		return -1;
	}

	cookie_self = packet_out::GenerateCookie();
	tl::expected<std::unique_ptr<packet>, PacketError> request
	    = pktfty->make_packet<PT_JOIN_REQUEST>(PLR_BROADCAST, PLR_MASTER, cookie_self, game_init_info);
	const bool sent = request.has_value() && send(**request).has_value();

	const uint32_t start = SDL_GetTicks();
	while (sent && plr_self == PLR_BROADCAST && peers_[0].link != dc_link::NoLink
	    && SDL_GetTicks() - start < JoinAnswerMs) {
		poll();
		SDL_Delay(10);
	}
	if (plr_self == PLR_BROADCAST) {
		const bool refused = peers_[0].link == dc_link::NoLink;
		LeaveSession();
		SDL_SetError("%s", refused ? "The host closed the connection. Its game may be full."
		                           : "The host did not answer.");
		return -1;
	}
	return plr_self;
}

bool dc_link_provider::RelayHello(std::string_view code)
{
	uint8_t frame[FrameHeaderSize + 1 + relay::CodeLength];
	const size_t size = relay::MakeHello(frame + FrameHeaderSize, code.substr(0, relay::CodeLength));
	WriteLE32(frame, static_cast<uint32_t>(size) | (static_cast<uint32_t>(relay::Flags) << 16));
	relayAnswer_[0] = '\0';
	if (!transport_->Send(peers_[0].link, frame, FrameHeaderSize + size)) {
		SDL_SetError("%s", "The online server closed the connection.");
		return false;
	}
	const uint32_t start = SDL_GetTicks();
	while (relayAnswer_[0] == '\0' && peers_[0].link != dc_link::NoLink && SDL_GetTicks() - start < relay::AnswerMs) {
		poll();
		SDL_Delay(10);
	}
	if (relayAnswer_[0] == 'K') {
		std::snprintf(relayCode_, sizeof(relayCode_), "%s", relayAnswer_ + 1);
		std::printf("LINK online game code %s\n", relayCode_);
		return true;
	}
	if (relayAnswer_[0] == 'E')
		SDL_SetError("%s", relayAnswer_ + 1);
	else
		SDL_SetError("%s", peers_[0].link == dc_link::NoLink ? "The online server closed the connection." : "The online server did not answer.");
	return false;
}

void dc_link_provider::RemindCode()
{
	// Shown when the game starts, and again now and then while nobody has joined.
	bool alone = true;
	for (plr_t i = 0; i < MAX_PLRS; i++) {
		if (i != plr_self && IsConnected(i))
			alone = false;
	}
	const uint32_t now = SDL_GetTicks();
	if (codeShownAt_ != 0 && (!alone || now - codeShownAt_ < relay::CodeReminderMs))
		return;
	codeShownAt_ = now != 0 ? now : 1;
	char text[48];
	std::snprintf(text, sizeof(text), "Online game code: %s", relayCode_);
	EventPlrMsg(text);
}

dc_link_provider::Peer *dc_link_provider::PeerOf(plr_t plr)
{
	for (Peer &peer : peers_) {
		if (peer.link != dc_link::NoLink && peer.plr == plr)
			return &peer;
	}
	return nullptr;
}

tl::expected<void, PacketError> dc_link_provider::poll()
{
	if (!active_)
		return {};
	transport_->Poll();

	if (host_) {
		const uint32_t now = SDL_GetTicks();
		while (true) {
			const dc_link::link_t link = transport_->Accept();
			if (link == dc_link::NoLink)
				break;
			Peer *place = nullptr;
			for (Peer &peer : peers_) {
				if (peer.link == dc_link::NoLink) {
					place = &peer;
					break;
				}
			}
			if (place == nullptr) {
				transport_->Close(link);
				continue;
			}
			place->link = link;
			place->plr = PLR_BROADCAST;
			place->openedAt = now;
			place->buffered = 0;
		}
		for (Peer &peer : peers_) {
			if (peer.link != dc_link::NoLink && peer.plr == PLR_BROADCAST && now - peer.openedAt > JoinRequestMs)
				PeerGone(peer);
		}
	}

	for (Peer &peer : peers_) {
		if (peer.link != dc_link::NoLink)
			ReadPeer(peer);
	}
	return {};
}

void dc_link_provider::ReadPeer(Peer &peer)
{
	// A few rounds, so that one busy connection cannot keep the others waiting.
	for (int round = 0; round < 8; round++) {
		const int received = transport_->Recv(peer.link, peer.buffer + peer.buffered, sizeof(peer.buffer) - peer.buffered);
		if (received == dc_link::RecvClosed) {
			PeerGone(peer);
			return;
		}
		if (received == 0)
			return;
		peer.buffered = static_cast<uint16_t>(peer.buffered + received);

		// The frames of upstream's frame_queue: four bytes, little-endian, length in the low
		// half and flags in the high half, then the packet.
		size_t offset = 0;
		while (peer.buffered - offset >= FrameHeaderSize) {
			const uint32_t header = LoadLE32(peer.buffer + offset);
			const size_t size = header & 0xFFFF;
			if (size == 0 || size > MaxPacketSize) {
				LogVerbose("dc_link: bad frame size {}", size);
				PeerGone(peer);
				return;
			}
			if (peer.buffered - offset < FrameHeaderSize + size)
				break;
			if (!HandleFrame(peer, peer.buffer + offset + FrameHeaderSize, size, static_cast<uint16_t>(header >> 16)))
				return;
			offset += FrameHeaderSize + size;
		}
		std::memmove(peer.buffer, peer.buffer + offset, peer.buffered - offset);
		peer.buffered = static_cast<uint16_t>(peer.buffered - offset);
	}
}

bool dc_link_provider::HandleFrame(Peer &peer, const uint8_t *data, size_t size, uint16_t flags)
{
	if (flags == relay::Flags) {
		// The relay's answer to the first frame: 'K' and the game's code, or 'E' and why not
		const size_t length = std::min(size, sizeof(relayAnswer_) - 1);
		std::memcpy(relayAnswer_, data, length);
		relayAnswer_[length] = '\0';
		if (length == 0)
			std::snprintf(relayAnswer_, sizeof(relayAnswer_), "E");
		return true;
	}
	// Type, source, destination: everything the host needs to pass a packet on unopened.
	if (size < 3)
		return true;
	if (flags != 0) {
		// Only a PC host sends flagged frames, to say it could not decrypt us; this build
		// does not encrypt, so such a host needs "Create Public Game".
		LogVerbose("dc_link: host reported error {}", data[0]);
		return true;
	}
	const uint8_t type = data[0];
	const plr_t source = data[1];
	const plr_t dest = data[2];

	if (!host_) {
		Deliver(data, size);
		return peer.link != dc_link::NoLink;
	}

	if (peer.plr == PLR_BROADCAST) {
		if (type != PT_JOIN_REQUEST)
			return true;
		tl::expected<std::unique_ptr<packet>, PacketError> pkt = pktfty->make_packet(buffer_t(data, data + size));
		if (pkt.has_value())
			HandleJoinRequest(peer, **pkt);
		return peer.link != dc_link::NoLink;
	}

	// A console speaks for its own player only.
	if (source != peer.plr)
		return true;

	if (dest == PLR_BROADCAST) {
		SendToPlayers(PLR_BROADCAST, source, data, size);
		Deliver(data, size);
	} else if (dest == plr_self) {
		Deliver(data, size);
	} else if (dest < MAX_PLRS) {
		SendToPlayers(dest, source, data, size);
	}
	return peer.link != dc_link::NoLink;
}

void dc_link_provider::HandleJoinRequest(Peer &peer, packet &pkt)
{
	tl::expected<cookie_t, PacketError> cookie = pkt.Cookie();
	if (!cookie.has_value())
		return;

	plr_t newPlayer = PLR_BROADCAST;
	int players = 0;
	for (plr_t i = 0; i < MAX_PLRS; i++) {
		if (IsConnected(i))
			players++;
		else if (newPlayer == PLR_BROADCAST)
			newPlayer = i;
	}
	if (newPlayer == PLR_BROADCAST || players >= transport_->MaxPlayers()) {
		// Full. Closing is the whole answer, as with upstream's server.
		PeerGone(peer);
		return;
	}

	// Everybody learns of the newcomer and the newcomer of everybody, then it gets its number.
	for (plr_t i = 0; i < MAX_PLRS; i++) {
		if (!IsConnected(i))
			continue;
		tl::expected<std::unique_ptr<packet>, PacketError> existing = pktfty->make_packet<PT_CONNECT>(PLR_MASTER, PLR_BROADCAST, i);
		if (existing.has_value())
			SendRaw(peer, (*existing)->Data().data(), (*existing)->Data().size());
		if (i == plr_self)
			continue;
		tl::expected<std::unique_ptr<packet>, PacketError> added = pktfty->make_packet<PT_CONNECT>(PLR_MASTER, PLR_BROADCAST, newPlayer);
		if (added.has_value())
			SendToPlayers(i, PLR_BROADCAST, (*added)->Data().data(), (*added)->Data().size());
	}
	if (peer.link == dc_link::NoLink)
		return;

	tl::expected<std::unique_ptr<packet>, PacketError> accept
	    = pktfty->make_packet<PT_JOIN_ACCEPT>(PLR_MASTER, PLR_BROADCAST, *cookie, newPlayer, game_init_info);
	if (!accept.has_value() || !SendRaw(peer, (*accept)->Data().data(), (*accept)->Data().size()))
		return;

	peer.plr = newPlayer;
	// Marks the player connected and sends it the turns we have already queued.
	Connect(newPlayer);
}

namespace {
// Test trace of the first packets each way (the link to a PC host was first brought up with it)
unsigned TraceLeft = 120;
void Trace(const char *dir, const uint8_t *data, size_t size)
{
	if (!LinkTraceOn())
		return;
	if (size >= 200)
		std::printf("LINK big %s t=%u type %02x src %u dst %u size %u\n", dir, static_cast<unsigned>(SDL_GetTicks()), data[0], data[1], data[2], static_cast<unsigned>(size));
	if (TraceLeft == 0 || size < 3)
		return;
	TraceLeft--;
	std::printf("LINK %s type %02x src %u dst %u size %u", dir, data[0], data[1], data[2], static_cast<unsigned>(size));
	for (size_t i = 3; i < size && i < 15; i++)
		std::printf(" %02x", data[i]);
	std::printf("\n");
}
} // namespace

void dc_link_provider::Deliver(const uint8_t *data, size_t size)
{
	Trace("in ", data, size);
	tl::expected<std::unique_ptr<packet>, PacketError> pkt = pktfty->make_packet(buffer_t(data, data + size));
	if (!pkt.has_value()) {
		std::printf("LINK bad packet: %s\n", pkt.error().what());
		return;
	}
	tl::expected<void, PacketError> result = RecvLocal(**pkt);
	if (!result.has_value())
		std::printf("LINK in refused: %s\n", result.error().what());
}

bool dc_link_provider::SendRaw(Peer &peer, const uint8_t *data, size_t size)
{
	if (peer.link == dc_link::NoLink || size > MaxPacketSize)
		return false;
	// Header and packet in one call, so the transport takes the frame whole or not at all.
	uint8_t frame[FrameHeaderSize + MaxPacketSize];
	WriteLE32(frame, static_cast<uint32_t>(size));
	std::memcpy(frame + FrameHeaderSize, data, size);
	if (transport_->Send(peer.link, frame, FrameHeaderSize + size))
		return true;
	PeerGone(peer);
	return false;
}

void dc_link_provider::SendToPlayers(plr_t dest, plr_t except, const uint8_t *data, size_t size)
{
	for (Peer &peer : peers_) {
		if (peer.link == dc_link::NoLink || peer.plr >= MAX_PLRS || peer.plr == except)
			continue;
		if (dest == PLR_BROADCAST || dest == peer.plr)
			SendRaw(peer, data, size);
	}
}

tl::expected<void, PacketError> dc_link_provider::send(packet &pkt)
{
	if (!active_)
		return {};
	const plr_t dest = pkt.Destination();
	// base pings every player number every five seconds, present or not. Nothing answers for
	// the absent ones, and on a phone line every byte counts.
	if (pkt.Type() == PT_ECHO_REQUEST && (dest >= MAX_PLRS || !IsConnected(dest)))
		return {};

	const buffer_t &data = pkt.Data();
	Trace("out", data.data(), data.size());
	if (host_)
		SendToPlayers(dest, PLR_BROADCAST, data.data(), data.size());
	else
		SendRaw(peers_[0], data.data(), data.size());
	return {};
}

void dc_link_provider::PeerGone(Peer &peer)
{
	if (peer.link == dc_link::NoLink)
		return;
	const plr_t plr = peer.plr;
	transport_->Close(peer.link);
	peer.link = dc_link::NoLink;
	peer.plr = PLR_BROADCAST;
	peer.buffered = 0;

	if (host_) {
		if (plr >= MAX_PLRS)
			return; // it never got as far as joining
		tl::expected<std::unique_ptr<packet>, PacketError> pkt
		    = pktfty->make_packet<PT_DISCONNECT>(PLR_MASTER, PLR_BROADCAST, plr, leaveinfo_t::LEAVE_DROP);
		if (!pkt.has_value())
			return;
		SendToPlayers(PLR_BROADCAST, plr, (*pkt)->Data().data(), (*pkt)->Data().size());
		RecvLocal(**pkt);
		return;
	}

	// The host is gone and every other player was reached through it. The game goes on alone;
	// without this the engine would wait ten seconds for their turns before saying the same.
	for (plr_t i = 0; i < MAX_PLRS; i++) {
		if (i == plr_self || !IsConnected(i))
			continue;
		tl::expected<std::unique_ptr<packet>, PacketError> pkt
		    = pktfty->make_packet<PT_DISCONNECT>(PLR_MASTER, PLR_BROADCAST, i, leaveinfo_t::LEAVE_DROP);
		if (pkt.has_value())
			RecvLocal(**pkt);
	}
}

void dc_link_provider::DisconnectNet(plr_t plr)
{
	// Called by base when a player has left or is being dropped; the game has been told.
	if (!host_ || !active_)
		return;
	Peer *peer = PeerOf(plr);
	if (peer == nullptr)
		return;
	transport_->Close(peer->link);
	peer->link = dc_link::NoLink;
	peer->plr = PLR_BROADCAST;
	peer->buffered = 0;
}

void dc_link_provider::LeaveSession()
{
	if (transport_ != nullptr) {
		for (Peer &peer : peers_) {
			if (peer.link != dc_link::NoLink)
				transport_->Close(peer.link);
			peer.link = dc_link::NoLink;
			peer.plr = PLR_BROADCAST;
		}
	}
	active_ = false;
	dc_link::EndSession();
}

bool dc_link_provider::SNetLeaveGame(net::leaveinfo_t type)
{
	if (!active_)
		return true;
	const bool result = base::SNetLeaveGame(type);
	poll();
	LeaveSession();
	return result;
}

bool dc_link_provider::SNetReceiveMessage(uint8_t *sender, void **data, size_t *size)
{
	// The one entry point that only the game's own thread uses (the turn thread uses the
	// others), so the place for anything that touches the screen.
	if (active_) {
		ShowNotices();
		Announce();
		if (relayCreator_)
			RemindCode();
	}
	return base::SNetReceiveMessage(sender, data, size);
}

void dc_link_provider::ShowNotices()
{
	char text[96];
	while (transport_->TakeNotice(text, sizeof(text)))
		EventPlrMsg(text);
}

void dc_link_provider::Announce()
{
	if (!host_ || game_init_info.size() != sizeof(GameData))
		return;
	const uint32_t now = SDL_GetTicks();
	if (lastAnnounce_ != 0 && now - lastAnnounce_ < AnnounceMs)
		return;
	lastAnnounce_ = now != 0 ? now : 1;

	// What a console searching the network is shown: the game, how many are in it, who hosts.
	uint8_t info[sizeof(dc_link::FoundHost::info)] = {};
	size_t size = sizeof(GameData);
	std::memcpy(info, game_init_info.data(), size);
	uint8_t players = 0;
	for (plr_t i = 0; i < MAX_PLRS; i++) {
		if (IsConnected(i))
			players++;
	}
	info[size++] = players;
	if (MyPlayer != nullptr) {
		const size_t nameSize = std::min(std::strlen(MyPlayer->_pName), sizeof(info) - size - 1);
		std::memcpy(info + size, MyPlayer->_pName, nameSize);
		size += nameSize;
	}
	info[size++] = '\0';
	transport_->Announce(info, size);
}

void dc_link_provider::SNetGetProviderCaps(struct _SNETCAPS *caps)
{
	base::SNetGetProviderCaps(caps);
	if (game_init_info.size() < sizeof(GameData))
		return;

	// Both consoles must come to the same figures here, or they would exchange turns at
	// different intervals. So they are not taken from each console's own hardware: the host
	// wrote them into the game description when it created the game, and a joiner reads them.
	const uint32_t players = game_init_info[MaxPlayersOffset];
	if (players >= 2 && players <= MAX_PLRS)
		caps->maxplayers = players;
	const uint32_t budget = game_init_info[BudgetOffset] | (game_init_info[BudgetOffset + 1] << 8);
	if (budget == 0)
		return; // Ethernet, or a PC host: upstream's figures

	// The engine sends one message every `updateRate` game ticks, of at most a size it derives
	// from bytessec, and exchanges a turn every 4 * updateRate ticks (nthread.cpp). Pick the
	// shortest interval at which a useful message still fits the line.
	const uint32_t ticks = std::max<uint32_t>(game_init_info[TickRateOffset], 20);
	uint32_t updateRate = 2;
	uint32_t size = 0;
	for (const uint32_t candidate : { 2U, 4U, 5U, 10U, 20U }) {
		updateRate = candidate;
		const uint32_t turns = ticks * TurnBytes / (4 * candidate);
		const uint32_t perMessage = budget > turns ? (budget - turns) * candidate / ticks : 0;
		size = perMessage > MessageOverhead ? perMessage - MessageOverhead : 0;
		// Under 128 bytes the engine doubles the interval by itself.
		if (size >= 128)
			break;
	}
	size = std::clamp<uint32_t>(size, 128, 512);

	caps->defaultturnssec = 20 / updateRate;
	uint32_t bytesPerSecond = size * 20 * 4 * caps->maxplayers / (3 * updateRate);
	while (EngineMessageSize(bytesPerSecond, updateRate, caps->maxplayers) < size)
		bytesPerSecond++;
	caps->bytessec = bytesPerSecond;
}

std::string dc_link_provider::make_default_gamename()
{
	char address[32] = "";
	if (dc_link::Transport *transport = dc_link::ActiveTransport(); transport != nullptr && !dc_link::TaskBusy())
		transport->LocalAddress(address, sizeof(address));
	if (address[0] != '\0')
		return address;
	return "System link";
}

bool dc_link_provider::send_info_request()
{
	dc_link::Transport *transport = dc_link::ActiveTransport();
	if (transport == nullptr || dc_link::TaskBusy())
		return false;
	transport->Search();
	return true;
}

void dc_link_provider::clear_gamelist()
{
}

std::vector<GameInfo> dc_link_provider::get_gamelist()
{
	std::vector<GameInfo> games;
	dc_link::Transport *transport = dc_link::ActiveTransport();
	if (transport == nullptr || dc_link::TaskBusy())
		return games;

	dc_link::FoundHost hosts[6];
	const int count = transport->Found(hosts, 6);
	for (int i = 0; i < count; i++) {
		const dc_link::FoundHost &host = hosts[i];
		if (host.infoSize < sizeof(GameData) + 2)
			continue;
		GameInfo game;
		// The menu joins a listed game by its name, so the name is the address.
		game.name = host.address;
		std::memcpy(&game.gameData, host.info, sizeof(GameData));
		game.gameData.swapLE();
		const char *hostName = reinterpret_cast<const char *>(host.info) + sizeof(GameData) + 1;
		const size_t maxName = host.infoSize - sizeof(GameData) - 1;
		game.players.emplace_back(hostName, strnlen(hostName, maxName));
		games.push_back(std::move(game));
	}
	return games;
}

} // namespace devilution::net

#endif // __DREAMCAST__
