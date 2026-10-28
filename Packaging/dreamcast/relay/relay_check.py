"""relay_check.py - is an online relay up and answering? Two pretend players: one creates a room,
the other joins it by its code, and both must be handed a player number.

    python tools/relay_check.py HOST[:PORT]
"""
import socket
import struct
import sys

FLAGS = 0x4C52
PT_JOIN_REQUEST, PT_JOIN_ACCEPT = 0x11, 0x12


def send(s, payload, flags=0):
    s.sendall(struct.pack("<HH", len(payload), flags) + payload)


def recv_exactly(s, n):
    data = b""
    while len(data) < n:
        part = s.recv(n - len(data))
        if not part:
            raise SystemExit("relay closed the connection")
        data += part
    return data


def recv(s):
    size, flags = struct.unpack("<HH", recv_exactly(s, 4))
    return flags, recv_exactly(s, size)


def player(addr, hello, info=b""):
    s = socket.create_connection(addr, timeout=10)
    send(s, hello, FLAGS)
    flags, answer = recv(s)
    if answer[:1] != b"K":
        raise SystemExit("relay said: " + answer[1:].decode())
    send(s, bytes([PT_JOIN_REQUEST, 0xFF, 0xFE]) + b"\x01\x02\x03\x04" + info)
    while True:
        flags, pkt = recv(s)
        if pkt[0] == PT_JOIN_ACCEPT:
            return s, answer[1:].decode(), pkt[7]


def main():
    host, _, port = sys.argv[1].partition(":")
    addr = (host, int(port or 6112))
    a, code, plr_a = player(addr, b"C", b"game-info")
    b, _, plr_b = player(addr, b"J" + code.encode())
    print("room %s: creator is player %d, joiner is player %d" % (code, plr_a, plr_b))
    a.close()
    b.close()


if __name__ == "__main__":
    main()
