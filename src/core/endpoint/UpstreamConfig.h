#ifndef WINJECT_CORE_ENDPOINT_UPSTREAM_CONFIG_H_
#define WINJECT_CORE_ENDPOINT_UPSTREAM_CONFIG_H_

#include <stddef.h>
#include <stdint.h>
#include <string>

namespace winject::core
{

enum class UpstreamMode
{
    udp_static,
    udp_client,
    udp_server,
    // In-process datagrams via named lossy queues. See QueueUpstream.
    queue,
};

// rx/tx are a UDP host:port, or QUEUE_FORWARDING registry names.
// UDP: both set = static; rx only = server bind; tx only = client connect.
// Queue: both required and distinct. rx is consumed (app toward air);
// tx is produced (air toward app).
struct EndpointAddress
{
    std::string rx;
    std::string tx;
};

inline UpstreamMode upstream_mode(const EndpointAddress& endpoint)
{
    const bool has_rx = !endpoint.rx.empty();
    const bool has_tx = !endpoint.tx.empty();
    if (has_rx && has_tx)
    {
        return UpstreamMode::udp_static;
    }
    if (has_rx)
    {
        return UpstreamMode::udp_server;
    }
    if (has_tx)
    {
        return UpstreamMode::udp_client;
    }
    return UpstreamMode::udp_static;
}

enum class FecType
{
    none,
    RsBlockErasure,
};

struct UpstreamConfig
{
    size_t index = 0;
    UpstreamMode mode = UpstreamMode::udp_static;
    // UDP host:port, or queue registry names when mode is queue.
    EndpointAddress endpoint;
    // QUEUE_FORWARDING: the host's running cv_reactor. Empty for UDP.
    std::string reactor;
    uint8_t bus_tx = 0;
    uint8_t bus_rx = 0;
    size_t scheduler_budget = 256;
    size_t rx_queue_capacity = 1024;
    FecType fec_type = FecType::none;
    int fec_k = 0;
    int fec_n = 0;
    // A short block is flushed this long after its first datagram (>= 1).
    int fec_timeout_ms = 20;
    // Parity spread: a block's data and parity span this long from its first
    // datagram (0 .. 250; 0 sends parity right behind the block's data).
    int fec_spread_ms = 0;
    // A shard or datagram waiting in the radio TX queue longer than this is
    // dropped instead of sent (0 = no limit; 0 .. k_tx_max_age_ms_max). Bounds
    // the queueing delay when the air cannot keep up.
    int tx_max_age_ms = 0;
    // Capacity of the radio TX queue, in datagrams or shards; the oldest is
    // dropped when it is full (1 .. k_tx_queue_capacity_max). Fixed for the
    // upstream's life. The FEC write stream is sized from it too.
    size_t tx_queue_capacity = 256;
};

inline constexpr int k_tx_max_age_ms_max = 10000;
inline constexpr size_t k_tx_queue_capacity_max = 16384;

}  // namespace winject::core

#endif  // WINJECT_CORE_ENDPOINT_UPSTREAM_CONFIG_H_
