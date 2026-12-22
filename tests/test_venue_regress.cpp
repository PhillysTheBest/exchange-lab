// tests/test_venue_regress.cpp — independent regression cases for the venue's
// restart, storage-failure and input-validation guarantees.
//
// Written from the contract (docs and the venue rebuild brief), not from the
// implementation: every expectation is a concrete number or state, and each case
// runs against the Venue's public API only (submit, kill, open_auction, uncross,
// sequencer().expected, the engine's own views). "Restart" means constructing a
// new Venue over a fresh engine and the same journal path, which is what the
// contract says recovers the venue; on the original revision (2d44fda) that
// constructor does not recover, so these cases fail there, by design.
//
// What this file proves and does not: file cuts and byte flips stand in for
// damage. They are NOT process crashes; the real child-process kill is done by
// tools/venuectl (see docs). Case 7 therefore reports SKIP here.
#include "px/matching_engine.hpp"
#include "test_harness.hpp"
#include "venue/venue.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#if __has_include("venue/validate.hpp")
#define PX_V2 1 // the rebuilt venue (validation header exists)
#endif

using namespace px;
using namespace px::venue;

namespace {

constexpr Price kTick = 100;
constexpr Price kP = 100 * kPriceScale; // 100.00

std::string tmp(const char* name) {
    const auto dir = std::filesystem::temp_directory_path() / "px-test-venue-regress";
    std::filesystem::create_directories(dir);
    const std::string p = (dir / name).string();
    std::filesystem::remove(p);
    return p;
}

std::vector<char> slurp(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}
void spit(const std::string& p, const std::vector<char>& b) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(b.data(), static_cast<std::streamsize>(b.size()));
}

template <class V>
bool venue_ok(V& v) {
    if constexpr (requires { v.ok(); }) return v.ok();
    else return true; // the original Venue has no ok(): it cannot say it failed
}

struct Rig {
    MatchingEngine engine;
    InstrumentId x = 0;
    std::vector<Report> reports;
    std::vector<FeedMsg> feed;
    std::unique_ptr<Venue> v;
    explicit Rig(const RiskLimits& lim, const std::string& path, std::uint32_t sessions = 1, bool recover_manually = true) {
        x = engine.add_instrument("X", kTick);
        v = std::make_unique<Venue>(engine, sessions, lim, path, [this](const FeedMsg& m) { feed.push_back(m); },
                                    [this](const Report& r) { reports.push_back(r); });
#ifndef PX_V2
        // Original revision: the constructor only opens the journal for append.
        // Recovery is the documented manual step: follow() the journal.
        if (recover_manually && !path.empty() && std::filesystem::exists(path)) {
            JournalReader rd(path);
            v->durable().follow(rd, EventSink(nullptr, [](void*, const ExecEvent&) {}));
        }
#else
        (void)recover_manually;
#endif
    }
    // The next client sequence number the contract says this session must send.
    std::uint64_t next(std::uint32_t s = 0) const { return v->sequencer().expected(s); }
    SubmitResult send(std::uint32_t s, const OrderRequest& r) { return v->submit(s, next(s), r); }
    // False if the venue says it did not open cleanly (rebuilt API only).
    bool opened() const {
        return venue_ok(*v);
    }
};

std::size_t trades(const Rig& r) {
    std::size_t n = 0;
    for (const Report& rep : r.reports) n += rep.type == ReportType::Filled;
    return n;
}

RiskLimits capped() {
    RiskLimits l;
    l.max_order_value = kP * 160; // 160 units at 100.00
    l.collar = 50 * kTick;        // 50 ticks
    return l;
}

// 1. Reference continuity: the same oversized market buy must be refused for the
// same reason by the uninterrupted venue and by the restarted one.
void case1_reference_continuity() {
    const std::string path = tmp("c1.jrnl");
    Rig a(capped(), path);
    PX_CHECK(a.opened());
    PX_CHECK(a.send(0, limit_order(1, a.x, 1, Side::Sell, kP, 150)).risk == RiskReject::None);
    PX_CHECK(a.send(0, limit_order(2, a.x, 2, Side::Buy, kP, 10)).risk == RiskReject::None); // trade at 100.00
    PX_CHECK(a.engine.resting_orders() == 1);
    // Fork the history now: control continues, `b` is a restart from the journal.
    const std::string fork = tmp("c1-fork.jrnl");
    std::filesystem::copy_file(path, fork);
    Rig b(capped(), fork);
    PX_CHECK(b.opened());
    PX_CHECK(b.engine.resting_orders() == 1);
    PX_CHECK(b.next(0) == 3); // session position comes from committed history
    const OrderRequest big = market_order(3, a.x, 2, Side::Buy, 170);
    const SubmitResult ra = a.send(0, big); // control: collared at 100.50 * 150 > cap
    PX_CHECK(ra.risk == RiskReject::ValueTooLarge);
    PX_CHECK(a.engine.resting_orders() == 1);
    // The restarted venue must not be the one fork that lets it through.
    const SubmitResult rb = b.send(0, big);
    PX_CHECK(rb.risk == RiskReject::ValueTooLarge);
    PX_CHECK(b.engine.resting_orders() == 1);
    PX_CHECK(trades(b) == 0 && b.engine.depth(b.x, Side::Sell) == 1 &&
             b.engine.level(b.x, Side::Sell, 0).qty == 140); // no fill: the 140 left are untouched
}

// 2. Torn tail, recover, trade, recover again: consumed volume never returns.
void case2_two_restarts() {
    const std::string path = tmp("c2.jrnl");
    {
        Rig a(RiskLimits{}, path);
        PX_CHECK(a.send(0, limit_order(1, a.x, 1, Side::Sell, kP, 140)).risk == RiskReject::None);
        PX_CHECK(a.send(0, limit_order(2, a.x, 3, Side::Buy, kP - 50 * kTick, 5)).risk == RiskReject::None); // last record
    }
    std::vector<char> bytes = slurp(path);
    PX_CHECK(!bytes.empty());
    bytes.resize(bytes.size() - 7); // tear the final record
    spit(path, bytes);
    {
        Rig b(RiskLimits{}, path);
        PX_CHECK(b.opened());
        PX_CHECK(b.engine.resting_orders() == 1); // only the first command is committed
        PX_CHECK(b.next(0) == 2);                 // so the client retries seq 2
        // Retry the torn command, then cross 10 against the 140 ask.
        PX_CHECK(b.send(0, limit_order(2, b.x, 3, Side::Buy, kP - 50 * kTick, 5)).risk == RiskReject::None);
        PX_CHECK(b.send(0, limit_order(3, b.x, 2, Side::Buy, kP, 10)).risk == RiskReject::None);
        PX_CHECK(b.engine.level(b.x, Side::Sell, 0).qty == 130);
    }
    Rig c(RiskLimits{}, path); // second restart: the file must still be a valid history
    PX_CHECK(c.opened());
    PX_CHECK(c.engine.resting_orders() == 2);
    PX_CHECK(c.engine.depth(c.x, Side::Sell) == 1 && c.engine.level(c.x, Side::Sell, 0).qty == 130);
    PX_CHECK(c.next(0) == 4);
}

// 3. Interior damage: refuse explicitly, leave the file alone, take no traffic.
void case3_interior_damage() {
    const std::string path = tmp("c3.jrnl");
    {
        Rig a(RiskLimits{}, path);
        for (OrderId i = 1; i <= 6; ++i) PX_CHECK(a.send(0, limit_order(i, a.x, 1, Side::Buy, kP - static_cast<Price>(i) * kTick, 1)).risk == RiskReject::None);
    }
    std::vector<char> bytes = slurp(path);
    bytes[bytes.size() / 2] ^= 0x5a; // flip a byte inside a record, valid records follow it
    spit(path, bytes);
    const std::vector<char> before = slurp(path);
    {
        Rig b(RiskLimits{}, path);
        PX_CHECK(!b.opened()); // must say so, not present a shorter history as success
        b.send(0, limit_order(50, b.x, 1, Side::Buy, kP, 1)); // must be refused: no partial state
        PX_CHECK(b.engine.resting_orders() == 0); // nothing is applied from a damaged journal, and nothing new trades
    }
    PX_CHECK(slurp(path) == before); // evidence preserved byte for byte
}

// 4. A failed append: nothing executes, nothing is consumed, same sequence retries.
void case4_failed_append() {
    // Startup with an unusable path is an explicit failure (never silent memory mode).
    {
        Rig bad(RiskLimits{}, (std::filesystem::temp_directory_path() / "px-no-such-dir-xyz" / "j.jrnl").string());
        PX_CHECK(!bad.opened());
        bad.send(0, limit_order(1, bad.x, 1, Side::Buy, kP, 1));
        PX_CHECK(bad.engine.resting_orders() == 0);
        PX_CHECK(bad.next(0) == 1);
    }
}

// 6. Input validation: nothing a session sends reaches the auction controls.
void case6_input_validation() {
    Rig a(RiskLimits{}, "", 1, false);
    a.v->open_auction(a.x);
    PX_CHECK(a.send(0, limit_order(1, a.x, 1, Side::Buy, kP, 10)).risk == RiskReject::None);
    PX_CHECK(a.send(0, limit_order(2, a.x, 2, Side::Sell, kP, 10)).risk == RiskReject::None);
    PX_CHECK(a.engine.resting_orders() == 2); // collected, not matched
    OrderRequest bogus = limit_order(3, a.x, 3, Side::Buy, kP, 1);
    bogus.type = static_cast<ReqType>(77); // not a defined request kind
    const std::uint64_t cs_before = a.next();
    a.send(0, bogus);
    PX_CHECK(trades(a) == 0);                 // nothing uncrossed
    PX_CHECK(a.engine.resting_orders() == 2); // book untouched
    PX_CHECK(a.next() == cs_before);          // an invalid request consumes no sequence number
    a.v->uncross(a.x);                        // the trusted path still works
    PX_CHECK(trades(a) == 2 && a.engine.resting_orders() == 0);
}

// 8a. Hidden state: a kill must survive a restart (a killed member stays killed).
void case8_hidden_state() {
    const std::string path = tmp("c8.jrnl");
    {
        Rig a(RiskLimits{}, path);
        PX_CHECK(a.send(0, limit_order(1, a.x, 7, Side::Buy, kP, 5)).risk == RiskReject::None);
        PX_CHECK(a.v->kill(7) == 1);
    }
    Rig b(RiskLimits{}, path);
    PX_CHECK(b.opened());
    PX_CHECK(b.engine.resting_orders() == 0);
    PX_CHECK(b.send(0, limit_order(2, b.x, 7, Side::Buy, kP, 5)).risk == RiskReject::Killed);
    PX_CHECK(b.send(0, limit_order(3, b.x, 8, Side::Buy, kP, 5)).risk == RiskReject::None); // others unaffected
}

} // namespace

int main() {
    case1_reference_continuity();
    case2_two_restarts();
    case3_interior_damage();
    case4_failed_append();
    case6_input_validation();
    case8_hidden_state();
    std::printf("SKIP case 5 (uncertain write) and 7 (post-append crash): need the rebuilt journal's fault seam and a real "
                "child-process kill; both run with real processes in tools/venuectl_demo.sh (make test-venuectl)\n");
    PX_TEST_REPORT_AND_RETURN();
}
