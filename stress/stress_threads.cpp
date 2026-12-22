// stress/stress_threads.cpp — contention, create/destroy churn and exhaustion on 32+ threads.
//
// usage: stress_threads [THREADS=32] [SCALE=1] [SCENARIO]
//
//   rings     THREADS/2 producer-consumer pairs on SpscRings of capacity 1, 2 and 64, every
//             payload word checked, so a torn or reordered slot is seen
//   merge     THREADS sessions pushing resends, gaps and boundary orders into MergeSequencer,
//             whose consumer refuses at random (Retry) and drives a real Venue
//   shards    ShardedEngines with THREADS shards, built and torn down again and again, half the
//             time by the destructor with the rings still full
//   journal   THREADS threads racing to create, own and append to one journal while others
//             follow it: one owner at a time, and not one committed record lost
//   isolation THREADS venues at once, each with full pools, mass kills and book-wide sweeps;
//             all must end identical, so nothing is shared by accident
//   memory    a peer that never lets FrameReader drain; its buffer must stay bounded
//
// A watchdog aborts if a scenario makes no progress for 120 s, which is what a deadlock looks
// like. Build lines for ASan, UBSan and TSan: stress/README.md.
#include "px/matching_engine.hpp"
#include "stress/alloc_watch.hpp"
#include "venue/shards.hpp"
#include "venue/venue.hpp"
#include "venue/wire.hpp"

#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace px;
using namespace px::venue;

namespace {

std::atomic<std::uint64_t> g_failures{0};
std::atomic<std::uint64_t> g_progress{0};

#define CHECK(cond)                                                                     \
    do {                                                                                \
        if (!(cond) && g_failures.fetch_add(1) < 20)                                    \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
    } while (0)

struct Rng {
    std::uint64_t x;
    explicit Rng(std::uint64_t seed) : x(seed * 0x9E3779B97F4A7C15ull | 1) {}
    std::uint64_t operator()(std::uint64_t n) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        return (x >> 16) % n;
    }
};

// More threads than cores: hand the core over, or a spin only burns its whole time slice.
void wait_a_little() { std::this_thread::yield(); }

EngineConfig small(std::uint32_t orders, std::uint32_t levels) {
    EngineConfig c;
    c.max_orders = orders;
    c.max_levels = levels;
    c.levels_per_side = levels;
    c.max_instruments = 64;
    return c;
}

// Mostly plausible, always at an edge: extreme sizes and prices, reused ids, foreign cancels.
OrderRequest nasty(Rng& r, OwnerId owner, OrderId base, std::uint64_t ids, InstrumentId instruments) {
    static constexpr Price px_edge[] = {0, 1, 99, kMaxPrice, kMaxPrice + 1, std::numeric_limits<Price>::min(),
                                        std::numeric_limits<Price>::max()};
    static constexpr Qty q_edge[] = {0, 1, std::numeric_limits<Qty>::max()};
    const OrderId id = r(50) == 0 ? kInvalidOrderId : base + r(ids);
    const auto instr = static_cast<InstrumentId>(r(instruments + (r(64) == 0)));
    const Side side = r(2) ? Side::Buy : Side::Sell;
    const Price price = r(20) == 0 ? px_edge[r(7)] : 100 * static_cast<Price>(1 + r(40));
    const Qty qty = r(10) == 0 ? q_edge[r(3)] : static_cast<Qty>(1 + r(100));
    switch (r(10)) {
    case 0: case 1: return cancel_order(id, instr, owner);
    case 2: return amend_order(id, instr, owner, price, qty);
    case 3: { OrderRequest m = market_order(id, instr, owner, side, qty); m.price = price; return m; }
    case 4: return limit_order(id, instr, owner, side, price, qty, Tif::IOC);
    default: return limit_order(id, instr, owner, side, price, qty);
    }
}

// ---- rings ------------------------------------------------------------------

struct Wide { // 256 bytes: a slot that spans cache lines can tear if the cursors are wrong
    std::array<std::uint64_t, 32> w;
};
template <std::size_t Cap>
void ring_pair(std::uint64_t n, std::uint64_t salt, std::vector<std::jthread>& out, std::barrier<>& start) {
    auto ring = std::make_shared<SpscRing<Wide, Cap>>();
    out.emplace_back([=, &start] {
        start.arrive_and_wait();
        for (std::uint64_t i = 0; i < n; ++i) {
            Wide m;
            for (std::size_t k = 0; k < m.w.size(); ++k) m.w[k] = i * 31 + k + salt;
            while (!ring->try_push(m)) wait_a_little();
        }
    });
    out.emplace_back([=, &start] {
        start.arrive_and_wait();
        for (std::uint64_t i = 0; i < n; ++i) {
            Wide m;
            while (!ring->try_pop(m)) wait_a_little();
            bool whole = true;
            for (std::size_t k = 0; k < m.w.size(); ++k) whole &= m.w[k] == i * 31 + k + salt;
            CHECK(whole);
            g_progress.fetch_add(1, std::memory_order_relaxed);
        }
        Wide extra;
        CHECK(!ring->try_pop(extra));
    });
}
void rings(unsigned threads, std::uint64_t scale) {
    const unsigned pairs = threads / 2;
    std::barrier start(static_cast<std::ptrdiff_t>(pairs) * 2);
    std::vector<std::jthread> t;
    for (unsigned p = 0; p < pairs; ++p) {
        if (p % 3 == 0) ring_pair<1>(5'000 * scale, p, t, start);
        else if (p % 3 == 1) ring_pair<2>(10'000 * scale, p, t, start);
        else ring_pair<64>(50'000 * scale, p, t, start);
    }
}

// ---- merge ------------------------------------------------------------------

void merge(unsigned sessions, std::uint64_t scale) {
    MatchingEngine engine(small(2048, 256));
    for (int i = 0; i < 4; ++i) engine.add_instrument("X", 100);
    RiskLimits lim;
    lim.max_messages = 400;
    lim.collar = 1500;
    lim.max_open_orders = 64;
    FeedBook feed;
    bool feed_ok = true;
    Venue venue(engine, sessions, lim, "", [&](const FeedMsg& m) { feed_ok &= feed.apply(m) == FeedBook::Result::Applied; }, [](const Report&) {});
    auto in = std::make_unique<MergeSequencer<64>>(sessions); // small rings: producers hit "full" constantly

    const std::uint64_t good = 1'500 * scale;
    std::atomic<std::uint64_t> resends{0}, gaps{0};
    std::atomic<unsigned> done{0};
    std::vector<std::jthread> producers;
    for (unsigned s = 0; s < sessions; ++s) {
        producers.emplace_back([&, s] {
            Rng r(s + 1);
            const auto push = [&](std::uint64_t cseq) {
                Inbound m;
                m.client_seq = cseq;
                m.session = static_cast<std::uint32_t>(r(1u << 20)); // a lie: the ring decides the session
                m.req = nasty(r, 1 + s % 7, 1'000'000ull * s, 200, 4);
                while (!in->ring(s).try_push(m)) wait_a_little();
            };
            for (std::uint64_t c = 1; c <= good; ++c) {
                if (r(4) == 0) { push(r(c)); resends.fetch_add(1); } // below c: already sent, or 0, which nobody sends
                if (r(8) == 0) { push(r(2) ? c + 1 + r(9) : std::numeric_limits<std::uint64_t>::max()); gaps.fetch_add(1); }
                push(c);
            }
            done.fetch_add(1, std::memory_order_release);
        });
    }
    Rng r(99);
    std::vector<std::uint64_t> last(sessions, 0);
    std::uint64_t committed = 0, invalid = 0;
    for (;;) {
        const bool finished = done.load(std::memory_order_acquire) == sessions;
        const std::uint64_t before = committed;
        const std::size_t took = in->poll([&](const Inbound& m, std::uint64_t num) {
            if (r(5) == 0) return Disposition::Retry; // storage said no: must come back, once, in order
            CHECK(m.client_seq == last[m.session] + 1);
            last[m.session] = m.client_seq;
            if (r(2000) == 0) venue.kill(static_cast<OwnerId>(1 + r(7)));
            if (r(500) == 0) venue.revive(static_cast<OwnerId>(1 + r(7)));
            if (r(900) == 0) (void)venue.open_auction(static_cast<InstrumentId>(r(4)));
            if (r(300) == 0) (void)venue.uncross(static_cast<InstrumentId>(r(4)));
            const SubmitResult res = venue.submit(m.session, venue.sequencer().expected(m.session), m.req);
            CHECK(res.status == Status::Applied || res.status == Status::Invalid);
            invalid += res.status == Status::Invalid;
            in->sequencer().commit(m.session, m.client_seq, num);
            ++committed;
            return Disposition::Committed;
        });
        g_progress.fetch_add(took, std::memory_order_relaxed);
        bool held = false;
        for (unsigned s = 0; s < sessions; ++s) held |= in->holding(s);
        if (finished && took == 0 && !held && committed == before) break;
        if (took == 0) wait_a_little();
    }
    CHECK(committed == good * sessions);
    CHECK(in->sequencer().in_seq() == committed);
    CHECK(in->duplicates() == resends.load());
    CHECK(in->gaps() == gaps.load());
    CHECK(in->uncommitted() == 0);
    CHECK(invalid > 0);
    CHECK(feed_ok && feed.resting_orders() == engine.resting_orders());
    CHECK(engine.check_invariants());
}

// ---- shards -----------------------------------------------------------------

void shards(unsigned count, std::uint64_t scale) {
    const EngineConfig cfg = small(512, 64);
    const auto setup = [](MatchingEngine& e) { for (int i = 0; i < 64; ++i) e.add_instrument("S", 100); };
    for (std::uint64_t cycle = 0; cycle < 6 * scale; ++cycle) {
        Rng r(cycle + 1);
        std::vector<OrderRequest> reqs;
        for (int i = 0; i < 20'000; ++i) reqs.push_back(nasty(r, static_cast<OwnerId>(1 + r(5)), 0, 5'000, 64));
        ShardedEngines venue(count, cfg, setup);
        for (const OrderRequest& q : reqs) venue.route(q);
        g_progress.fetch_add(reqs.size(), std::memory_order_relaxed);
        if (cycle % 2) continue; // the destructor must drain and join with work still queued
        venue.finish();
        for (unsigned s = 0; s < count; ++s) {
            MatchingEngine alone(cfg);
            setup(alone);
            EventHasher h;
            const EventSink sink(&h, [](void* c, const ExecEvent& e) { static_cast<EventHasher*>(c)->add(e); });
            std::uint64_t n = 0;
            for (const OrderRequest& q : reqs)
                if (venue.shard_of(q.instr) == s) { alone.process(q, sink); ++n; }
            CHECK(venue.processed(s) == n && venue.event_hash(s) == h.value());
            CHECK(venue.engine(s).check_invariants());
        }
    }
}

// ---- journal ----------------------------------------------------------------

void journal(unsigned threads, std::uint64_t scale) {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() /
                         ("px-stress-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    const unsigned followers = threads / 4, writers = threads - followers;
    for (std::uint64_t round = 0; round < 40 * scale; ++round) { // a fresh file each time: creation is a race too
        const std::string path = (dir / (std::to_string(round) + ".j")).string();
        std::atomic<int> owners{0};
        std::atomic<std::uint64_t> appended{0};
        std::atomic<unsigned> live{writers};
        std::barrier start(static_cast<std::ptrdiff_t>(threads));
        {
            std::vector<std::jthread> t;
            for (unsigned w = 0; w < writers; ++w) {
                t.emplace_back([&, w] {
                    Rng r(round * 1000 + w + 1);
                    start.arrive_and_wait();
                    for (int attempt = 0; attempt < 12; ++attempt) {
                        std::vector<JournalEntry> history;
                        JournalV2 j = JournalV2::open_exclusive(path, 7, history);
                        if (!j.writable()) {
                            CHECK(j.status() == OpenStatus::NotOwner);
                            wait_a_little();
                            continue;
                        }
                        CHECK(owners.fetch_add(1) == 0);
                        CHECK(history.size() == appended.load()); // every record any owner committed is still there
                        for (std::uint64_t k = r(6); k > 0; --k) {
                            Command c;
                            c.kind = CmdKind::Revive;
                            c.req.owner = w;
                            if (j.append(j.last_in_seq() + 1, c) == AppendResult::Committed) appended.fetch_add(1);
                            else CHECK(!"append failed");
                        }
                        owners.fetch_sub(1);
                        g_progress.fetch_add(1, std::memory_order_relaxed);
                    }
                    live.fetch_sub(1);
                });
            }
            for (unsigned f = 0; f < followers; ++f) {
                t.emplace_back([&] {
                    start.arrive_and_wait();
                    JournalFollower fol(path, 7);
                    std::vector<JournalEntry> got;
                    for (bool last = false; !last;) {
                        last = live.load() == 0; // one more look after the last writer left
                        const OpenStatus s = fol.read_more(got);
                        CHECK(open_status_usable(s) || s == OpenStatus::IoError);
                        wait_a_little();
                    }
                    CHECK(got.size() == appended.load());
                    for (std::size_t i = 0; i < got.size(); ++i) CHECK(got[i].in_seq == i + 1);
                });
            }
        }
        std::vector<JournalEntry> history;
        const JournalV2 j = JournalV2::open_exclusive(path, 7, history);
        CHECK(j.writable() && history.size() == appended.load());
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// ---- isolation --------------------------------------------------------------

std::uint64_t heavy_venue(std::uint32_t orders) {
    MatchingEngine engine(small(orders, 1024));
    engine.add_instrument("X", 1);
    EventHasher h;
    Venue v(engine, 1, RiskLimits{}, "", nullptr, nullptr);
    v.durable().set_tap(&h, [](void* c, const ExecEvent& e) { static_cast<EventHasher*>(c)->add(e); });
    std::uint64_t c = 0;
    OrderId id = 0;
    for (int round = 0; round < 3; ++round) {
        for (std::uint32_t i = 0; i < orders + 50; ++i) // past capacity: the last 50 must be refused, not lost
            (void)v.submit(0, ++c, limit_order(++id, 0, 1 + i % 3, Side::Sell, 1 + i % 1024, std::numeric_limits<Qty>::max()));
        CHECK(engine.resting_orders() == orders);
        (void)v.kill(1);                                                        // a third of the book at once
        (void)v.submit(0, ++c, market_order(++id, 0, 9, Side::Buy, std::numeric_limits<Qty>::max()));
        for (int k = 0; k < 200; ++k) (void)v.submit(0, ++c, market_order(++id, 0, 2, Side::Buy, 1u << 31)); // self trades
        (void)v.kill(2);
        (void)v.kill(3);
        CHECK(engine.resting_orders() == 0 && engine.live_levels() == 0);
        for (OwnerId o = 1; o <= 3; ++o) v.revive(o);
        g_progress.fetch_add(1, std::memory_order_relaxed);
    }
    CHECK(engine.check_invariants());
    return h.value();
}
void isolation(unsigned threads, std::uint64_t scale) {
    const auto orders = static_cast<std::uint32_t>(3'000 * scale);
    std::vector<std::uint64_t> hash(threads);
    {
        std::vector<std::jthread> t;
        for (unsigned i = 0; i < threads; ++i) t.emplace_back([&, i] { hash[i] = heavy_venue(orders); });
    }
    const std::uint64_t alone = heavy_venue(orders);
    for (const std::uint64_t h : hash) CHECK(h == alone);
}

// ---- memory -----------------------------------------------------------------

void memory(unsigned, std::uint64_t scale) {
    FrameReader rd;
    std::vector<std::uint8_t> two;
    frame_heartbeat(two);
    frame_heartbeat(two);
    rd.feed(two.data(), 1); // from here on every read ends one byte into a frame
    px::stress::g_largest.store(0);
    std::uint64_t got = 0;
    for (std::uint64_t i = 0; i < 1'000'000 * scale; ++i) {
        rd.feed(two.data() + 1, 3);
        Frame f;
        while (rd.next(f)) ++got;
    }
    CHECK(got == 1'000'000 * scale);
    std::printf("  largest single allocation while reading %llu frames: %llu bytes\n",
                static_cast<unsigned long long>(got), static_cast<unsigned long long>(px::stress::g_largest.load()));
    CHECK(px::stress::g_largest.load() <= 64 * 1024);
}

} // namespace

int main(int argc, char** argv) {
    const unsigned threads = argc > 1 ? static_cast<unsigned>(std::strtoul(argv[1], nullptr, 10)) : 32;
    const std::uint64_t scale = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1;
    const std::string only = argc > 3 ? argv[3] : "";
    if (threads < 4 || threads > 256 || scale == 0) {
        std::fprintf(stderr, "usage: stress_threads [THREADS 4..256] [SCALE >= 1] [SCENARIO]\n");
        return 2;
    }
    std::jthread watchdog([](std::stop_token stop) {
        std::uint64_t seen = g_progress.load();
        for (int quiet = 0; !stop.stop_requested();) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            const std::uint64_t now = g_progress.load();
            quiet = now == seen ? quiet + 1 : 0;
            seen = now;
            if (quiet > 600) {
                std::fprintf(stderr, "WATCHDOG: no progress for 120 s, assuming a deadlock\n");
                std::abort();
            }
        }
    });
    struct { const char* name; void (*run)(unsigned, std::uint64_t); } const all[] = {
        {"rings", rings}, {"merge", merge}, {"shards", shards}, {"journal", journal}, {"isolation", isolation}, {"memory", memory}};
    bool ran = false;
    for (const auto& s : all) {
        if (!only.empty() && only != s.name) continue;
        ran = true;
        const std::uint64_t before = g_failures.load();
        const auto t0 = std::chrono::steady_clock::now();
        s.run(threads, scale);
        const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        const std::uint64_t bad = g_failures.load() - before;
        std::printf("%s %-10s %u threads, %.1f s, %llu failed checks\n", bad ? "FAIL" : "ok  ", s.name, threads, sec,
                    static_cast<unsigned long long>(bad));
        std::fflush(stdout);
    }
    if (!ran) {
        std::fprintf(stderr, "no scenario called %s\n", only.c_str());
        return 2;
    }
    return g_failures.load() == 0 ? 0 : 1;
}
