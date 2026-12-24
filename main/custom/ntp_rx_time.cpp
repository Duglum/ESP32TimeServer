// ESP32 Time Server
// Copyright Duglum, 2026. License: MIT (see LICENSE)
//
// See ntp_rx_time.h

#include "ntp_rx_time.h"

uint32_t ntp_rx_byte_time_ns(uint32_t link_speed_mbps)
{
    switch (link_speed_mbps)
    {
    case 10:
        return 800;
    case 100:
        return 80;
    case 1000:
        return 8;
    default:
        return 0;
    }
}

uint64_t ntp_rx_end_of_frame(uint64_t start_of_frame, size_t datagram_end, uint32_t byte_time_ns)
{
    if (byte_time_ns == 0)
        return start_of_frame;
    const uint64_t frame_ns = (static_cast<uint64_t>(datagram_end) + NTP_RX_FCS_SIZE) * byte_time_ns;
    return start_of_frame + ((frame_ns << 32) + 500000000ULL) / 1000000000ULL; // rounded
}
