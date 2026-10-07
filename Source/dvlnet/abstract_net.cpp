#include "dvlnet/abstract_net.h"

#include "dvlnet/loopback.h"
#include "utils/stubs.h"

#if !defined(NONET) || defined(DC_LINK)
#include "dvlnet/cdwrap.h"

#ifndef DISABLE_ZERO_TIER
#include "dvlnet/base_protocol.h"
#include "dvlnet/protocol_zt.h"
#endif

#ifndef DISABLE_TCP
#include "dvlnet/tcp_client.h"
#endif
#endif

#ifdef DC_LINK
#include "dvlnet/dc_link/dc_link.h"
#include "dvlnet/dc_link/dc_link_session.hpp"
#endif

namespace devilution::net {

#ifdef DC_LINK
namespace {

// A named function and not a lambda: cdwrap keeps a reference to what it is given.
std::unique_ptr<abstract_net> MakeDcLink()
{
	return std::make_unique<dc_link_provider>();
}

} // namespace
#endif

std::unique_ptr<abstract_net> abstract_net::MakeNet(provider_t provider)
{
#if defined(NONET) && !defined(DC_LINK)
	return std::make_unique<loopback>();
#else
	switch (provider) {
#ifdef DC_LINK
	case SELCONN_DC_ETHERNET:
		dc_link::SelectBackend(dc_link::Backend::Ethernet);
		return std::make_unique<cdwrap>(MakeDcLink);
	case SELCONN_DC_SERIAL:
		dc_link::SelectBackend(dc_link::Backend::Serial);
		return std::make_unique<cdwrap>(MakeDcLink);
	case SELCONN_DC_MODEM:
		dc_link::SelectBackend(dc_link::Backend::Modem);
		return std::make_unique<cdwrap>(MakeDcLink);
#endif
#ifndef DISABLE_TCP
	case SELCONN_TCP:
		return std::make_unique<cdwrap>([]() {
			return std::make_unique<tcp_client>();
		});
#endif
#ifndef DISABLE_ZERO_TIER
	case SELCONN_ZT:
		return std::make_unique<cdwrap>([]() {
			return std::make_unique<base_protocol<protocol_zt>>();
		});
#endif
	case SELCONN_LOOPBACK:
		return std::make_unique<loopback>();
	default:
		ABORT();
	}
#endif
}

} // namespace devilution::net
