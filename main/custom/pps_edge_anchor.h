// ESP32 Time Server
// Copyright Duglum, 2026. License: MIT (see LICENSE)
//
// Local time of a PPS edge from its hardware capture ticks (pps_discipline_task in main.cpp). Pure, no ESP-IDF: host
// tested (testing/host/pps_edge_anchor_test.cpp).
//
// The capture ticks are exact, the time taken in the interrupt is not: d = interrupt time - tick time is a constant plus
// the interrupt latency, which is always late: some us in normal running, tens of ms while the cache is off for a flash
// erase or write (the MCPWM interrupt waits then), and that for many edges in a row during a firmware upload. The constant
// is the central value of d (mean of the lowest 75 % of the last PPS_ANCHOR_WINDOW values); edge = tick time + constant.
//
// The capture counter and the local timebase run from the same crystal, so the constant holds for the whole uptime,
// whether there is a PPS or not. Therefore:
//  - the tick timeline and the window go on over a PPS loss, a PPS that moved and a restart of the frequency estimate. Up
//    to 166f471 they started again there, and an interrupt that was late at just that edge became the constant: the
//    clock was set tens of ms off. The periods of the 32 bit counter (53.7 s at 80 MHz) that passed since the last used
//    edge come from the interrupt time, for which a late interrupt does not matter;
//  - a value more than PPS_ANCHOR_LATE_NS above the constant is a late interrupt and is not taken, however many there are
//    in a row (after PPS_ANCHOR_RELEARN_EDGES, longer than any flash activity, the window starts again: not known to
//    happen);
//  - a value as far below it shows that everything in the window was late (only after a start during flash activity): the
//    window starts again with it. pps_edge_anchor_confirmed() is false until two values agree: main.cpp sets no clock
//    from the constant before.
// In normal running (no value more than PPS_ANCHOR_LATE_NS off, at most 6.5 us seen in 580000 edges) the result is bit for
// bit the one of 166f471.
#pragma once

#include <cstdint>

constexpr int PPS_ANCHOR_WINDOW = 64;                 // edges used for the central value
constexpr double PPS_ANCHOR_LATE_NS = 20000.0;        // above the central value: a late interrupt
constexpr uint16_t PPS_ANCHOR_RELEARN_EDGES = 600;    // late edges in a row after which the window starts again
constexpr int64_t PPS_ANCHOR_TRUST_NS = 1000000000LL; // interrupt and tick time further apart: the ticks do not belong to
                                                      // the timeline

struct pps_edge_anchor_t // about 1 kB: static
{
    double d[PPS_ANCHOR_WINDOW]; // relative to ref_ns
    double sorted[PPS_ANCHOR_WINDOW];
    int count;
    int head;
    int64_t ref_ns;        // integer part of the first d of the window: the doubles stay small and exact (review Z-13)
    double central_ns;     // the constant, relative to ref_ns
    uint64_t unwrapped;    // tick timeline: the last used edge
    uint32_t last_ticks;   // ... as captured
    int64_t last_local_ns; // ... its local time
    uint16_t late_run;     // late interrupts in a row
};

// Place of an edge on the tick timeline; changes nothing, for every edge before it is known whether it is used
struct pps_edge_place_t
{
    bool known;            // false: no timeline yet, or the ticks do not belong to it
    uint64_t unwrapped;
    int64_t tick_whole_ns; // unwrapped in ns: whole seconds of ticks
    double tick_rest_ns;   // ... and the rest
    int64_t local_ns;      // local time of the edge (with the mean interrupt latency); the interrupt time if not known
};
pps_edge_place_t pps_edge_anchor_place(const pps_edge_anchor_t &a, uint32_t ticks, int64_t isr_local_ns, uint32_t tick_hz);

// A used edge, with its place: its local time (with the mean interrupt latency) as whole ns and a rest of +-0.5 ns
struct pps_edge_time_t
{
    int64_t ns;
    double frac_ns;
    double excess_ns; // how late the interrupt was against the central value
};
pps_edge_time_t pps_edge_anchor_use(pps_edge_anchor_t &a, pps_edge_place_t place, uint32_t ticks, int64_t isr_local_ns, uint32_t tick_hz);

// Two interrupt times agree
inline bool pps_edge_anchor_confirmed(const pps_edge_anchor_t &a) { return a.count >= 2; }
