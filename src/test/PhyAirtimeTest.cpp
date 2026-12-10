#include "radio/PhyAirtime.h"

#include <gtest/gtest.h>

using winject::core::phy_mode_from_name;
using winject::core::phy_txtime_us;
using winject::core::PhyMode;

namespace
{
PhyMode mode(const char* name, uint8_t channel = 6)
{
    PhyMode m;
    EXPECT_TRUE(phy_mode_from_name(name, channel, &m));
    return m;
}
}  // namespace

TEST(PhyAirtimeTest, SpotValuesFromReviewTable)
{
    EXPECT_EQ(phy_txtime_us(mode("DSS_1M_L"), 1504), 12224u);
    EXPECT_EQ(phy_txtime_us(mode("CCK_11M_S"), 1504), 1190u);
    EXPECT_EQ(phy_txtime_us(mode("OFDM_6M"), 1504), 2038u);
    EXPECT_EQ(phy_txtime_us(mode("OFDM_54M"), 1504), 250u);
    EXPECT_EQ(phy_txtime_us(mode("OFDM_MCS7_LGI"), 1504), 230u);
    EXPECT_EQ(phy_txtime_us(mode("OFDM_MCS7_SGI"), 1504), 214u);
}

TEST(PhyAirtimeTest, FiveGhzOmitsSignalExtension)
{
    PhyMode m24;
    PhyMode m5;
    ASSERT_TRUE(phy_mode_from_name("OFDM_24M", 6, &m24));
    ASSERT_TRUE(phy_mode_from_name("OFDM_24M", 36, &m5));
    EXPECT_EQ(phy_txtime_us(m24, 1504) - phy_txtime_us(m5, 1504), 6u);
}

TEST(PhyAirtimeTest, EveryTableNameResolves)
{
    const char* names[] = {
        "DSS_1M_L",      "DSS_2M_S",      "DSS_2M_L", "CCK_5M_L", "CCK_5M_S",
        "CCK_11M_L",     "CCK_11M_S",     "OFDM_6M",  "OFDM_9M",  "OFDM_12M",
        "OFDM_18M",      "OFDM_24M",      "OFDM_36M", "OFDM_48M", "OFDM_54M",
        "OFDM_MCS0_LGI", "OFDM_MCS7_SGI",
    };
    for (const char* n : names)
    {
        PhyMode m;
        EXPECT_TRUE(phy_mode_from_name(n, 1, &m));
        EXPECT_GT(phy_txtime_us(m, 1504), 0u);
    }
}

// DSSS/CCK pace at DIFS (measured C6 spacing 82 us at CCK 11M); OFDM/HT use
// the measured C6 turnaround until they are measured themselves.
TEST(PhyAirtimeTest, DefaultGapByFamilyAndBand)
{
    using winject::core::phy_default_gap_us;
    EXPECT_EQ(phy_default_gap_us(mode("DSS_1M_L")), 50u);
    EXPECT_EQ(phy_default_gap_us(mode("CCK_11M_S")), 50u);
    EXPECT_EQ(phy_default_gap_us(mode("OFDM_24M")), 80u);
    EXPECT_EQ(phy_default_gap_us(mode("OFDM_MCS7_SGI")), 80u);
    EXPECT_EQ(phy_default_gap_us(mode("OFDM_24M", 36)), 80u);
}
