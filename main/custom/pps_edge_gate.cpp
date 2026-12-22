// ESP32 Time Server
// Copyright Duglum, 2026. License: MIT (see LICENSE)
//
// See pps_edge_gate.h

#include "pps_edge_gate.h"

namespace
{
    // Whole seconds (1 to 3) from an earlier edge to this one, 0 = the interval does not fit (with the learned rate, or
    // with an unknown one)
    uint8_t whole_seconds(int64_t from_us, uint32_t from_ticks, const pps_edge_input_t &in, bool rate_known)
    {
        const int64_t gap_us = in.edge_us - from_us;
        if (gap_us <= 0 || gap_us > PPS_GATE_TIMEOUT_US)
            return 0; // also: the ticks below are unambiguous
        const uint32_t gap_ticks = in.ticks - from_ticks; // modulo arithmetic handles the 32 bit wrap
        const double rate = rate_known ? 1.0 + in.rate_ppm * 1e-6 : 1.0;
        const double seconds = static_cast<double>(gap_ticks) / (in.hz * rate);
        if (!(seconds >= 0.5 && seconds < 3.5))
            return 0;
        const uint8_t whole = static_cast<uint8_t>(seconds + 0.5);
        const double off_us = (seconds - whole) * 1e6;
        const double limit_us = PPS_GATE_INTERVAL_US + (rate_known ? 0.0 : PPS_GATE_UNKNOWN_RATE_PPM * whole);
        return (off_us <= limit_us && off_us >= -limit_us) ? whole : 0;
    }

    bool phase_within(const pps_edge_input_t &in, int64_t limit_us)
    {
        return in.phase_ns <= limit_us * 1000 && in.phase_ns >= -limit_us * 1000;
    }
} // namespace

bool pps_edge_gate_timeout(pps_edge_gate_t &g, int64_t now_us)
{
    if (!g.alive || now_us - g.last_us <= PPS_GATE_TIMEOUT_US)
        return false;
    g.alive = false;
    g.locked = false;
    g.clock_set = false;
    return true;
}

int64_t pps_edge_gate_wait_us(const pps_edge_gate_t &g, int64_t now_us, int64_t max_us)
{
    if (!g.alive)
        return max_us;
    const int64_t left_us = g.last_us + PPS_GATE_TIMEOUT_US + 1 - now_us;
    return left_us < 1 ? 1 : (left_us < max_us ? left_us : max_us);
}

bool pps_edge_gate_drop(pps_edge_gate_t &g)
{
    const bool was_alive = g.alive;
    g.alive = false;
    g.locked = false;
    g.clock_set = false;
    g.candidates = 0;
    g.loose_candidates = 0;
    return was_alive;
}

void pps_edge_gate_clock_set(pps_edge_gate_t &g)
{
    g.clock_set = true;
}

pps_edge_result_t pps_edge_gate_check(pps_edge_gate_t &g, const pps_edge_input_t &in)
{
    const auto use = [&](bool restart, uint8_t seconds, bool reacquired, bool rate_wrong) -> pps_edge_result_t
    {
        const pps_edge_result_t result{pps_edge_verdict_t::used, restart, restart ? uint8_t{0} : seconds, reacquired, rate_wrong};
        g.last_us = in.edge_us;
        g.last_ticks = in.ticks;
        g.alive = true;
        if (restart)
            g.clock_set = false;
        return result;
    };
    const auto reject = [](pps_edge_verdict_t verdict) -> pps_edge_result_t { return {verdict, false, 0, false, false}; };

    pps_edge_verdict_t odd = pps_edge_verdict_t::interval;
    if (g.locked)
    {
        const uint8_t seconds = whole_seconds(g.last_us, g.last_ticks, in, in.rate_valid);
        if (seconds != 0)
        {
            if (!(in.phase_known && g.clock_set) || phase_within(in, PPS_GATE_LOCKED_PHASE_US))
            {
                g.candidates = 0;
                g.loose_candidates = 0;
                return use(false, seconds, false, false);
            }
            odd = pps_edge_verdict_t::phase;
        }
    }

    // Not an edge of the followed PPS (or none is followed): count the consistent edges in a row
    if (in.time_set && !in.gnss_valid)
    {
        g.candidates = 0;
        g.loose_candidates = 0;
        return reject(pps_edge_verdict_t::no_gnss);
    }
    const uint8_t seconds = g.candidates != 0 ? whole_seconds(g.candidate_us, g.candidate_ticks, in, in.rate_valid) : uint8_t{0};
    if (seconds == 0)
        g.candidates = 1;
    else if (g.candidates < PPS_GATE_REACQUIRE_EDGES)
        ++g.candidates;
    if (g.loose_candidates == 0 || whole_seconds(g.candidate_us, g.candidate_ticks, in, false) == 0)
        g.loose_candidates = 1;
    else if (g.loose_candidates < PPS_GATE_WRONG_RATE_EDGES)
        ++g.loose_candidates;
    const bool rate_wrong = g.candidates < PPS_GATE_REACQUIRE_EDGES && g.loose_candidates >= PPS_GATE_WRONG_RATE_EDGES;
    const bool enough = g.candidates >= PPS_GATE_REACQUIRE_EDGES || rate_wrong;
    // The estimators go on when the previous edge of the count was used as well (only before the first lock)
    const bool restart = seconds == 0 || !g.candidate_used || rate_wrong;
    g.candidate_us = in.edge_us;
    g.candidate_ticks = in.ticks;
    g.candidate_used = false;
    if (g.locked)
        return reject(odd);

    if (in.time_set)
    {
        if (!enough)
            return reject(pps_edge_verdict_t::reacquire);
        if (!in.gnss_trusted)
            return reject(pps_edge_verdict_t::no_gnss);
        if (in.phase_known && !phase_within(in, PPS_GATE_RESTART_PHASE_US))
            return reject(pps_edge_verdict_t::phase);
    }
    g.candidate_used = true;
    g.locked = enough;
    return use(restart, seconds, in.time_set && restart, rate_wrong);
}
