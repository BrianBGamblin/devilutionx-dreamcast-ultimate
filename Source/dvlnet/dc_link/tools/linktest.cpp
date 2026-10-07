/**
 * @file dvlnet/dc_link/tools/linktest.cpp
 * @brief PC test of the reliable link layer: two engines joined by a simulated bad line
 *
 * Not part of any build. The link layer (dc_link_reliable.cpp) has no console dependency, so
 * the part of the serial and modem backends that is hardest to get right can be run here:
 * random data both ways over lines that drop, flip and insert bytes, a receiver that stops
 * reading, line-rate agreement with rates that do not work, and the ways a link ends.
 *
 *   g++ -std=c++20 -O1 -I<repo>/Source linktest.cpp ../dc_link_reliable.cpp -o linktest && ./linktest
 *
 * Prints one block per scenario and "ALL OK", or the checks that failed.
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "dvlnet/dc_link/dc_link_reliable.hpp"

using namespace devilution::net::dc_link;

static uint32_t rngState = 12345;
static uint32_t Rng()
{
	rngState = rngState * 1664525u + 1013904223u;
	return rngState >> 8;
}

struct Line {
	// per mille
	int corrupt = 0;
	int drop = 0;
	int insert = 0;
	/** Rate index from which this direction stops working (garbage), -1 = never. */
	int brokenFrom = -1;
};

struct End {
	ReliableLink link;
	int portRate = 0;
	std::vector<uint8_t> sent;
	std::vector<uint8_t> received;
	size_t toSend = 0;
	bool reading = true;
	uint32_t bytesPerSecond = 11520;
	double budget = 0;
};

static void Transfer(End &from, End &to, const Line &line, uint32_t now, uint32_t stepMs)
{
	uint8_t buf[2048];
	from.budget += from.bytesPerSecond * stepMs / 1000.0;
	if (from.budget > from.bytesPerSecond / 10.0)
		from.budget = from.bytesPerSecond / 10.0;
	size_t n = 0;
	if (from.budget >= from.bytesPerSecond / 20.0) {
		size_t space = static_cast<size_t>(from.budget) * 2 + 64;
		if (space > sizeof(buf))
			space = sizeof(buf);
		n = from.link.Output(buf, space, now);
		from.budget -= n;
	}

	if (from.link.PendingRate() >= 0) {
		from.portRate = from.link.PendingRate();
		from.link.RateApplied(now);
	}

	std::vector<uint8_t> wire;
	for (size_t i = 0; i < n; i++) {
		uint8_t b = buf[i];
		const bool garbage = from.portRate != to.portRate || (line.brokenFrom >= 0 && from.portRate >= line.brokenFrom);
		if (garbage)
			b = static_cast<uint8_t>(Rng());
		if (static_cast<int>(Rng() % 1000) < line.drop)
			continue;
		if (static_cast<int>(Rng() % 1000) < line.corrupt)
			b ^= static_cast<uint8_t>(1 << (Rng() % 8));
		wire.push_back(b);
		if (static_cast<int>(Rng() % 1000) < line.insert)
			wire.push_back(static_cast<uint8_t>(Rng()));
	}
	if (!wire.empty())
		to.link.Input(wire.data(), wire.size(), now);
}

static void Pump(End &e)
{
	// application side
	while (e.toSend > 0 && e.link.IsUp()) {
		uint8_t chunk[512];
		size_t n = 1 + Rng() % sizeof(chunk);
		if (n > e.toSend)
			n = e.toSend;
		for (size_t i = 0; i < n; i++)
			chunk[i] = static_cast<uint8_t>(Rng());
		if (e.link.QueuedBytes() > 20000)
			break;
		if (!e.link.Send(chunk, n))
			break;
		e.sent.insert(e.sent.end(), chunk, chunk + n);
		e.toSend -= n;
	}
	if (e.reading) {
		uint8_t in[700];
		int n;
		while ((n = e.link.Recv(in, 1 + Rng() % sizeof(in))) > 0)
			e.received.insert(e.received.end(), in, in + n);
	}
}

static int failures = 0;
static void Check(bool ok, const char *what)
{
	std::printf("   %s: %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		failures++;
}

struct Scenario {
	const char *name;
	Line ab, ba;
	uint8_t ceilA = 0, ceilB = 0;
	size_t bytesA = 60000, bytesB = 60000;
	uint32_t bps = 11520;
	bool stallB = false;
	int expectRate = 0;
	uint32_t maxMs = 600000;
};

static void Run(const Scenario &sc)
{
	std::printf("%s\n", sc.name);
	auto *a = new End;
	auto *b = new End;
	ReliableLink::Config ca, cb;
	ca.rateCeiling = sc.ceilA;
	cb.rateCeiling = sc.ceilB;
	a->bytesPerSecond = b->bytesPerSecond = sc.bps;
	if (sc.bps < 5000) {
		ca.initialRtoMs = cb.initialRtoMs = 800;
		ca.window = cb.window = 512;
	}
	a->toSend = sc.bytesA;
	b->toSend = sc.bytesB;
	uint32_t now = 1000;
	a->link.Open(ca, true, 0x1234, now);
	b->link.Open(cb, false, 0x4321, now + 700);
	uint32_t upAt = 0;
	const uint32_t step = 10;
	for (; now < sc.maxMs; now += step) {
		if (sc.stallB)
			b->reading = (now / 3000) % 2 == 0;
		Pump(*a);
		Pump(*b);
		Transfer(*a, *b, sc.ab, now, step);
		Transfer(*b, *a, sc.ba, now, step);
		if (upAt == 0 && a->link.IsUp() && b->link.IsUp())
			upAt = now;
		if (upAt != 0 && a->toSend == 0 && b->toSend == 0 && a->received.size() == b->sent.size() && b->received.size() == a->sent.size())
			break;
		if (a->link.state() == ReliableLink::State::Lost || b->link.state() == ReliableLink::State::Lost)
			break;
	}
	std::printf("   up after %u ms, done after %u ms, rate %d/%d, A: out %u in %u bad %u retx %u  B: out %u in %u bad %u retx %u\n",
	    upAt ? upAt - 1000 : 0, now - 1000, a->link.Rate(), b->link.Rate(),
	    a->link.stats().framesOut, a->link.stats().framesIn, a->link.stats().badFrames, a->link.stats().retransmits,
	    b->link.stats().framesOut, b->link.stats().framesIn, b->link.stats().badFrames, b->link.stats().retransmits);
	Check(upAt != 0, "link came up");
	Check(a->link.IsUp() && b->link.IsUp(), "link still up");
	Check(a->sent.size() == sc.bytesA && b->sent.size() == sc.bytesB, "everything was queued");
	{
		size_t n = b->received.size() < a->sent.size() ? b->received.size() : a->sent.size();
		bool prefix = n == 0 || std::memcmp(b->received.data(), a->sent.data(), n) == 0;
		std::printf("   B has %u of %u bytes, %s\n", (unsigned)b->received.size(), (unsigned)a->sent.size(), prefix ? "all correct so far" : "CORRUPT");
	}
	Check(b->received == a->sent, "B received exactly what A sent");
	Check(a->received == b->sent, "A received exactly what B sent");
	Check(a->link.Rate() == sc.expectRate && b->link.Rate() == sc.expectRate && a->portRate == sc.expectRate && b->portRate == sc.expectRate, "line rate as expected");
	delete a;
	delete b;
}

static void RunEndings()
{
	std::printf("endings\n");
	for (int mode = 0; mode < 4; mode++) {
		auto *a = new End;
		auto *b = new End;
		ReliableLink::Config c;
		uint32_t now = 5;
		a->link.Open(c, true, 7, now);
		b->link.Open(c, mode == 3, 9, now);
		Line clean;
		bool cut = false;
		for (; now < 30000; now += 10) {
			Pump(*a);
			Pump(*b);
			Line dead;
			dead.drop = 1000;
			Transfer(*a, *b, cut && mode == 1 ? dead : clean, now, 10);
			Transfer(*b, *a, cut && mode == 1 ? dead : clean, now, 10);
			if (now >= 2000 && !cut && mode != 3) {
				cut = true;
				if (mode == 0)
					b->link.Close(now);
				if (mode == 2)
					b->link.Open(c, false, 99, now); // restarted console
			}
		}
		switch (mode) {
		case 0:
			Check(a->link.state() == ReliableLink::State::Lost, "peer closes: lost");
			std::printf("      (%s)\n", a->link.Problem());
			break;
		case 1:
			Check(a->link.state() == ReliableLink::State::Lost && b->link.state() == ReliableLink::State::Lost, "cable pulled: both lost");
			std::printf("      (%s)\n", a->link.Problem());
			break;
		case 2:
			Check(a->link.state() == ReliableLink::State::Lost, "peer restarted: lost");
			std::printf("      (%s)\n", a->link.Problem());
			break;
		case 3:
			Check(!a->link.IsUp() && !b->link.IsUp() && a->link.Problem()[0] != 0, "two hosts: never up, problem reported");
			std::printf("      (%s)\n", a->link.Problem());
			break;
		}
		uint8_t tmp[4];
		if (mode != 3)
			Check(a->link.Recv(tmp, 4) == -1, "Recv reports the end");
		delete a;
		delete b;
	}
}

int main()
{
	Line clean;
	Line noisy;
	noisy.corrupt = 2;
	noisy.drop = 1;
	noisy.insert = 1;
	Line awful;
	awful.corrupt = 10;
	awful.drop = 10;
	awful.insert = 5;
	Line brokenFast;
	brokenFast.brokenFrom = 1;
	Line brokenTop;
	brokenTop.brokenFrom = 2;

	Run({ "clean cable, base rate", clean, clean });
	Run({ "noisy cable", noisy, noisy });
	Run({ "awful cable", awful, awful, 0, 0, 20000, 20000 });
	Run({ "clean, receiver stalls 3 s at a time", clean, clean, 0, 0, 80000, 80000, 11520, true });
	Run({ "noisy, receiver stalls", noisy, noisy, 0, 0, 40000, 40000, 11520, true });
	Run({ "modem speed, noisy", noisy, noisy, 0, 0, 20000, 20000, 3360 });
	Run({ "modem speed 14400, clean, one way burst", clean, clean, 0, 0, 30000, 500, 1440 });
	{
		Scenario s { "rate: both allow 2", clean, clean, 2, 2 };
		s.expectRate = 2;
		Run(s);
	}
	{
		Scenario s { "rate: 2 and 1 agree on 1", noisy, noisy, 2, 1 };
		s.expectRate = 1;
		Run(s);
	}
	{
		Scenario s { "rate: fast rates do not work, fall back to base", clean, clean, 2, 2 };
		s.ab = brokenFast;
		s.ba = brokenFast;
		Run(s);
	}
	{
		Scenario s { "rate: top rate fails, next one works", clean, clean, 2, 2 };
		s.ab = brokenTop;
		s.ba = brokenTop;
		s.expectRate = 1;
		Run(s);
	}
	{
		Scenario s { "rate: fast rate broken in one direction only", clean, clean, 1, 1 };
		s.ab = brokenFast;
		Run(s);
	}
	RunEndings();
	std::printf(failures == 0 ? "ALL OK\n" : "%d FAILURES\n", failures);
	return failures != 0;
}
