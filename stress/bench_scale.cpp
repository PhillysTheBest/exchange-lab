// stress/bench_scale.cpp — Google Benchmark: how each critical path behaves from 10 to
// 10,000,000 elements. The question is the shape, not the headline number: a path that should
// be flat and grows, a single request that stalls the matching thread, or an allocation where
// there should be none.
//
// Every row reports, beside the time:
//   per_elem     time divided by the elements the path touched
//   allocs       heap allocations inside the timed region, per iteration
//   largest_B    the largest single allocation there, in bytes
//   p999_ns, max_ns   (churn rows) the slowest requests, which an average hides. A shared or
//                virtual machine adds its own pauses to max_ns; compare rows, not machines
//
// Build and run lines: stress/README.md.
#include "px/matching_engine.hpp"
#include "stress/alloc_watch.hpp"
#include "venue/venue.hpp"
#include "venue/wire.hpp"

#include <benchmark/benchmark.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

using namespace px;
using namespace px::venue;
using Clock = std::chrono::steady_clock;

namespace {

constexpr std::int64_t kMin = 10, kMax = 10'000'000;

void ignore(void*, const ExecEvent& e) {
    SeqNum seen = e.seq;
    benchmark::DoNotOptimize(seen);
}
const EventSink kIgnore(nullptr, ignore);

EngineConfig sized(std::uint64_t orders, std::uint64_t levels) {
    EngineConfig c;
    c.max_orders = static_cast<std::uint32_t>(orders + 1024);
    c.max_levels = static_cast<std::uint32_t>(levels + 1024);
    c.levels_per_side = static_cast<std::uint32_t>(levels + 1024);
    c.max_instruments = 1;
    return c;
}

// A bijection on [0, n) that defeats the prefetcher: orders are touched in no useful order.
std::uint64_t scatter(std::uint64_t i, std::uint64_t n) {
    std::uint64_t step = 0x9E3779B1u % n | 1;
    for (;; step += 2) { // n is a power of ten, so "coprime" means not a multiple of 5
        if (step % 5 != 0) break;
    }
    return (i * (step % n) + n / 3) % n;
}

// Times only what runs inside go(), and only its allocations.
class Meter {
public:
    explicit Meter(benchmark::State& s) : s_(s) {}
    template <typename Fn>
    void go(Fn&& fn) {
        const std::uint64_t a = stress::g_allocs.load(std::memory_order_relaxed);
        stress::g_largest.store(0, std::memory_order_relaxed);
        const auto t0 = Clock::now();
        fn();
        const auto t1 = Clock::now();
        allocs_ += stress::g_allocs.load(std::memory_order_relaxed) - a;
        largest_ = std::max(largest_, stress::g_largest.load(std::memory_order_relaxed));
        s_.SetIterationTime(std::chrono::duration<double>(t1 - t0).count());
    }
    void done(std::int64_t elements) {
        using C = benchmark::Counter;
        s_.counters["per_elem"] = C(static_cast<double>(elements), C::kIsIterationInvariantRate | C::kInvert);
        s_.counters["allocs"] = C(static_cast<double>(allocs_), C::kAvgIterations);
        s_.counters["largest_B"] = static_cast<double>(largest_);
    }

private:
    benchmark::State& s_;
    std::uint64_t allocs_ = 0, largest_ = 0;
};

struct Book {
    MatchingEngine e;
    Book(std::uint64_t orders, std::uint64_t levels) : e(sized(orders, levels)) { e.add_instrument("X", 1); }
    // n asks over `levels` prices. The worst price goes in first, so building is not itself quadratic.
    void fill(std::uint64_t n, std::uint64_t levels, OwnerId owner = 1) {
        for (std::uint64_t i = 0; i < n; ++i)
            e.process(limit_order(i, 0, owner, Side::Sell, static_cast<Price>(1000 + levels - i * levels / n), 10), kIgnore);
    }
};

// ---- the engine -------------------------------------------------------------

// n orders rest, over 1,000 prices.
void BM_Fill(benchmark::State& st) {
    const auto n = static_cast<std::uint64_t>(st.range(0));
    Meter m(st);
    for (auto _ : st) {
        Book b(n, 1000);
        m.go([&] { b.fill(n, 1000); });
        if (b.e.resting_orders() != n) st.SkipWithError("the book did not fill");
    }
    m.done(st.range(0));
}

// n orders cancelled in scattered order: a cache miss in the id map, the order and its queue.
void BM_CancelScattered(benchmark::State& st) {
    const auto n = static_cast<std::uint64_t>(st.range(0));
    Meter m(st);
    for (auto _ : st) {
        Book b(n, 1000);
        b.fill(n, 1000);
        m.go([&] { for (std::uint64_t i = 0; i < n; ++i) b.e.process(cancel_order(scatter(i, n), 0, 1), kIgnore); });
        if (b.e.resting_orders() != 0) st.SkipWithError("orders left behind");
    }
    m.done(st.range(0));
}

// One request, n fills: the longest the matching thread can be held by a single order.
void BM_OneOrderSweepsAll(benchmark::State& st) {
    const auto n = static_cast<std::uint64_t>(st.range(0));
    Meter m(st);
    for (auto _ : st) {
        Book b(n, 1000);
        b.fill(n, 1000);
        m.go([&] { b.e.process(market_order(n + 1, 0, 2, Side::Buy, std::numeric_limits<Qty>::max()), kIgnore); });
        if (b.e.resting_orders() != 0) st.SkipWithError("the sweep stopped early");
    }
    m.done(st.range(0));
}

// n price levels, then an order at the worst price and its cancel: the level index shifts all n.
void BM_WorstPriceLevel(benchmark::State& st) {
    const auto n = static_cast<std::uint64_t>(st.range(0));
    Book b(n, n);
    b.fill(n, n);
    const auto worst = static_cast<Price>(1000 + n + 5);
    Meter m(st);
    for (auto _ : st) {
        m.go([&] {
            b.e.process(limit_order(n + 1, 0, 1, Side::Sell, worst, 1), kIgnore);
            b.e.process(cancel_order(n + 1, 0, 1), kIgnore);
        });
    }
    if (b.e.live_levels() != n) st.SkipWithError("the level index is wrong");
    m.done(st.range(0));
}

// n orders resting while old ones are replaced by new ids. The mean should be flat apart from
// cache misses; the tail shows any clean-up the id map does in one go.
void BM_Churn(benchmark::State& st) {
    const auto n = static_cast<std::uint64_t>(st.range(0));
    constexpr std::uint64_t kOps = 200'000;
    Book b(n + 1, 1000);
    b.fill(n, 1000);
    std::vector<OrderId> live(n);
    for (std::uint64_t i = 0; i < n; ++i) live[i] = i;
    std::vector<std::uint32_t> ns(kOps);
    OrderId next = n;
    std::uint64_t at = 0;
    Meter m(st);
    for (auto _ : st) {
        m.go([&] {
            for (std::uint64_t i = 0; i < kOps; ++i) {
                OrderId& slot = live[scatter(at++ % n, n)];
                const auto t0 = Clock::now();
                b.e.process(cancel_order(slot, 0, 1), kIgnore);
                ++next;
                b.e.process(limit_order(next, 0, 1, Side::Sell, static_cast<Price>(1001 + next % 1000), 10), kIgnore);
                ns[i] = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
                slot = next;
            }
        });
    }
    if (b.e.resting_orders() != n) st.SkipWithError("the churn lost an order");
    std::sort(ns.begin(), ns.end());
    m.done(kOps);
    st.counters["p999_ns"] = ns[kOps - kOps / 1000];
    st.counters["max_ns"] = ns.back();
}

// FlatOrderMap::index_of run backwards: the id whose hash is i << 32, so every one has bucket 0.
std::uint64_t colliding_id(std::uint64_t i) {
    const auto unmultiply = [](std::uint64_t x, std::uint64_t by) {
        std::uint64_t inverse = 1; // of `by`, modulo 2^64, by Newton's method
        for (int k = 0; k < 6; ++k) inverse *= 2 - by * inverse;
        return x * inverse;
    };
    const auto unshift = [](std::uint64_t x, int by) {
        std::uint64_t y = x;
        for (int k = 0; k < 64; k += by) y = x ^ (y >> by);
        return y;
    };
    std::uint64_t x = unshift(i << 32, 31);
    x = unshift(unmultiply(x, 0x94d049bb133111ebull), 27);
    return unshift(unmultiply(x, 0xbf58476d1ce4e5b9ull), 30);
}

// n orders whose ids a client chose so that they all land in one bucket of the id map, then a
// cancel of the last. Ids come from outside and the map's hash is fixed and public, so this is a
// thing a client can do. A row costs n * n / 2 probes to set up, so it stops at 10,000.
void BM_HostileIds(benchmark::State& st) {
    const auto n = static_cast<std::uint64_t>(st.range(0));
    Book b(n + 1, 1000);
    for (std::uint64_t i = 1; i <= n; ++i)
        b.e.process(limit_order(colliding_id(i), 0, 1, Side::Sell, static_cast<Price>(1000 + i % 1000), 10), kIgnore);
    Meter m(st);
    for (auto _ : st) {
        m.go([&] {
            b.e.process(cancel_order(colliding_id(n), 0, 1), kIgnore);
            b.e.process(limit_order(colliding_id(n), 0, 1, Side::Sell, 1000, 10), kIgnore);
        });
    }
    if (b.e.resting_orders() != n) st.SkipWithError("the book did not fill");
    m.done(1);
}

// ---- the venue --------------------------------------------------------------

struct Rig {
    MatchingEngine e;
    Venue v;
    std::uint64_t cseq = 0;
    explicit Rig(std::uint64_t n) : e(sized(n, 1000)), v((e.add_instrument("X", 1), e), 1, RiskLimits{}, "", nullptr, nullptr) {}
    void fill(std::uint64_t n, OwnerId owner) {
        for (std::uint64_t i = 0; i < n; ++i) {
            ++cseq;
            (void)v.submit(0, cseq, limit_order(cseq, 0, owner, Side::Sell, static_cast<Price>(1000 + i % 1000), 10));
        }
    }
};

// The kill switch on an owner with ONE order while n other orders rest.
void BM_KillOneOrderAmong(benchmark::State& st) {
    const auto n = static_cast<std::uint64_t>(st.range(0));
    Rig r(n + 1);
    r.fill(n, 1);
    Meter m(st);
    for (auto _ : st) {
        r.v.revive(2);
        r.fill(1, 2);
        m.go([&] { (void)r.v.kill(2); });
    }
    if (r.e.resting_orders() != n) st.SkipWithError("the kill took the wrong orders");
    m.done(1);
}

// The kill switch on an owner with all n of them, in one command.
void BM_KillAll(benchmark::State& st) {
    const auto n = static_cast<std::uint64_t>(st.range(0));
    Meter m(st);
    for (auto _ : st) {
        Rig r(n);
        r.fill(n, 1);
        m.go([&] { (void)r.v.kill(1); });
        if (r.e.resting_orders() != 0) st.SkipWithError("orders survived the kill");
    }
    m.done(st.range(0));
}

// n journal records checked, decoded and replayed: how long a restart or a takeover takes.
void BM_Recover(benchmark::State& st) {
    const auto n = static_cast<std::uint64_t>(st.range(0));
    std::vector<std::uint8_t> file(kJournalHeaderBytesV2 + n * kJournalRecordBytesV2);
    detail::encode_header_v2(file.data(), 7);
    for (std::uint64_t i = 0; i < n; ++i) { // half rest, half are cancelled again: the book stays small
        JournalEntry e;
        e.in_seq = i + 1;
        e.cmd.session = 0;
        e.cmd.client_seq = i + 1;
        e.cmd.req = i % 2 ? cancel_order(i, 0, 1) : limit_order(i + 1, 0, 1, Side::Sell, static_cast<Price>(1000 + i % 100), 10);
        detail::encode_entry_v2(file.data() + kJournalHeaderBytesV2 + i * kJournalRecordBytesV2, e);
    }
    Meter m(st);
    for (auto _ : st) {
        MatchingEngine e(sized(1024, 1000));
        e.add_instrument("X", 1);
        Sequencer seq(1);
        RiskGate risk{RiskLimits{}};
        DurableEngine durable(e, "");
        Publisher pub(nullptr, nullptr);
        Transition tr(risk, durable, pub, nullptr);
        bool ok = true;
        m.go([&] {
            std::vector<JournalEntry> all;
            const std::uint64_t cfg = 7;
            ok = detail::scan_v2(file.data(), file.size(), &cfg, 0, 0, all).status == OpenStatus::Ok;
            for (const JournalEntry& entry : all) ok = ok && apply_committed(seq, tr, entry);
        });
        if (!ok || seq.in_seq() != n) st.SkipWithError("the journal did not replay");
    }
    m.done(st.range(0));
}

// ---- the wire ---------------------------------------------------------------

// A backlog of n heartbeats arriving in one read.
void BM_ReadBacklog(benchmark::State& st) {
    std::vector<std::uint8_t> bytes;
    for (std::int64_t i = 0; i < st.range(0); ++i) frame_heartbeat(bytes);
    Meter m(st);
    for (auto _ : st) {
        FrameReader rd;
        std::int64_t got = 0;
        m.go([&] {
            rd.feed(bytes.data(), bytes.size());
            for (Frame f; rd.next(f);) ++got;
        });
        if (got != st.range(0)) st.SkipWithError("frames lost");
    }
    m.done(st.range(0));
}

// n reads that each end one byte into a frame, which keeps the reader from ever emptying.
void BM_ReadNeverDrained(benchmark::State& st) {
    std::vector<std::uint8_t> two;
    frame_heartbeat(two);
    frame_heartbeat(two);
    Meter m(st);
    for (auto _ : st) {
        FrameReader rd;
        rd.feed(two.data(), 1);
        std::int64_t got = 0;
        m.go([&] {
            for (std::int64_t i = 0; i < st.range(0); ++i) {
                rd.feed(two.data() + 1, 3);
                for (Frame f; rd.next(f);) ++got;
            }
        });
        if (got != st.range(0)) st.SkipWithError("frames lost");
    }
    m.done(st.range(0));
}

#define PX_SCALE(fn) BENCHMARK(fn)->RangeMultiplier(10)->Range(kMin, kMax)->UseManualTime()
PX_SCALE(BM_Fill)->MinTime(0.02);
PX_SCALE(BM_CancelScattered)->MinTime(0.02);
PX_SCALE(BM_OneOrderSweepsAll)->MinTime(0.02);
PX_SCALE(BM_WorstPriceLevel)->MinTime(0.02);
PX_SCALE(BM_Churn)->MinTime(0.02);
BENCHMARK(BM_HostileIds)->RangeMultiplier(10)->Range(kMin, 10'000)->UseManualTime()->MinTime(0.02);
PX_SCALE(BM_KillOneOrderAmong)->Iterations(20); // most of its time is untimed setup
PX_SCALE(BM_KillAll)->MinTime(0.02);
PX_SCALE(BM_Recover)->MinTime(0.02);
PX_SCALE(BM_ReadBacklog)->MinTime(0.02);
PX_SCALE(BM_ReadNeverDrained)->MinTime(0.02);

} // namespace

BENCHMARK_MAIN();
