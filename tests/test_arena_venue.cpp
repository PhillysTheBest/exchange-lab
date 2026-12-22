// tests/test_arena_venue.cpp — the arena's venue-backed mode (SessionConfig::venue_mode).
//
// What is checked, all through public APIs:
//   1. Off by default: a session without the flag has no venue and is byte-identical to
//      before. With the flag on and no limits, the event hash equals the engine-only
//      hash on a full default session (the venue adds validation, sequencing and risk,
//      and none of them changes a valid flow).
//   2. A scripted two-strategy market: one resting sell of 80 is valid and rests; a
//      second sell of 500 is refused by max_order_qty=100 (one OrderTooLarge, reaches no
//      book, the strategy sees a Rejected event); a crossing buy of 10 fills 10 and leaves
//      70 resting.
//   3. Driver parity: the commands the simulator submitted (venue_log) are field for field
//      the canonical commands a driver builds for the same actions, and a fresh Venue fed
//      those commands through the same Venue::submit() gives the same per-command result,
//      the same book and the same sequence positions.
//   4. Same seed, same hash; a limit that refuses much of a real roster still ends cleanly
//      and the books balance.
// Not claimed: journal replay restoring the scheduler or a strategy's RNG. These sessions
// open no journal.
#include "arena/session.hpp"
#include "test_harness.hpp"

#include <cstdint>
#include <cstdio>
#include <vector>

using namespace px;
using namespace px::arena;

namespace {

constexpr Price kP = 100 * kPriceScale;

// A strategy that sends a fixed batch on its first wake and then watches.
struct Script {
    const char* name = "script";
    SimTime reaction_ns = 1'000;
    SimTime timer_ns = 0;
    std::vector<Action> acts;
    bool sent = false;
    std::uint64_t rejects_seen = 0;

    void reset(std::uint64_t) { sent = false; }
    ActionBatch on_event(const MarketView& v) {
        rejects_seen = v.rejects;
        ActionBatch b;
        if (sent) return b;
        sent = true;
        for (const Action& a : acts) b.push(a);
        return b;
    }
};

Roster two_strategies() {
    Roster r;
    Script a;
    a.name = "seller";
    a.reaction_ns = 1'000;
    a.acts = {Action::limit(Side::Sell, kP, 80), Action::limit(Side::Sell, kP, 500)};
    Script b;
    b.name = "buyer";
    b.reaction_ns = 50'000;
    b.acts = {Action::limit(Side::Buy, kP, 10, Tif::IOC)};
    r.strategies.push_back(make_strategy(a));
    r.informed.push_back(false);
    r.strategies.push_back(make_strategy(b));
    r.informed.push_back(false);
    return r;
}

SessionConfig script_cfg(bool venue_mode) {
    SessionConfig c;
    c.seed = 7;
    c.max_requests = 3;
    c.venue_mode = venue_mode;
    c.venue_limits.max_order_qty = 100;
    c.venue_log_cap = 16;
    return c;
}

bool same_command(const venue::Command& a, const venue::Command& b) {
    return a.kind == b.kind && a.session == b.session && a.client_seq == b.client_seq &&
           a.req.type == b.req.type && a.req.order_id == b.req.order_id && a.req.owner == b.req.owner &&
           a.req.instr == b.req.instr && a.req.side == b.req.side && a.req.ord == b.req.ord &&
           a.req.tif == b.req.tif && a.req.price == b.req.price && a.req.qty == b.req.qty;
}

void test_default_is_engine_only() {
    Session s;
    s.start(script_cfg(false), two_strategies());
    s.run();
    PX_CHECK(s.venue() == nullptr);
    PX_CHECK(s.venue_log().empty());
    // No gate in front: the oversize sell rests too. 80 + 500 - 10 filled = 570 resting.
    PX_CHECK(s.stats().trades == 1);
    PX_CHECK(s.engine().level(s.instrument(), Side::Sell, 0).qty == 570);
}

void test_flag_without_limits_changes_nothing() {
    SessionConfig fast;
    fast.seed = 42;
    fast.max_requests = 30'000;
    SessionConfig venue = fast;
    venue.venue_mode = true; // default RiskLimits: every limit off
    Session a, b;
    a.start(fast, RosterConfig{});
    a.run();
    b.start(venue, RosterConfig{});
    b.run();
    PX_CHECK(b.venue() != nullptr);
    PX_CHECK(a.event_hash() == b.event_hash());
    PX_CHECK(a.hash() == b.hash());
    PX_CHECK(a.stats().trades == b.stats().trades && a.stats().requests == b.stats().requests);
    PX_CHECK(b.stats().venue_refused == 0);
    // every request was one committed command: in_seq equals the request count
    PX_CHECK(b.venue()->durable().in_seq() == b.stats().requests);
    std::printf("  engine-only hash %016llx == venue-backed (no limits) %016llx, %zu requests\n",
                static_cast<unsigned long long>(a.hash()), static_cast<unsigned long long>(b.hash()),
                b.stats().requests);
}

void test_scripted_rejection_and_fill() {
    Session s;
    s.start(script_cfg(true), two_strategies());
    s.run();
    const venue::RiskReject too_large = venue::RiskReject::OrderTooLarge;
    PX_CHECK(s.stats().requests == 3);
    PX_CHECK(s.stats().venue_risk_rejects[static_cast<std::size_t>(too_large)] == 1);
    PX_CHECK(s.stats().rejects == 1);          // the strategy saw one Rejected event
    PX_CHECK(s.ledger().at(0).rejects == 1);   // and it was the seller's
    PX_CHECK(s.ledger().at(1).rejects == 0);
    PX_CHECK(s.stats().trades == 1 && s.stats().volume == 10);
    PX_CHECK(s.ledger().at(0).position == -10 && s.ledger().at(1).position == 10);
    // 80 rested, 10 traded, the 500 never reached the book: 70 left.
    PX_CHECK(s.engine().depth(s.instrument(), Side::Sell) == 1);
    PX_CHECK(s.engine().level(s.instrument(), Side::Sell, 0).qty == 70);
    PX_CHECK(s.engine().resting_orders() == 1);
    // The refused command was still a committed command: three sequence numbers.
    PX_CHECK(s.venue()->sequencer().in_seq() == 3 && s.venue()->durable().in_seq() == 2); // the gate kept one off the engine
    PX_CHECK(s.venue()->sequencer().expected(0) == 3 && s.venue()->sequencer().expected(1) == 2);
    std::printf("  scripted: 1 refused (order too large), 1 fill of 10, 70 resting\n");
}

void test_driver_parity() {
    Session s;
    s.start(script_cfg(true), two_strategies());
    s.run();
    const auto& log = s.venue_log();
    PX_CHECK(log.size() == 3);

    // The driver's side: the same actions as canonical commands, built independently.
    const InstrumentId instr = s.instrument();
    std::vector<venue::Command> want(3);
    auto mk = [&](std::size_t i, std::uint32_t session, std::uint64_t cseq, const OrderRequest& r) {
        want[i].kind = venue::CmdKind::Order;
        want[i].session = session;
        want[i].client_seq = cseq;
        want[i].req = r;
    };
    mk(0, 0, 1, limit_order(1, instr, 1, Side::Sell, kP, 80));
    mk(1, 0, 2, limit_order(2, instr, 1, Side::Sell, kP, 500));
    mk(2, 1, 1, limit_order(3, instr, 2, Side::Buy, kP, 10, Tif::IOC));
    for (std::size_t i = 0; i < 3 && i < log.size(); ++i) PX_CHECK(same_command(log[i], want[i]));

    // A fresh venue over an identical engine, driven through the same client API.
    EngineConfig ec;
    ec.max_orders = 1u << 13;
    ec.max_levels = 1u << 11;
    ec.levels_per_side = 512;
    ec.max_instruments = 1;
    MatchingEngine eng(ec);
    const InstrumentId di = eng.add_instrument("ARENA", script_cfg(true).tick);
    PX_CHECK(di == instr);
    venue::Venue driver(eng, 2, script_cfg(true).venue_limits, "", nullptr, nullptr);
    const venue::SubmitResult r0 = driver.submit(0, 1, want[0].req);
    const venue::SubmitResult r1 = driver.submit(0, 2, want[1].req);
    const venue::SubmitResult r2 = driver.submit(1, 1, want[2].req);
    PX_CHECK(r0.status == venue::Status::Applied && r0.risk == venue::RiskReject::None);
    PX_CHECK(r1.status == venue::Status::Applied && r1.risk == venue::RiskReject::OrderTooLarge);
    PX_CHECK(r2.status == venue::Status::Applied && r2.risk == venue::RiskReject::None);
    PX_CHECK(r0.in_seq == 1 && r1.in_seq == 2 && r2.in_seq == 3);

    PX_CHECK(eng.resting_orders() == s.engine().resting_orders());
    PX_CHECK(eng.level(di, Side::Sell, 0).qty == s.engine().level(instr, Side::Sell, 0).qty);
    PX_CHECK(eng.level(di, Side::Sell, 0).price == s.engine().level(instr, Side::Sell, 0).price);
    PX_CHECK(driver.sequencer().in_seq() == s.venue()->sequencer().in_seq() && driver.durable().in_seq() == s.venue()->durable().in_seq());
    for (std::uint32_t k = 0; k < 2; ++k) PX_CHECK(driver.sequencer().expected(k) == s.venue()->sequencer().expected(k));
    std::printf("  driver parity: 3 canonical commands equal, same results, same book, same sequence positions\n");
}

void test_determinism_and_heavy_refusal() {
    SessionConfig c;
    c.seed = 99;
    c.max_requests = 20'000;
    c.venue_mode = true;
    c.venue_limits.max_order_qty = 30; // refuses the 50-lot quotes, passes smaller orders
    Session a, b;
    a.start(c, RosterConfig{});
    a.run();
    b.start(c, RosterConfig{});
    b.run();
    PX_CHECK(a.hash() == b.hash());
    std::uint64_t refused = 0;
    for (std::uint64_t n : a.stats().venue_risk_rejects) refused += n;
    PX_CHECK(refused > 0 && refused < a.stats().requests && a.stats().trades > 0);
    PX_CHECK(a.stats().rejects >= refused); // every refusal reached the strategy as a Rejected event
    PX_CHECK(a.stats().venue_refused == 0);
    PX_CHECK(a.ledger().value_sum(a.fair_value().value()) == 0);
    std::printf("  heavy refusal: %llu of %zu requests refused by the gate, books balance\n",
                static_cast<unsigned long long>(refused), a.stats().requests);
}

} // namespace

int main() {
    test_default_is_engine_only();
    test_flag_without_limits_changes_nothing();
    test_scripted_rejection_and_fill();
    test_driver_parity();
    test_determinism_and_heavy_refusal();
    PX_TEST_REPORT_AND_RETURN();
}
