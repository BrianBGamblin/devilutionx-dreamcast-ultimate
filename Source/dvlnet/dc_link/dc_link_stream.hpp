/**
 * @file dvlnet/dc_link/dc_link_stream.hpp
 * @brief A transport made of a raw serial line and the reliable link layer
 *
 * The serial cable and the modem differ only in how bytes get on and off the wire and in how
 * the line is brought up. That part is a ByteDevice; everything else (the link layer, its
 * thread, pacing, the Transport interface) is shared in dc_link_stream.cpp.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

#include "dvlnet/dc_link/dc_link_reliable.hpp"
#include "dvlnet/dc_link/dc_link_transport.hpp"

namespace devilution::net::dc_link {

class ByteDevice {
public:
	virtual ~ByteDevice() = default;

	/** Is the hardware there and free? Called before anything else; may be called again. */
	virtual bool Detect(Progress &progress) = 0;

	/**
	 * Takes the hardware and brings the line up as far as that can be waited for: a joiner's
	 * modem dials and waits for the answer here; a host's modem only starts listening.
	 * @param option see Transport::Host() and Transport::Join()
	 */
	virtual bool Open(bool host, std::string_view option, Progress &progress) = 0;

	/** Gives the hardware back. */
	virtual void Close() = 0;

	/** True while bytes can flow (always for a cable; for a modem, while the call is up). */
	virtual bool Ready() = 0;

	/** Called every few milliseconds by the link thread while open, whether Ready() or not. */
	virtual void Service(uint32_t now)
	{
	}

	/** Bytes that have arrived, without waiting. */
	virtual size_t Read(uint8_t *out, size_t size) = 0;

	/** Takes as many bytes as fit without waiting; returns how many. */
	virtual size_t Write(const uint8_t *data, size_t size) = 0;

	/** True when every byte given to Write() has left the wire. */
	virtual bool TxIdle() = 0;

	/** What the line carries now, in bytes per second. */
	[[nodiscard]] virtual uint32_t BytesPerSecond() const = 0;

	/** Line rates the device can switch between; index 0 is the one a link starts at. */
	[[nodiscard]] virtual int RateCount() const
	{
		return 1;
	}
	virtual void SetRate(int index)
	{
	}

	/** Link-layer timing that suits this kind of line. */
	[[nodiscard]] virtual ReliableLink::Config LinkConfig() const = 0;

	[[nodiscard]] virtual const char *LastError() const = 0;

	virtual bool TakeNotice(char *text, size_t size)
	{
		return false;
	}
};

std::unique_ptr<Transport> MakeStreamTransport(std::unique_ptr<ByteDevice> device, const char *name);

} // namespace devilution::net::dc_link
