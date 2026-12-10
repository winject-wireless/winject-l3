#ifndef WINJECT_MANAGER_UTILS_RADIO_QUEUES_H_
#define WINJECT_MANAGER_UTILS_RADIO_QUEUES_H_

#include <algorithm>
#include <atomic>
#include <bfc/config.hpp>
#include <bfc/event_queue.hpp>
#include <bfc/shared_sized_buffer.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace winject::core
{
// Reactive BFC queue; packets retain the slot prefix (route + upstream air
// header). UpstreamLink interprets sequence/FEC; demux only reads the route bus
// byte.
using ReactiveLossyQueue =
    bfc::reactive_circular_lossy_queue<bfc::shared_sized_buffer>;

// Bounded lossy FIFO. push returns occupancy before the call; a non-zero
// capacity and a return equal to capacity means the oldest item was dropped.
// The optional push notification runs after releasing the queue mutex.
//
// Latency limit: with a max age set, an item still queued after that long is
// dropped from the head the next time the queue is looked at (push, pop,
// head_size, size, has_data, pending_stats), and counted in expired_stats(),
// not as a capacity drop. Items are in arrival order, so only the head is
// checked. 0 = no limit.
class BoundedLossyQueue
{
public:
    using Clock = std::chrono::steady_clock;

    explicit BoundedLossyQueue(
        size_t capacity = 1024, bfc::config::function<void()> on_push = {},
        bfc::config::function<Clock::time_point()> clock = {})
        : max_slots(capacity),
          on_push_fn(std::move(on_push)),
          clock_fn(std::move(clock))
    {
        slots.resize(max_slots);
    }

    // Takes effect for items already queued. Any thread.
    void set_max_age(std::chrono::milliseconds age)
    {
        const auto ms = std::clamp<int64_t>(age.count(), 0, UINT32_MAX);
        max_age_ms.store(static_cast<uint32_t>(ms), std::memory_order_relaxed);
    }

    std::chrono::milliseconds max_age() const
    {
        return std::chrono::milliseconds(
            max_age_ms.load(std::memory_order_relaxed));
    }

    size_t push(bfc::shared_sized_buffer packet)
    {
        const size_t packet_bytes = packet.size();
        size_t before = 0;
        bool enqueued = false;
        std::optional<bfc::shared_sized_buffer> dropped;
        {
            std::lock_guard<std::mutex> lock(mutex);
            const Clock::time_point now = now_locked();
            expire_locked(now);
            before = count;
            if (max_slots == 0)
            {
                dropped.emplace(std::move(packet));
            }
            else if (count < max_slots)
            {
                enqueued = true;
                const size_t tail = (head + count) % max_slots;
                slots[tail].emplace(Slot{std::move(packet), now});
                ++count;
            }
            else
            {
                enqueued = true;
                dropped.emplace(std::move(slots[head]->packet));
                slots[head].emplace(Slot{std::move(packet), now});
                head = (head + 1) % max_slots;
            }
            if (enqueued)
            {
                if (dropped)
                {
                    bytes -= dropped->size();
                }
                bytes += packet_bytes;
            }
        }
        if (enqueued && on_push_fn)
        {
            on_push_fn();
        }
        return before;
    }

    size_t head_size()
    {
        std::lock_guard<std::mutex> lock(mutex);
        expire_locked();
        if (count == 0)
        {
            return 0;
        }
        return slots[head]->packet.size();
    }

    std::optional<bfc::shared_sized_buffer> pop(size_t max = SIZE_MAX)
    {
        std::optional<bfc::shared_sized_buffer> item;
        {
            std::lock_guard<std::mutex> lock(mutex);
            expire_locked();
            if (count == 0 || slots[head]->packet.size() > max)
            {
                return {};
            }
            item.emplace(std::move(slots[head]->packet));
            slots[head].reset();
            head = (head + 1) % max_slots;
            --count;
            bytes -= item->size();
        }
        return item;
    }

    bool has_data()
    {
        std::lock_guard<std::mutex> lock(mutex);
        expire_locked();
        return count != 0;
    }

    size_t size()
    {
        std::lock_guard<std::mutex> lock(mutex);
        expire_locked();
        return count;
    }

    size_t capacity() const
    {
        return max_slots;
    }

    void pending_stats(uint64_t* packets, uint64_t* bytes)
    {
        std::lock_guard<std::mutex> lock(mutex);
        expire_locked();
        if (packets)
        {
            *packets = count;
        }
        if (bytes)
        {
            *bytes = this->bytes;
        }
    }

    // Items dropped for being older than the max age, since construction.
    void expired_stats(uint64_t* packets, uint64_t* bytes)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (packets)
        {
            *packets = expired_packets;
        }
        if (bytes)
        {
            *bytes = expired_bytes;
        }
    }

private:
    struct Slot
    {
        bfc::shared_sized_buffer packet;
        Clock::time_point queued;
    };

    Clock::time_point now_locked() const
    {
        return clock_fn ? clock_fn() : Clock::now();
    }

    void expire_locked()
    {
        if (count != 0 && max_age_ms.load(std::memory_order_relaxed) > 0)
        {
            expire_locked(now_locked());
        }
    }

    void expire_locked(Clock::time_point now)
    {
        const uint32_t limit = max_age_ms.load(std::memory_order_relaxed);
        if (limit == 0)
        {
            return;
        }
        const auto max_age_d = std::chrono::milliseconds(limit);
        while (count != 0 && now - slots[head]->queued > max_age_d)
        {
            const size_t n = slots[head]->packet.size();
            bytes -= n;
            expired_bytes += n;
            ++expired_packets;
            slots[head].reset();
            head = (head + 1) % max_slots;
            --count;
        }
    }

    std::mutex mutex;
    const size_t max_slots;
    bfc::config::function<void()> on_push_fn;
    bfc::config::function<Clock::time_point()> clock_fn;
    std::atomic<uint32_t> max_age_ms{0};
    size_t head = 0;
    size_t count = 0;
    uint64_t bytes = 0;
    uint64_t expired_packets = 0;
    uint64_t expired_bytes = 0;
    std::vector<std::optional<Slot>> slots;
};
}  // namespace winject::core
#endif  // WINJECT_MANAGER_UTILS_RADIO_QUEUES_H_
