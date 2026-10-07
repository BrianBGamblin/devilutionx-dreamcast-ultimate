# System link for Diablo Dreamcast: design note

Written 2026-10-07 against branch `coop` (6fb90b09). Nothing here is built or referenced by CMake.
**[R]** = verified by reading the file at the lines given. **[A]** = assumption or estimate, not
verified. Paths are relative to `src\` unless they start with a drive or `KOS\`
(`C:\DreamSDK\opt\toolchains\dc\kos`).

**Recommendation in one line:** a `dc_link` provider derived from `net::base`, Ethernet TCP on KOS
sockets, one console hosts and the others join, same wire format as upstream `tcp_client`. Do not
do the serial cable.

## 1. The provider interface as it stands

- **What a provider is.** `abstract_net` has 15 pure virtuals: `create`, `join`, the eleven `SNet*`
  calls, `setup_gameinfo`, `make_default_gamename` (`Source/dvlnet/abstract_net.h:19-35`) [R].
- **What `base` leaves to write.** `base` implements all the `SNet*` calls (`base.h:21-31`). A
  subclass supplies `create`, `join`, `poll()`, `send(packet&)`, `IsGameHost()`,
  `make_default_gamename()` and optionally `DisconnectNet()` (`base.h:33-35, 90`) [R].
- **Free from `base`** [R, `base.cpp`]: packet dispatch (`RecvLocal`, 209-238); the joiner's half
  of the handshake and game info delivery (`HandleAccept`, 80-110); turn queues, the wait for every
  connected player's turn, a late joiner's turn numbering (304-447); message queue with self-delivery
  (240-287); leave and drop events (130-154, 483-528); a ping every 5 s (64-78, 240-248).
- **Not in `base`:** the host side. Handing out player ids, `PT_JOIN_ACCEPT`, `PT_CONNECT` to the
  others, relaying by destination, and `PT_DISCONNECT` when a socket dies are all in `tcp_server`
  (`tcp_server.cpp:123-182, 272-290`) [R]. That is about 150 lines of logic to re-create.
- **How `tcp_client` uses it.** `create()` starts a `tcp_server` inside the same object and then
  joins its own server over localhost (`tcp_client.cpp:26-31`); `join()` connects, sends
  `PT_JOIN_REQUEST` with a random cookie and polls up to 2.5 s for the accept (33-124). `send`
  wraps the packet in a frame (221-232); `poll` runs asio handlers (131-146) [R].
- **Wire format** [R]: frame = 4 bytes little-endian, low 16 bits length, high 16 bits flags
  (`frame_queue.cpp:59-72, 90-102`); then `type, src, dest` and type-specific fields
  (`packet.h:28-41, 219-262`). `PLR_MASTER` 0xFE is the host, `PLR_BROADCAST` 0xFF (`packet.h:62-63`).
- **Dependencies** [R]: asio is used only by `tcp_client.*` and `tcp_server.*`. `base`, `packet`,
  `frame_queue`, `cdwrap`, `loopback` have none and are already in the source list of every build
  (`Source/CMakeLists.txt:75-80`); the linker drops them today (the map
  `build-dreamcast-unpacked/devilutionx.map` holds only `loopback` symbols). libsodium is used only
  by `packet.*`.
- **Encryption compiles out cleanly** [R]: every use is under `#ifdef PACKET_ENCRYPTION`
  (`packet.h:12-14, 50-55, 480-486, 504-511`; `packet.cpp:6-57, 219-280, 291-310`). Without it a
  password is ignored and the menu hides the password option (`selgame.cpp:168-170`). A PC peer must
  then use "Create Public Game".
- **What `NONET` does today** [R]: forces loopback (`abstract_net.cpp:23-25`), hides the other menu
  entries (`selconn.cpp:57-65`), removes the provider mutex (`storm/storm_net.cpp:7-13, 31-33`),
  and with unpacked data also removes delta compression (`msg.cpp:23-26, 758-771`). In CMake it
  keeps asio, libzt and libsodium out (`CMake/Dependencies.cmake:234-240, 308-314`) and is what
  allows `-fno-rtti` and `-fno-exceptions` (`CMakeLists.txt:150-151, 249-259`; both flags are on
  every compile line of `build-dreamcast-unpacked/build.ninja`).
- **asio: too heavy, but not measured.** Its source is not in this tree (fetched at configure,
  `3rdParty/asio/CMakeLists.txt:4-8`), so there is no size number. The case is structural: turning
  `NONET` off forces RTTI on for the whole 2.7 MB binary (`CMakeLists.txt:150`), and asio needs a
  reactor port for KOS (the 3DS port carries custom asio code, `tcp_client.h:11-12`). `PLAN.md:89`
  says asio also needs exceptions; upstream builds it with `ASIO_NO_EXCEPTIONS`
  (`3rdParty/asio/CMakeLists.txt:11`), so that part of the note looks wrong.

## 2. Recommended architecture

```
multi.cpp -> storm_net.cpp -> dc_link (derives net::base)   host role: id table, relay, drop
                                  |  frame_queue per link
                              Transport (dc_link_transport.hpp): Start Listen Accept Connect Send Recv Poll Close
                                  |
                        TcpTransport (dc_link_tcp.cpp, KOS sockets)      [SerialTransport: not recommended]
```

- **Build switch.** Keep `NONET ON`. Add one option, say `DC_LINK`, which adds the three new
  sources, and change four guards to `!defined(NONET) || defined(DC_LINK)`: `abstract_net.cpp:23`,
  `storm_net.cpp:7, 31` and every lock below, `selconn.cpp:57`, `msg.cpp:23` (see section 4).
- **Provider slot.** Reuse `SELCONN_TCP` (`storm/storm_net.hpp:16-18`) and rename its label
  (`selconn.cpp:29-33`). The whole existing TCP menu flow then applies unchanged.
- **Host.** `create()`: `Start`, `Listen(6112)`, give itself id 0 and call `Connect(0)` directly;
  no socket to itself. `poll()`: accept; for each link read, deframe, `make_packet`; a join request
  gets the `tcp_server` treatment; anything else is relayed by destination and, if it is for id 0
  or broadcast, passed to `RecvLocal`. `send()`: relay by destination.
- **Joiner.** As `tcp_client::join`, with a bounded connect.
- **Same wire format as upstream.** A Dreamcast can then join a PC host and a PC can join a
  Dreamcast (versions must match: `selgame.cpp:92-97`). This is `PLAN.md` phase 2a for free.
- **Finding the host.** With a router: typed address first (section 3). UDP broadcast discovery
  second: KOS sends to the interface broadcast address (`KOS\kernel\net\net_ipv4.c:139-141`) [R];
  receiving it is [A]. It will not work between two Flycasts (section 5).
- **Direct cable, no router.** `net_init(0)` waits up to 60 s for DHCP
  (`KOS\kernel\net\net_dhcp.c:275-277`) [R]. It skips DHCP if the device already has an address
  (`net_core.c:204`), so "host = 192.168.77.1, joiner = .2" set before `net_init` should give a
  zero-typing direct link [A]. Needs a crossover cable [A].
- **Threading.** No new thread. `base` polls inside `SNetReceiveMessage`, `SNetReceiveTurns` and
  `SNetGetOwnerTurnsWaiting` (`base.cpp:249, 306, 542`). The engine's own thread
  (`nthread.cpp:48-70`, started for any multiplayer game at 181-186, so it already runs in co-op)
  keeps calling them while the game thread loads a level (`diablo.cpp:845-882`). That is why the
  `storm_net` mutex must come back. KOS's network thread does the TCP work.
- **Loopback stays** for single player and same-screen co-op; `MakeNet` picks by provider.
- **Several local heroes per console, later.** `base` assumes one player per connection in:
  `plr_self` as the only source id (`base.h:79`; `base.cpp:266-275`); one local turn queue
  (`base.cpp:370-385`) while a turn is awaited from every connected id (289-302); `HandleAccept`
  taking one id only (82-84). Upstream's server maps one socket to one id
  (`tcp_server.cpp:154-155`). The co-op code is also host-only so far
  (`controls/local_coop.cpp:180`). Workable route: one join request per extra hero on the same
  link, a set of local ids, turns sent for each, source id taken from `MyPlayerId` as loopback does
  (`loopback.cpp:35-44`). It needs our own host (a PC host cannot do it) and `playerStateTable_`
  made protected (`base.h:93`). About 150-250 lines [A].

## 3. Menus

- `selconn.cpp`: show two entries on Dreamcast, "Same console" (loopback) and "System Link".
- `selgame.cpp` already has "Create Public Game" / "Join Game", then difficulty and speed, and ends
  in `SNetCreateGame` (692) or `SNetJoinGame(selgame_Ip, ...)` (655) [R]. Keep it.
- Host: after create, show "Your address: 192.168.1.23" from `Transport::LocalAddress()`.
- Join: the address field is a `UiEdit` (`selgame.cpp:385`), which needs a keyboard; there is no
  pad text entry in this build [R, none found under `platform/dreamcast`]. Replace it on Dreamcast
  with a four-number dial: left/right picks a number, up/down changes it, L/R by ten, A joins.
  Prefill the first three numbers from the console's own address and the whole field from
  `szPreviousHost` (`selgame.cpp:141`), so a second session is one button press.

## 4. Memory, code size, and the KOS TCP fix

- **Code** [R sizes from `sh-elf-size` on `libkallisti.a`, none of it linked today]: TCP 13.4 KB,
  UDP 6.2, DHCP 3.9, ARP/IPv4/IPv6/ICMP/NDP 16, sockets 2.9, Broadband Adapter 6.1, LAN adapter
  4.2: about 55 KB. Plus `base`, `packet`, `frame_queue` and the new provider: 30-50 KB [A].
- **Static data** [R]: the Broadband Adapter driver has 85 KB of `.bss`, paid in every mode.
- **Heap** [A]: per socket one receive and one send buffer; a host with three joiners at 32 KB + 8 KB
  is 120 KB, plus thread stacks and send queues. Budget 0.3-0.4 MB in all. Measure at step 1.
- **The join burst is the real risk.** A joiner is sent the state of every visited level in one
  tick (`msg.cpp:2755-2787`). Uncompressed that is about 6 KB a level [A: 127 items + 200 monsters,
  `msg.cpp:236-241`], so 100-150 KB queued at once on the host late in a game. Turning the
  compression back on (`USE_PKWARE`, `msg.cpp:23`) cuts that and is required anyway to join a PC
  host, which sends compressed deltas. PKWare is not linked today (0 matches in the map) [R].
- **HoMM3's `kos_net_tcp.c`** is stock `net_tcp.c` with four receive-side fixes [R, by diff]:
  accept only in-order bytes (stock appended any in-window segment and corrupted the stream);
  take a whole segment or none; trim a retransmission that overlaps what was already taken; send a
  window update when `recv()` reopens the window. `net.c:67-69` also raises the receive buffer to
  64 KB. **Diablo needs the same file.** The first fix is a real data-corruption bug on any network,
  and a corrupted stream here means a desynced game. Add it the way `kos_fs_iso9660.c` is already
  carried in `platform/dreamcast`.

## 5. Testing without two consoles

- **How HoMM3 does it** [R, `HoMM3-Ultimate\goda\NETPLAY.md:37-56, 187`]: two patched Flycasts with
  `EmulateBBA = yes`, both connecting *out* to a relay on the PC.
- **Diablo's Flycast already has `EmulateBBA = yes`** (`tools\flycast_d\emu.cfg:122`) [R]. A second
  copy needs its own folder, config, log file and process name.
- **Outbound works, inbound does not.** Flycast's adapter is a NAT; it opens listening ports only
  for game ids in a built-in table (`tools-src\flycast\core\network\picoppp.cpp:76-81, 1240-1252,
  1384-1399`) [R]. So: (1) test the joiner first against PC DevilutionX hosting on Wubba; (2) for a
  Dreamcast host, add our disc id and TCP 6112 to that table in our Flycast build, then the second
  Flycast joins the PC's LAN address [A that this path works end to end].
- **Serial link between two Flycasts exists:** `BattleCable` (`core\cfg\option.cpp:186`,
  `core\network\null_modem.h:30, 258`) carries SCIF bytes over UDP [R]. It takes the serial port,
  which is where all our test logs go (`emu.cfg:16, 115`).

## 6. Serial link cable: not worth doing

- **Speed** [R]: `scif_set_parameters(baud, fifo)`; divisor is `50000000 / (32 * baud) - 1`
  (`KOS\kernel\arch\dreamcast\hardware\scif.c:217-219`): 115,200 by default, up to 1,562,500 in
  theory. What the cable carries reliably is [A].
- **Load** [R for the mechanism, A for totals]: each player sends one message every 2-4 ticks,
  5-10 a second at normal speed (`nthread.cpp:109-121`, `multi.cpp:680-692`): a 27-byte header
  (`msg.h:694-708`) plus commands plus monster sync that fills up to 512 bytes
  (`multi.cpp:606-611`, `sync.cpp:233-273`). Town: about 0.2 KB/s per player. A dungeon fight:
  2.5-5 KB/s. Turns add 30 bytes/s. 115,200 baud is 11.5 KB/s each way: enough for one hero per
  console, not for two each, and the join burst alone takes 10 s or more.
- **The real cost is reliability.** KOS turns hardware flow control off (`scif.c:246`) and buffers
  about 1 KB (1,044 bytes of `.bss` in `scif.o`), which is 90 ms at 115,200. A level load is 6-8 s.
  So it needs its own receive thread, checksums, sequence numbers and resend: a small TCP, written
  and debugged by us.
- **Conflicts** [R]: KOS debug output goes to the same port (`PLAN.md:436-437` measured it), so
  logging must be off in link games; under dcload-serial the port cannot be used at all
  (`scif.c:205-207`).
- **Reach** [A, from memory]: the cable was sold mainly in Japan for a handful of games, is
  uncommon now, links exactly two consoles, and each needs its own TV and disc.
- **Verdict:** 600-900 lines and the hardest testing in the project, for a cable almost nobody
  owns. The `Transport` interface leaves the door open; do not walk through it.

## 7. Plan (each step testable alone) and risks

| # | Step | Size |
|---|---|---|
| 1 | `DC_LINK` option; link KOS net + `kos_net_tcp.c`; boot-time test: address by DHCP, one line to a PC listener and back; measure heap | 80 lines |
| 2 | `dc_link` joiner only; storm mutex back on; Dreamcast joins PC DevilutionX (address from a file on the disc) | 250 |
| 3 | Delta compression on; kill a monster together, both see the drop; walk down three levels | 30 + testing |
| 4 | Host role; PC joins a Flycast host (Flycast port table patched) | 250 |
| 5 | Two Flycasts, one hosts; drop and timeout handling (pull the plug) | 100 |
| 6 | Menus: provider entry, address dial, "your address" line | 250 |
| 7 | Direct cable with fixed addresses; then broadcast discovery | 150 |
| 8 | Extra local heroes over the link | 200 |

Risks, most serious first:
1. **Memory.** Network state plus a second hero's graphics plus the join burst, against 1.4 MB
   spare on Hellfire's worst level (`PLAN.md`, STATE item 3).
2. **Frame rate becomes shared.** A turn waits for every player (`base.cpp:289-302`), so the
   slowest console sets the pace; `nthread.cpp:214-244` already skips drawing to catch up.
3. **PC cross-play is fragile:** exact version match, and anything this fork changes in game
   rules or message layout breaks sync with a stock PC build.
4. **KOS non-blocking `connect`/`accept` are unused by HoMM3** (it used blocking calls on a
   thread); the draft's use of them is unverified.
5. **Nothing here has run on a real adapter.**

## Draft code in this folder

`dc_link_transport.hpp` (interface) and `dc_link_tcp.cpp` (KOS sockets backend). Never compiled.
The provider class itself (`dc_link.h/.cpp`) is not drafted.
