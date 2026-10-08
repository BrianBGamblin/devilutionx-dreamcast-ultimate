# System link for Diablo Dreamcast

Branch `link` (from `coop` a6e3e058), 2026-10-07. This replaces the design note of the same day;
section 12 lists where the build departs from that note and why.

**State in one line:** everything below is written and compiles with the real cross compiler;
the link layer is tested on a PC; **nothing has run on a console or in an emulator.**
`[R]` = verified by reading the file named. `[A]` = assumption or estimate. `[T]` = tested here.
`TODO(hardware)` in the sources marks every point that needs a real console to settle.

Paths are relative to `Source\` unless they start with a drive or `KOS\`
(`C:\DreamSDK\opt\toolchains\dc\kos`).

## 1. What exists

Console-to-console multiplayer, one console hosting and the others joining, over three kinds of
hardware behind one provider:

| Connection entry | Hardware | Players | Carried by |
|---|---|---|---|
| Link: Ethernet | Broadband Adapter or LAN adapter | 4 | TCP on KallistiOS sockets, hosts found by UDP broadcast |
| Link: serial cable | console-to-console serial cable (SCIF) | 2 | our reliable link layer over the raw port |
| Link: modem | built-in modem, one console calls the other | 2 | the same link layer over the modem's data mode |

No DreamPi, no internet provider, no PC. "Same screen (this console)" is the loopback provider
as before and is not touched.

```
multi.cpp -> storm_net.cpp (mutex) -> cdwrap -> dc_link_provider : net::base      dc_link.h/.cpp
   client role from base (turns, messages, handshake as joiner)
   host role added here (player numbers, relay, drop on a dead link)
                    |  frames: 4 bytes (length | flags<<16), then the packet     = upstream's frame_queue format
              dc_link::Transport                                   dc_link_transport.hpp
              /            |                    \
   TcpTransport      StreamTransport(SerialDevice)   StreamTransport(ModemDevice)
   dc_link_tcp.cpp   dc_link_stream.cpp + dc_link_serial.cpp / dc_link_modem.cpp
   KOS sockets            \_ ReliableLink (dc_link_reliable.cpp) on its own thread _/
   + kos_net_tcp.c
session and worker thread for the menus: dc_link_session.cpp;  menus: DiabloUI/multi/dc_link_menu.cpp
```

| File | What it is |
|---|---|
| `dvlnet/dc_link/dc_link.h/.cpp` | the provider, `dc_link_provider` |
| `dvlnet/dc_link/dc_link_transport.hpp` | the transport interface, `Progress`, `FoundHost` |
| `dvlnet/dc_link/dc_link_session.hpp/.cpp` | which backend is selected; slow bring-up on a worker thread |
| `dvlnet/dc_link/dc_link_tcp.cpp` | Ethernet: TCP, link-local address, router in the background, discovery |
| `dvlnet/dc_link/dc_link_reliable.hpp/.cpp` | reliable byte stream over a raw line; no console dependency |
| `dvlnet/dc_link/dc_link_stream.hpp/.cpp` | `ByteDevice` + link layer + its thread = a transport |
| `dvlnet/dc_link/dc_link_serial.cpp` | SCIF port, driven directly, interrupt rings |
| `dvlnet/dc_link/dc_link_modem.cpp` | KallistiOS modem driver: dial, answer, direct cable |
| `dvlnet/dc_link/tools/linktest.cpp` | PC test of the link layer (not in any build) |
| `DiabloUI/multi/dc_link_menu.hpp/.cpp` | progress screen, pad entry of an address or a phone number |
| `platform/dreamcast/kos_net_tcp.c` | KallistiOS's TCP with its receive path fixed (section 6) |

Existing files changed, all inside `#ifdef DC_LINK` or a CMake `if(DC_LINK)`. With the option
off the five changed `.cpp` files preprocess to exactly the token stream of `coop` a6e3e058
`[T: compared with the real compiler's -E]`, and no line that a compiled `__LINE__` user sits
below has moved, so the binary should be the same byte for byte `[A: not built]`. The files:
`CMake/platforms/dreamcast.cmake`,
`CMake/Dependencies.cmake`, `Source/CMakeLists.txt`, `platform/dreamcast/CMakeLists.txt`,
`dvlnet/abstract_net.cpp`, `storm/storm_net.hpp`, `storm/storm_net.cpp`, `msg.cpp`,
`DiabloUI/multi/selconn.cpp`, `DiabloUI/multi/selgame.cpp`. `dvlnet/base.*`, `loopback.*` and
`controls/local_coop.*` are untouched.

## 2. Switching it on

`-DDC_LINK=ON` at configure time (default `OFF`). `build_dc.sh` has no switch for it yet: add
`-DDC_LINK=$LINK` to its second `cmake` line the way `DC_MEMTRACK` is passed. The option:

- defines `DC_LINK` for every source;
- adds the eight `dc_link` sources and `kos_net_tcp.c`, and gives the latter
  `KOS\kernel\net` as an include directory (it uses the kernel's private headers);
- builds PKWare and `encrypt.cpp` even with unpacked data (section 7).

`NONET` stays on, as the earlier note recommended, and nothing made that impossible: `base`,
`packet`, `cdwrap` use neither asio nor libsodium nor RTTI nor exceptions and were already
compiled (and dropped by the linker) in every build `[R: they are in libdevilutionx_SRCS]`.
The compile flags stay `-fno-rtti -fno-exceptions`.

## 3. The provider

`dc_link_provider` derives from `net::base`, which supplies the joiner's side: packet dispatch,
`PT_JOIN_ACCEPT` handling, turn queues, messages, echo, leave and drop events `[R: base.cpp]`.
Added here:

- **Host role** (what `tcp_server` does upstream, about 150 lines there): accept a connection;
  on its `PT_JOIN_REQUEST` pick the first free player number, send `PT_CONNECT` both ways for
  every player already in, then `PT_JOIN_ACCEPT` with the game description; pass packets on by
  destination **without opening them** (type, source and destination are the first three
  bytes); a console may only speak for its own player number; a connection that ends becomes
  `PT_DISCONNECT(LEAVE_DROP)` for everybody else and for the local game. The host is player 0
  and has no connection to itself.
- **Joiner:** one connection, to the host. If it ends, every other player is reported dropped at
  once and the game goes on alone (upstream waits ten seconds for the same result).
- **Wire format:** upstream's frames and packets, unencrypted. On Ethernet a PC running the same
  version of DevilutionX can host or join with "Create Public Game" `[A: never tried; and this
  fork's own changes to game rules or message layout would break sync with a stock PC build]`.
  One addition: the host writes the line's budget into the four bytes of the game description
  that the engine leaves unused (section 8); a PC ignores them, and a PC host sends zeros,
  which reads as "no limit".
- **Drop and timeouts:** a closed or reset connection is noticed at once (all transports). A
  console that vanishes silently is dropped by the engine after 10 s without its turns
  (`multi.cpp` `BeginTimeout`), and on the cable or the phone line the link layer declares the
  link lost first after 5 s / 20 s of silence. A console that connects and does not ask to join
  within 10 s is let go.
- **Threads:** the provider is entered by the game thread and by the engine's turn thread
  (`nthread.cpp`), so the `storm_net` mutex is compiled in again, and
  `DvlNet_ProcessNetworkPackets()`, which upstream leaves unlocked, takes it too. Anything that
  touches the screen (notices such as "Modem connected at 31200 bits per second") is done in
  `SNetReceiveMessage`, the one entry only the game thread uses.
- **Allocation:** each packet still costs the allocations `net::packet` makes (two or three
  vectors and the packet object); avoiding them means rewriting `packet`, which was left alone.
  The provider adds none per packet: fixed receive buffers, a stack buffer for sending.

## 4. Transports

All three implement `Transport`: `Prepare` (find the hardware), `Host`, `Join` (these three may
block and take a `Progress` to report through and be cancelled by), `Accept`, `Send`, `Recv`,
`Poll`, `Close`, plus `MaxPlayers`, `BytesPerSecond`, notices and discovery.

### Ethernet (`dc_link_tcp.cpp`)

- Drivers are started on demand (`bba_init`, `la_init`, `net_init`), not at boot.
- **Addresses without typing or waiting.** `net_init` waits up to 60 s for a router
  (`KOS\kernel\net\net_dhcp.c`, `net_dhcp_request`) unless the device already has an address
  (`net_core.c`) `[R]`. So the device is first given a link-local address made from its hardware
  address (169.254.x.y), the stack starts at once, and the router is asked on a detached thread;
  `Prepare` waits at most 6 s for it. With a router both consoles end up with its addresses;
  on one cable both keep 169.254. `TODO(hardware)`: a request made while a link-local address
  is set; a router slower than 6 s leaves one console on each kind of address, and they then
  find each other but cannot connect.
- **Discovery:** one UDP datagram each way on port 6112, both sent to 255.255.255.255 (KOS maps
  that to the Ethernet broadcast address and does not filter received datagrams by destination
  `[R: net_ipv4.c]`). The host answers with the game description, the number of players and
  the host's hero name; a searching console lists what it heard in the last 7 s.
- TCP port 6112, non-blocking sockets, 16 KB receive and 8 KB send buffer per connection, our
  own queue behind the send buffer (grows to 256 KB at most, then the connection is dropped).
- Works unchanged over PPP if some other code has brought a dial-up connection up first: a
  device that already has an address is used as it is. Nothing here dials a provider.

### The link layer (`dc_link_reliable.cpp`), used by serial and modem

Frames `0x7E body 0x7E` with `0x7E`/`0x7D` escaped (resynchronises on the next flag after any
garbage); body = type, fields, payload, CRC-32. DATA frames carry `seq` and `ack` as byte
positions of the stream (16 bits), a receive window, up to 96/192 payload bytes, and double as
acknowledgements and keep-alives. Cumulative acknowledge, go-back resend on timeout or on a
"gap" flag from the receiver, round-trip estimate for the timer, at most six frames in flight,
frame size shrinks while frames are being lost. HELLO frames carry a session number each way;
the CRC of DATA frames is seeded with both, so frames of a stale session can never be taken for
the current one. Two consoles that both host (or both join) are told so.

**Line rate agreement** (serial): the handshake always runs at the base rate and carries each
side's ceiling; both then switch to the lower ceiling and go up only when each has heard a good
frame *and* heard the other say so; if that does not happen within 1.5 s both return to the base
rate and start over with the ceiling lowered. `[T]`

**Tested on a PC** (`tools/linktest.cpp`, mingw g++): 60 KB each way over a clean line, lines
with 0.4 % and 2.5 % of bytes dropped, flipped or inserted, a receiver that stops reading for 3 s
at a time, 3,360 and 1,440 bytes per second, rate agreement with rates that fail in both or in
one direction, close, cable pulled, restarted console, two hosts. All data arrives intact in
every case; throughput on a clean line is 90 % of the line rate.

It runs on a thread of its own (`dc_link_stream.cpp`, priority above the game, every scheduler
tick): the game may spend seconds in a level load, and a link not served for that long would be
declared dead or lose bytes. Output is paced to the line rate, at most a tenth of a second ahead.

### Serial cable (`dc_link_serial.cpp`)

- The SCIF port is programmed directly, not through `scif_*`: KallistiOS's interrupt buffer is
  1 KB and wraps silently, its error interrupt prints, and `scif_write` waits in a loop
  `[R: KOS\kernel\arch\dreamcast\hardware\scif.c]`. Here: a 4 KB receive ring and a 1 KB
  transmit ring, both moved by interrupts (receive at 4 bytes in the 16-byte hardware queue).
- No hardware flow control (KallistiOS runs the port without it too).
- Rates: 120,192 bit/s (the divisor KallistiOS uses for "115200"), 260,416, 520,833; both
  consoles divide the same 50 MHz, so any divisor matches exactly. The ceiling is 260,416
  (`RateCeiling` in the file) until somebody has measured the faster one.
- **The port is shared with debug output.** While the link has the port, KallistiOS's debug
  console is switched to `null` and put back afterwards, so `printf` and the test logs are silent
  during a serial game. Under dcload-serial the backend refuses to start. A release disc that
  offers this backend must not rely on serial logs.

### Modem (`dc_link_modem.cpp`)

- Uses the KallistiOS driver as it is: V.8 automatic rate (V.34, up to 33,600 bit/s), 8 data
  bits, no error correction `[R: KOS\...\hardware\modem]`; the link layer supplies that.
- **Join:** wait up to 4 s for a dial tone (dial anyway without one), dial, wait up to 75 s for
  the connection, cancellable throughout.
- **Host, phone line:** answer mode; the driver answers when the phone rings. The host starts
  its game at once and plays until the call comes; it is told when the modem connects.
- **Host / join, "direct cable":** two consoles joined by one phone cable have no dial tone and
  no ring. The joiner dials one digit to nobody and waits for the answer tone; the host calls
  the driver's internal `modemConnectionAnswerCallback()` to answer without a ring, and again
  every time the driver gives up (25 s). `TODO(hardware)`: this is the least certain part of the
  whole work; and some modem models take their power from the line and need a line-voltage
  adapter in the cable `[A]`.
- After a call ends a host listens again.

## 5. Menus (pad only)

- **Connection list** (`selconn.cpp`): "Same screen (this console)", "Link: Ethernet", "Link:
  serial cable", "Link: modem".
- Choosing a link entry first finds the hardware, with a progress screen ("Looking for the
  network adapter...", "Asking the router for an address..."); a failure is a message
  ("No modem found.") and a return to the list.
- **Action list** (`selgame.cpp`): Ethernet: Host a game / Join by address / the games found on
  the network, refreshed every 2 s. Serial: Host a game / Join the other console. Modem: Host:
  wait for a call / Host: direct cable / Join: dial a number / Join: direct cable.
- **Hosting** goes on through difficulty and speed as before. **Joining** shows a progress
  screen with the transport's own words ("Dialling 5551234...", "Looking for the other
  console...") and Cancel; failures are messages. Nothing waits without a way out, with one
  exception: the last step of joining (the host's answer) blocks for at most 8 s.
- **Address entry:** four numbers; left/right chooses one, up/down changes it (held = repeat),
  the triggers change it by ten. Starts from the last address used, else from this console's
  own network. **Phone number:** twenty places of 0-9, `*`, `#` or empty, same controls.
- The host's address is the game name, which the automap shows.
- The screens reuse `UiList`, `UiArtText`, `UiArtTextButton` and `UiSelOkDialog`.

## 6. The KallistiOS TCP fix (`platform/dreamcast/kos_net_tcp.c`)

The earlier note's claim holds. In stock `KOS\kernel\net\net_tcp.c` (commit d142b568),
`process_pkt` accepts a data segment whenever its sequence number lies inside the receive
window (`SEQ_GE(seq, rcv.nxt) && SEQ_LT(seq, rcv.nxt + rcv.wnd)`) and then copies it to the
*tail of the receive buffer* and adds its length to `rcv.nxt`, without ever comparing `seq` with
`rcv.nxt` `[R: lines 2504-2518 and 2666-2685]`. So when a segment is lost and the next one
arrives, that next one is appended where the lost one belonged and acknowledged as if nothing
were missing: the stream silently loses a segment's worth of bytes and everything after it is
shifted. On a lock-step game that is a desync or a broken frame. The vendored copy is the stock
file with five changes, each marked `dc_link:`; the first four are the ones the HoMM3 netplay
work arrived at (`HoMM3-Ultimate\goda\kos_net_tcp.c`, compared by diff), without its logging:

1. only the next in-order bytes are accepted; anything else is answered with an ACK of `rcv.nxt`;
2. a segment larger than the window is refused whole (stock kept the part that fitted);
3. a resent segment that starts before `rcv.nxt` and reaches past it is trimmed, not rejected;
4. `recv()` sends a window update when the window reopens past half (stock never announced it);
5. new: `SO_RCVBUF`/`SO_SNDBUF` on a socket that is not connected yet only note the size. Stock
   allocated a buffer there which `connect()` then replaced and lost (16 KB per join here), and
   which `listen()` overwrote with its queue.

It replaces `net_tcp.o` of libkallisti the way `kos_fs_iso9660.c` replaces its original: its
objects come before the library. Re-sync when KallistiOS is updated.

## 7. What the engine needed

Four guards changed from `NONET` to `!defined(NONET) || defined(DC_LINK)`, as planned:

| Where | What comes back |
|---|---|
| `dvlnet/abstract_net.cpp` | the provider switch in `MakeNet`, with three new cases |
| `storm/storm_net.cpp` (18 places) | the provider mutex |
| `DiabloUI/multi/selconn.cpp` | (not a guard change: three more list entries) |
| `msg.cpp:23` | `USE_PKWARE`: the level state sent to a joiner is compressed |

- **Delta compression.** Needed for a phone line and for a PC host (which compresses whether we
  want it or not). It links PKWare (5 KB of code) and allocates 36 KB plus twice the level's
  size while compressing, on the host, once per level per joining player.
- **RTTI:** nothing in the path uses `dynamic_cast` or `typeid` `[R: grep]`. `cdwrap` is given
  a named function instead of a lambda, because it keeps a reference to what it is given.
- **Provider numbers:** `SELCONN_DC_ETHERNET`, `SELCONN_DC_SERIAL`, `SELCONN_DC_MODEM` after
  `SELCONN_LOOPBACK`, with names in `ConnectionNames`.
- `IsLoopback` is false in a link game, which is what keeps same-screen co-op joins out of it
  (`controls/local_coop.cpp` asks for it) and makes the engine wait for the level state.

## 8. Bandwidth

**What a game sends** `[R: nthread.cpp nthread_start/nthread_recv_turns, multi.cpp NetSendHiPri,
sync.cpp sync_all_monsters, msg.h]`. Each player sends one message every `sgbNetUpdateRate`
ticks and takes part in a turn every four times that. With upstream's provider figures the
rate is 2, so at normal speed (20 ticks/s): 10 messages and 2.5 turns a second per player.
A message is a 27-byte header, the player's commands, and monster sync that fills what is left
up to the size limit: a 36-byte header and 10 bytes per monster.

| Per player, one direction | Message | Bytes/s at normal speed |
|---|---|---|
| Town, standing or walking | 27 + a few | about 0.3 KB/s |
| Dungeon, 10-20 monsters awake | 160-270 | 1.6-2.7 KB/s |
| Worst case, message full | 512 | 5.1 KB/s |
| Turns | 8 each | 20 B/s |

On a cable or phone line each message costs 22 bytes more (packet header 3, frame 4, link frame
12, escaping) and a turn 26 in all: +0.3 KB/s. Faster game speeds scale all of it (up to 2.5x
at "Fastest"). In a two-player game each direction carries one player's stream.

**What the lines carry** (one direction; the link layer's own share measured in the PC test,
the game is given 80 % of the line):

| Line | Raw | For the game | Verdict |
|---|---|---|---|
| Ethernet | 1 MB/s and more | no limit | nothing to do |
| Serial, 120,192 bit/s | 12.0 KB/s | 9.6 KB/s | carries the worst case at normal speed |
| Modem, 33,600 bit/s | 3.4 KB/s | 2.7 KB/s | too little for a full fight |
| Modem, 14,400 bit/s | 1.4 KB/s | 1.15 KB/s | far too little unthrottled |

**Throttling** uses the engine's own mechanism, which is what Storm's modem provider used in
1996: `SNetGetProviderCaps` (`bytessec`, `defaultturnssec`, `maxplayers`) sets the message size
and the rate. `dc_link_provider::SNetGetProviderCaps` picks the shortest interval at which a
message of at least 128 bytes fits the budget, counting the per-message overhead and the tick
rate of the game. Both consoles **must** arrive at the same figures (or they would exchange
turns at different intervals), so the host computes the budget once, when it creates the game,
and sends it to the joiner inside the game description.

- Serial: budget 9.6 KB/s: full 512-byte messages every 2 ticks at normal speed; the limit only
  bites at the faster game speeds.
- Modem: a host starts its game before anybody has called, so the rate is not known when the
  figures are fixed. Every modem game is therefore planned for **14,400 bit/s**: 5 messages a
  second of at most 202 bytes (about 13 monsters synced per message), a turn every 0.8 s. A
  faster connection gives headroom and shorter delays, not more traffic; a slower one is
  announced ("a slow line, expect lag"). `TODO(hardware)`: whether play at this rhythm feels
  right, and whether to plan for 28,800 instead when the modems allow.
- No coalescing was added: a tick's commands already travel in one message, and the link layer
  packs whatever is queued into as few frames as fit.

**The join burst.** A joiner is sent every visited level in one tick. Per level, uncompressed:
1 byte per untouched item and monster slot, 9 bytes per live monster, about 30 per changed item:
1.5-3 KB for an explored level `[A]`, so 25-70 KB for a whole game, perhaps half that
compressed `[A]`. It waits in the transport's queue (limit 256 KB) and leaves at line rate:
2-4 s on the cable, 5-25 s on a phone line, during which the joiner shows the engine's
"waiting" bar and the host's own messages queue behind it.

## 9. Memory

Measured with `sh-elf-size` on objects compiled with the build's flags (`-Os`, no LTO) and on
the members of `libkallisti.a`:

| Code | KB |
|---|---|
| New: provider 14.0, link layer 4.8, stream 3.7, serial 1.6, modem 2.2, TCP 4.3, session 1.7, menus 5.7 | 38.0 |
| Existing, now linked: `base` 17.4, `packet` 3.6, `cdwrap` 3.0, PKWare + `encrypt` 5.3 | 29.3 |
| KallistiOS network stack (our TCP 11.8 in place of 13.4) | about 44 |
| KallistiOS drivers: Broadband Adapter 6.1, LAN adapter 4.2, modem 12.5 | 22.8 |
| **Total code** | **about 135** |

| Static data | KB |
|---|---|
| Broadband Adapter driver `.bss` (paid whether or not a link game is played) | 85.3 |
| LAN adapter 1.7, ours 1.4, the rest of the stack under 1 | about 4 |

| Heap, only while the backend is in use | KB |
|---|---|
| Provider object (four 1 KB frame buffers, `base`'s queues) | about 5 |
| Ethernet: 24 per connection inside KallistiOS (16 receive + 8 send); stack threads | 24 as joiner, 72 as host of three, plus about 70 for the stack's two threads `[A]` |
| Serial: link layer 9, its send queue 4, thread stack 16, port rings 5 | about 36 |
| Modem: the same without the rings, plus the driver's two 1 KB buffers | about 33 |
| Worker thread while a menu step runs | 32 `[A: KallistiOS default stack]` |
| Send queue during a join burst | up to 256, normally under 64 |
| Compression while a level is being packed for a joiner | 36 + twice the level |

Roughly **0.14 MB of code, 0.09 MB static, 0.05-0.15 MB of heap in a game, and a transient of
up to 0.3 MB on the host when somebody joins late**, against 1.5-2 MB spare. Measure the heap
at the first real run (`DC_MEMTRACK`).

## 10. Testing

**PC, now:** `tools/linktest.cpp` (command in its header). Run it after any change to the link
layer.

**Two Flycasts, Ethernet.** Each needs its own folder, config and log. Flycast's Broadband
Adapter is a NAT with its own stack `[R: A:\DC Projects\tools-src\flycast\core\network\
picoppp.cpp]`: outbound TCP works, inbound only for ports in its built-in table of games, and
broadcasts do not travel between instances. So, in this order:
1. Flycast joins **PC DevilutionX** hosting ("Create Public Game", same version) by typed address
   = the PC's LAN address. Tests `Prepare`, the non-blocking connect, the joiner role, the
   mutex, delta decompression. `[A]` that game rules still match a stock PC build.
2. For a Dreamcast host, add this disc's id and TCP 6112 to Flycast's port table in our build
   of it; then a second Flycast (or the PC) joins the PC's address. Tests the host role.
3. Discovery cannot be tested in Flycast: it needs a real network or one cable.

**Two Flycasts, serial.** Flycast can join two instances' serial ports: `BattleCable = yes` in
`[network]` (`core\network\null_modem.h`, bytes over UDP) `[R]`. That exercises the whole
serial backend except electrical behaviour, if Flycast's SCIF raises receive and transmit
interrupts the way the hardware does `[A]`. The emulator's serial console is the same port: the
test logs (`serial.log`) are not available in such a run; use the screen and `LogToFile`.

**Modem.** Flycast emulates the modem chip but always "connects" it to its own PPP server
`[R: core\hw\modem\modem.cpp]`; there is no modem-to-modem path. A Flycast run can show at most
that `Prepare` and dialling do not hang. Everything else needs two consoles, and either two
phone lines (or a line simulator), or one phone cable for the direct mode.

**Two real consoles**, in order of confidence: Ethernet through a router; Ethernet on one cable
(crossover unless an adapter does auto-crossing `[A]`); serial cable; modem over a line
simulator or PBX; modem on a bare cable.

## 11. Known gaps and risks, most serious first

1. **Nothing has run.** Syntax-checked and compiled to objects with the real compiler; never
   linked into the game, never executed, except the link layer on a PC.
2. **Modem direct-cable answering** rests on an internal driver function called from a thread
   (section 4) and on the modems accepting a line without voltage.
3. **Serial interrupts** are written from the SH7750 manual; flag clearing and the transmit
   interrupt in particular need a logic analyser or a patient evening. If the faster rate is
   flaky rather than dead, the link stays on it and merely resends a lot: watch
   `ReliableLink::Stats`.
4. **Memory** on the host when a player joins late in a long game (section 9).
5. **The slowest console sets the pace**: turns wait for every player, and a level load on one
   console stalls the others for its duration (the engine shows the hourglass).
6. **Router timing**: a router that takes longer than 6 s to answer splits the address kinds.
7. **Non-blocking `connect()`/`accept()`** in KallistiOS are used on reading alone (HoMM3 used
   blocking calls).
8. **A leaving host ends the game for everybody else** (each plays on alone); there is no host
   migration, as in upstream's TCP provider.
9. **PC cross-play** is a side effect, not a goal, and untested.
10. Option text and messages are English only (they go through `_()` but have no translations).
11. `build_dc.sh` does not pass `DC_LINK` yet; the scripts and test harness were not touched.
12. Compatibility check: a joiner that finds the host on another version is told so but stays
    connected until it leaves the menu (upstream's behaviour, `selgame.cpp`).

## 12. Departures from the first design note, and why

- **Serial cable and modem are built.** The note advised against the cable; the owner asked for
  every console-to-console option. The cost it predicted (a small TCP of our own) is
  `dc_link_reliable.cpp`, 600 lines, shared by both and tested on a PC.
- **New provider numbers** instead of reusing `SELCONN_TCP`: three backends need three entries,
  and `SELCONN_TCP`'s menu flow ends in a keyboard text field.
- **Menus ask the transport before the provider** (the session and its worker thread): the note
  had `create()`/`join()` do the slow work, which would freeze the screen for a phone call.
- **Link-local address first, router second** instead of fixed addresses per role: it needs no
  choice from the player and works with more than two consoles on a switch.
- **Receive buffer 16 KB, not 32/64:** with the window update (fix 4) a full buffer slows the
  sender instead of losing data, and a host holds three of them.
- **`playerStateTable_` stays private:** the host role needs only `IsConnected()` and
  `Connect()`, which are protected already.
- **A fifth TCP change** (buffer sizes before `connect`/`listen`), found while checking the
  draft's own worry about a leak.

## 13. Several local heroes per console, later (not built)

Today a console is one player: one connection carries one player number. To let a linked game
carry same-screen co-op heroes, exactly this has to change:

1. **`net::base`** assumes one local player: `plr_self` is the only source of outgoing packets
   (`SNetSendMessage`, `SNetSendTurn`, `SendTurnIfReady`), there is one local turn queue, and
   `HandleAccept` takes one number. It needs a set of local numbers, a turn sent for each every
   interval (the same value), and the source of a message taken from `MyPlayerId` at the moment
   of sending, which is what `loopback.cpp` does and what `LocalPlayerScope` relies on.
   `playerStateTable_` would have to become protected. About 100 lines in `base`, or a copy of
   its turn code in the provider.
2. **`dc_link_provider`**: `Peer::plr` becomes a small set (a bit mask); the rule "a console
   speaks only for its own player" becomes "for its own players"; one `PT_JOIN_REQUEST` per
   extra hero on the same connection (the handshake already answers with a number per request,
   so the wire format does not change); a dead connection drops every number in the set. About
   60 lines. A PC host cannot do this; it needs our host.
3. **`controls/local_coop.cpp`** refuses to add a hero unless the game is a loopback one
   (`!IsLoopback`), and a joined hero is created locally without telling anybody. In a linked
   game the join must ask the host for a number first and send `CMD_SEND_PLRINFO` for the new
   hero as `NetInit` does for the first.
4. **Budget:** two heroes on one console double that console's traffic; on the modem the plan
   in section 8 has no room for it, on the cable and Ethernet it has.
