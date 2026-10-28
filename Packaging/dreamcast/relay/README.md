# Online relay (experimental)

Online games of DevilutionX Dreamcast Ultimate go through a small relay server: every player
connects out to it, so nobody has to open ports on a home router. The host's screen shows a
four-letter code and the others join with it, on a Dreamcast (Broadband Adapter) or a PC
build of this fork. The project runs no public relay; anyone can run one.

Run it on any computer the players can reach on TCP port 6112 (Python 3, nothing else):

```sh
python3 dvl_relay.py --port 6112
```

On Linux, `dvl-relay.service` runs it as a locked-down systemd service (instructions inside).
`python3 relay_check.py HOST` checks a relay from elsewhere: two pretend players make and
join a room.

On the Dreamcast: Multi Player, Ethernet, "Set an online server", enter the relay's address
(the console uses port 6112). On a PC build: `[Network] Relay Server=host:port` in diablo.ini.

Tested between emulated consoles and PCs only so far, not with a real Broadband Adapter.
