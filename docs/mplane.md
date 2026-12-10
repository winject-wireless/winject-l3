# Manager m-plane and configuration

winject-manager is controlled two ways: a **configuration file** read at startup, and the **manager m-plane**, a text console over UDP for changing upstreams and reading stats at runtime. A host that links the library reaches the same m-plane through C++ calls ([Function-call API](#function-call-api)). How the manager, radios and air framing fit together is in [winject.md](winject.md).

## Message exchange

The manager m-plane is request/response and always client-initiated:

```
client -> manager : request  (UDP datagram to winject.console_in)
client <- manager : response (UDP datagram to the request's source address)
```

- The manager **binds** `winject.console_in`. Each reply is sent to the **source address and port** of the request. Clients use an ephemeral UDP socket: send to `console_in`, read the reply on the same socket.
- Optional request prefix `cmd:<u8> ` (0–255). Replies are tagged `OK:<id>` / `NOK:<id>` with the same id. Ids are scoped per sender; a retransmitted tagged request still in flight is ignored. Too many in-flight requests → `NOK EBUSY` (tagged when the request was).
- Untagged requests get untagged replies (one at a time per socket; no correlation).
- One command per datagram, at most 511 bytes. Empty lines and lines starting with `#` are ignored (no reply).
- Every command has a long name and a short alias (`list_upstream` / `lu`).
- Unknown commands reply `NOK ENOSYS`.
- There is no authentication. Bind `console_in` to loopback (or a trusted interface) only.

Bench configs use loopback `console_in` per manager, for example A `127.0.0.1:2400` and B `127.0.0.1:2410`.

### Reply conventions

| Reply | Meaning |
|---|---|
| `OK` / `OK <fields>` | Success |
| `NOK EINVAL` | Missing, unknown, repeated, empty or out-of-range argument |
| `NOK ENOENT` | Unknown upstream id |
| `NOK EEXIST` | `add_upstream` with an id already in use |
| `NOK ENODEV` | Radio command while the radio m-plane is not connected |
| `NOK ENODATA` | `radio_caps_info` while the FCS mode is not known yet |
| `NOK ENOSYS` | Unknown command |
| `NOK ECANCELED` | A forwarded radio command was dropped because the radio connection was reset (for example by `radio_device mplane=`) |
| `NOK ETIMEDOUT` | The radio did not answer a forwarded command in time |
| `NOK EIO` | Local failure (socket open or send) |
| `NOK EBUSY` | Too many requests in flight on the manager |
| `NOK EPROTO` | The radio's protocol version `X.Y` differs from the manager's, or the radio has no `version` command |
| `NOK <radio code>` | A forwarded radio command failed; the radio's code is passed through |

FEC appears as one field. Requests take `fec=NONE|BLOCK` (`RS_BLOCK_ERASURE` is accepted for `BLOCK`) plus `k=` and `n=`. Replies and stats show `fec=none` or `fec=block(<k>,<n>)`, for example `fec=block(10,16)`.

## Commands

### General

| Request | Description | Response |
|---|---|---|
| `help\|?\|h` | List the commands | One usage line per command |
| `ping\|p` | Check that the manager is alive | `pong` |
| `version\|ver` | Manager build and protocol version | `OK version ver=vX.Y.Z proto=X.Y` |

#### Version discovery (frozen)

A client must discover the peer's protocol before using other commands. The
exchange below is **frozen**: it does not change when `X.Y` is bumped. Only
additive `key=value` tokens may be added to the reply; clients ignore unknown
keys. See [versioning.md](versioning.md) for the release rule and compatibility
check.

| Frozen | Exact form |
|---|---|
| Transport | UDP/IPv4; one request per datagram; replies to the request's source address and port |
| Request | `version` (alias `ver`), no arguments, optionally prefixed `cmd:<u8> ` |
| Reply | starts with `OK version` (or `OK:<u8> version` when tagged), then `ver=vX.Y.Z` and `proto=X.Y` among space-separated tokens |
| Correlation | optional `cmd:<u8>` on the request; matching `OK:<u8>` / `NOK:<u8>` on replies |
| Unknown command | `NOK ENOSYS` (or `NOK:<u8> ENOSYS` when tagged); if `version` returns this, treat the peer as pre-`v1.0` |

Procedure for a new connection:

1. Send `version` (tagged or not) as the **first** request.
2. `OK version ...` → compare `proto=` with the client's own `X.Y`. Equal →
   compatible; unequal → do not use other commands (`NOK EPROTO` on radio
   passthrough when versions differ).
3. `NOK ENOSYS` → incompatible (no `version` command).
4. Timeout → retry; never assume compatible without a successful `version`.

### Upstreams

| Request | Description | Response |
|---|---|---|
| `add_upstream\|au id=<u8> txbus=<u8> rxbus=<u8> type=UDP rx=<address:port> tx=<address:port> fec=<NONE\|BLOCK> k=<n> n=<n> fec_timeout=<ms> fec_spread=<ms> quanta=<bytes> [tx_max_age=<ms>] [tx_queue_capacity=<packets>]` | Add an upstream. `type` must be `UDP`. `rx` only = server mode (bind), `tx` only = client mode (send to), both = static | `OK upstream id=<u8> txbus=<u8> rxbus=<u8> type=UDP rx=<address:port> tx=<address:port> fec=none\|block(<k>,<n>) fec_timeout=<n>ms fec_spread=<n>ms quanta=<bytes> tx_max_age=<n>ms tx_queue_capacity=<n>` |
| `list_upstream\|lu [ids=<u8>,...]` | List upstreams, optionally only the given ids | `N=<count>`, then one `upstream id=...` line per upstream (same fields as above) |
| `update_upstream\|uu id=<u8> [fec=<NONE\|BLOCK>] [k=<n>] [n=<n>] [fec_timeout=<ms>] [fec_spread=<ms>] [quanta=<bytes>] [tx_max_age=<ms>]` | Change FEC, scheduling or the TX latency limit of an existing upstream | Same as `add_upstream` |
| `remove_upstream\|ru id=<u8>` | Remove an upstream | `OK` |

`fec_timeout` accepts a number of milliseconds with an optional `ms` suffix (`50` or `50ms`). It closes a partial FEC block that long after its first datagram (at least 1 ms with FEC). `fec_spread` (same format, 0–250 ms, default 0) spreads each block's parity so that its shards span that long from its first datagram; see [upstream-fec.md](upstream-fec.md). `quanta` is the upstream's scheduling share per TX pass, in bytes of SDU plus its 4-byte LC header (config key `scheduler_budget`). An upstream may always send its first SDU of a pass even when it is larger than `quanta`, so a small `quanta` slows an upstream but never blocks it. `tx_max_age` (milliseconds with an optional `ms` suffix, 0–10000, default 0 = off; config key `tx_max_age_ms`) is a latency limit on the upstream's radio TX queue: a datagram or FEC shard that has waited longer than that is dropped instead of sent. Without it a full queue (256 packets by default) can hold hundreds of milliseconds of video when the air cannot keep up (256 × the pacing interval, about 330 ms at CCK 11M). Expired packets are counted apart from capacity drops (`tx_expired_pkt` / `tx_expired_byt` in `lut`, `upstream_<id>_tx_queue_expired`). It changes live, like the FEC settings. `tx_queue_capacity` (1–16384 packets, default 256; config key `tx_queue_capacity`) is the size of that queue: when it is full the oldest packet is dropped (`upstream_<id>_tx_queue_drops`). It is set when the upstream is added and fixed afterwards (`update_upstream` rejects it), as the FEC write stream is sized from it. A small queue and `tx_max_age` both bound the delay: the queue by count, the age limit by time, which does not depend on the modulation.

### Statistics

| Request | Description | Response |
|---|---|---|
| `list_upstream_rx_stat\|lur [ids=<u8>,...]` | RX counters per upstream | `N=<count> T=<epoch µs>`, then per upstream: `upstream_rx_stat id=<u8> rxbyt=<u64> rxpkt=<u64> rx_oversize=<u64> rxgap=<u64> fec=... fec_rec=<u64> fec_lost=<u64> fec_rxbyt=<u64> fec_rxpkt=<u64> fec_rxgap=<u64> rx_push_drop=<u64> fec_given_up=<u64> fec_late=<u64> fec_drops=<u64> fec_spread_ms=<f> fec_jitter_ms=<f> air_rxpkt=<u64> air_rxbyt=<u64>`. `air_rxpkt`/`air_rxbyt`: every slot taken from the air (plain and FEC, before recovery) and its bytes. `rxgap`: slots missing from the LC sequence (air loss, all types). FEC receive: `fec_rec` data shards rebuilt from parity, `fec_lost` blocks that lost data plus bad shards, `fec_rxbyt`/`fec_rxpkt` FEC slots received, `fec_rxgap` app datagrams lost after FEC, `fec_given_up` blocks given up at their deadline, `fec_late` data shards that came behind the release point, `fec_drops` datagrams the receiver dropped for want of room, `fec_spread_ms`/`fec_jitter_ms` the sender's parity spread and the arrival jitter as measured (250 / 0 until two blocks). `rx_push_drop` (queue mode): deliveries that evicted the oldest datagram from the app RX queue; 0 otherwise |
| `list_upstream_tx_stat\|lut [ids=<u8>,...]` | TX counters per upstream, including what is still queued | `N=<count> T=<epoch µs>`, then per upstream: `upstream_tx_stat id=<u8> txbyt=<u64> txpkt=<u64> fec=... fec_txbyt=<u64> fec_txpkt=<u64> tx_pending_byt=<u64> tx_pending_pkt=<u64> tx_expired_byt=<u64> tx_expired_pkt=<u64>` |
| `get_metrics\|gm [keys=<key>,...]` | Snapshot of manager and d-plane counters (§ `get_metrics` keys), optionally filtered by a comma-separated key list | `N=<count> T=<epoch µs>`, then one `key=value` line per metric |

- `rx_oversize`: application datagrams dropped because they exceed 1444 bytes (`k_stream_payload_max`), or 1438 with FEC.
- `rxgap`: air RX sequence gaps (lost slot payloads on this upstream's bus).
- `tx_pending_byt` / `tx_pending_pkt`: bytes and datagrams waiting in the upstream's TX queue, not yet sent to the radio.
- `tx_expired_byt` / `tx_expired_pkt`: bytes and datagrams dropped from that queue for exceeding `tx_max_age` (counted apart from capacity drops). Expiry is lazy: it happens when the queue is next pushed, popped or read, so a stalled radio shows them when something looks.

### Radio

| Request | Description | Response |
|---|---|---|
| `radio_device\|rd id=<u8> [mplane=<ip:port>] [dplane=<ip:port>] [fcs=AUTO\|SIGNAL\|ACTUAL]` | Set or read the radio the manager drives. Only `id=0`. Keys left out keep their value; `id=0` alone reads. Addresses cannot be cleared | `OK radio_device id=0 mplane=<ip:port> dplane=<ip:port> fcs=<mode>` |
| `radio_domain [id=<u8>]` | The radio's air domain (`winject.domain`, hex). Only `id=0`. It cannot be changed on a live radio | `OK radio_domain id=0 domain=<hex>` |

`mplane` and `dplane` are each a `host:port` (the radio m-plane console and the UDP d-plane for inject, registration, and forward). Config always sets `mplane`, and sets `dplane` unless the d-plane runs over in-process queues (`radio.dplane_tx` / `radio.dplane_rx` / `radio.reactor`); a queue d-plane is fixed at startup, so `dplane=` then fails with `EINVAL`. A `radio_device` command may omit either key to keep the current address; neither can be cleared. `fcs` is the trailer mode (`AUTO` learns from the radio when the m-plane is up). The reply is sent once manager state is updated; it does not wait for the radio.

These are forwarded to the radio's m-plane when the console is up and the protocol versions match; otherwise they reply `NOK ENODEV` or `NOK EPROTO`. `radio_caps_info` is the exception (see below).

| Request | Description | Response |
|---|---|---|
| `radio_info\|ri` | Current PHY and last RSSI (radio `radio_tx_info`) | The radio's reply, for example `radio_tx channel=1 tx_power=20 modulation=OFDM_24M cca=false` and `radio_rx rssi=-10` |
| `radio_stats\|rs` | Radio d-plane counters (radio `tx_info` and `rx_info`) | Two lines, for example `tx_info tx_queue_sz=0 in_flight=0 dropped_invalid_frame=0 dropped_tx_queue=0 dropped_wifi=0 ether_pkt=100 air_pkt=100 ts=<µs>` and `rx_info rx_queue_sz=0 dropped_filter_mismatched=0 dropped_rx_queue=0 dropped_no_peer=0 dropped_send_failed=0 ether_pkt=100 air_pkt=100 ts=<µs>` |
| `radio_tx\|rt [channel=<1-14>] [tx_power=<dBm>] [modulation=<name>] [cca=<0\|1>]` | Change one or more PHY fields (radio `radio_tx`); the manager keeps them for its PHY reconcile. The radio checks the ranges; the manager answers `EINVAL` itself for `channel` > 255, `tx_power` outside -128..127 and an unknown modulation, or one the channel does not allow | `OK radio_tx channel=... tx_power=... modulation=... cca=...` |
| `radio_mplane\|rmp <radio command line>` | Transparent radio m-plane: the rest of the line is sent to the radio unchanged, for radio-specific commands the manager does not model (for example the C6's `radio_tx_cal`). The manager does not track what it changes: a PHY field changed this way can be overwritten by the manager's PHY reconcile, so use `radio_tx` for those | The radio's reply, for example `radio_tx_cal group=dsss default=true points=...` |
| `radio_caps_info\|rci` | FCS trailer mode the manager applies to forwarded frames. Asks the radio when its console is up (and updates the manager); otherwise answers from the configured or last-learned mode | `OK radio_caps_info fcs=SIGNAL\|ACTUAL`, or `NOK ENODATA` if the mode is not known yet |
| `reset\|r` | Restart the radio (not idempotent) | `OK` |
| `config slot=<u8>` | Select the radio settings slot the manager saves to (0 = scratch pad until set). No alias | `OK slot=<u8>` |

`tools/radio_stats.py` reads `radio_stats` and `get_metrics` from both managers and combines the radio counters with the manager's `radio_tx_pkt` / `radio_rx_pkt` for the Ethernet legs.

## `get_metrics` keys

Counters are monotonic for the lifetime of the manager process. Diff two snapshots for rates or loss.

| Key | Meaning |
|---|---|
| `radio_tx_pkt`, `radio_tx_byt` | MPDUs / bytes sent to the radio's inject port (host → radio) |
| `radio_rx_pkt`, `radio_rx_byt` | Datagrams / bytes received from the radio's forward path (radio → host), before the trailer check |
| `radio_fcs_mode` | FCS trailer mode in use: `0` unknown, `1` SIGNAL, `2` ACTUAL |
| `radio_fcs_err_pkt` | Forwarded frames whose trailer check failed (dropped) |
| `radio_fcs_unknown_pkt` | Forwarded frames dropped because the FCS mode was not known yet |
| `radio_tx_drops` | Queue d-plane: oldest inject MPDUs evicted from a full inject queue (always 0 for UDP) |
| `radio_proto_ok` | `1` when the connected radio's protocol `X.Y` matches the manager; `0` while unknown or mismatched |
| `radio_version` | Radio `vX.Y.Z` from `version`, or `-` while unknown |
| `tx_send_fail_mpdu`, `tx_send_fail_byt` | MPDUs the manager could not send to the radio (for example over 1472 bytes, or a socket error) |
| `tx_pacing_txtime_us`, `tx_pacing_gap_us`, `tx_pacing_interval_us` | TX pacing in use for a full frame: modelled airtime, inter-frame gap (50 µs DSSS/CCK, 80 µs OFDM and HT; no backoff), and the resulting spacing ((airtime + gap) / 90 %) |
| `rx_drop_domain` | Forwarded frames that are not winject frames of this domain |
| `rx_drop_bus` | Slots whose LC bus matches no upstream `rx_bus` |
| `upstream_<id>_air_rx_gap_loss` | Air RX sequence gaps on upstream `<id>` |
| `upstream_<id>_air_rx_resyncs` | Air RX sequence jumped back more than 64 (peer restart); taken as the new reference, no loss counted |
| `upstream_<id>_fec_rx_drops` | Datagrams the FEC read stream of upstream `<id>` dropped because its rings were full (should stay 0) |
| `upstream_<id>_air_rx_lc_type_unknown` | Slots dropped on upstream `<id>` for an LC type this build does not know (the peer runs a different manager) |
| `upstream_<id>_app_rx_oversize_pkt` | Application datagrams over 1444 bytes (1438 with FEC) dropped on upstream `<id>` |
| `upstream_<id>_app_delivery_attempts` | Decoded/raw datagrams handed to the application transport, including local failures |
| `upstream_<id>_app_delivery_accepted` | Datagrams accepted locally by the socket or output queue; does not prove peer receipt |
| `upstream_<id>_app_delivery_errors` | Local send failures (or unavailable output queue capacity) |
| `upstream_<id>_app_delivery_no_peer` | Datagram deliveries dropped because a UDP server has not learned a peer |
| `upstream_<id>_app_delivery_closed` | Delivery attempts that raced transport close |
| `upstream_<id>_app_delivery_evictions` | Old output-queue entries evicted while accepting new entries |
| `upstream_<id>_tx_queue_drops` | Oldest raw datagrams or encoded shards evicted from the bounded upstream TX queue (`tx_queue_capacity`, default 256) |
| `upstream_<id>_tx_queue_expired`, `upstream_<id>_tx_queue_expired_bytes` | Datagrams or shards (and their bytes) dropped from that queue for waiting longer than `tx_max_age`; not counted in `tx_queue_drops` |
| `upstream_<id>_rx_queue_evictions` | Oldest air payloads evicted from the upstream's radio RX inbox by the demux |
| `upstream_<id>_app_tx_queue_evictions` | Oldest app datagrams evicted from the app TX queue by a UDP receive (queue upstreams: counted by the app) |
| `upstream_<id>_air_rx_fec_unexpected` | FEC shards (LC type fec) received on upstream `<id>` while its FEC is disabled; still decoded. Non-zero means the two ends disagree on `fec.type` |

Example (replies arrive on the same UDP socket you send from):

```text
get_metrics keys=radio_tx_pkt,radio_rx_pkt,radio_proto_ok,radio_version
```

## Function-call API

[`include/winject_l3`](../include/winject_l3) is the m-plane as C++ objects, for a host that runs l3 in-process, such as the rover and ground ESP32-P4 apps. The text console is a client of it. The design and its decisions are in the l3 public API plan (aidocs/public-api.md, outside this repo).

```cpp
#include "WinjectL3.h"            // winject::L3 and the handles
#include "winject_l3/Console.h"   // console::execute / format / Service

int rc = winject::L3::run(cfg, [&](const winject::L3& l3) {
    console.start(l3, cfg.console_in, "my-console-reactor");  // optional
});
```

| Command | Call | Result |
|---|---|---|
| `add_upstream` / `remove_upstream` | `l3.upstreams().add(UpstreamSpec)` / `remove(id)` | `Result<Upstream>` / `Status` |
| `list_upstream` | `upstreams().list()` or `get(id)`, then `Upstream::spec()` | `Result<UpstreamSpec>` |
| `update_upstream` | `Upstream::update(UpstreamPatch)`, or `set_fec` / `set_quanta` / `set_tx_max_age` | `Result<UpstreamSpec>` |
| `list_upstream_rx_stat` / `_tx_stat` | `Upstream::rx_stats()` / `tx_stats()` | `Result<Upstream{Rx,Tx}Stats>` |
| `get_metrics` | `l3.metrics(keys)` | `Result<vector<Metric>>` |
| `radio_device` | `l3.radios().get()`, then `Radio::device()` / `set_device(RadioDevice)` | `Result<RadioDevice>` / `Status` |
| `radio_domain` | `Radio::domain()` | `Result<uint16_t>` |
| `radio_tx` | `Radio::set_phy(RadioPhyPatch)`, or `set_channel` / `set_modulation` / `set_power` / `set_cca` | `Result<RadioInfo>` |
| `radio_info` / `radio_caps_info` / `radio_stats` | `Radio::info()` / `caps()` / `stats()` | `Result<RadioInfo>` / `Result<RadioCaps>` / `Result<RadioStats>` |
| `reset` / `config slot=` | `Radio::reset()` / `set_config_slot(slot)` | `Status` |
| `radio_mplane` | `Radio::mplane(line)` | `Result<std::string>`: the radio's reply body |
| `version` | `winject::L3::version()` | `Version` |
| any line | `console::execute(l3, line)` | the console's reply text |

- l3 has one radio. `RadioManager::create(RadioSpec)` checks it and builds the d-plane off air; `add` connects and programs it. `l3.apply(cfg)` does create, then the upstreams, then add, which is what `run` does with its `Config`.
- `Status::error` is empty on success, else the console's `NOK` code (`EINVAL`, `ENOENT`, `ENODEV`, ... or a radio code). The API adds `ESRCH` (l3 not running), `ETIMEDOUT` (no answer within the call's timeout, default 5 s: the outcome is unknown, so read the state back before retrying a change), `ECANCELED` (l3 stopped first) and `EDEADLK` (a blocking call from inside `UpstreamSpec::on_queue`).
- Any thread may call l3. `run`'s calling thread is l3's callback thread: it runs `apply`, then `started`, then every `Done` and every `L3::post`. Blocking calls, radio ones included, also work from there. l3's own thread runs no user code except `on_queue`.
- Radio calls also have a callback form (`Radio::info(Done<RadioInfo>)`), called exactly once.
- `RadioInfo::text` and `RadioCaps::text` are the radio's reply as sent; the console relays them. `radio_stats` is rebuilt from `RadioStats` by `console::format`, which prints the same lines the radio firmwares do.
- `console::Service` runs the UDP console on a reactor the host creates, registers in `console::ReactorRegistry` (vstreamer's registry type) and runs. It never waits on l3, so that reactor can be shared.
- `run(cfg, started, thread_setup)`: `thread_setup` runs before each thread `run` starts (`L3::Thread::upstream`, `L3::Thread::l3`), so an ESP-IDF host can set `esp_pthread_set_cfg` per thread.

## Configuration file

Run the Linux manager with `winject-manager <config file>`. The file holds `key = value` lines; `#` starts a comment. Examples are in `configuration/` (`host_x86/`, `host_arm/`, and the bench pairs in `winject-tests/esp32/` and `winject-tests/realtek/`). That process parses the file in its `main`, calls `winject::L3::run(const Config&, started)` and starts the UDP console from `started`. An ESP-IDF host fills the same `Config` in code (`idf/example/main/main.cpp`) and does not pass argv.

### Format overview

Keys fall into three namespaces:

| Namespace | Purpose |
|---|---|
| `radio.*` | Radio the manager drives: `mplane` and `dplane` (`host:port`), PHY (`channel`, `modulation`, `power`), optional `cca` and `fcs` |
| `winject.*` | Shared air domain and manager behaviour: required `domain`, optional `console_in` and `stats_sec` |
| `upstream.size` + `upstream-N.*` | Application bridges: `mode`, `rx` / `tx`, `tx_bus` / `rx_bus`, scheduling, optional FEC; queue mode also needs `reactor` |

`radio.mplane` and `radio.dplane` are independent: hosts and ports may differ (for example Realtek on `127.0.0.1` with console `2201` and d-plane `9000`). On every upstream, `rx` and `tx` use the same names for UDP `host:port` endpoints or, in `QUEUE_FORWARDING`, queue registry names.

Minimal static UDP upstream:

```ini
radio.mplane = 192.168.253.11:22
radio.dplane = 192.168.253.11:9000
radio.channel = 1
radio.modulation = OFDM_24M
radio.power = 20
winject.domain = 1234

upstream.size = 1
upstream-0.mode = UDP_STATIC_FORWARDING
upstream-0.tx_bus = b2
upstream-0.rx_bus = a1
upstream-0.scheduler_budget = 4096
upstream-0.rx = 0.0.0.0:22081
upstream-0.tx = 127.0.0.1:21082
```

Bench layout and scenarios: [configuration/scenario.md](../configuration/scenario.md).

### Radio (`radio.*`)

| Key | Default | Meaning |
|---|---|---|
| `radio.mplane` | required | Radio m-plane `host:port` (ESP32 `:22`, Realtek `:2201`) |
| `radio.dplane` | required unless queue d-plane | Radio d-plane `host:port` (ESP32 `:9000`, Realtek `:9000` / `:9003`) |
| `radio.dplane_tx` | | Queue d-plane: registry name of the inject queue (manager → radio). With `radio.dplane_rx` and `radio.reactor`, replaces `radio.dplane` (exclusive with it) |
| `radio.dplane_rx` | | Queue d-plane: registry name of the forward queue (radio → manager); must differ from `radio.dplane_tx` |
| `radio.reactor` | | Queue d-plane: the host's running `cv_reactor` (registry name), which wakes both ends |
| `radio.channel` | `1` | 1–14; channel 14 allows only DSSS/CCK modulations |
| `radio.modulation` | `DSS_1M_L` | PHY rate name, for example `OFDM_24M` |
| `radio.power` | `20` | TX power, dBm at the antenna connector (-30..30); the radio applies the nearest level it can and reports it as `tx_power_applied` |
| `radio.cca` | | `0` or `1`: radio CCA, programmed with the PHY. Omitted = the radio keeps its current setting |
| `radio.fcs` | `auto` | Initial `radio_device fcs` (`auto`, `signal`, `actual`) |

### Link and manager (`winject.*`)

| Key | Default | Meaning |
|---|---|---|
| `winject.domain` | required | 16-bit hex domain, non-zero; carried in Address 3 (see [winject.md](winject.md)) |
| `winject.stats_sec` | `0` | Log stream stats every N seconds; `0` = off. Overridden by the `WINJECT_STATS_SEC` environment variable |
| `winject.console_in` | | `address:port` the manager binds for commands (replies go to the sender). Unset = the manager m-plane is off |

TX pacing is not configurable: it follows `radio.modulation` at 90 % of its airtime (see [winject.md](winject.md)).

### Upstreams (`upstream.*`, `upstream-N.*`)

`upstream.size = <count>`, then for each `N` from 0:

| Key | Meaning |
|---|---|
| `upstream-N.mode` | `UDP_SERVER_FORWARDING`, `UDP_CLIENT_FORWARDING`, `UDP_STATIC_FORWARDING`, or `QUEUE_FORWARDING`. UDP modes must match the addresses given. `UDP_GENERIC_FORWARDING` is rejected |
| `upstream-N.rx` | UDP: `address:port` to receive application datagrams on (server mode replies to the last sender; static mode forwards only datagrams whose source is exactly the `tx` address and port, so the peer must send from its `tx` port and `tx` must be its unicast address, and drops the rest). Queue: registry name consumed (application datagrams toward the air; the sender's `queue_transport_tx`). `bind_address` and `queue_in` are rejected |
| `upstream-N.tx` | UDP: `address:port` to send received air datagrams to. Queue: registry name produced (air datagrams toward the application; the sender's `queue_transport_rx`). Must differ from `rx`, and neither name may be reused. `connect_address` and `queue_out` are rejected |
| `upstream-N.reactor` | Queue mode: name of the host's running `cv_reactor`. Several upstreams may share one reactor. UDP modes reject this key |
| `upstream-N.tx_bus` | Bus stamped on this upstream's air traffic: 1–2 hex digits, non-zero (for example `b2`). `bus_tx` and `upstream_tx-N.bus` are rejected |
| `upstream-N.rx_bus` | Bus whose air traffic is delivered to this upstream. At least one of `tx_bus` / `rx_bus` is required. `bus_rx` and `upstream_rx-N.bus` are rejected |
| `upstream-N.scheduler_budget` | Scheduling share per TX pass, bytes (default 256; console `quanta`) |
| `upstream-N.tx_queue_capacity` | Capacity of the upstream's radio TX queue in packets (1–16384, default 256; fixed once added; console `tx_queue_capacity`) |
| `upstream-N.tx_max_age_ms` | Latency limit on the upstream's radio TX queue: older datagrams and shards are dropped unsent (0–10000, default 0 = off; console `tx_max_age`) |
| `upstream-N.fec.type` | `NONE` or `RS_BLOCK_ERASURE` |
| `upstream-N.fec.k`, `upstream-N.fec.n` | Data and total shards per block (`1 ≤ k < n ≤ 31`; 5-bit fields in the shard header) |
| `upstream-N.fec.timeout_ms` | Close a partial block this long after its first datagram (default 20; at least 1 with FEC) |
| `upstream-N.fec.spread_ms` | Parity spread: a block's shards span this long from its first datagram (0–250, default 0: parity right behind the block's data) |

Server mode has `rx` only, client mode `tx` only, static mode both. `QUEUE_FORWARDING` has `rx`, `tx`, and `reactor`: `rx` and `tx` are queue names. The host registers both queues (nonzero capacity, distinct objects) on `bfc::cv_reactor_circular_lossy_queue_registry<bfc::shared_sized_buffer>` and the reactor on `bfc::cv_reactor_registry` before the manager opens the upstream. The manager does not create or stop them. Each queue has one consumer. With none of `rx`, `tx`, and `reactor`, the queues are L3-owned: the manager creates them (`rx_queue_capacity` each) and hands the host an `UpstreamQueue` through `Config::on_upstream_queue`, which the host sets before `Config::load` (validation fails without it). In-process apps such as `app_bwtest` (`idf/app_bwtest`) use this. `add_upstream` remains a UDP upstream. A flow between two managers pairs one side's `tx_bus` with the other side's `rx_bus` (see [winject.md](winject.md) § Domains and buses).

### Legacy and removed keys

Loading a file with any of these keys fails with an error that names the replacement or states the key is removed.

| Old key | Replacement |
|---|---|
| `winject.channel`, `winject.modulation`, `winject.power`, `winject.cca`, `winject.radio_fcs` | `radio.channel`, `radio.modulation`, `radio.power`, `radio.cca`, `radio.fcs` |
| `winject.console`, `radio.console` | `radio.mplane` (`host:port`) |
| `winject.device`, `radio.dplane_port`, `winject.dplane_port`, `radio.inject_port`, `winject.inject_port`, `winject.forward_port`, `winject.forward_base` | `radio.dplane` (`host:port`) |
| `manager.console_in` | `winject.console_in` |
| `upstream-N.bind_address`, `upstream-N.connect_address` | `upstream-N.rx`, `upstream-N.tx` |
| `upstream-N.queue_in`, `upstream-N.queue_out` | `upstream-N.rx`, `upstream-N.tx` |
| `upstream-N.bus_tx`, `upstream-N.bus_rx`, `upstream_tx-N.bus`, `upstream_rx-N.bus` | `upstream-N.tx_bus`, `upstream-N.rx_bus` |
| `upstream-N.mode = UDP_GENERIC_FORWARDING` | `UDP_STATIC_FORWARDING` |

Removed with no replacement: `radio.device`, `radio.skip_console`, `winject.skip_console`, and the old TX pacing keys (`winject.max_rate_kbps`, `winject.tx_gap_us`, `winject.max_data_per_tick`, `winject.tx_burst_size`, `winject.tx_burst_interval_us`, `winject.local_ip`). The radio m-plane is always required.

## Related docs

- Architecture, data paths and on-air framing: [winject.md](winject.md)
- Code style and tests: [contributing.md](contributing.md)

Upstream FEC updates reconstruct the upstream instance. Pending RX/TX/FEC data
is discarded, learned UDP peers and per-instance counters reset, and fresh
reactor callbacks are registered. Invalid updates leave the active instance
intact. A scheduling-budget-only update preserves the instance.
