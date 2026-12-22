// ESP32 Time Server
// Copyright Duglum, 2026. License: MIT (see LICENSE)
//
// Decides which PPS edges the clock discipline (pps_discipline_task in main.cpp) may use. Pure, no ESP-IDF: host tested
// (testing/host/pps_edge_gate_test.cpp). The idea of the re-acquisition is from upstream 4.2.5 (classify_pps_edge).
//
// Up to 166f471 the first edge after a PPS loss was used without a check, and so was the 4th odd edge in a row (four
// glitches within a second were enough). One wrong edge then moved the model clock and stepped the PTP clock (measured with
// injected faults: up to 165 ms wrong at stratum 1 for 4 s). The rule:
//  - followed ("locked"): an edge is used only when it lies 1, 2 or 3 whole seconds after the last used one, within
//    PPS_GATE_INTERVAL_US of the crystal rate learned, and when it is not more than PPS_GATE_LOCKED_PHASE_US off the
//    clock. Any other edge is rejected and changes nothing, however many there are: the last used edge stays the
//    reference, so glitches between good edges cost nothing;
//  - no edge used for PPS_GATE_TIMEOUT_US: the PPS is lost (pps_edge_gate_timeout, true once per loss). That covers
//    missing edges and edges that are all rejected, e.g. of a PPS that really moved;
//  - after a loss the PPS is followed again with the PPS_GATE_REACQUIRE_EDGES-th edge in a row at whole-second spacing
//    while the GNSS time is valid, and only up to PPS_GATE_RESTART_PHASE_US off the clock. An edge that does not fit
//    starts the count again with itself. The count also runs over the edges rejected before the loss, so a PPS that
//    moved is followed soon after the loss;
//  - before the time is set for the first time every edge is used (nothing is served from it yet, and the frequency
//    estimate must not start later); an edge that does not fit starts the estimators again. These edges count towards
//    the first lock, so it comes with the first edge after the time was set.
//
// Interval without a learned rate (only the first seconds after the start): the crystal error is unknown. The estimate
// of the discipline accepts up to 200 ppm, so an interval within 200 ppm cannot be called wrong; a real crystal is far
// inside (35 ppm on the owner's board: 106 us in 3 s, more than PPS_GATE_INTERVAL_US). At most 650 us in 3 s, still
// below PPS_GATE_LOCKED_PHASE_US.
//
// A learned rate that is wrong (by more than PPS_GATE_INTERVAL_US per second, e.g. learned from a receiver whose first
// pulses after the fix still moved) would make every good edge look odd, and no edge used means that it is never
// corrected. So PPS_GATE_WRONG_RATE_EDGES edges in a row that fit without the rate (the limit above), but not with it,
// are taken as the PPS, and the caller has to forget the rate (rate_wrong).
//
// Phase: against the clock that is served (the model clock), not against the system clock. The system clock is slewed
// (adjtime, some ms per second): after a lock with a legitimate offset it is off for seconds while the edges are good,
// and every edge would be rejected. The model clock is right with the first edge used. It counts for a followed PPS only
// after it was set from an edge of this lock (pps_edge_gate_clock_set), and not at all while it is not valid (the clock
// was set by the GNSS time sync, coasted for more than an hour). For the edges the interval is the sharper test (both use
// the ticks); the phase catches a clock that is off itself.
//
// The time of an edge has to come from its ticks as well, never from the interrupt: that one is tens of ms late during
// flash writes. The first form of this gate took the interrupt time for the phase, rejected good edges during every
// firmware upload and lost the PPS over it.
//
// The interval is calculated from the hardware capture ticks (modulo 2^32: 53.7 s at 80 MHz) only when the times of the
// edges are at most PPS_GATE_TIMEOUT_US apart, so a wrap of the counter within the interval is harmless and a gap of
// more than one counter period is never taken for a short one.
#pragma once

#include <cstdint>

constexpr int64_t PPS_GATE_TIMEOUT_US = 3500000;       // no edge used for this long: the PPS is lost
constexpr double PPS_GATE_INTERVAL_US = 50.0;          // deviation of the interval from the learned rate
constexpr double PPS_GATE_UNKNOWN_RATE_PPM = 200.0;    // added per second of the interval while no rate is known
constexpr uint8_t PPS_GATE_REACQUIRE_EDGES = 3;        // edges in a row after a loss
constexpr uint8_t PPS_GATE_WRONG_RATE_EDGES = 10;      // ... that fit only without the learned rate
constexpr int64_t PPS_GATE_LOCKED_PHASE_US = 1000;     // largest phase of a followed PPS
constexpr int64_t PPS_GATE_RESTART_PHASE_US = 250000;  // largest phase when the PPS is followed again

enum class pps_edge_verdict_t : uint8_t
{
    used,
    interval,  // rejected: not at a whole second after the last used edge
    phase,     // rejected: too far off the clock
    reacquire, // not used yet: waiting for enough consistent edges
    no_gnss,   // not used: the GNSS time is not valid (or not for long enough)
};
constexpr uint8_t PPS_EDGE_VERDICTS = 5;

struct pps_edge_input_t
{
    int64_t edge_us;    // local time of the edge from its ticks (custom/pps_edge_anchor.h); the interrupt time before the
                        // first used edge
    uint32_t ticks;     // hardware capture
    double hz;          // nominal rate of the capture counter
    double rate_ppm;    // crystal error learned (> 0 = fast), used when rate_valid
    bool rate_valid;
    bool time_set;      // the time was set since the start
    bool gnss_valid;    // the GNSS time is valid at this edge
    bool gnss_trusted;  // ... and was so for long enough after a loss
    bool phase_known;   // phase_ns can be used
    int64_t phase_ns;   // clock at the edge minus the nearest whole second
};

struct pps_edge_result_t
{
    pps_edge_verdict_t verdict;
    bool restart;          // used: the estimators start again with this edge
    uint8_t seconds;       // used without restart: whole seconds since the previous used edge
    bool reacquired;       // used: the PPS is followed again after a loss
    bool rate_wrong;       // used: the learned rate does not fit the edges, forget it (the estimators start again)
};

struct pps_edge_gate_t
{
    int64_t last_us = 0;            // the last used edge
    int64_t candidate_us = 0;       // the last edge of the count
    uint32_t last_ticks = 0;
    uint32_t candidate_ticks = 0;
    uint8_t candidates = 0;         // consistent edges in a row (up to PPS_GATE_REACQUIRE_EDGES)
    uint8_t loose_candidates = 0;   // ... without the learned rate (up to PPS_GATE_WRONG_RATE_EDGES)
    bool candidate_used = false;    // the last edge of the count was used
    bool alive = false;             // an edge was used and the PPS is not lost since
    bool locked = false;
    bool clock_set = false;         // the clock was set from an edge of this lock
};

// To be called before every edge (now_us = its edge_us) and after every wait: true once when no edge was used for
// PPS_GATE_TIMEOUT_US
bool pps_edge_gate_timeout(pps_edge_gate_t &g, int64_t now_us);

// Time from now_us until pps_edge_gate_timeout() returns true (at least 1), at most max_us
int64_t pps_edge_gate_wait_us(const pps_edge_gate_t &g, int64_t now_us, int64_t max_us);

// The PPS is not followed any more for another reason (GNSS time not valid): as after a loss, the count starts again.
// Returns whether it was followed.
bool pps_edge_gate_drop(pps_edge_gate_t &g);

// The clock whose phase is given in phase_ns was set from the edge just used
void pps_edge_gate_clock_set(pps_edge_gate_t &g);

// One edge. Bounded work, no allocation.
pps_edge_result_t pps_edge_gate_check(pps_edge_gate_t &g, const pps_edge_input_t &in);
