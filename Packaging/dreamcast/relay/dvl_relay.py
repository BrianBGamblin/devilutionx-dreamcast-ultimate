#!/usr/bin/env python3
"""dvl_relay.py - internet relay for DevilutionX Dreamcast Ultimate and this fork's PC build.

Every player connects OUT to the relay, so nobody has to open a port on a router. The relay
does what upstream DevilutionX's tcp_server does inside a hosting PC (hands each player a
number, passes turns and messages on), once per room.

    python dvl_relay.py [--port 6112] [--bind 0.0.0.0] [--verbose] [--code TEST]

Wire: upstream's frames (4 bytes little-endian, the length in the low 16 bits and flags in the
high 16, then the packet). A connection's first frame carries RELAY_FLAGS and asks for a room:
    b'C'            create a room        answer b'K' + code
    b'J' + code     join that room       answer b'K' + code, or b'E' + reason
After that, the ordinary game packets (type, source, destination, ...), never opened beyond
those three bytes except the join request.
"""
import argparse
import asyncio
import collections
import ipaddress
import logging
import secrets
import socket
import struct
import time

RELAY_FLAGS = 0x4C52
PT_JOIN_REQUEST, PT_JOIN_ACCEPT, PT_CONNECT, PT_DISCONNECT = 0x11, 0x12, 0x13, 0x14
PLR_MASTER, PLR_BROADCAST = 0xFE, 0xFF
LEAVE_DROP = 0x40000006
MAX_PLRS = 4
HELLO_SECS = 15
IDLE_SECS = 60          # upstream's timeout_active
MAX_QUEUED = 256 * 1024  # a player this far behind is dropped rather than slowing the room
MAX_CONNS = 512         # the relay is on the open internet: caps on what one address or all can hold
MAX_PER_ADDR = 8
# Guessing game codes: a right code is let in at once. A wrong one answers after WRONG_CODE_SECS,
# and only WRONG_CODE_SLOTS wrong answers are made at a time, so guessing has one speed limit for
# the whole relay however many networks it comes from. An address with too many wrong codes in
# WRONG_CODE_WINDOW is turned away (only that machine: an IPv4 address or an IPv6 /64); its
# network (IPv4 /24, IPv6 /48) with too many waits five times as long for wrong answers, so
# neighbours are never locked out.
WRONG_CODE_SECS = 2
WRONG_CODE_SLOTS = 16
WRONG_CODE_ADDR_LIMIT = 10
WRONG_CODE_NET_LIMIT = 50
WRONG_CODE_WINDOW = 300
JOIN_SECS = 15          # after the hello, the game's join request must come this soon
CODE_LETTERS = "ABCDEFGHJKLMNPQRSTUVWXYZ"  # no I or O: they read as 1 and 0
CODE_LENGTH = 4

log = logging.getLogger("relay")


def frame(payload, flags=0):
    return struct.pack("<HH", len(payload), flags) + payload


async def read_frame(reader):
    size, flags = struct.unpack("<HH", await reader.readexactly(4))
    if size == 0:
        raise ConnectionError("empty frame")
    return flags, await reader.readexactly(size)


class Conn:
    def __init__(self, writer):
        self.writer = writer
        self.plr = None
        self.room = None
        self.ip = writer.get_extra_info("peername")[0]
        self.addr = machine(self.ip)
        self.name = "%s:%d" % writer.get_extra_info("peername")[:2]

    def send(self, payload, flags=0):
        if self.writer.is_closing():
            return
        if self.writer.transport.get_write_buffer_size() > MAX_QUEUED:
            log.warning("%s too far behind, dropped", self.name)
            self.writer.close()
            return
        self.writer.write(frame(payload, flags))


class Room:
    def __init__(self, code):
        self.code = code
        self.players = [None] * MAX_PLRS
        self.info = None  # the creator's game description, handed to every joiner
        self.created = time.time()

    def connected(self):
        return [c for c in self.players if c is not None]


rooms = {}
conns = {}  # address -> open connections
wrong_codes = collections.deque(maxlen=20000)  # (time, address, network) of recent wrong codes
wrong_code_slots = None  # asyncio.Semaphore(WRONG_CODE_SLOTS), made in main()


def machine(addr):
    """What counts as one machine for the caps: an IPv4 address, or an IPv6 /64 (one home
    holds a whole /64 and could take a new address from it for every try)."""
    ip = ipaddress.ip_address(addr)
    if ip.version == 6 and ip.ipv4_mapped:
        ip = ip.ipv4_mapped
    if ip.version == 4:
        return str(ip)
    return str(ipaddress.ip_network("%s/64" % ip, strict=False))


def network(addr):
    """The network an address belongs to for the guessing limit: one home or provider block."""
    ip = ipaddress.ip_address(addr)
    if ip.version == 6 and ip.ipv4_mapped:
        ip = ip.ipv4_mapped
    return ipaddress.ip_network("%s/%d" % (ip, 24 if ip.version == 4 else 48), strict=False)


def recent_wrong_codes():
    now = time.time()
    while wrong_codes and now - wrong_codes[0][0] > WRONG_CODE_WINDOW:
        wrong_codes.popleft()
    return wrong_codes


def address_guessing(addr):
    """Whether this address has sent too many wrong codes lately."""
    return sum(1 for _, a, _ in recent_wrong_codes() if a == addr) >= WRONG_CODE_ADDR_LIMIT


def network_guessing(net):
    """Whether this address's network has sent too many wrong codes lately."""
    return sum(1 for _, _, n in recent_wrong_codes() if n == net) >= WRONG_CODE_NET_LIMIT


FIXED_CODE = None  # --code: tests know the first room's code in advance


def new_code():
    if FIXED_CODE and FIXED_CODE not in rooms:
        return FIXED_CODE
    while True:
        code = "".join(secrets.choice(CODE_LETTERS) for _ in range(CODE_LENGTH))
        if code not in rooms:
            return code


def handle_join(room, conn, pkt, creator):
    if len(pkt) < 7:
        return False
    newplr = next((i for i, c in enumerate(room.players) if c is None), None)
    if newplr is None:
        return False  # full: closing is the whole answer, as with upstream's server
    if room.info is None:
        if not creator:
            return False
        room.info = pkt[7:]
    cookie = pkt[3:7]
    for i, other in enumerate(room.players):
        if other is None:
            continue
        other.send(bytes([PT_CONNECT, PLR_MASTER, PLR_BROADCAST, newplr]))
        conn.send(bytes([PT_CONNECT, PLR_MASTER, PLR_BROADCAST, i]))
    conn.send(bytes([PT_JOIN_ACCEPT, PLR_MASTER, PLR_BROADCAST]) + cookie + bytes([newplr]) + room.info)
    conn.plr = newplr
    room.players[newplr] = conn
    log.info("room %s: %s is player %d (%d in the room)", room.code, conn.name, newplr, len(room.connected()))
    return True


def route(room, conn, pkt):
    src, dest = pkt[1], pkt[2]
    if src != conn.plr:
        return  # a player speaks for itself only
    if dest == PLR_BROADCAST:
        for other in room.connected():
            if other is not conn:
                other.send(pkt)
    elif dest < MAX_PLRS:
        other = room.players[dest]
        if other is not None and other is not conn:
            other.send(pkt)


def drop(conn):
    room = conn.room
    if room is None:
        return
    if conn.plr is not None and room.players[conn.plr] is conn:
        room.players[conn.plr] = None
        leave = bytes([PT_DISCONNECT, PLR_MASTER, PLR_BROADCAST, conn.plr]) + struct.pack("<I", LEAVE_DROP)
        for other in room.connected():
            other.send(leave)
        log.info("room %s: player %d left (%d in the room)", room.code, conn.plr, len(room.connected()))
    if not room.connected() and rooms.get(room.code) is room:
        del rooms[room.code]
        log.info("room %s closed", room.code)


async def handle(reader, writer):
    sock = writer.get_extra_info("socket")
    if sock is not None:
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    conn = Conn(writer)
    if sum(conns.values()) >= MAX_CONNS or conns.get(conn.addr, 0) >= MAX_PER_ADDR:
        log.warning("%s: too many connections, refused", conn.name)
        writer.close()
        return
    conns[conn.addr] = conns.get(conn.addr, 0) + 1
    try:
        flags, hello = await asyncio.wait_for(read_frame(reader), HELLO_SECS)
        if flags != RELAY_FLAGS or not hello:
            log.info("%s: not a relay hello, closed", conn.name)
            return
        creator = hello[:1] == b"C"
        if creator:
            room = Room(new_code())
            rooms[room.code] = room
            log.info("%s created room %s", conn.name, room.code)
        elif hello[:1] == b"J":
            code = hello[1:].decode("ascii", "replace").strip().upper()
            net = network(conn.ip)
            if address_guessing(conn.addr):
                # this one machine's own doing; its neighbours are not affected
                async with wrong_code_slots:
                    await asyncio.sleep(WRONG_CODE_SECS)
                log.warning("%s: too many wrong codes, refused", conn.name)
                conn.send(b"EToo many wrong codes. Try again in a few minutes.", RELAY_FLAGS)
                await writer.drain()
                return
            room = rooms.get(code)
            if room is None:
                wrong_codes.append((time.time(), conn.addr, net))
                # a network guessing a lot waits longer for its wrong answers; nobody is refused for it
                async with wrong_code_slots:
                    await asyncio.sleep(WRONG_CODE_SECS * (5 if network_guessing(net) else 1))
                conn.send(b"EThere is no game with that code.", RELAY_FLAGS)
                await writer.drain()
                return
            if None not in room.players:
                conn.send(b"EThat game is full.", RELAY_FLAGS)
                await writer.drain()
                return
        else:
            return
        conn.room = room
        conn.send(b"K" + room.code.encode("ascii"), RELAY_FLAGS)
        joined_by = time.monotonic() + JOIN_SECS
        while True:
            wait = IDLE_SECS if conn.plr is not None else max(0.1, joined_by - time.monotonic())
            flags, pkt = await asyncio.wait_for(read_frame(reader), wait)
            if flags != 0 or len(pkt) < 3:
                log.info("%s: not a game packet, closed", conn.name)
                return
            if conn.plr is None:
                if pkt[0] == PT_JOIN_REQUEST and not handle_join(room, conn, pkt, creator):
                    return
            else:
                route(room, conn, pkt)
    except (asyncio.TimeoutError, asyncio.IncompleteReadError, ConnectionError, OSError) as e:
        log.debug("%s: %s", conn.name, e.__class__.__name__)
    finally:
        drop(conn)
        writer.close()
        conns[conn.addr] -= 1
        if not conns[conn.addr]:
            del conns[conn.addr]


async def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--port", type=int, default=6112)
    ap.add_argument("--bind", default="0.0.0.0")
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("--code", help="code for a new room while that code is free (tests)")
    args = ap.parse_args()
    global FIXED_CODE, wrong_code_slots
    FIXED_CODE = args.code.upper() if args.code else None
    wrong_code_slots = asyncio.Semaphore(WRONG_CODE_SLOTS)
    logging.basicConfig(level=logging.DEBUG if args.verbose else logging.INFO,
                        format="%(asctime)s %(message)s", datefmt="%H:%M:%S")
    server = await asyncio.start_server(handle, args.bind, args.port)
    log.info("relay listening on %s:%d", args.bind, args.port)
    async with server:
        await server.serve_forever()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
