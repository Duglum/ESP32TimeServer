// ESP32 Time Server host tests: the local time of a PPS edge from its capture ticks (main/custom/pps_edge_anchor.cpp), alone
// and together with the edge gate (main/custom/pps_edge_gate.cpp) as in pps_discipline_task(), with late interrupts
#define TEST_NAME "pps_edge_anchor_test"
#include "check.h"

#include "custom/pps_edge_anchor.h"
#include "custom/pps_edge_gate.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <functional>
#include <random>
#include <vector>

namespace
{
    constexpr uint32_t TICK_HZ = 80000000;
    constexpr double LATENCY_NS = 3000.0; // smallest interrupt latency

    // The anchor of 166f471 (main.cpp, sections 1 and 3 of pps_discipline_task()): the reference for bit identity, and to
    // show what a late interrupt did at a restart
    struct old_anchor_t
    {
        double d[64] = {}, sorted[64] = {};
        int count = 0, head = 0;
        int64_t ref = 0;
        uint64_t unwrapped = 0;
        uint32_t last_ticks = 0;

        pps_edge_time_t use(bool restart, uint32_t ticks, int64_t isr_local_ns)
        {
            if (restart)
            {
                unwrapped = 0;
                count = 0;
                head = 0;
            }
            else
                unwrapped += static_cast<uint32_t>(ticks - last_ticks);
            last_ticks = ticks;
            const double hz = TICK_HZ;
            const int64_t whole = static_cast<int64_t>(unwrapped / TICK_HZ) * 1000000000LL;
            const double rest = static_cast<double>(unwrapped % TICK_HZ) * 1e9 / hz;
            if (count == 0)
                ref = isr_local_ns - whole - llround(rest);
            const double v = static_cast<double>(isr_local_ns - whole - ref) - rest;
            d[head] = v;
            head = (head + 1) % 64;
            if (count < 64)
                count++;
            for (int i = 0; i < count; ++i)
                sorted[i] = d[i];
            std::sort(sorted, sorted + count);
            const int keep = std::max(1, (count * 3) / 4);
            double sum = 0.0;
            for (int i = 0; i < keep; ++i)
                sum += sorted[i];
            const double central = sum / keep;
            const double sub = rest + central;
            const int64_t sub_whole = llround(sub);
            return {whole + ref + sub_whole, sub - static_cast<double>(sub_whole), v - central};
        }
    };

    bool same_bits(double a, double b) { return std::bit_cast<uint64_t>(a) == std::bit_cast<uint64_t>(b); }

    // The PPS task: anchor, gate, frequency estimate, served (model) clock. Edges at true times (s); the crystal is off by
    // ppm; the interrupt of an edge is late by late_ms (on top of the latency and its jitter), the capture ticks are not.
    struct task_t
    {
        pps_edge_anchor_t anchor{};
        pps_edge_gate_t gate;
        old_anchor_t old;           // the old anchor, restarted where the old code did it: at every edge.restart
        double ppm = -35.5;
        uint64_t tick_zero = 123456789;
        std::mt19937 g{19};
        bool time_set = false;
        bool rate_valid = false;
        double rate_ppm = 0.0;
        double estimate_from = 0.0;
        double last_used = 0.0;
        bool model_valid = false;
        int64_t model_ns = 0;       // local time of the last used edge, served as a whole second
        double pps_off_s = 0.0;     // the PPS is this far off true time (a PPS that moved)
        uint32_t count[PPS_EDGE_VERDICTS] = {};
        int timeouts = 0;
        int restarts = 0;
        int reacquired = 0;
        double worst_us = 0.0;      // largest error of the served clock against the used edge
        double worst_old_us = 0.0;  // the same with the old anchor

        double local(double t) const { return t * 1e9 * (1.0 + ppm * 1e-6) + 7e9; }

        void idle(double t)
        {
            if (pps_edge_gate_timeout(gate, static_cast<int64_t>(local(t) / 1000.0)))
                ++timeouts;
        }

        bool edge(double t, double late_ms = 0.0)
        {
            const double edge_ns = local(t);
            const uint32_t ticks = static_cast<uint32_t>(tick_zero + static_cast<uint64_t>(llround(edge_ns * (TICK_HZ * 1e-9))));
            const int64_t isr = llround(edge_ns + LATENCY_NS + static_cast<double>(g() % 400) + late_ms * 1e6);
            const pps_edge_place_t place = pps_edge_anchor_place(anchor, ticks, isr, TICK_HZ);
            const int64_t now_us = place.local_ns / 1000;
            if (pps_edge_gate_timeout(gate, now_us))
                ++timeouts;
            const bool phase_known = place.known && model_valid;
            int64_t phase_ns = 0;
            if (phase_known)
            {
                const double since = static_cast<double>(place.local_ns - model_ns) / (1.0 + (rate_valid ? rate_ppm : 0.0) * 1e-6);
                phase_ns = llround(since - std::round(since / 1e9) * 1e9);
            }
            const pps_edge_result_t r = pps_edge_gate_check(gate, {now_us, ticks, static_cast<double>(TICK_HZ), rate_ppm, rate_valid,
                                                                   time_set, true, true, phase_known, phase_ns});
            ++count[static_cast<size_t>(r.verdict)];
            if (r.verdict != pps_edge_verdict_t::used)
                return false;
            reacquired += r.reacquired;
            const pps_edge_time_t at = pps_edge_anchor_use(anchor, place, ticks, isr, TICK_HZ);
            const pps_edge_time_t at_old = old.use(r.restart, ticks, isr);
            if (r.restart || !place.known)
            {
                ++restarts;
                estimate_from = t;
            }
            else if (t - estimate_from > 3.9)
            {
                rate_valid = true;
                rate_ppm = ppm;
            }
            last_used = t;
            if (time_set && pps_edge_anchor_confirmed(anchor))
            {
                model_valid = true;
                model_ns = at.ns;
                pps_edge_gate_clock_set(gate);
                worst_us = std::max(worst_us, std::fabs(static_cast<double>(at.ns) - edge_ns - LATENCY_NS) * 1e-3);
                worst_old_us = std::max(worst_old_us, std::fabs(static_cast<double>(at_old.ns) - edge_ns - LATENCY_NS) * 1e-3);
            }
            return true;
        }
        uint32_t rejected() const { return count[1] + count[2] + count[3] + count[4]; }
        void forget_worst() { worst_us = worst_old_us = 0.0; }
    };

    task_t started(int until = 100)
    {
        task_t s;
        for (int t = 1; t <= until; ++t)
        {
            s.time_set = t > 2;
            CHECK(s.edge(t));
        }
        CHECK(s.rejected() == 0 && s.timeouts == 0 && s.restarts == 1 && s.worst_us < 0.5);
        return s;
    }
    constexpr double LATES_MS[] = {5.0, 20.0, 40.0, 100.0};
} // namespace

void run_tests()
{
    std::mt19937 g(4);

    // Normal running: bit for bit the result of 166f471, from the first edge on, with jitter up to 6.5 us, missing pulses,
    // wraps of the counter, at the start and after a year of uptime
    for (const double uptime_s : {0.0, 31536000.0})
    {
        pps_edge_anchor_t a{};
        old_anchor_t old;
        double t = uptime_s + 5.0;
        for (int i = 0; i < 100000; ++i)
        {
            t += g() % 50 == 0 ? 2 + static_cast<double>(g() % 2) : 1;
            const double edge_ns = std::fmod(t, 1e6) * 1e9 * (1.0 - 35.5e-6);
            const int64_t base = static_cast<int64_t>(t / 1e6) * static_cast<int64_t>(1e15 * (1.0 - 35.5e-6));
            const uint32_t ticks = static_cast<uint32_t>(static_cast<uint64_t>(base / 1000 * 80) + static_cast<uint64_t>(llround(edge_ns * 0.08)));
            const uint32_t x = g() % 1000;
            const int64_t jitter = x < 990 ? g() % 300 : g() % 6500;
            const int64_t isr = base + llround(edge_ns) + 3000 + jitter;
            const pps_edge_place_t place = pps_edge_anchor_place(a, ticks, isr, TICK_HZ);
            CHECK(place.known == (i > 0));
            const pps_edge_time_t n = pps_edge_anchor_use(a, place, ticks, isr, TICK_HZ);
            const pps_edge_time_t o = old.use(i == 0, ticks, isr);
            CHECK(n.ns == o.ns && same_bits(n.frac_ns, o.frac_ns) && same_bits(n.excess_ns, o.excess_ns));
            CHECK(a.unwrapped == old.unwrapped);
        }
        CHECK(a.count == PPS_ANCHOR_WINDOW);
    }
    // One late interrupt while the PPS is followed: the edge is used and the clock does not move
    for (const double late : LATES_MS)
    {
        task_t s = started();
        CHECK(s.edge(101, late));
        CHECK(s.edge(102));
        CHECK(s.rejected() == 0 && s.worst_us < 0.5);
    }
    // Many in a row (an upload: about 16 edges; also a minute and 5 minutes of it), each late by another time: none
    // rejected, no loss, and the clock does not move. The old anchor was pulled once more than a quarter of its window was
    // late
    for (const int run : {16, 60, 300})
    {
        task_t s = started();
        for (int t = 101; t <= 100 + run; ++t)
            CHECK(s.edge(t, 5.0 + static_cast<double>(s.g() % 95000) * 1e-3));
        CHECK(s.edge(101 + run));
        CHECK(s.rejected() == 0 && s.timeouts == 0 && s.restarts == 1 && s.worst_us < 0.5);
        CHECK(run < 60 || s.worst_old_us > 1000.0);
    }
    // ... with missing pulses between them, and right after the start (no rate estimate, few values in the window)
    {
        task_t s = started();
        for (const int t : {102, 105, 107, 110, 111})
            CHECK(s.edge(t, 60.0));
        CHECK(s.rejected() == 0 && s.timeouts == 0 && s.worst_us < 0.5);
        task_t e = started(3);
        for (int t = 4; t <= 20; ++t)
            CHECK(e.edge(t, 40.0));
        CHECK(e.rejected() == 0 && e.worst_us < 0.5);
    }
    // During the re-acquisition: the first, the second, the third edge or all of them late, and the edges after it. Followed
    // with the third, the clock at the right place at once. The old anchor took the interrupt time of the first used edge:
    // the clock was off by the whole delay
    for (const double late : LATES_MS)
        for (int which = 1; which <= 15; ++which)
        {
            task_t s = started();
            s.idle(104.5);
            CHECK(s.timeouts == 1);
            s.forget_worst();
            CHECK(!s.edge(105, (which & 1) != 0 ? late : 0.0));
            CHECK(!s.edge(106, (which & 2) != 0 ? late * 0.9 : 0.0));
            CHECK(s.edge(107, (which & 4) != 0 ? late : 0.0));
            CHECK(s.edge(108, (which & 8) != 0 ? late : 0.0));
            CHECK(s.edge(109));
            CHECK(s.reacquired == 1 && s.timeouts == 1 && s.restarts == 2 && s.worst_us < 0.5);
            if ((which & 4) != 0)
                CHECK(std::fabs(s.worst_old_us - late * 1000.0) < 10.0);
        }
    // The timeout counts from the edge, not from its late interrupt
    {
        task_t s = started();
        CHECK(s.edge(101, 100.0));
        s.idle(104.499);
        CHECK(s.timeouts == 0);
        s.idle(104.502);
        CHECK(s.timeouts == 1);
    }
    // 3 s after an edge, the interrupt 600 ms late (never seen, more than the 0.5 s of the limit): still no loss
    {
        task_t s = started();
        CHECK(s.edge(103, 600.0));
        CHECK(s.rejected() == 0 && s.timeouts == 0 && s.worst_us < 0.5);
    }
    // A wrong pulse is still rejected, late interrupt or not: 40 ms after a dropout, and between good edges
    for (const double late : {0.0, 40.0})
    {
        task_t s = started();
        s.idle(105);
        CHECK(!s.edge(105.04, late));
        CHECK(!s.edge(106, late));
        CHECK(!s.edge(107));
        CHECK(s.edge(108, late));
        CHECK(!s.edge(108.04, late));
        CHECK(s.edge(109, late));
        CHECK(s.reacquired == 1 && s.worst_us < 0.5);
    }
    // A late interrupt that makes up for a wrong pulse (the pulse 40 ms early, its interrupt 40 ms late: the interrupt time
    // fits) does not help it
    {
        task_t s = started();
        CHECK(!s.edge(100.96, 40.0));
        CHECK(s.edge(102));
        CHECK(s.worst_us < 0.5);
    }
    // A PPS that really moved by 5 ms, with every interrupt late: one loss, followed at its new place without an error of
    // the interrupt
    {
        task_t s = started();
        int used_at = 0;
        for (int t = 101; t <= 120; ++t)
            if (s.edge(t + 0.005, 20.0 + t % 7) && used_at == 0)
                used_at = t;
        CHECK(used_at == 104 && s.timeouts == 1 && s.reacquired == 1 && s.worst_us < 0.5);
    }
    // The first start during flash activity. Before the time is set nothing is served; one interrupt in time is enough, and
    // the clock is only set once two agree
    for (const double late : LATES_MS)
        for (int late_edges = 1; late_edges <= 6; ++late_edges)
        {
            task_t s;
            for (int t = 1; t <= 12; ++t)
            {
                s.time_set = t > 2;
                s.edge(t, t <= late_edges ? late + (t * 7) % 5 : 0.0);
                if (t > late_edges + 1)
                    CHECK(s.model_valid);
            }
            CHECK(s.rejected() == 0 && s.timeouts == 0 && s.restarts == 1 && s.worst_us < 0.5);
        }
    // Losses of up to 30 days: the periods of the capture counter (53.7 s) come from the interrupt time, late or not
    for (const double gap_s : {4.0, 53.0, 54.0, 107.0, 3600.0, 86400.0, 2592000.0})
        for (const double late : {0.0, 40.0, 100.0})
        {
            task_t s = started();
            s.idle(100 + std::min(gap_s, 3.9));
            s.model_valid = gap_s < 3600.0; // coasts for an hour at most
            s.forget_worst();
            s.edge(100 + gap_s, late);
            s.edge(101 + gap_s, late);
            CHECK(s.edge(102 + gap_s, late));
            CHECK(s.edge(103 + gap_s));
            CHECK(s.reacquired == 1 && s.restarts == 2 && s.worst_us < 0.5);
            CHECK(s.anchor.count > 60); // the window went on
        }
    // Ticks that do not belong to the timeline (no capture data): not known; when such an edge is used the timeline starts
    // again with it
    {
        task_t s = started();
        const int64_t isr = llround(s.local(101)) + 3000;
        const pps_edge_place_t p = pps_edge_anchor_place(s.anchor, s.anchor.last_ticks + 3 * TICK_HZ, isr, TICK_HZ);
        CHECK(!p.known && p.local_ns == isr);
        const pps_edge_time_t e = pps_edge_anchor_use(s.anchor, p, 5, isr, TICK_HZ);
        CHECK(e.ns == isr && s.anchor.count == 1 && s.anchor.unwrapped == 0 && !pps_edge_anchor_confirmed(s.anchor));
        const pps_edge_place_t q = pps_edge_anchor_place(s.anchor, 5 + TICK_HZ, isr + 1000000100, TICK_HZ);
        CHECK(q.known && q.unwrapped == TICK_HZ);
    }
    // The constant itself grew (not known to happen): learned again after 600 edges, not before
    {
        task_t s = started();
        int t = 101;
        for (; t < 101 + PPS_ANCHOR_RELEARN_EDGES - 1; ++t)
            CHECK(s.edge(t, 0.5));
        CHECK(s.worst_us < 0.5);
        for (; t < 110 + PPS_ANCHOR_RELEARN_EDGES; ++t)
            CHECK(s.edge(t, 0.5));
        CHECK(std::fabs(s.worst_us - 500.0) < 1.0);
    }
    // A day with flash activity at random times (runs of 1 to 20 late interrupts, 5 to 100 ms), dropouts and glitches: every
    // good edge used while the PPS is followed, and the clock never off
    {
        task_t s = started();
        int late_run = 0;
        int dropouts = 0;
        uint32_t glitches = 0;
        for (int t = 101; t <= 86400; ++t)
        {
            if (late_run == 0 && g() % 60 == 0)
                late_run = 1 + static_cast<int>(g() % 20);
            const double late = late_run > 0 ? 5.0 + static_cast<double>(g() % 95000) * 1e-3 : 0.0;
            late_run -= late_run > 0;
            const int into = t % 3000;
            if (into < 6)
            {
                dropouts += into == 5;
                continue;
            }
            CHECK(s.edge(t, late) == (into >= 8));
            if (into >= 8 && g() % 30 == 0)
            {
                ++glitches;
                CHECK(!s.edge(t + 0.11 + static_cast<double>(g() % 780) * 1e-3, late));
            }
        }
        CHECK(s.timeouts == dropouts && s.reacquired == dropouts && s.worst_us < 0.5);
        CHECK(s.count[static_cast<size_t>(pps_edge_verdict_t::phase)] == 0);
        CHECK(s.count[static_cast<size_t>(pps_edge_verdict_t::interval)] == glitches);
        CHECK(s.count[static_cast<size_t>(pps_edge_verdict_t::reacquire)] == 2U * static_cast<uint32_t>(dropouts));
        CHECK(s.worst_old_us > 5000.0);
    }
    // 200000 random inputs: no overflow, the window within its limits
    {
        pps_edge_anchor_t a{};
        int64_t isr = 0;
        for (int i = 0; i < 200000; ++i)
        {
            isr += static_cast<int64_t>(g()) * (g() % 100 == 0 ? 1000 : 1);
            const uint32_t ticks = static_cast<uint32_t>(g());
            const pps_edge_place_t p = pps_edge_anchor_place(a, ticks, isr, TICK_HZ);
            CHECK(p.known || p.local_ns == isr);
            if (g() % 4 != 0)
                pps_edge_anchor_use(a, p, ticks, isr, TICK_HZ);
            CHECK(a.count >= 0 && a.count <= PPS_ANCHOR_WINDOW && a.head >= 0 && a.head < PPS_ANCHOR_WINDOW);
            CHECK(a.late_run < PPS_ANCHOR_RELEARN_EDGES);
        }
    }
}
