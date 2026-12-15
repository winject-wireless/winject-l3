#ifndef WINJECT_MANAGER_RADIO_TX_MUX_H_
#define WINJECT_MANAGER_RADIO_TX_MUX_H_

#include "endpoint/UpstreamConfig.h"
#include "radio/PhyAirtime.h"
#include "radio/RadioDefs.h"
#include "radio/RadioUpstreamTable.h"
#include "radio/TxEvent.h"

#include <atomic>
#include <bfc/config.hpp>
#include <bfc/function.hpp>
#include <bfc/shared_sized_buffer.hpp>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <optional>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include <utility>
#include <vector>

namespace winject::core
{

inline constexpr size_t k_pacing_full_psdu_bytes = 1504;
// Share of the modulation's airtime (frame airtime + inter-frame gap) that
// TX pacing uses.
inline constexpr uint32_t k_tx_airtime_share_pct = 90;
class RadioDplane;

class TxMux
{
public:
    explicit TxMux(RadioUpstreamTable& table);
    ~TxMux();

    void configure(uint16_t domain);
    void set_phy_mode(const PhyMode& mode);
    uint32_t pacing_txtime_full_us() const;
    uint32_t pacing_gap_us() const;
    // Spacing between full-size frames: (airtime + gap) / 90 %.
    uint32_t pacing_interval_full_us() const;
    // Binding posts the first turn; all TX work runs on the chosen reactor.
    // Producers request work after releasing their queue/table locks.
    template <typename Reactor>
    void start(Reactor& reactor)
    {
        start_on(
            reactor.minimum_timer_step(),
            [&reactor](Callback fn)
            {
                reactor.wake_up(std::move(fn));
            },
            [&reactor](int64_t us, Callback fn)
            {
                return reactor.get_timer().wait_us(us, std::move(fn));
            },
            [&reactor](TimerId id)
            {
                reactor.get_timer().cancel(id);
            });
    }
    // The caller passes this queue to the upstream constructor. Push wakes TX.
    std::shared_ptr<BoundedLossyQueue> make_tx_queue(size_t capacity = 1024);
    void stop();
    void request_tick();
    void post_send_socket_change(std::shared_ptr<RadioDplane> radio,
                                 const sockaddr_in& dplane);
    void log_stats(double interval_sec);
    uint64_t take_air_bytes();
    uint64_t tx_send_fail_mpdu() const;
    uint64_t tx_send_fail_byt() const;

private:
    // True when pacing or the bounded work budget requires another turn.
    bool tick_impl();
    using TimerId = std::pair<int64_t, uint64_t>;
    using Callback = bfc::config::function<void()>;
    using Wake = bfc::config::function<void(Callback)>;
    using Arm = bfc::config::function<TimerId(int64_t, Callback)>;
    using Cancel = bfc::config::function<void(TimerId)>;
    struct ReactorState;
    void start_on(uint64_t timer_step_us, Wake wake, Arm arm, Cancel cancel);
    void notify_reactor();
    void on_reactor(const std::shared_ptr<ReactorState>& state, bool wake);
    bool has_pending_tx_locked() const;
    void init_schedule_shares(std::vector<size_t>& shares) const;
    // Sends one MPDU led by entry `primary`. `now` is the caller's clock read:
    // pacing compares it with next_tx_at and sets pacing_blocked on refusal.
    bool emit_mpdu(size_t primary, std::vector<size_t>& schedule_shares,
                   std::chrono::steady_clock::time_point now);
    bool note_build_fail(size_t body_bytes);
    uint32_t frame_interval_us(size_t psdu_bytes) const;
    void update_pacing_credit_locked();
    void handle_event(TxEvent& ev);
    TxEventQueue take_events();
    void apply_events(TxEventQueue events);

    struct QueueWake;
    std::shared_ptr<QueueWake> queue_wake;
    RadioUpstreamTable& table;
    PhyMode phy{};
    uint32_t gap_us = 80;
    uint32_t pacing_credit_us = 0;
    // The bound reactor's minimum_timer_step(); 1 until start().
    uint64_t reactor_step_us = 1;
    // Set by emit_mpdu when pacing (next_tx_at) refused a frame.
    bool pacing_blocked = false;
    uint16_t domain = 0;
    std::chrono::steady_clock::time_point next_tx_at{};
    size_t next = 0;
    // MPDU scratch for a radio that copies on send (see
    // RadioDplane::queues_buffers).
    uint8_t mpdu_buf[WIFI_RADIO_INJECT_MAX]{};
    // Reused across turns: a turn and its plan allocate no vectors. emit_mpdu
    // empties the plan on return, so no slot buffer outlives its MPDU.
    struct PlanEntry
    {
        size_t entry_index = 0;
        bfc::shared_sized_buffer slot_payload;
        size_t slot_bytes = 0;
    };
    std::vector<PlanEntry> plan;
    std::vector<size_t> schedule_shares;
    uint64_t air_bytes_interval = 0;
    std::atomic<uint64_t> tx_send_fail_mpdu_total{0};
    std::atomic<uint64_t> tx_send_fail_byt_total{0};

    std::mutex wake_mu;
    TxEventQueue tx_events;
    std::shared_ptr<ReactorState> reactor_state;
};

}  // namespace winject::core

#endif  // WINJECT_MANAGER_RADIO_TX_MUX_H_
