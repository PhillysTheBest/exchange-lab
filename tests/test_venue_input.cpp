// tests/test_venue_input.cpp — input validation, sequencing and safe retries.
//
// Four properties, each checked on the real types:
//   1. Malformed requests are told apart from valid ones, field by field, and a
//      valid Cancel is never refused for fields it does not use.
//   2. An unknown request type cannot reach the auction logic: no trade, no
//      phase change. A trusted uncross still works.
//   3. Sequencer::preview moves nothing; commit takes the numbers exactly once.
//   4. A message whose append failed can be offered again with the same client
//      sequence and is applied once; a committed one is a duplicate.
#include "px/matching_engine.hpp"
#include "test_harness.hpp"
#include "venue/sequencer.hpp"
#include "venue/validate.hpp"
#include "venue/wire.hpp"

#include <cstdio>
#include <vector>

using namespace px;
using namespace px::venue;

namespace {

constexpr Price kP = 100 * kPriceScale;

OrderRequest good_new() { return limit_order(1, 0, 7, Side::Buy, kP, 5); }

void test_validate_matrix() {
    PX_CHECK(validate_request(good_new()) == Validity::Ok);
    OrderRequest r = good_new();
    r.ord = static_cast<OrdType>(2);
    PX_CHECK(validate_request(r) == Validity::BadOrdType);
    r = good_new();
    r.tif = static_cast<Tif>(9);
    PX_CHECK(validate_request(r) == Validity::BadTif);
    r = good_new();
    r.side = static_cast<Side>(2);
    PX_CHECK(validate_request(r) == Validity::BadSide);
    r = good_new();
    r.price = -1;
    PX_CHECK(validate_request(r) == Validity::BadPrice);
    r.price = kMaxPrice + 1;
    PX_CHECK(validate_request(r) == Validity::BadPrice);
    r.price = kMaxPrice;
    PX_CHECK(validate_request(r) == Validity::Ok);
    r.price = 0; // zero is a business rejection (the engine says InvalidPrice), not malformed
    PX_CHECK(validate_request(r) == Validity::Ok);
    r = good_new();
    r.qty = 0; // likewise InvalidQty
    PX_CHECK(validate_request(r) == Validity::Ok);
    // A market order's price is unused, so any value is representable.
    r = good_new();
    r.ord = OrdType::Market;
    r.tif = Tif::IOC;
    r.price = -77;
    PX_CHECK(validate_request(r) == Validity::Ok);

    // Cancel reads only order_id, instr and owner: garbage elsewhere is fine.
    OrderRequest c = cancel_order(5, 0, 7);
    PX_CHECK(validate_request(c) == Validity::Ok);
    c.price = -5;
    c.qty = 0xffffffffu;
    c.ord = static_cast<OrdType>(200);
    c.tif = static_cast<Tif>(200);
    c.side = static_cast<Side>(200);
    PX_CHECK(validate_request(c) == Validity::Ok);

    // Amend reads price and qty; its tif, ord and side are not used.
    OrderRequest a = good_new();
    a.type = ReqType::Amend;
    a.tif = static_cast<Tif>(9);
    PX_CHECK(validate_request(a) == Validity::Ok);
    a.price = kMaxPrice + 1;
    PX_CHECK(validate_request(a) == Validity::BadPrice);

    // Clients cannot send operator requests, nor a type nobody defined.
    PX_CHECK(validate_request(open_auction(0)) == Validity::BadType);
    PX_CHECK(validate_request(uncross(0)) == Validity::BadType);
    OrderRequest u = good_new();
    u.type = static_cast<ReqType>(5);
    PX_CHECK(validate_request(u) == Validity::BadType);
    u.type = static_cast<ReqType>(255);
    PX_CHECK(validate_request(u) == Validity::BadType);

    // Typed entry point: only an Order command carrying a valid client request.
    Command cmd;
    cmd.session = 0;
    cmd.client_seq = 1;
    cmd.req = good_new();
    PX_CHECK(validate_client_command(cmd) == Validity::Ok);
    for (CmdKind k : {CmdKind::Kill, CmdKind::Revive, CmdKind::OpenAuction, CmdKind::Uncross, CmdKind::PullOrders}) {
        cmd.kind = k;
        PX_CHECK(validate_client_command(cmd) == Validity::BadType);
    }
    cmd.kind = static_cast<CmdKind>(99);
    PX_CHECK(validate_client_command(cmd) == Validity::BadType);
}

void test_wire_checked() {
    // The decoded path gives the same verdicts as the typed one.
    std::vector<std::uint8_t> out;
    OrderRequest bad = good_new();
    bad.side = static_cast<Side>(9);
    frame_order(out, 1, bad);
    frame_order(out, 2, good_new());
    frame_order(out, 3, open_auction(0));
    FrameReader fr;
    fr.feed(out.data(), out.size());
    Frame f;
    std::uint64_t seq = 0;
    OrderRequest req;
    Validity v = Validity::Ok;
    PX_CHECK(fr.next(f) && parse_order_checked(f, seq, req, v) && seq == 1 && v == Validity::BadSide);
    PX_CHECK(fr.next(f) && parse_order_checked(f, seq, req, v) && seq == 2 && v == Validity::Ok);
    PX_CHECK(fr.next(f) && parse_order_checked(f, seq, req, v) && seq == 3 && v == Validity::BadType);
    PX_CHECK(why_invalid(Validity::BadType) == kWhyInvalidBase + 1 && why_invalid(Validity::BadType) > 3);
    // A wrong-length body is a shape error, not a validity verdict.
    Frame shortf;
    shortf.type = 'O';
    shortf.body.assign(10, 0);
    PX_CHECK(!parse_order_checked(shortf, seq, req, v));
}

struct Engine {
    MatchingEngine e;
    std::vector<ExecEvent> ev;
    InstrumentId x;
    Engine() : x(e.add_instrument("X", 100)) {}
    void run(const OrderRequest& r) {
        ev.clear();
        e.process(r, EventSink(this, [](void* c, const ExecEvent& e2) { static_cast<Engine*>(c)->ev.push_back(e2); }));
    }
};

void test_engine_dispatch() {
    Engine g;
    g.run(open_auction(g.x));
    PX_CHECK(g.ev.size() == 1 && g.ev[0].type == EventType::Phase && g.ev[0].reason == static_cast<std::uint8_t>(BookPhase::Auction));
    g.run(limit_order(1, g.x, 1, Side::Buy, kP, 10));
    g.run(limit_order(2, g.x, 2, Side::Sell, kP, 10));
    PX_CHECK(g.e.resting_orders() == 2); // collecting, not matching

    // An unknown type, aimed at the auction instrument, must not uncross it.
    for (int t : {5, 6, 100, 255}) {
        OrderRequest bogus = uncross(g.x);
        bogus.type = static_cast<ReqType>(t);
        g.run(bogus);
        PX_CHECK(g.ev.size() == 1 && g.ev[0].type == EventType::Rejected &&
                 g.ev[0].reason == static_cast<std::uint8_t>(RejectReason::InvalidType));
        PX_CHECK(g.e.resting_orders() == 2); // no trade, nothing removed
    }
    // Still in the auction: a market order is refused as WrongPhase, which it
    // would not be had a bogus request closed the auction.
    OrderRequest m = limit_order(3, g.x, 3, Side::Buy, 0, 1, Tif::IOC);
    m.ord = OrdType::Market;
    g.run(m);
    PX_CHECK(g.ev.size() == 1 && g.ev[0].reason == static_cast<std::uint8_t>(RejectReason::WrongPhase));
    // And an open request out of turn still says WrongPhase: types are told apart.
    g.run(open_auction(g.x));
    PX_CHECK(g.ev.size() == 1 && g.ev[0].reason == static_cast<std::uint8_t>(RejectReason::WrongPhase));

    // The legitimate uncross still works: one trade, back to continuous.
    g.run(uncross(g.x));
    std::size_t trades = 0;
    bool phase = false;
    for (const ExecEvent& e : g.ev) {
        trades += e.type == EventType::Trade;
        phase = phase || (e.type == EventType::Phase && e.reason == static_cast<std::uint8_t>(BookPhase::Continuous));
    }
    PX_CHECK(trades == 1 && phase && g.e.resting_orders() == 0);
}

void test_preview_and_commit() {
    Sequencer s(2);
    std::uint64_t a = 0, b = 0;
    PX_CHECK(s.preview(0, 1, a) == Admit::Accepted && a == 1);
    PX_CHECK(s.preview(0, 1, b) == Admit::Accepted && b == 1); // twice, same candidate
    PX_CHECK(s.in_seq() == 0 && s.expected(0) == 1 && s.expected(1) == 1);
    s.commit(0, 1, a);
    PX_CHECK(s.in_seq() == 1 && s.expected(0) == 2);
    PX_CHECK(s.preview(0, 1, b) == Admit::Duplicate);
    PX_CHECK(s.preview(0, 3, b) == Admit::Gap);
    PX_CHECK(s.in_seq() == 1 && s.expected(0) == 2); // refusals consume nothing
    PX_CHECK(s.preview(2, 1, b) == Admit::UnknownSession);
    // Two sessions interleaved share one stream.
    PX_CHECK(s.preview(1, 1, b) == Admit::Accepted && b == 2);
    s.commit(1, 1, b);
    PX_CHECK(s.preview(0, 2, a) == Admit::Accepted && a == 3);
    // An operator command takes the next place without a client number.
    PX_CHECK(s.next_in_seq() == 3);
    s.commit_admin(3);
    PX_CHECK(s.in_seq() == 3 && s.expected(0) == 2 && s.expected(1) == 2);
    PX_CHECK(s.preview(0, 2, a) == Admit::Accepted && a == 4);
    // Recovery: restore reaches the same cursors as live commits did.
    Sequencer r(2);
    r.restore(0, 1, 1);
    r.restore(1, 1, 2);
    r.commit_admin(3);
    PX_CHECK(r.in_seq() == s.in_seq() && r.expected(0) == s.expected(0) && r.expected(1) == s.expected(1));
    // admit() is still preview + commit.
    Sequencer t(1);
    std::uint64_t n = 0;
    PX_CHECK(t.admit(0, 1, n) == Admit::Accepted && n == 1 && t.admit(0, 1, n) == Admit::Duplicate && t.in_seq() == 1);
}

// A journal that can fail: the consumer of the sequencer, as the venue will be.
void test_retry_after_failed_append() {
    MergeSequencer<64> m(2);
    auto push = [&](std::uint32_t s, std::uint64_t cs, OrderId id) {
        Inbound in;
        in.client_seq = cs;
        in.req = limit_order(id, 0, 1, Side::Buy, kP, 1);
        PX_CHECK(m.ring(s).try_push(in));
    };
    push(0, 1, 10);
    push(0, 2, 11);
    push(1, 1, 20);

    bool storage_ok = false;
    std::vector<std::pair<std::uint64_t, OrderId>> committed; // (in_seq, order id)
    std::vector<std::uint64_t> offered_candidates;
    auto consumer = [&](const Inbound& in, std::uint64_t cand) {
        offered_candidates.push_back(cand);
        if (!storage_ok) return Disposition::Retry; // append said NotWritten
        m.sequencer().commit(in.session, in.client_seq, cand);
        committed.emplace_back(cand, in.req.order_id);
        return Disposition::Committed;
    };
    m.poll(consumer);
    PX_CHECK(committed.empty());
    PX_CHECK(m.sequencer().in_seq() == 0 && m.sequencer().expected(0) == 1 && m.sequencer().expected(1) == 1);
    PX_CHECK(m.holding(0) && m.holding(1)); // held, not lost
    PX_CHECK(m.duplicates() == 0 && m.gaps() == 0);
    // Repeated failures keep the same candidate number.
    m.poll(consumer);
    for (std::uint64_t c : offered_candidates) PX_CHECK(c == 1);

    storage_ok = true;
    for (int i = 0; i < 6; ++i) m.poll(consumer);
    PX_CHECK(!m.holding(0) && !m.holding(1));
    // Everything arrived once; the held messages went first, each session in order,
    // and the stream is gapless.
    PX_CHECK(committed.size() == 3);
    for (std::size_t i = 0; i < committed.size(); ++i) PX_CHECK(committed[i].first == i + 1);
    PX_CHECK(committed[0].second == 10 && committed[1].second == 20 && committed[2].second == 11);
    PX_CHECK(m.sequencer().in_seq() == 3 && m.sequencer().expected(0) == 3 && m.sequencer().expected(1) == 2);
    PX_CHECK(m.uncommitted() == 0);

    // The same message again (a client resend) is now a duplicate and is not offered.
    const std::size_t before = offered_candidates.size();
    push(0, 1, 10);
    m.poll(consumer);
    PX_CHECK(m.duplicates() == 1 && offered_candidates.size() == before && committed.size() == 3);
    // A skipped number is a gap, also not offered.
    push(1, 5, 99);
    m.poll(consumer);
    PX_CHECK(m.gaps() == 1 && offered_candidates.size() == before && m.sequencer().expected(1) == 2);

    // A consumer that says Committed without committing is caught.
    push(1, 2, 21);
    m.poll([&](const Inbound&, std::uint64_t) { return Disposition::Committed; });
    PX_CHECK(m.uncommitted() == 1);
}

void test_legacy_poll_form() {
    MergeSequencer<64> m(1);
    Inbound in;
    in.client_seq = 1;
    PX_CHECK(m.ring(0).try_push(in));
    std::uint64_t seen = 0;
    m.poll([&](std::uint64_t num, const Inbound& i) { seen = num * 100 + i.session; });
    PX_CHECK(seen == 100 && m.sequencer().in_seq() == 1 && m.sequencer().expected(0) == 2);
}

} // namespace

int main() {
    test_validate_matrix();
    test_wire_checked();
    test_engine_dispatch();
    test_preview_and_commit();
    test_retry_after_failed_append();
    test_legacy_poll_form();
    PX_TEST_REPORT_AND_RETURN();
}
