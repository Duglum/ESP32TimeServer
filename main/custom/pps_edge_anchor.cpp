// ESP32 Time Server
// Copyright Duglum, 2026. License: MIT (see LICENSE)
//
// See pps_edge_anchor.h

#include "pps_edge_anchor.h"

#include <algorithm>
#include <cmath>

namespace
{
    void set_ticks(pps_edge_place_t &p, uint64_t unwrapped, uint32_t tick_hz)
    {
        p.unwrapped = unwrapped;
        p.tick_whole_ns = static_cast<int64_t>(unwrapped / tick_hz) * 1000000000LL;
        p.tick_rest_ns = static_cast<double>(unwrapped % tick_hz) * 1e9 / static_cast<double>(tick_hz);
    }
} // namespace

pps_edge_place_t pps_edge_anchor_place(const pps_edge_anchor_t &a, uint32_t ticks, int64_t isr_local_ns, uint32_t tick_hz)
{
    pps_edge_place_t p{};
    p.local_ns = isr_local_ns;
    if (a.count == 0)
        return p;
    const uint32_t delta = ticks - a.last_ticks; // modulo arithmetic handles the 32 bit wrap
    const double tick_ns = 1e9 / static_cast<double>(tick_hz);
    const double missing_ns = static_cast<double>(isr_local_ns - a.last_local_ns) - static_cast<double>(delta) * tick_ns;
    const int64_t periods = std::max<int64_t>(0, std::llround(missing_ns / (4294967296.0 * tick_ns)));
    set_ticks(p, a.unwrapped + delta + (static_cast<uint64_t>(periods) << 32), tick_hz);
    const int64_t local_ns = p.tick_whole_ns + a.ref_ns + std::llround(p.tick_rest_ns + a.central_ns);
    p.known = isr_local_ns - local_ns <= PPS_ANCHOR_TRUST_NS && local_ns - isr_local_ns <= PPS_ANCHOR_TRUST_NS;
    if (p.known)
        p.local_ns = local_ns;
    return p;
}

pps_edge_time_t pps_edge_anchor_use(pps_edge_anchor_t &a, pps_edge_place_t place, uint32_t ticks, int64_t isr_local_ns, uint32_t tick_hz)
{
    if (!place.known)
    {
        a.count = 0;
        set_ticks(place, 0, tick_hz);
    }
    const auto value = [&] { return static_cast<double>(isr_local_ns - place.tick_whole_ns - a.ref_ns) - place.tick_rest_ns; };
    double d = 0.0;
    bool take = true;
    if (a.count != 0)
    {
        d = value();
        if (d - a.central_ns > PPS_ANCHOR_LATE_NS)
        {
            take = ++a.late_run >= PPS_ANCHOR_RELEARN_EDGES;
            if (take)
                a.count = 0;
        }
        else if (d - a.central_ns < -PPS_ANCHOR_LATE_NS)
            a.count = 0;
    }
    if (take)
    {
        a.late_run = 0;
        if (a.count == 0)
        {
            a.ref_ns = isr_local_ns - place.tick_whole_ns - std::llround(place.tick_rest_ns);
            a.head = 0;
            d = value();
        }
        a.d[a.head] = d;
        a.head = (a.head + 1) % PPS_ANCHOR_WINDOW;
        if (a.count < PPS_ANCHOR_WINDOW)
            a.count++;
        for (int i = 0; i < a.count; ++i)
            a.sorted[i] = a.d[i];
        std::sort(a.sorted, a.sorted + a.count);
        const int keep = std::max(1, (a.count * 3) / 4);
        double sum = 0.0;
        for (int i = 0; i < keep; ++i)
            sum += a.sorted[i];
        a.central_ns = sum / keep;
    }
    const double sub_ns = place.tick_rest_ns + a.central_ns;
    const int64_t sub_whole_ns = std::llround(sub_ns);
    a.unwrapped = place.unwrapped;
    a.last_ticks = ticks;
    a.last_local_ns = place.tick_whole_ns + a.ref_ns + sub_whole_ns;
    return {a.last_local_ns, sub_ns - static_cast<double>(sub_whole_ns), d - a.central_ns};
}
