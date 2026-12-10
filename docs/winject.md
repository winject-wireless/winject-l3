# Winject architecture

Winject carries UDP application traffic between hosts over raw 802.11 frames, without association, ACKs or an access point. Each host runs **winject-manager**, which talks to one winject **radio** over Ethernet. The manager packs application datagrams into 802.11 MPDUs and hands them to the radio, which transmits them as-is. A peer radio receives them in promiscuous mode and forwards them to its manager, which unpacks and delivers them to local UDP applications.

This document covers the system architecture, the manager's internal structure, and the on-air framing.

## System overview

```
  host A                                                          host B
+-------------------------------+                    +-------------------------------+
| UDP apps (video, iperf, ...)  |                    | UDP apps                      |
|        ^   |                  |                    |        ^   |                  |
|        |   v  upstreams       |                    |        |   v  upstreams       |
| winject-manager               |                    | winject-manager               |
|   radio.mplane -----------+  |                    |  +-------- radio.mplane       |
|   radio.dplane -----------+  |                    |  +- radio.dplane             |
+----------------------------|--+                    +--|----------------------------+
                Ethernet     |                          |     Ethernet
+----------------------------v--+                    +--v----------------------------+
| radio A (ESP32)               |   802.11 MPDUs     | radio B (ESP32)               |
|   inject -> raw TX            | ~~~~~~~~~~~~~~~~~> |   promiscuous RX -> forward   |
|   forward <- promiscuous RX   | <~~~~~~~~~~~~~~~~~ |   inject -> raw TX            |
+-------------------------------+   same channel     +-------------------------------+
```

The two sides are symmetric. Any number of manager/radio pairs can share a channel; a **domain** (Address 3) separates groups, and **buses** separate traffic flows within a group.

### Planes

| Plane | Endpoint | Purpose |
|---|---|---|
| Radio m-plane | `radio.mplane` (`host:port`, ESP32 `:22`, Realtek `:2201`) | Text commands from the manager to the radio: PHY (`radio_tx`), domain filter (`rx_filter_addr3`), capabilities (`radio_caps_info`), counters (`tx_info`, `rx_info`), `save` / `load`, `reset`. Specified in the radio firmware repos |
| Radio d-plane | `radio.dplane` (`host:port`, typical `:9000`) | One UDP endpoint for inject (24–1472 byte MPDUs), peer registration (1–23 bytes), and forward (MPDU + 4-byte trailer to the registered peer). See the radio repos for the length rules |
| Manager m-plane | `winject.console_in` | Text commands from operators and tools to the manager: upstreams, metrics, radio passthrough. Specified in [mplane.md](mplane.md) |

## Manager

### Components

| Component | Source | Role |
|---|---|---|
| `L3Impl` | [`L3Impl.*`](../src/l3/L3Impl.cpp) | The l3 applet behind the public API ([`include/winject_l3`](../include/winject_l3)): owns everything below; startup, radio programming sequence, metrics. Handle calls run on its reactor thread |
| `Config` | [`Config.*`](../src/l3/Config.cpp) | Parses the `winject.*`, `radio.*`, and `upstream-N.*` keys |
| `IOReactor` | [`IOReactor.h`](../src/core/utils/IOReactor.h) | epoll reactor (`bfc::epoll_reactor`); runs all socket I/O and timers on one thread. Teardown and `wake_up` ordering: [reactor-teardown.md](reactor-teardown.md) |
| `RadioMplaneClient` | [`RadioMplaneClient.*`](../src/core/mplane/RadioMplaneClient.cpp) | Radio m-plane client: correlated requests (`cmd:<u8>`), timeouts, `apply_radio`; queries return parsed structs plus the raw reply |
| `ConsoleService` | [`ConsoleService.*`](../src/l3/console/ConsoleService.cpp) | Manager m-plane server (`console_in`; replies to sender), behind `winject::l3::console::Service` |
| `RadioSupervisor` | [`RadioSupervisor.*`](../src/core/radio/RadioSupervisor.cpp) | Keeps the radio in the configured state: PHY reconcile, filter reconcile, heartbeat, forward re-registration, TX pacing per modulation |
| `WifiUdp` | [`WifiUdp.*`](../src/core/radio/WifiUdp.cpp) | d-plane socket to `radio_device.dplane`: MPDUs and 1-byte registration; checks the forward trailer per FCS mode |
| `WifiQueue` | [`WifiQueue.*`](../src/core/radio/WifiQueue.cpp) | Same d-plane bytes through registered lossy queues (`radio.dplane_tx` / `radio.dplane_rx` + `radio.reactor`); peer is typically winject_proxy on the same host. m-plane stays UDP. RX runs on that CV reactor's thread. Both transports implement [`RadioDplane`](../src/core/radio/RadioDplane.h); `L3Impl` picks one from the radio spec |
| `TxMux` | [`TxMux.*`](../src/core/radio/TxMux.cpp) | TX scheduler: picks upstreams, builds MPDUs, paces them at 90 % of the modulation's airtime |
| `RxDemux` | [`RxDemux.*`](../src/core/radio/RxDemux.cpp) | RX: validates domain, splits slots, routes each slot by its LC bus to upstreams |
| `RadioUpstreamTable` | [`RadioUpstreamTable.*`](../src/core/radio/RadioUpstreamTable.cpp) | Shared bus routing, RX/TX queue handles and weak statistics references, guarded by one mutex |
| `UpstreamLink` / `UDPUpstream` / `QueueUpstream` | [`UpstreamLink.*`](../src/core/endpoint/UpstreamLink.cpp) | Shared FEC and radio RX queue; separate UDP and queue application transports. Constructor/destructor lifecycle. See [upstream-endpoint.md](upstream-endpoint.md) |
| `UpstreamStats` | [`UpstreamStats.*`](../src/core/endpoint/UpstreamStats.cpp) | Stamps and checks the LC header (bus, type, sequence); duplicate drop and gap counting |
| `DatagramAir` | [`DatagramAir.*`](../src/core/endpoint/DatagramAir.cpp) | Runs the upstream's [winject-fec](https://github.com/winject-wireless/winject-fec) write and read streams: plain or k-of-n Reed–Solomon FEC (ISA-L) |
| `Mpdu` / `Frame` / `LCHeader` | [`frames/`](../src/core/frames/Mpdu.cpp) | On-air framing (see § Framing) |
| `MetricsRegistry` | [`MetricsRegistry.*`](../src/core/utils/MetricsRegistry.cpp) | Counters exported by `get_metrics` |

### Threads

| Thread | Runs |
|---|---|
| Callback thread (`winject::L3::run`'s caller) | `apply`, `started`, every `Done` and `L3::post`: all user code. Never l3's own work |
| l3 reactor (`std::thread` from `run`) | The work of each API call, UDP socket input, Wi-Fi RX depayload/routing, TX scheduling (UDP radio), radio m-plane, management and statistics. Upstream socket callbacks only enqueue application datagrams. Runs no user code except `UpstreamSpec::on_queue` |
| Supplied upstream CV reactor | Application input, radio RX queue processing, TX/RX FEC timers, and application delivery. l3 runs a shared CV reactor for UDP (a `std::thread` from `run`); queue upstreams use the host's configured reactor. A queue radio's TX scheduling runs on `radio.reactor` |
| Console reactor (host) | `winject::l3::console::Service`: the UDP console socket only; it never waits on l3 |

Upstream instances create no threads. Their radio RX queues are bound to the
supplied reactor. TX queues are supplied at construction and bound to wake the
scheduler automatically on push. TxMux consumes those queues directly and has
no periodic polling fallback. See [reactive-tx.md](reactive-tx.md).

Cross-thread socket and registration changes on the main reactor should use
`IOReactor::wake_up` so work runs after the current I/O handler batch; see
[reactor-teardown.md](reactor-teardown.md).

### Data path: TX

1. An application sends a UDP datagram to `UDPUpstream`; its IO callback enqueues it for the supplied CV reactor (queue upstreams push directly into the host CV reactor). Datagrams over 1444 bytes (1438 with FEC) are dropped and counted (`app_rx_oversize_pkt`).
2. With FEC enabled, the datagram goes into the encoder, which emits k systematic and n−k parity shards; otherwise it is queued as-is.
3. The TxMux reactor callback picks a primary registered TX queue that has data, then fills the remaining room in the MPDU from other upstreams, up to 5 slots and 1448 body bytes.
4. Each slot payload is prefixed with the LC header (upstream `tx_bus`, LC type, per-bus sequence).
5. The MPDU header gets the domain in Address 3, the slot lengths in Address 1–2, and a 12-bit MPDU sequence.
6. `WifiUdp::send` sends it as one UDP datagram to `radio.dplane`. Pacing decides when the next MPDU may go.
7. The radio transmits it unchanged.

### Data path: RX

1. The radio forwards the frame plus trailer to the registered host port. `WifiUdp::on_forward` (reactor) checks the trailer for the radio's FCS mode, and drops and counts failures (`radio_fcs_err_pkt`). It strips the trailer.
2. `RxDemux::on_mpdu` validates the frame (DATA, `CA:FE:BA:BE` prefix, slot sizes fill the body), and drops other domains (`rx_drop_domain`).
3. For each slot, the LC bus selects every upstream with that `rx_bus`. An unknown bus is counted (`rx_drop_bus`), and bus 0 is ignored.
4. Demux pushes the intact LC-framed SDU into the registered upstream RX queue. Its CV callback uses `UpstreamStats` to check the LC sequence: it drops duplicates and counts gaps (`air_rx_gap_loss`).
5. If the LC type is fec, the upstream's FEC read stream takes the body; a plain body is the datagram. It sends the resulting datagrams to the application: the configured destination (client mode) or the last sender (server mode).

### Control path

At startup the manager connects to the radio m-plane (`radio_device.mplane`, from config or `radio_device mplane=`) and:

1. queries `radio_caps_info` to learn the FCS trailer mode (`NOK ENOSYS` from older firmware means `ACTUAL`);
2. programs `radio_tx` (channel, power, modulation, and CCA when `radio.cca` is set) and `rx_filter_addr3` (domain);
3. stores it with `save <slot>`.

While the m-plane is up, `RadioSupervisor` runs these on reactor timers: it re-reads the PHY and filter every 5 s and corrects them, pings the radio 250 ms after each pong (no pong within 500 ms drops the m-plane, which is retried every second), and re-registers on `radio.dplane` every second so the radio keeps forwarding to this manager. The first registration happens at startup.

The manager m-plane also forwards radio commands for operators and bench tools (`radio_info`, `radio_tx`, `radio_stats`, `reset`, `radio_caps_info`); see [mplane.md](mplane.md). The bench scripts and tools reach the radios only through these.

## Radio (ESP32)

The radio firmware is deliberately simple. It knows nothing about slots, buses or FEC, only MPDUs and the domain filter.

| Stage | Behavior |
|---|---|
| Inject | The Ethernet RX callback takes IPv4/UDP frames to its own MAC/IP on port 9000 directly off the EMAC ring, bypassing lwIP. IP fragments are not reassembled: they fall through to lwIP, which answers with ICMP port unreachable. That's why the manager caps an MPDU at 1472 bytes |
| TX queue | Frames go into a bounded inject queue (`tx_queue_sz`), drained by one task into `esp_wifi_80211_tx` with at most 4 in flight. The task pauses after every 8 frames. Measured sustained rate at OFDM 24M: ~1,450–1,550 frames/s; above that the queue overflows (`dropped_tx_queue`) |
| RX | Promiscuous mode; frames whose Address 3 matches `rx_filter_addr3` are queued (`rx_queue_sz`), others are counted as `dropped_filter_mismatched` |
| Forward | A drain task sends each queued frame + trailer to the registered peer on the d-plane port. The ESP32 hardware does not deliver the received FCS, so it reports `fcs=SIGNAL`: trailer `00000000` = hardware CRC passed, `FFFFFFFF` = failed |
| Counters | `tx_info` / `rx_info` report monotonic counters for every stage (`ether_pkt`, `air_pkt`, `dropped_*`), so a host can attribute each lost frame to a stage |

The radio m-plane, d-plane and counters are specified in the winject-radio-esp32 repository.

## Domains and buses

- **Domain** (`winject.domain`, 16-bit hex, non-zero): carried in Address 3 as `CA:FE:BA:BE:<hi>:<lo>`. The radio filters on it in its RX callback, so frames of other domains never reach the manager. Use one domain per group of cooperating managers on a channel.
- **Bus** (`upstream-N.tx_bus` / `rx_bus`, 1–2 hex digits, non-zero, for example `b2`): carried in each slot's LC header. On TX, an upstream stamps its `tx_bus`. On RX, a slot is delivered to **every** upstream whose `rx_bus` matches. Bus 0 is not valid.
- **Pairing:** a flow from host A to host B needs A's upstream `tx_bus` equal to B's upstream `rx_bus`. A bidirectional pair uses two buses, for example A `tx_bus=b2 rx_bus=a1` and B `tx_bus=a1 rx_bus=b2`. The bench configs in `configuration/winject-tests/<scenario>/` use pairs `b2`/`a1` and `c3`/`d4`.
- Slot position in the MPDU has no meaning; only the LC bus routes a slot.

## Framing

### Layering (TX)

```
UDP or queue application datagram           (user SDU, ≤ 1444 bytes; ≤ 1438 with FEC)
        |
        v  copied once behind 7 bytes of room: [LC room 4][fec slot 3][datagram]
        v  winject-fec write stream          (plain, or data shard now + parity later)
LC body (plain datagram or FEC shard)
        |
        v  LC header written into the room: [bus u8 | lc_type u8 | sn u16 BE]
slot payload                                (per upstream)
        |
        v  Mpdu: up to 5 slots in one 802.11 DATA frame body
802.11 MPDU                                 (≤ 1472 bytes on inject)
        |
        v  UDP to radio.dplane
radio (raw 802.11 TX)
```

RX reverses the chain: demux slots → route by LC bus → check LC sn and type → FEC read stream (plain at once; FEC data in sequence) → deliver a UDP datagram or push one queue entry (a view of the radio buffer, no copy).

`QUEUE_FORWARDING` (`upstream-N.mode`) carries the same SDU as UDP, through a pair of host-owned lossy queues instead of a socket. `rx` is what the application sends (a stream sender's `queue_transport_tx`); `tx` is what the application receives (its `queue_transport_rx`). The host runs the named `cv_reactor`. See [mplane.md](mplane.md).

### 802.11 header

Winject uses a plain **non-QoS DATA** frame:

| Field | Role |
|---|---|
| Frame control | Type `DATA`, flags `0` (no To/From DS, no fragmentation, no retry) |
| Duration | `0` |
| Address 1–2 | **Packed slot lengths** (see § Slots). The first packed bit is always `1`, which is the group (multicast) bit of Address 1, so radios never expect an ACK |
| Address 3 | **Domain**: `CA:FE:BA:BE:<domain BE>` |
| Sequence control | 12-bit MPDU sequence (`next_tx_sequence()`), fragment `0` |
| Frame body | Non-empty slot payloads, back to back |
| FCS | Added by the transmitting radio's hardware. On RX the manager sees the 4-byte forward trailer, interpreted per `fcs=` mode by `WifiUdp`; MPDU buffers exclude it (`set_enable_fcs(false)`) |

Limits ([`RadioDefs.h`](../src/core/radio/RadioDefs.h), [`NetUtil.h`](../src/core/utils/NetUtil.h)):

| Limit | Value | Symbol |
|---|---|---|
| MPDU on inject (host → radio) | **1472** bytes: one IPv4/UDP datagram on a 1500-byte MTU | `WIFI_RADIO_INJECT_MAX` |
| MPDU on forward (radio → host) | **1500** bytes | `WIFI_RADIO_RX_MAX` |
| 802.11 header | **24** bytes | `WIFI_HDR_LEN` |
| TX frame body (all slots) | **1448** bytes | `WIFI_PAYLOAD_MAX`, `k_wifi_payload_max` |
| RX frame body | **1476** bytes | `WIFI_RX_PAYLOAD_MAX` |
| User datagram per slot | **1444** bytes (1448 − 4 LC header) | `k_stream_payload_max` |

On RX, [`Mpdu::rescan`](../src/core/frames/Mpdu.cpp) accepts only DATA frames with zero flags whose declared slot sizes exactly fill the body.

### Slots

The frame body holds up to **5** (`WIFI_PDU_SLOTS`) slot payloads. Their lengths are bit-packed into Address 1 and Address 2 (12 bytes): 1 marker bit (always `1`), then 5 × 11 bits, least-significant bit first. Each length is 0–2047; `0` means the slot is empty. Non-empty slots are stored in order with no per-slot header beyond the LC header.

On TX the mux puts the primary upstream first, then other upstreams with data, within each upstream's scheduling share and the remaining body room, until it reaches five slots or runs out of space.

### LC header

Every slot payload starts with a 1-byte **route header** (bus) for demux, then a 3-byte **upstream air header** (LC type + sn). [`RouteHeader` / `UpstreamAirHeader`](../src/core/frames/LCHeader.h) compose the 4-byte prefix ([`LCHeader`](../src/core/frames/LCHeader.h) is the full prefix on the wire):

```
 0               1               2               3
 0 1 2 3 4 5 6 7 0 1 2 3 4 5 6 7 0 1 2 3 4 5 6 7 0 1 2 3 4 5 6 7
+---------------+---------------+-------------------------------+------------------+
|    bus u8     |  lc_type u8   |          sn (BE u16)          | body             |
+---------------+---------------+-------------------------------+------------------+
```

- **bus**: the sending upstream's `tx_bus`; selects receiving upstreams by `rx_bus`.
- **lc_type**: `0` plain (the body is the datagram), `1` fec (the body is a [winject-fec](https://github.com/winject-wireless/winject-fec) shard). The type is the only thing that sends a body to the FEC read stream; the receiver never looks inside the body to decide. Other values are dropped and counted (`air_rx_lc_type_unknown`); their sn still counts as on the air. No version field: both ends run matching managers.
- **sn**: per-upstream TX sequence, 16 bits, over every slot the upstream sends on its bus, parity included; incremented as the upstream stamps each slot ([`stamp_slot_prefix`](../src/core/endpoint/UpstreamStats.cpp)) and wrapping at 65536. TxMux moves pre-framed slots without interpreting type or sn.
- RX ([`accept_air_payload`](../src/core/endpoint/UpstreamStats.cpp)) drops a slot with the same sn as the last accepted one (duplicate), counts gaps with 16-bit wrap-aware comparison (forward jumps below 32768; `air_rx_gap_loss`), takes a jump back past 64 as a peer restart (`air_rx_resyncs`), and passes the body on with its type.

Two sequence numbers exist: the 12-bit **MPDU sequence** in the 802.11 header (per radio, per frame) and the 16-bit **LC sn** (per bus, per slot). Loss accounting uses the LC sn.

### FEC (optional)

Configured per upstream: `upstream-N.fec.type = RS_BLOCK_ERASURE` with `fec.k`, `fec.n`, `fec.timeout_ms` (default 20, at least 1) and `fec.spread_ms` (default 0, up to 250), or at runtime with `add_upstream` / `update_upstream fec=BLOCK k= n= fec_timeout= fec_spread=` ([mplane.md](mplane.md)). Blocks have **k** data shards and **n − k** parity shards (`1 ≤ k < n ≤ 31`); any k received shards recover the block (Reed–Solomon erasure, ISA-L). The streams come from [winject-fec](https://github.com/winject-wireless/winject-fec), pinned in [`cmake/WinjectFecFetch.cmake`](../cmake/WinjectFecFetch.cmake).

- **TX ([`fec_write_stream`](https://github.com/winject-wireless/winject-fec/blob/main/include/winject_fec/write_stream.hpp)):** each datagram goes out at once as a data shard. A block closes after k datagrams, or `fec.timeout_ms` after its first; its full n − k parity then goes out at its place in the spread: parity row j of a block of c shards at `max(close + j·spread/c, first + (k + j)·spread/c)`, so a block's shards span `fec.spread_ms` from its first datagram. With spread 0 parity follows the block's last data shard. All slots share one bounded radio TX queue (`tx_queue_capacity`, default 256 packets); overflow drops the oldest queued packet and increments `upstream_<id>_tx_queue_drops`.
- **RX ([`fec_read_stream`](https://github.com/winject-wireless/winject-fec/blob/main/include/winject_fec/read_stream.hpp)):** plain bodies go to the app at once. FEC data goes out in sequence: at once when nothing is missing before it; behind a hole when the hole is rebuilt from its block's parity or given up at a deadline learnt from the sender's measured spread and jitter (250 ms after the close until two blocks have been measured). The read stream reads k/n from parity headers, so peers can use different k/n, and it takes fec bodies even on an upstream with FEC disabled; those are counted in `upstream_<id>_air_rx_fec_unexpected` because the two ends disagree on `fec.type`.

Shard headers ([winject-fec wire](https://github.com/winject-wireless/winject-fec/blob/main/include/winject_fec/wire.hpp), bits MSB first):

```
data shard (3 B):    u8  1 | spare 7 (0)          u16 BE sequence number (data shards only)   data
parity shard (4 B):  u16 BE 0 | n 5 | k 5 | k_i 5  u16 BE first data sequence of the block    parity
```

| Field | Meaning |
|---|---|
| data sequence | One counter over data shards; starts at a random value so a restarted peer does not reuse recent ids, and runs on across a live FEC change |
| `n`, `k`, `k_i` | The block's parity count, data count and this parity's row; the block covers data `[seq, seq + k)` |

Parity is computed over rows of `[u16 BE length | data | zero pad]`, so a rebuilt row carries its own length; the length is never sent with a data shard. The largest datagram an FEC upstream carries is `k_stream_payload_max − 4 − 2` = **1438** bytes. On a link with bursty loss, a parity spread recovers far more blocks; see [fec-spreading.md](fec-spreading.md).

### Byte layout of one slot

```
plain:        [ bus 1 B ][ type=0 1 B ][ sn 2 B ][ datagram ... ]
fec data:     [ bus 1 B ][ type=1 1 B ][ sn 2 B ][ 0x80 1 B ][ data seq 2 B ][ datagram ... ]
fec parity:   [ bus 1 B ][ type=1 1 B ][ sn 2 B ][ n|k|k_i 2 B ][ block seq 2 B ][ parity ... ]
```

An MPDU is the 24-byte 802.11 header followed by up to five such slots.

## Related docs

- Manager configuration, console and metrics: [mplane.md](mplane.md)
- Code style and tests: [contributing.md](contributing.md)
