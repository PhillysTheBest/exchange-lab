// tests/test_venue_risk.cpp — deterministic risk and event state: the same committed
// commands give the same decisions whether they ran live or were replayed first
// (venue/transition.hpp, venue/risk.hpp). Uses the real engine, gate, publisher.
#include "px/matching_engine.hpp"
#include "test_harness.hpp"
#include "venue/command.hpp"
#include "venue/feed.hpp"
#include "venue/recovery.hpp"
#include "venue/risk.hpp"
#include "venue/transition.hpp"

#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

using namespace px;
using namespace px::venue;

namespace {

constexpr Price kTick = 1;

struct Rig {
    MatchingEngine engine;
    std::unique_ptr<RiskGate> risk;
    std::unique_ptr<DurableEngine> durable;
    std::unique_ptr<Publisher> pub;
    std::unique_ptr<Transition> tr;
    std::uint64_t h = 1469598103934665603ULL; // hash of everything that left, since last reset
    std::uint64_t outputs = 0;                // callbacks since construction
    std::uint64_t next_in = 1;
    std::vector<RiskReject> decisions;

    explicit Rig(const RiskLimits& lim) {
        engine.add_instrument("AAA", kTick);
        engine.add_instrument("BBB", kTick);
        risk = std::make_unique<RiskGate>(lim);
        durable = std::make_unique<DurableEngine>(engine, "");
        pub = std::make_unique<Publisher>([this](const FeedMsg& m) { mix(m.seq, m.ref, static_cast<std::uint64_t>(m.price), m.qty, m.instr, static_cast<std::uint64_t>(m.type)); },
                                          [this](const Report& r) { mix(r.seq, r.order_id, static_cast<std::uint64_t>(r.price), r.qty, r.leaves, r.owner * 16 + static_cast<std::uint64_t>(r.type) * 256 + r.reason * 4096); });
        tr = std::make_unique<Transition>(*risk, *durable, *pub, [this](const Report& r) { mix(999, r.order_id, 0, 0, 0, r.owner * 16 + r.reason * 4096); });
    }
    void mix(std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d, std::uint64_t e, std::uint64_t f) {
        ++outputs;
        for (const std::uint64_t v : {a, b, c, d, e, f}) h = (h ^ v) * 1099511628211ULL;
    }
    Applied run(const Command& c, bool replay) {
        const Applied a = tr->apply(next_in++, c, replay);
        decisions.push_back(a.risk);
        return a;
    }
};

Command ord(const OrderRequest& r, std::uint32_t session = 0) {
    Command c;
    c.kind = CmdKind::Order;
    c.session = session;
    c.client_seq = 1;
    c.req = r;
    return c;
}
Command admin(CmdKind k, OwnerId owner = 0, InstrumentId instr = 0) {
    Command c;
    c.kind = k;
    c.req.owner = owner;
    c.req.instr = instr;
    return c;
}

RiskLimits limits() {
    RiskLimits l;
    l.max_order_qty = 1000;
    l.max_order_value = 150 * 400; // 60000
    l.collar = 20;
    l.max_open_orders = 3;
    l.max_messages = 5;
    l.throttle_window = 12;
    return l;
}

// A scripted run that touches every rule, then a deterministic pseudo-random tail.
std::vector<Command> stream() {
    std::vector<Command> s;
    OrderId id = 1;
    s.push_back(ord(limit_order(id++, 0, 1, Side::Sell, 100, 50)));
    s.push_back(ord(limit_order(id++, 0, 2, Side::Buy, 100, 20)));        // trade at 100: reference AAA
    s.push_back(ord(market_order(id++, 0, 2, Side::Buy, 100000)));        // too large
    s.push_back(ord(market_order(id++, 0, 2, Side::Buy, 400)));           // value 120*400 = 48000 ok, sweeps ask
    s.push_back(ord(market_order(id++, 1, 2, Side::Buy, 10)));            // BBB: no reference + cap => NoPriceBound
    s.push_back(ord(limit_order(id++, 1, 2, Side::Sell, 50, 10)));
    s.push_back(ord(limit_order(id++, 1, 3, Side::Buy, 50, 5)));          // trade at 50 on BBB: independent reference
    s.push_back(ord(limit_order(id++, 0, 3, Side::Buy, 200, 5)));         // outside collar
    for (int i = 0; i < 4; ++i) s.push_back(ord(limit_order(id++, 0, 3, Side::Buy, 90 + i, 5))); // open-order cap
    s.push_back(ord(amend_order(12, 0, 3, 91, 4)));                       // amend
    s.push_back(ord(cancel_order(13, 0, 3)));
    s.push_back(admin(CmdKind::Kill, 3));
    s.push_back(ord(limit_order(id++, 0, 3, Side::Buy, 95, 1)));          // killed
    s.push_back(admin(CmdKind::Revive, 3));
    s.push_back(ord(limit_order(id++, 0, 3, Side::Buy, 95, 1)));
    s.push_back(admin(CmdKind::OpenAuction, 0, 0));
    s.push_back(ord(limit_order(id++, 0, 1, Side::Sell, 99, 5)));
    s.push_back(ord(limit_order(id++, 0, 2, Side::Buy, 101, 5)));
    s.push_back(admin(CmdKind::Uncross, 0, 0));
    s.push_back(admin(CmdKind::PullOrders, 3));
    std::uint64_t x = 88172645463325252ULL;
    const auto rnd = [&x](std::uint64_t n) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; return x % n; };
    for (int i = 0; i < 70; ++i) {
        const OwnerId o = 1 + static_cast<OwnerId>(rnd(3));
        const InstrumentId in = static_cast<InstrumentId>(rnd(2));
        const Side sd = rnd(2) ? Side::Buy : Side::Sell;
        switch (rnd(8)) {
        case 0: s.push_back(ord(market_order(id++, in, o, sd, static_cast<Qty>(1 + rnd(300))))); break;
        case 1: s.push_back(ord(cancel_order(1 + rnd(id), in, o))); break;
        case 2: s.push_back(ord(amend_order(1 + rnd(id), in, o, static_cast<Price>(40 + rnd(80)), static_cast<Qty>(1 + rnd(20))))); break;
        case 3: s.push_back(admin(rnd(2) ? CmdKind::Kill : CmdKind::Revive, o)); break;
        default: s.push_back(ord(limit_order(id++, in, o, sd, static_cast<Price>(40 + rnd(80)), static_cast<Qty>(1 + rnd(40)), rnd(4) ? Tif::GTC : Tif::IOC)));
        }
    }
    return s;
}

struct State {
    std::vector<RestingOrder> book;
    Price ref[2];
    bool killed[4];
    std::uint32_t win[4];
    std::uint64_t feed_seq, rseq[4];
    std::vector<std::vector<LevelView>> levels;
};
State state_of(Rig& r) {
    State s;
    s.book = r.durable->resting().in_rest_order();
    for (int i = 0; i < 2; ++i) s.ref[i] = r.risk->last_trade(static_cast<InstrumentId>(i));
    for (OwnerId o = 0; o < 4; ++o) {
        s.killed[o] = r.risk->killed(o);
        s.win[o] = r.risk->window_count(o);
        s.rseq[o] = r.pub->next_report_seq(o);
    }
    s.feed_seq = r.pub->feed_seq();
    for (InstrumentId i = 0; i < 2; ++i)
        for (const Side sd : {Side::Buy, Side::Sell}) {
            std::vector<LevelView> v;
            for (std::uint32_t d = 0; d < r.engine.depth(i, sd); ++d) v.push_back(r.engine.level(i, sd, d));
            s.levels.push_back(v);
        }
    return s;
}
bool same(const State& a, const State& b) {
    if (a.book.size() != b.book.size() || a.feed_seq != b.feed_seq) return false;
    for (std::size_t i = 0; i < a.book.size(); ++i) {
        const RestingOrder &x = a.book[i], &y = b.book[i];
        if (x.id != y.id || x.price != y.price || x.leaves != y.leaves || x.owner != y.owner || x.instr != y.instr) return false;
    }
    for (int i = 0; i < 2; ++i) if (a.ref[i] != b.ref[i]) return false;
    for (int o = 0; o < 4; ++o) if (a.killed[o] != b.killed[o] || a.win[o] != b.win[o] || a.rseq[o] != b.rseq[o]) return false;
    if (a.levels.size() != b.levels.size()) return false;
    for (std::size_t i = 0; i < a.levels.size(); ++i) {
        if (a.levels[i].size() != b.levels[i].size()) return false;
        for (std::size_t j = 0; j < a.levels[i].size(); ++j)
            if (a.levels[i][j].price != b.levels[i][j].price || a.levels[i][j].qty != b.levels[i][j].qty || a.levels[i][j].orders != b.levels[i][j].orders) return false;
    }
    return true;
}

// For every split: replay the prefix muted into a clean rig, run the suffix live,
// and compare with the uninterrupted run, command by command.
void test_every_split() {
    const std::vector<Command> s = stream();
    Rig full(limits());
    std::vector<std::uint64_t> hash_after;
    std::vector<RiskReject> dec;
    for (const Command& c : s) {
        full.run(c, false);
        hash_after.push_back(full.h);
    }
    bool saw[10] = {};
    for (const RiskReject d : full.decisions) saw[static_cast<int>(d)] = true;
    for (RiskReject want : {RiskReject::OrderTooLarge, RiskReject::PriceOutsideCollar, RiskReject::TooManyOpenOrders,
                            RiskReject::Throttled, RiskReject::Killed, RiskReject::NoPriceBound})
        PX_CHECK(saw[static_cast<int>(want)]); // the stream really reaches each rule
    int bad = 0;
    for (std::size_t k = 0; k <= s.size(); ++k) {
        Rig r(limits());
        for (std::size_t i = 0; i < k; ++i) r.run(s[i], true);
        if (r.outputs != 0) ++bad; // replay produced an external callback
        // Same suffix live: the hash of what leaves must equal the uninterrupted run's suffix.
        r.h = 1469598103934665603ULL;
        std::uint64_t fh = 1469598103934665603ULL;
        for (std::size_t i = 0; i < s.size(); ++i) { (void)fh; }
        for (std::size_t i = k; i < s.size(); ++i) {
            r.run(s[i], false);
            if (r.decisions.back() != full.decisions[i]) ++bad;
        }
        // Full-run reference suffix hash: rerun uninterrupted rig up to k, then reset hash and continue.
        Rig ref(limits());
        for (std::size_t i = 0; i < k; ++i) ref.run(s[i], false);
        ref.h = 1469598103934665603ULL;
        for (std::size_t i = k; i < s.size(); ++i) ref.run(s[i], false);
        if (ref.h != r.h) ++bad;
        if (!same(state_of(ref), state_of(r))) ++bad;
        if (!same(state_of(full), state_of(r))) ++bad;
    }
    PX_CHECK(bad == 0);
}

void test_market_cap_policy() {
    const auto setup = [](Rig& r) {
        r.run(ord(limit_order(1, 0, 1, Side::Sell, 100, 500)), false);
        r.run(ord(limit_order(2, 0, 2, Side::Buy, 100, 10)), false); // reference 100
    };
    Rig live(limits());
    setup(live);
    Rig rep(limits());
    rep.run(ord(limit_order(1, 0, 1, Side::Sell, 100, 500)), true);
    rep.run(ord(limit_order(2, 0, 2, Side::Buy, 100, 10)), true);
    const Command big = ord(market_order(3, 0, 2, Side::Buy, 600)); // hi 120 * 600 = 72000 > 60000
    const std::uint64_t before = live.outputs;
    PX_CHECK(live.run(big, false).risk == RiskReject::ValueTooLarge);
    PX_CHECK(rep.run(big, false).risk == RiskReject::ValueTooLarge);
    PX_CHECK(live.outputs == before + 1); // only the rejection report; no fills
    PX_CHECK(state_of(live).book.size() == 1 && state_of(live).book[0].leaves == 490);
    // The very next decision is identical on both.
    const Command small = ord(market_order(4, 0, 2, Side::Buy, 100)); // 120*100 = 12000
    PX_CHECK(live.run(small, false).risk == RiskReject::None && rep.run(small, false).risk == RiskReject::None);
    PX_CHECK(state_of(live).book[0].leaves == 390 && same(state_of(live), state_of(rep)));
    // A market sell is measured at hi too (its proceeds are not bounded by lo).
    PX_CHECK(live.run(ord(market_order(5, 0, 3, Side::Sell, 600)), false).risk == RiskReject::ValueTooLarge);
    // A genuinely missing reference (BBB) is NoPriceBound, buy and sell, under a cap.
    PX_CHECK(live.run(ord(market_order(6, 1, 3, Side::Buy, 1)), false).risk == RiskReject::NoPriceBound);
    PX_CHECK(live.run(ord(market_order(7, 1, 3, Side::Sell, 1)), false).risk == RiskReject::NoPriceBound);
    // AAA's reference does not leak into BBB, and a valid limit order still passes.
    PX_CHECK(live.run(ord(limit_order(8, 1, 3, Side::Buy, 50, 10)), false).risk == RiskReject::None);
    // Cap off: a market order with no reference passes unchanged, as before.
    RiskLimits off = limits();
    off.max_order_value = 0;
    Rig nocap(off);
    nocap.run(ord(limit_order(1, 0, 1, Side::Sell, 100, 5)), false);
    PX_CHECK(nocap.run(ord(market_order(2, 0, 2, Side::Buy, 5)), false).risk == RiskReject::None);
    PX_CHECK(nocap.durable->resting().size() == 0);
}

void test_arithmetic_does_not_wrap() {
    RiskLimits l;
    l.max_order_value = std::numeric_limits<std::int64_t>::max() / 2;
    l.collar = std::numeric_limits<Price>::max(); // ref + collar would overflow int64
    Rig r(l);
    r.run(ord(limit_order(1, 0, 1, Side::Sell, 100, 1)), false);
    r.run(ord(limit_order(2, 0, 2, Side::Buy, 100, 1)), false); // reference 100
    // price * qty = 1e10 * 4e9 exceeds int64: must be a value rejection, not a wrapped pass
    PX_CHECK(r.run(ord(limit_order(3, 0, 1, Side::Sell, kMaxPrice, 4'000'000'000u)), false).risk == RiskReject::ValueTooLarge);
    PX_CHECK(r.run(ord(market_order(4, 0, 2, Side::Buy, 4'000'000'000u)), false).risk == RiskReject::ValueTooLarge);
    RiskLimits z;
    z.max_messages = 1;
    z.throttle_window = 0; // would divide by zero
    Rig rz(z);
    PX_CHECK(rz.run(ord(limit_order(1, 0, 1, Side::Buy, 10, 1)), false).risk == RiskReject::None);
}

void test_unknown_types_change_nothing() {
    Rig r(limits());
    r.run(ord(limit_order(1, 0, 1, Side::Sell, 100, 5)), false);
    const State before = state_of(r);
    const std::uint64_t out = r.outputs;
    OrderRequest bad = limit_order(2, 0, 2, Side::Buy, 100, 5);
    bad.type = static_cast<ReqType>(99);
    PX_CHECK(r.run(ord(bad), false).risk == RiskReject::BadRequest);
    PX_CHECK(!r.run(ord(bad), false).engine_ran);
    PX_CHECK(r.run(ord(open_auction(0)), false).risk == RiskReject::VenueOnly); // a session may not open one
    PX_CHECK(r.run(ord(uncross(0)), false).risk == RiskReject::VenueOnly);
    Command k = admin(static_cast<CmdKind>(77));
    PX_CHECK(r.run(k, false).risk == RiskReject::BadRequest);
    PX_CHECK(r.engine.resting_orders() == 1 && state_of(r).book[0].leaves == 5 && r.outputs == out + 4);
    PX_CHECK(same(before, state_of(r)) || before.feed_seq == state_of(r).feed_seq); // only rejection reports left
}

void test_replay_is_silent_and_reentry_refused() {
    Rig r(limits());
    r.run(ord(limit_order(1, 0, 1, Side::Sell, 100, 5)), true);
    r.run(ord(limit_order(2, 0, 2, Side::Buy, 100, 5)), true);
    r.run(ord(limit_order(3, 0, 2, Side::Buy, 300, 5)), true); // a rejected one, too
    PX_CHECK(r.outputs == 0 && !r.pub->muted());
    PX_CHECK(r.pub->feed_seq() > 0 && r.pub->next_report_seq(1) > 1); // numbering advanced anyway
    // A callback that tries to submit during apply gets refused and changes nothing.
    MatchingEngine eng;
    eng.add_instrument("AAA", kTick);
    RiskGate gate(limits());
    DurableEngine dur(eng, "");
    Transition* tp = nullptr;
    bool refused = false, was_busy = false;
    Publisher pub(nullptr, [&](const Report&) {
        was_busy = tp->in_apply();
        refused = tp->apply(99, ord(limit_order(77, 0, 1, Side::Buy, 10, 1)), false).risk == RiskReject::BadRequest;
    });
    Transition tr(gate, dur, pub, nullptr);
    tp = &tr;
    tr.apply(1, ord(limit_order(1, 0, 1, Side::Buy, 10, 1)), false);
    PX_CHECK(was_busy && refused && eng.resting_orders() == 1 && !tr.in_apply());
}


// A market order under a collar becomes a limit at last +/- collar. That bound can be off the
// tick, below zero or above the highest legal price, and the engine refused all three, so a
// valid market order, a sale in a falling market above all, could not trade.
void test_collared_market_order_always_has_a_legal_price() {
    constexpr Price tick = 100;
    constexpr Price top = kMaxPrice - kMaxPrice % tick;
    const struct { Price last, collar, want; Side side; } cases[] = {
        {1000, 100, 1100, Side::Buy},  {1000, 150, 1100, Side::Buy},  {1000, 150, 900, Side::Sell},
        {1000, 1000, 100, Side::Sell}, {1000, 5000, 100, Side::Sell}, {top, 500, top, Side::Buy},
        {1000, 50, 1000, Side::Buy},   {1000, 50, 1000, Side::Sell},
    };
    for (const auto& k : cases) {
        RiskLimits lim;
        lim.collar = k.collar;
        RiskGate gate(lim);
        ExecEvent t;
        t.type = EventType::Trade;
        t.instr = 0;
        t.price = k.last;
        gate.on_event(t);
        OrderRequest r = market_order(1, 0, 1, k.side, 5);
        PX_CHECK(gate.check(1, r, RestingBook{}, tick) == RiskReject::None);
        PX_CHECK(r.ord == OrdType::Limit && r.price == k.want);
    }
}
} // namespace

int main() {
    test_collared_market_order_always_has_a_legal_price();
    test_every_split();
    test_market_cap_policy();
    test_arithmetic_does_not_wrap();
    test_unknown_types_change_nothing();
    test_replay_is_silent_and_reentry_refused();
    PX_TEST_REPORT_AND_RETURN();
}
