// ESP32 Time Server host tests: which PPS edges the clock discipline uses (main/custom/pps_edge_gate.cpp)
#define TEST_NAME "pps_edge_gate_test"
#include "check.h"

#include "custom/pps_edge_gate.h"

#include <cmath>
#include <random>

namespace
{
    using verdict = pps_edge_verdict_t;
    constexpr double HZ = 80e6;

    // The PPS task around the gate: edges at true times (s) seen by a crystal that is off by ppm. The frequency
    // estimate is there after 4 s of used edges, the clock is set by every used edge once the time is set.
    struct sim_t
    {
        pps_edge_gate_t gate;
        double ppm = -35.5;             // the test board: 35.5 ppm slow
        uint64_t tick_offset = 1000000; // of the capture counter
        bool time_set = true;
        bool gnss_valid = true;
        bool gnss_trusted = true;
        bool rate_valid = false;
        double rate_ppm = 0.0;
        double estimate_from = -1.0; // time of the first edge of the estimators
        bool clock_valid = false;
        double clock_off_s = 0.0; // served clock - true time
        int timeouts = 0;
        double last_timeout = 0.0;
        double last_used = 0.0;
        uint32_t count[PPS_EDGE_VERDICTS] = {};
        int restarts = 0;
        int reacquired = 0;
        int rate_wrong = 0;
        uint8_t last_seconds = 0;

        int64_t local_us(double t) const { return std::llround(t * 1e6 * (1.0 + ppm * 1e-6)) + 5000000; }

        void wait_until(double t) // the task wakes up at t without an edge
        {
            if (pps_edge_gate_timeout(gate, local_us(t)))
            {
                ++timeouts;
                last_timeout = t;
            }
        }

        // isr_late_us: jitter of the time of the edge (late interrupts: pps_edge_anchor_test.cpp)
        verdict edge(double t, double isr_late_us = 3.0)
        {
            const int64_t us = local_us(t) + std::llround(isr_late_us);
            if (pps_edge_gate_timeout(gate, us))
            {
                ++timeouts;
                last_timeout = t;
            }
            const uint32_t ticks = static_cast<uint32_t>(tick_offset + static_cast<uint64_t>(std::llround(t * HZ * (1.0 + ppm * 1e-6))));
            const double clock = t + clock_off_s;
            const int64_t phase_ns = std::llround((clock - std::round(clock)) * 1e9);
            const pps_edge_result_t r = pps_edge_gate_check(gate, {us, ticks, HZ, rate_ppm, rate_valid, time_set, gnss_valid,
                                                                   gnss_trusted, clock_valid, phase_ns});
            ++count[static_cast<size_t>(r.verdict)];
            if (r.verdict != verdict::used)
            {
                CHECK(!r.restart && !r.reacquired && !r.rate_wrong && r.seconds == 0);
                return r.verdict;
            }
            if (r.rate_wrong)
            {
                ++rate_wrong;
                rate_valid = false;
            }
            reacquired += r.reacquired;
            if (r.restart)
            {
                ++restarts;
                estimate_from = t;
                CHECK(r.seconds == 0);
            }
            else
            {
                CHECK(r.seconds == static_cast<uint8_t>(std::lround(t - last_used)));
                if (t - estimate_from > 3.9)
                {
                    rate_valid = true;
                    rate_ppm = ppm;
                }
            }
            last_seconds = r.seconds;
            last_used = t;
            if (time_set)
            {
                clock_valid = true;
                clock_off_s = std::round(t) - t; // the edge is a whole second
                pps_edge_gate_clock_set(gate);
            }
            return r.verdict;
        }

        uint32_t rejected() const
        {
            uint32_t sum = 0;
            for (size_t i = 1; i < PPS_EDGE_VERDICTS; ++i)
                sum += count[i];
            return sum;
        }
        uint32_t n(verdict v) const { return count[static_cast<size_t>(v)]; }
        int64_t clock_off_us() const { return std::llround(clock_off_s * 1e6); }
    };

    // Started like the board: edges before the time is set, set after the second one, then followed until `until`
    sim_t started(double ppm = -35.5, int until = 30)
    {
        sim_t s;
        s.ppm = ppm;
        s.time_set = false;
        CHECK(s.edge(1) == verdict::used);
        CHECK(s.edge(2) == verdict::used);
        s.time_set = true;
        for (int t = 3; t <= until; ++t)
            CHECK(s.edge(t) == verdict::used);
        return s;
    }
} // namespace

void run_tests()
{
    std::mt19937 g(166);

    // Start: the first edge after the time was set is used, the estimators run from the very first edge on (the
    // frequency estimate comes no later than without the gate), nothing is rejected, at any crystal error
    for (const double ppm : {-50.0, -35.5, 0.0, 35.5, 50.0, -199.0, 199.0})
    {
        sim_t s;
        s.ppm = ppm;
        s.time_set = false;
        CHECK(s.edge(1) == verdict::used);
        CHECK(!s.gate.locked);
        CHECK(s.edge(2) == verdict::used);
        s.time_set = true;
        CHECK(s.edge(3) == verdict::used);
        CHECK(s.gate.locked);
        CHECK(s.edge(4) == verdict::used);
        CHECK(!s.rate_valid);
        CHECK(s.edge(5) == verdict::used);
        CHECK(s.rate_valid && s.estimate_from == 1.0);
        CHECK(s.rejected() == 0 && s.restarts == 1 && s.reacquired == 0 && s.timeouts == 0);
    }
    // Normal operation for an hour with interrupt jitter: nothing rejected, no loss
    {
        sim_t s = started();
        for (int t = 31; t <= 3600; ++t)
        {
            s.wait_until(t - 0.001);
            CHECK(s.edge(t, static_cast<double>(g() % 60)) == verdict::used);
            CHECK(s.last_seconds == 1);
        }
        CHECK(s.rejected() == 0 && s.timeouts == 0 && s.restarts == 1 && s.reacquired == 0);
    }
    // A single glitch anywhere in the second: rejected, the edges around it are used, nothing restarts
    for (const double at : {0.00001, 0.1, 0.4, 0.5, 0.6, 0.9, 0.9999})
    {
        sim_t s = started();
        CHECK(s.edge(30 + at) == verdict::interval);
        CHECK(s.edge(31) == verdict::used);
        CHECK(s.last_seconds == 1);
        CHECK(s.edge(32) == verdict::used);
        CHECK(s.rejected() == 1 && s.restarts == 1 && s.timeouts == 0 && s.clock_off_us() == 0);
    }
    // The good edge replaced by one that is off (more than 50 us): the next good one is used
    for (const double off : {-0.04, -0.0001, 0.0001, 0.04})
    {
        sim_t s = started();
        CHECK(s.edge(31 + off) == verdict::interval);
        CHECK(s.edge(32) == verdict::used);
        CHECK(s.last_seconds == 2);
        CHECK(s.rejected() == 1 && s.restarts == 1);
    }
    // A burst of glitches in one second (the old rule used the 4th), also ones that come every second between the edges:
    // all rejected, every good edge used
    {
        sim_t s = started();
        for (int i = 1; i <= 50; ++i)
            CHECK(s.edge(30 + i * 0.0193) == verdict::interval);
        CHECK(s.edge(31) == verdict::used);
        for (int t = 31; t < 60; ++t)
        {
            CHECK(s.edge(t + 0.3) == verdict::interval);
            CHECK(s.edge(t + 1) == verdict::used);
        }
        CHECK(s.restarts == 1 && s.timeouts == 0 && s.reacquired == 0 && s.clock_off_us() == 0);
    }
    // Missing pulses: 1 or 2 (intervals of 2 and 3 s) go on without a loss, also before the rate is known
    {
        sim_t s = started();
        CHECK(s.edge(32) == verdict::used);
        CHECK(s.last_seconds == 2);
        s.wait_until(33.5);
        s.wait_until(34.9);
        CHECK(s.edge(35) == verdict::used);
        CHECK(s.last_seconds == 3);
        CHECK(s.rejected() == 0 && s.timeouts == 0 && s.restarts == 1);
        for (const double ppm : {-50.0, 50.0})
        {
            sim_t e = started(ppm, 3);
            CHECK(!e.rate_valid);
            CHECK(e.edge(6) == verdict::used);
            CHECK(e.rejected() == 0 && e.restarts == 1);
        }
    }
    // 3 missing pulses (4 s): a loss at 3.5 s, followed again with the third edge
    {
        sim_t s = started();
        s.wait_until(33.4999);
        CHECK(s.timeouts == 0);
        s.wait_until(33.501);
        CHECK(s.timeouts == 1);
        CHECK(s.edge(34) == verdict::reacquire);
        CHECK(s.edge(35) == verdict::reacquire);
        CHECK(s.edge(36) == verdict::used);
        CHECK(s.reacquired == 1 && s.restarts == 2 && s.timeouts == 1);
        CHECK(s.edge(37) == verdict::used);
        CHECK(s.edge(38) == verdict::used);
    }
    // The case of 2026-12-19: the first edge after a dropout is 40 ms late. It is not used and the clock does not move
    for (const double off : {-0.3, -0.04, 0.0002, 0.04, 0.3})
    {
        sim_t s = started();
        s.wait_until(34);
        CHECK(s.timeouts == 1);
        CHECK(s.edge(35 + off) == verdict::reacquire);
        CHECK(s.edge(36) == verdict::reacquire);
        CHECK(s.edge(37) == verdict::reacquire);
        CHECK(s.clock_off_us() == 0);
        CHECK(s.edge(38) == verdict::used);
        CHECK(s.clock_off_us() == 0 && s.reacquired == 1 && s.timeouts == 1);
    }
    // Two edges at the same wrong place, then good ones: still not used
    {
        sim_t s = started();
        s.wait_until(40);
        CHECK(s.edge(41.04) == verdict::reacquire);
        CHECK(s.edge(42.04) == verdict::reacquire);
        CHECK(s.edge(43) == verdict::reacquire);
        CHECK(s.edge(44) == verdict::reacquire);
        CHECK(s.edge(45) == verdict::used);
        CHECK(s.clock_off_us() == 0);
    }
    // A PPS that really moved (by less than 250 ms): held on the old one for 3.5 s, one loss, then followed. No loop: the
    // offset is a legitimate one and the following edges are used
    for (const double off : {-0.2, -0.002, -0.0001, 0.0001, 0.002, 0.2})
    {
        sim_t s = started();
        int used_at = 0;
        for (int t = 31; t <= 60; ++t)
            if (s.edge(t + off) == verdict::used && used_at == 0)
                used_at = t;
        CHECK(used_at == 34);
        CHECK(s.timeouts == 1 && s.reacquired == 1 && s.restarts == 2);
        CHECK(s.rejected() == 3); // 31, 32, 33
        CHECK(s.clock_off_us() == -std::llround(off * 1e6));
    }
    // Moved by more than 250 ms: never followed while the clock is valid (the server stays in holdover), at once when the
    // clock was set by the GNSS time sync
    {
        sim_t s = started();
        for (int t = 31; t <= 60; ++t)
            CHECK(s.edge(t + 0.3) != verdict::used);
        CHECK(s.n(verdict::phase) == 27); // from the 4th on
        CHECK(s.timeouts == 1);
        s.clock_valid = false;
        CHECK(s.edge(61.3) == verdict::used);
        CHECK(s.edge(62.3) == verdict::used);
    }
    // Rejected edges do not delay the timeout, and it comes once: 20 random edges per second instead of the PPS
    {
        sim_t s = started();
        double t = 30;
        while (t < 90)
        {
            // the task waits at most until the timeout
            const int64_t wait_us = pps_edge_gate_wait_us(s.gate, s.local_us(t), 1000000);
            CHECK(wait_us >= 1 && wait_us <= 1000000);
            const double next = t + 0.001 + (g() % 100000) * 1e-6;
            if (t + wait_us * 1e-6 < next)
            {
                t += wait_us * 1e-6 + 2e-6;
                s.wait_until(t);
                continue;
            }
            t = next;
            if (std::fabs(t - std::round(t)) > 0.001)
                CHECK(s.edge(t) != verdict::used);
        }
        CHECK(s.timeouts == 1);
        CHECK(s.last_timeout > 33.4998 && s.last_timeout < 33.51);
        // the wait before a loss ends with the timeout, after it nothing is due
        CHECK(pps_edge_gate_wait_us(s.gate, s.local_us(t), 1000000) == 1000000);
        // the PPS is back: the third edge
        CHECK(s.edge(100) == verdict::reacquire);
        CHECK(s.edge(101) == verdict::reacquire);
        CHECK(s.edge(102) == verdict::used);
        CHECK(s.timeouts == 1);
    }
    // The wait
    {
        sim_t s = started();
        const int64_t at = s.gate.last_us;
        CHECK(pps_edge_gate_wait_us(s.gate, at, 1000000) == 1000000);
        CHECK(pps_edge_gate_wait_us(s.gate, at + 3000000, 1000000) == 500001);
        CHECK(!pps_edge_gate_timeout(s.gate, at + 3500000));
        CHECK(pps_edge_gate_wait_us(s.gate, at + 3500000, 1000000) == 1);
        CHECK(pps_edge_gate_wait_us(s.gate, at + 9000000, 1000000) == 1);
        CHECK(pps_edge_gate_timeout(s.gate, at + 3500001));
        CHECK(!pps_edge_gate_timeout(s.gate, at + 3500002));
        CHECK(!pps_edge_gate_timeout(s.gate, at + 90000000));
    }
    // Edges without GNSS time: the caller drops the PPS, no edge counts. After it the count runs within the time the GNSS
    // has to be valid again (5 s), so it costs nothing more
    {
        sim_t s = started();
        CHECK(pps_edge_gate_drop(s.gate));
        CHECK(!pps_edge_gate_drop(s.gate));
        s.gnss_valid = false;
        s.gnss_trusted = false;
        for (int t = 31; t <= 50; ++t)
            CHECK(s.edge(t) == verdict::no_gnss);
        CHECK(s.timeouts == 0); // the loss was handled by the caller
        s.gnss_valid = true;
        CHECK(s.edge(51) == verdict::reacquire);
        CHECK(s.edge(52) == verdict::reacquire);
        CHECK(s.edge(53) == verdict::no_gnss);
        CHECK(s.edge(54) == verdict::no_gnss);
        CHECK(s.edge(55) == verdict::no_gnss);
        s.gnss_trusted = true;
        CHECK(s.edge(56) == verdict::used);
        CHECK(s.reacquired == 1);
        // GNSS time lost while the edges are counted: from the start again
        s.wait_until(60);
        CHECK(s.edge(61) == verdict::reacquire);
        CHECK(s.edge(62) == verdict::reacquire);
        s.gnss_valid = false;
        CHECK(s.edge(63) == verdict::no_gnss);
        s.gnss_valid = true;
        CHECK(s.edge(64) == verdict::reacquire);
        CHECK(s.edge(65) == verdict::reacquire);
        CHECK(s.edge(66) == verdict::used);
    }
    // Wrap of the 32 bit capture counter at every place of the second, also within the count and with missing pulses
    for (int i = 0; i < 40; ++i)
    {
        sim_t s;
        s.tick_offset = (1ULL << 32) - static_cast<uint64_t>(HZ * (0.5 + i * 0.25));
        s.time_set = false;
        for (int t = 1; t <= 12; ++t)
        {
            s.time_set = t > 2;
            if (t == 6 || t == 9 || t == 10)
                continue;
            CHECK(s.edge(t) == verdict::used);
        }
        CHECK(s.rejected() == 0 && s.restarts == 1);
        s.wait_until(16);
        CHECK(s.edge(17) == verdict::reacquire);
        CHECK(s.edge(18) == verdict::reacquire);
        CHECK(s.edge(19) == verdict::used);
    }
    // A gap of one or more periods of the counter (53.687 s at 80 MHz) plus a whole second looks like 1 s in the ticks:
    // it is a loss, whether the timeout ran before or not, and such an edge does not fit the count either
    for (const int periods : {1, 2, 5})
    {
        const double period = 4294967296.0 / (HZ * (1.0 - 35.5e-6));
        sim_t s = started();
        CHECK(s.edge(30 + periods * period + 1) == verdict::reacquire);
        CHECK(s.timeouts == 1);
        pps_edge_gate_t raw = started().gate; // the gate alone, without the timeout call of the task
        const pps_edge_input_t in{raw.last_us + std::llround((periods * period + 1) * 1e6), raw.last_ticks + 80000000U, HZ, 0.0,
                                  true, true, true, true, false, 0};
        CHECK(pps_edge_gate_check(raw, in).verdict != verdict::used);
        sim_t c = started();
        c.wait_until(40);
        CHECK(c.edge(41) == verdict::reacquire);
        CHECK(c.edge(42) == verdict::reacquire);
        CHECK(c.edge(42 + periods * period + 1) == verdict::reacquire);
        CHECK(c.gate.candidates == 1);
    }
    // No rate estimate, crystal +-50 ppm (150 us in 3 s, three times the limit with a rate): losses in the first seconds
    for (const double ppm : {-50.0, 50.0})
    {
        sim_t s = started(ppm, 4);
        CHECK(!s.rate_valid);
        s.wait_until(8);
        CHECK(s.timeouts == 1);
        CHECK(s.edge(9) == verdict::reacquire);
        CHECK(s.edge(12) == verdict::reacquire); // 3 s
        CHECK(s.edge(14) == verdict::used);      // 2 s
        CHECK(s.edge(17) == verdict::used);
        CHECK(s.rejected() == 2);
        // still an odd edge: 1 ms off
        CHECK(s.edge(18.001) == verdict::interval);
    }
    // The known rate is kept over a loss: an edge 100 us off does not fit
    {
        sim_t s = started(50.0);
        s.wait_until(40);
        CHECK(s.edge(41) == verdict::reacquire);
        CHECK(s.edge(42.0001) == verdict::reacquire);
        CHECK(s.gate.candidates == 1);
    }
    // Phase of more than 1 ms while followed (the clock is off although the interval fits): rejected, and when it stays
    // the loss and the count decide, with the limit of 250 ms: used again, no loop
    for (const double off : {-0.2, -0.0011, 0.0011, 0.2})
    {
        sim_t s = started();
        s.clock_off_s = off;
        CHECK(s.edge(31) == verdict::phase);
        CHECK(s.edge(32) == verdict::phase);
        CHECK(s.edge(33) == verdict::phase);
        CHECK(s.edge(34) == verdict::used);
        CHECK(s.timeouts == 1 && s.reacquired == 1);
        CHECK(s.edge(35) == verdict::used);
    }
    {
        sim_t s = started();
        s.clock_off_s = 0.0009;
        CHECK(s.edge(31) == verdict::used);
    }
    // The clock was set by the GNSS time sync (not valid until the next used edge), also with an offset: the PPS stays
    // followed. A clock that an edge of this lock did not set yet is not a reason to reject either
    {
        sim_t s = started();
        s.clock_valid = false;
        s.clock_off_s = 0.1;
        CHECK(s.edge(31) == verdict::used);
        CHECK(s.edge(32) == verdict::used);
        s.gate.clock_set = false;
        s.clock_off_s = 0.1;
        CHECK(s.edge(33) == verdict::used);
        CHECK(s.rejected() == 0 && s.restarts == 1);
    }
    // Before the time is set every edge is used while none is followed, and glitches do not matter; the first edge after
    // the time was set is only used when the count is complete
    {
        sim_t s;
        s.time_set = false;
        CHECK(s.edge(1) == verdict::used);
        CHECK(s.edge(1.3) == verdict::used);
        CHECK(s.edge(2) == verdict::used);
        CHECK(s.restarts == 3 && !s.gate.locked);
        s.time_set = true;
        CHECK(s.edge(3) == verdict::reacquire);
        CHECK(s.edge(4) == verdict::used);
        CHECK(s.clock_off_us() == 0);
        // a long wait for the time: followed, a glitch does not restart the estimators
        sim_t w;
        w.time_set = false;
        for (int t = 1; t <= 40; ++t)
            CHECK(w.edge(t) == verdict::used);
        CHECK(w.edge(40.2) == verdict::interval);
        w.time_set = true;
        CHECK(w.edge(41) == verdict::used);
        CHECK(w.restarts == 1);
    }
    // A learned rate that is wrong: no edge fits it, but the rate is forgotten after 10 edges that fit each other, and the
    // PPS is followed; before the time is set as well
    for (const bool time_set : {true, false})
    {
        sim_t s = started();
        s.time_set = time_set;
        s.clock_valid = time_set;
        s.rate_ppm = 40.0; // 75 ppm wrong
        int used_at = 0;
        for (int t = 31; t <= 60; ++t)
        {
            const bool used = s.edge(t) == verdict::used;
            if (used && s.rate_wrong != 0 && used_at == 0)
                used_at = t;
            if (used_at != 0)
                CHECK(used);
        }
        CHECK(s.rate_wrong == 1 && used_at == 40);
        CHECK(s.rate_valid && std::fabs(s.rate_ppm + 35.5) < 0.1);
    }
    // Random glitches for a day with dropouts, 1 to 5 per second: no wrong edge is ever used while the PPS is there
    // (none within 50 us of a second), the good ones are
    {
        sim_t s = started();
        uint32_t good = 0;
        for (int t = 31; t <= 86400; ++t)
        {
            const int glitches = g() % 20 == 0 ? 1 + static_cast<int>(g() % 5) : 0;
            for (int i = 0; i < glitches; ++i)
                CHECK(s.edge(t - 1 + 0.001 + (i + (g() % 1000) * 0.00099) * 0.998 / glitches) != verdict::used);
            if (t % 5000 < 10) // a dropout of 10 s
                continue;
            good += s.edge(t) == verdict::used;
        }
        CHECK(s.clock_off_us() == 0);
        CHECK(s.timeouts == 17 && s.reacquired == 17); // every dropout: one loss, followed again once
        CHECK(good > 86400 - 31 - 17 * 10 - 17 * 20);
    }
    // 200000 random inputs: the state stays within its limits
    {
        pps_edge_gate_t r;
        int64_t us = 0;
        for (int i = 0; i < 200000; ++i)
        {
            us += static_cast<int64_t>(g() % 5000000) - 100000;
            const pps_edge_input_t in{us, static_cast<uint32_t>(g()), HZ, static_cast<double>(g() % 400) - 200.0, (g() & 1) != 0,
                                      (g() & 7) != 0, (g() & 7) != 0, (g() & 1) != 0, (g() & 1) != 0,
                                      static_cast<int64_t>(g() % 1000000000) - 500000000};
            pps_edge_gate_timeout(r, us);
            const pps_edge_result_t e = pps_edge_gate_check(r, in);
            CHECK(static_cast<size_t>(e.verdict) < PPS_EDGE_VERDICTS && e.seconds <= 3);
            CHECK(e.verdict != verdict::used || r.last_us == us);
            CHECK(r.candidates <= PPS_GATE_REACQUIRE_EDGES && r.loose_candidates <= PPS_GATE_WRONG_RATE_EDGES);
            CHECK(!r.locked || r.alive);
        }
    }
}
