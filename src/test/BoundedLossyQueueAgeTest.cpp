#include "utils/RadioQueues.h"

#include <chrono>
#include <gtest/gtest.h>
#include <vector>

using winject::core::BoundedLossyQueue;
using namespace std::chrono_literals;

namespace
{
struct FakeClock
{
    BoundedLossyQueue::Clock::time_point now{};
    void advance(std::chrono::milliseconds d)
    {
        now += d;
    }
    bfc::config::function<BoundedLossyQueue::Clock::time_point()> fn()
    {
        return [this]
        {
            return now;
        };
    }
};

bfc::shared_sized_buffer packet(size_t n, uint8_t tag = 0)
{
    const std::vector<uint8_t> bytes(n, tag);
    return bfc::shared_sized_buffer::copy_from(bytes.data(), bytes.size());
}

uint64_t expired_packets(BoundedLossyQueue& q)
{
    uint64_t p = 0;
    q.expired_stats(&p, nullptr);
    return p;
}
}  // namespace

TEST(BoundedLossyQueueAgeTest, NoLimitKeepsOldItems)
{
    FakeClock clock;
    BoundedLossyQueue q(8, {}, clock.fn());
    q.push(packet(10));
    clock.advance(3600s);
    EXPECT_EQ(q.size(), 1u);
    EXPECT_EQ(q.head_size(), 10u);
    EXPECT_EQ(expired_packets(q), 0u);
}

TEST(BoundedLossyQueueAgeTest, HeadOlderThanLimitIsDroppedAndCounted)
{
    FakeClock clock;
    BoundedLossyQueue q(8, {}, clock.fn());
    q.set_max_age(100ms);
    q.push(packet(10, 1));
    clock.advance(60ms);
    q.push(packet(20, 2));
    clock.advance(60ms);  // first is 120 ms old, second 60 ms
    EXPECT_EQ(q.head_size(), 20u);
    uint64_t packets = 0, bytes = 0;
    q.pending_stats(&packets, &bytes);
    EXPECT_EQ(packets, 1u);
    EXPECT_EQ(bytes, 20u);
    uint64_t ep = 0, eb = 0;
    q.expired_stats(&ep, &eb);
    EXPECT_EQ(ep, 1u);
    EXPECT_EQ(eb, 10u);
    auto item = q.pop();
    ASSERT_TRUE(item.has_value());
    EXPECT_EQ(item->u8()[0], 2);
    EXPECT_FALSE(q.has_data());
}

TEST(BoundedLossyQueueAgeTest, ExactlyTheLimitIsStillSent)
{
    FakeClock clock;
    BoundedLossyQueue q(8, {}, clock.fn());
    q.set_max_age(100ms);
    q.push(packet(10));
    clock.advance(100ms);
    EXPECT_EQ(q.size(), 1u);
    clock.advance(1ms);
    EXPECT_EQ(q.size(), 0u);
    EXPECT_EQ(expired_packets(q), 1u);
}

TEST(BoundedLossyQueueAgeTest, PopSeesNoStaleItem)
{
    FakeClock clock;
    BoundedLossyQueue q(8, {}, clock.fn());
    q.set_max_age(50ms);
    for (int i = 0; i < 5; ++i)
    {
        q.push(packet(10));
    }
    clock.advance(51ms);
    EXPECT_FALSE(q.pop().has_value());
    EXPECT_EQ(expired_packets(q), 5u);
    q.push(packet(7));
    EXPECT_EQ(q.pop()->size(), 7u);
}

TEST(BoundedLossyQueueAgeTest, ExpiredItemsDoNotCountAsCapacityDrops)
{
    FakeClock clock;
    BoundedLossyQueue q(3, {}, clock.fn());
    q.set_max_age(100ms);
    EXPECT_EQ(q.push(packet(1)), 0u);
    EXPECT_EQ(q.push(packet(1)), 1u);
    EXPECT_EQ(q.push(packet(1)), 2u);
    // Full: the oldest is evicted (occupancy before == capacity).
    EXPECT_EQ(q.push(packet(1)), 3u);
    EXPECT_EQ(expired_packets(q), 0u);
    clock.advance(200ms);
    // All three are stale: the push finds room and reports an empty queue.
    EXPECT_EQ(q.push(packet(1)), 0u);
    EXPECT_EQ(expired_packets(q), 3u);
    EXPECT_EQ(q.size(), 1u);
}

TEST(BoundedLossyQueueAgeTest, LimitChangesApplyToQueuedItems)
{
    FakeClock clock;
    BoundedLossyQueue q(8, {}, clock.fn());
    q.push(packet(10));
    clock.advance(500ms);
    EXPECT_EQ(q.size(), 1u);
    q.set_max_age(100ms);
    EXPECT_EQ(q.max_age(), 100ms);
    EXPECT_EQ(q.size(), 0u);
    q.push(packet(10));
    q.set_max_age(0ms);
    clock.advance(10s);
    EXPECT_EQ(q.size(), 1u);
}

TEST(BoundedLossyQueueAgeTest, PushNotifiesAsBefore)
{
    FakeClock clock;
    int wakes = 0;
    BoundedLossyQueue q(
        2,
        [&wakes]
        {
            ++wakes;
        },
        clock.fn());
    q.set_max_age(10ms);
    q.push(packet(1));
    q.push(packet(1));
    EXPECT_EQ(wakes, 2);
}
