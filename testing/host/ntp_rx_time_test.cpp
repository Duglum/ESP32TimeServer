// ESP32 Time Server host tests: the receive time stamp of an NTP request at the end of its frame (main/custom/ntp_rx_time.cpp)
#define TEST_NAME "ntp_rx_time_test"
#include "check.h"

#include "custom/ntp_rx_time.h"

#include <random>

namespace
{
    constexpr uint64_t NTP_EPOCH_OFFSET = 2208988800ULL;
    constexpr int64_t SECOND_NS = 1000000000LL;

    // As ntp64_from_unix_ns() in main.cpp
    uint64_t ntp64(int64_t unix_ns)
    {
        const uint64_t sec = NTP_EPOCH_OFFSET + static_cast<uint64_t>(unix_ns / SECOND_NS);
        const uint64_t rem = static_cast<uint64_t>(unix_ns % SECOND_NS);
        return (sec << 32) | (((rem << 32) + 500000000ULL) / 1000000000ULL);
    }

    // The stamp and the sum are each rounded to 2^-32 s: at most one unit (0.23 ns) from the converted sum
    bool same(uint64_t a, uint64_t b) { return a - b <= 1 || b - a <= 1; }

    struct frame_t
    {
        size_t datagram_end; // destination MAC address to the end of the UDP datagram
        uint32_t ns_10, ns_100, ns_1000;
    };
    constexpr size_t ETH = 14, IP4 = 20, IP6 = 40, UDP = 8;
    constexpr frame_t FRAMES[] = {
        {ETH + IP4 + UDP + 48, 75200, 7520, 752},           // IPv4
        {ETH + IP6 + UDP + 48, 91200, 9120, 912},           // IPv6
        {ETH + IP4 + UDP + 72, 94400, 9440, 944},           // IPv4, signed (key ID 4, digest 20)
        {ETH + IP6 + UDP + 72, 110400, 11040, 1104},        // IPv6, signed
        {ETH + 60 + UDP + 72, 126400, 12640, 1264},         // IPv4 with the longest header (options), signed
        {ETH + IP6 + 60 + UDP + 72, 158400, 15840, 1584},   // the longest request the hardware path takes
        {1514, 1214400, 121440, 12144},                     // the longest Ethernet frame (never an accepted request)
    };
} // namespace

void run_tests()
{
    // The three speeds; everything else is unknown
    CHECK(ntp_rx_byte_time_ns(10) == 800);
    CHECK(ntp_rx_byte_time_ns(100) == 80);
    CHECK(ntp_rx_byte_time_ns(1000) == 8);
    for (const uint32_t speed : {0u, 1u, 11u, 99u, 2500u, 10000u, UINT32_MAX})
        CHECK(ntp_rx_byte_time_ns(speed) == 0);

    // Every frame at every speed: the expected ns are written out above, not calculated
    const int64_t now_ns = 1798118271LL * SECOND_NS + 123456789; // 2026-12-24
    for (const frame_t &f : FRAMES)
    {
        CHECK(same(ntp_rx_end_of_frame(ntp64(now_ns), f.datagram_end, ntp_rx_byte_time_ns(10)), ntp64(now_ns + f.ns_10)));
        CHECK(same(ntp_rx_end_of_frame(ntp64(now_ns), f.datagram_end, ntp_rx_byte_time_ns(100)), ntp64(now_ns + f.ns_100)));
        CHECK(same(ntp_rx_end_of_frame(ntp64(now_ns), f.datagram_end, ntp_rx_byte_time_ns(1000)), ntp64(now_ns + f.ns_1000)));
        // Link speed unknown: unchanged to the bit
        CHECK(ntp_rx_end_of_frame(ntp64(now_ns), f.datagram_end, ntp_rx_byte_time_ns(0)) == ntp64(now_ns));
    }
    // One value to the bit: 7520 ns = 32298.16 units of 2^-32 s
    CHECK(ntp_rx_end_of_frame(ntp64(now_ns), 90, 80) - ntp64(now_ns) == 32298);

    // Second rollover: the end of the frame is in the next second, or exactly on it
    {
        const int64_t second = 1798118272LL * SECOND_NS;
        const uint64_t t2 = ntp_rx_end_of_frame(ntp64(second - 1000), 90, 80);
        CHECK((t2 >> 32) == NTP_EPOCH_OFFSET + 1798118272ULL);
        CHECK(same(t2, ntp64(second + 6520)));
        CHECK(same(ntp_rx_end_of_frame(ntp64(second - 7520), 90, 80), ntp64(second)));
        CHECK((ntp_rx_end_of_frame(ntp64(second - 7521), 90, 80) >> 32) == NTP_EPOCH_OFFSET + 1798118271ULL);
    }
    // NTP era: 2036-02-07 06:28:16 UTC is second 0 of era 1
    {
        const int64_t era = (4294967296LL - static_cast<int64_t>(NTP_EPOCH_OFFSET)) * SECOND_NS;
        const uint64_t start = ntp64(era - 1000);
        CHECK((start >> 32) == 0xFFFFFFFFULL);
        const uint64_t t2 = ntp_rx_end_of_frame(start, 90, 80);
        CHECK((t2 >> 32) == 0);
        CHECK(same(t2, ntp64(era + 6520)));
        CHECK(t2 - start == 32298); // the difference is right across the era as well
        // T3 - T2 of the exchange cache (modulo 2^64) with T2 before and T3 after the change
        const uint64_t before = ntp_rx_end_of_frame(ntp64(era - 10000), 90, 80);
        CHECK((before >> 32) == 0xFFFFFFFFULL);
        CHECK(ntp64(era + 50000) - before < (1ULL << 32));
    }

    // Requests one after the other: with the shortest gap on the wire (FCS 4, inter-frame gap 12, preamble and SFD 8
    // bytes) every T2 is later than the one before, whatever the sizes, also when bytes follow the datagram
    {
        std::mt19937 g(7);
        for (const uint32_t speed : {10u, 100u, 1000u})
        {
            const uint32_t byte_ns = ntp_rx_byte_time_ns(speed);
            int64_t start_ns = now_ns;
            uint64_t last = 0;
            for (int i = 0; i < 20000; ++i)
            {
                const size_t datagram_end = 90 + g() % 101;                      // 90 .. 190
                const size_t behind = g() % 4 == 0 ? g() % 200 : 0;              // bytes behind the datagram
                const uint64_t t2 = ntp_rx_end_of_frame(ntp64(start_ns), datagram_end, byte_ns);
                CHECK(t2 > last);
                CHECK(t2 > ntp64(start_ns));
                last = t2;
                const int64_t frame_end_ns = start_ns + static_cast<int64_t>(datagram_end + behind + NTP_RX_FCS_SIZE) * byte_ns;
                // Never behind the end of the frame, so a T3 read after the reception stays later than T2
                CHECK(t2 <= ntp64(frame_end_ns) + 1);
                CHECK(ntp64(frame_end_ns + 1) >= t2);
                start_ns = frame_end_ns + 20LL * byte_ns;
            }
        }
    }

    // Against the exact sum for random stamps and lengths (0 .. 1518 bytes): never more than half a unit off
    {
        std::mt19937_64 g(9);
        for (int i = 0; i < 100000; ++i)
        {
            const uint64_t start = g();
            const size_t length = g() % 1519;
            const uint32_t byte_ns = ntp_rx_byte_time_ns(i % 3 == 0 ? 10 : i % 3 == 1 ? 100 : 1000);
            const uint64_t added = ntp_rx_end_of_frame(start, length, byte_ns) - start;
            const long double exact = static_cast<long double>((length + 4) * byte_ns) * 4.294967296L;
            const long double error = static_cast<long double>(added) - exact;
            CHECK(error <= 0.5001L && error >= -0.5001L);
        }
    }
}
