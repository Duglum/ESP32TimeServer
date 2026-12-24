// ESP32 Time Server
// Copyright Duglum, 2026. License: MIT (see LICENSE)
//
// The receive time stamp (T2) of an NTP request that the Ethernet MAC stamped: moved from the start of the frame, where
// the MAC takes the stamp (start-of-frame delimiter, as IEEE 1588 wants it; the ESP-IDF sources do not say where the MAC of
// the ESP32-P4 takes it), to the end of the frame. Pure, no ESP-IDF: host tested (testing/host/ntp_rx_time_test.cpp).
// The idea is from upstream 4.2.5.2.
//
// RFC 9769, section 1: transmit time stamps belong close to the beginning of the transmission, receive time stamps close
// to the end of the reception. chrony does the same with its own hardware stamps (process_hw_timestamp(): length from the
// destination MAC address to the end of the NTP message + 4 bytes FCS, divided by the link speed; the preamble is not
// counted, transmit stamps are not changed). With T1 / T3 at the start and T2 / T4 at the end of their frames both
// directions contain the time of one whole frame on the wire, also when client and server have different link speeds.
//
// Only for NTP. The PTP time stamps stay at the start of the frame (the message timestamp point of IEEE 1588).
//
// Which length: from the destination MAC address to the end of the UDP datagram, + FCS, and not the length the driver
// reports for the frame. For an NTP request both are the same (at least 90 bytes, so it is never padded). They differ
// when bytes follow the datagram: those are not part of the request (chrony does not count them either), and the length
// from the driver may contain 2 bytes that the MAC itself appends to IP frames (checksum offload "type 1"; whether the MAC
// of the ESP32-P4 has it is not documented in ESP-IDF). The length fields of a request cannot move T2 past the end of the
// frame: the caller has checked that the datagram ends where the IP packet ends, and inside the received frame.
#pragma once

#include <cstddef>
#include <cstdint>

constexpr size_t NTP_RX_FCS_SIZE = 4; // frame check sequence, not in the length the driver reports

// Time of one byte on the wire in ns at a link speed in Mbit/s: 800, 80 or 8; 0 for any other speed (unknown)
uint32_t ntp_rx_byte_time_ns(uint32_t link_speed_mbps);

// Moves a time stamp in NTP format (32.32) from the start to the end of a received frame. datagram_end: bytes from the
// destination MAC address to the end of the UDP datagram (at most a few 1000), without FCS. byte_time_ns 0 (link speed
// unknown): the time stamp is returned unchanged. The addition carries into the seconds and, modulo 2^64, into the next
// NTP era (2036). The result is within 2^-33 s (0.12 ns) of the exact sum.
uint64_t ntp_rx_end_of_frame(uint64_t start_of_frame, size_t datagram_end, uint32_t byte_time_ns);
