# Upstream endpoints

`UpstreamLink` owns radio RX buffering, FEC state, timer registrations and common
metrics. `UDPUpstream` and `QueueUpstream` implement application delivery.
Instances have immutable transport/FEC configuration and no worker thread.
Air framing is unchanged.

## Construction and ownership

Construct with `std::make_shared<UDPUpstream>(cv, io, config, radio_tx_queue)` or
`std::make_shared<QueueUpstream>(cv, config, radio_tx_queue, app_tx_queue,
app_rx_queue)`,
then call `bind_callbacks()` before publishing the instance. `UpstreamLink` inherits
`enable_shared_from_this`; binding requires shared ownership so callbacks can
retain weak references. Repeated binding is harmless.

There are no public open, close, stop-input or drain methods. What is fixed and
what is not:

- Fixed for the instance's life: its reactors, its queues, its endpoint (UDP
  address or queue names, and so its mode) and its buses. There is no reason
  to change them on a running link; a different value is a different upstream
  (remove and add).
- Changed at runtime: FEC type, k/n, timeout and spread (`set_fec()`; the write
  stream takes them from its next block, the block in flight keeps its parity,
  nothing restarts, invalid settings change nothing) and the scheduler budget.

Removing an upstream and adding it again starts from scratch: new learned UDP
peers, receive sequence state, FEC state, sequences and counters (the peer takes
the new sequences as a restart).

### Teardown and destruction

Call `teardown()` from the **IO reactor thread** (manager console path) before
dropping the last `shared_ptr` (upstream removal or replacement). It never
waits for the CV reactor, which may be stopped or busy in another handler:

- It marks the instance inactive and synchronously deregisters the CV queue
  handlers. A handler already dispatched sees `!active()` and returns without
  popping, so input stays for the replacement. A lease `wake_up` keeps both
  queues alive past the reactor's raw-pointer snapshot.
- `DatagramAir::stop()` runs on the calling thread. It takes the data-path
  mutex, so it waits out an in-flight data-path call, and `DeadlineTimer::unbind`
  waits out a firing FEC timer. Neither runs after `teardown()` returns.

`UDPUpstream::teardown()` first removes the application socket from the IO
reactor. Off the IO thread that removal is deferred; the `done_cb` holds the
shared socket, so its fd stays open until the removal ran and a replacement
cannot be given the same fd number. `QueueUpstream::teardown()` also releases
the app TX queue claim.

Do not call `teardown()` on the CV reactor thread: a handler of this instance
holds the data-path mutex there. The destructor does the same work
(`unbind_callbacks()` plus `air.stop()`) for paths that never call `teardown()`.

See [reactor-teardown.md](reactor-teardown.md) for BFC ordering rules.

The caller supplies shared pointers to the CV reactor and radio TX queue. UDP
additionally retains a shared pointer to its I/O reactor. `DatagramAir` retains
the CV reactor and uses its timer and wake method directly. The caller runs the
reactors. l3
runs one shared CV reactor for UDP upstream processing, while queue upstreams use
the externally registered host CV reactor.

`rx_queue()` returns a `shared_ptr` to the upstream-owned bounded, lossy RX queue.
`upstream-N.rx_queue_capacity` sets its capacity (default 1024, must be positive)
and the internal UDP application inbox capacity. Supplied application queue
capacities remain the responsibility of their producers.
Radio registration stores that queue and the supplied TX queue. The table holds
only a weak upstream reference for statistics. Unregister radio access before
releasing the instance. Retaining a queue does not retain its upstream callback
target. Deferred queue leases protect BFC's raw-pointer reactor scan snapshots.

## Receive path

RX demux validates and depayloads MPDUs and routes each LC-framed SDU by bus ID.
It does not strip the LC header, interpret LC types, filter sequence numbers,
decode FEC or deliver application packets. It pushes the SDU into the registered
RX queue. The queue is bound using BFC `set_reactor`; push automatically wakes
the CV reactor.

The upstream's CV callback drains the inbox in turns of at most 32 packets. It
checks LC sequence numbers and types, and feeds `DatagramAir`. Its winject-fec
streams' timers (RX give-up, TX flush and parity release) use this same CV
reactor. Recovered
or raw datagrams call the derived `deliver_datagram` method: nonblocking UDP send
or push into the application output queue.

## Transmit path

The scheduler creates a bounded `BoundedLossyQueue` through `TxMux::make_tx_queue`
and the caller passes it to the upstream constructor. Raw packets and encoded
shards are pushed immediately into this queue; there are no upstream TX pull,
size or availability methods. Queue push automatically requests scheduler work.
`upstream-N.tx_queue_capacity` (`UpstreamSpec::tx_queue_capacity`, default
256, fixed at add) sizes this queue; the FEC write stream is sized from it.
`upstream-N.tx_max_age_ms` (`UpstreamSpec::tx_max_age`, live) puts a latency
limit on this queue: an entry queued longer than that is dropped when the
scheduler or a push next looks at the queue, and counted in `expired_stats()`
(not as an eviction). The queue stamps each entry on push, so the limit also
applies to entries already queued when it changes. 0 = no limit.
The scheduler peeks/pops the queue directly while respecting airtime pacing,
scheduling budgets and frame capacity. Its queue wake binding is safe if a
producer retains the queue after scheduler destruction.

Queue application input is registered with the supplied CV reactor and bound for
automatic push notification. UDP's I/O callback receives at most eight datagrams
per turn and enqueues them into an internal application inbox. The CV reactor
consumes application input in batches of 32 and performs encoding. I/O and CV
reactors can therefore run on different caller-owned threads without splitting
FEC state across those threads.

Application queues must be distinct, have nonzero capacities and retain fixed
capacities while registered. Each input queue has one consumer; conflicting
upstream input bindings are rejected by queue identity. The application output
consumer binds that output queue to its own reactor if it needs notification.

## Delivery and counters

FEC processing is independent of UDP peer readiness. A UDP server learns its
peer from incoming application datagrams; received radio output before discovery
is dropped and counted. No output backlog waits for a peer. A UDP static
upstream has a fixed peer: only datagrams whose source is exactly the `tx`
address and port go to the air, and the rest are dropped.

`rx_counters()` tracks application delivery attempts, accepted packets/bytes, missing-peer
drops, send errors and output-queue evictions. Local acceptance does not prove
peer consumption. `tx_counters()` tracks application input packets/bytes,
oversize rejection, radio TX queue evictions, (UDP) app TX queue evictions and
(UDP static) foreign-source drops separately; a queue upstream's app pushes the
app TX queue itself and must count its own evictions. Foreign-source drops are
in-process only (no metric, no m-plane field): a static upstream that forwards
nothing while its rx port receives traffic usually has a peer sending from a
socket other than `tx`. Radio RX inbox evictions are counted by the radio demux
(`rx_queue_evictions()`). Metrics: `upstream_<id>_tx_queue_drops`,
`_rx_queue_evictions`, `_app_tx_queue_evictions`, `_app_delivery_evictions`. FEC TX counters
count shards submitted to the supplied TX
queue, including shards that can later be evicted. TX pending statistics include
partial encoder input and queued output. Overflow retains the newest packets.

See [upstream-fec.md](upstream-fec.md) for codec behavior and
[reactive-tx.md](reactive-tx.md) for scheduler pacing.
