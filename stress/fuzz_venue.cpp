// stress/fuzz_venue.cpp — libFuzzer target for everything that takes outside bytes or requests.
//
// The first byte picks a surface, the rest is that surface's input:
//   engine    MatchingEngine::process() with raw and near-valid requests, enum bytes included
//   session   hostile frames, split anywhere, through FrameReader and the decoder into a Venue with
//             fuzzed risk limits and operator commands. The public feed must rebuild the engine's
//             book, and replaying the accepted commands must land on the same state
//   wire      raw bytes into FrameReader and every decoder
//   journal   raw and re-checksummed v2 journal bytes into the scanner, then into a replay
//   snapshot  raw and re-checksummed snapshot files into load_snapshot() and restore()
//
// A crash is a sanitizer report or a CHECK. Build and run lines: stress/README.md.
#include "px/matching_engine.hpp"
#include "venue/venue.hpp"
#include "venue/wire.hpp"

#include <fuzzer/FuzzedDataProvider.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <unistd.h>
#include <vector>

using namespace px;
using namespace px::venue;

#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::fprintf(stderr, "CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::abort();                                                           \
        }                                                                           \
    } while (0)

namespace {

constexpr std::size_t kMaxOps = 512;
constexpr std::uint32_t kSessions = 3;

// Tiny, so the pools, the level index and the id map all fill up and wrap within one input.
EngineConfig tiny() {
    EngineConfig c;
    c.max_orders = 24;
    c.max_levels = 10;
    c.levels_per_side = 6;
    c.max_instruments = 3;
    return c;
}
void add_instruments(MatchingEngine& e) {
    e.add_instrument("ONE", 1);
    e.add_instrument("CENT", 100);
    e.add_instrument("A-SYMBOL-LONGER-THAN-THE-FIELD", kMaxPrice);
}

Price fuzz_price(FuzzedDataProvider& in) {
    static constexpr Price edge[] = {0, 1, -1, 99, 100, kMaxPrice - 1, kMaxPrice, kMaxPrice + 1,
                                     std::numeric_limits<Price>::max(), std::numeric_limits<Price>::min(),
                                     std::numeric_limits<Price>::min() + 1};
    switch (in.ConsumeIntegralInRange<int>(0, 3)) {
    case 0: return in.PickValueInArray(edge);
    case 1: return in.ConsumeIntegral<Price>();
    default: return 100 * in.ConsumeIntegralInRange<Price>(1, 12);
    }
}
Qty fuzz_qty(FuzzedDataProvider& in) {
    static constexpr Qty edge[] = {0, 1, std::numeric_limits<Qty>::max(), std::numeric_limits<Qty>::max() - 1, 1u << 31};
    return in.ConsumeBool() ? in.PickValueInArray(edge) : in.ConsumeIntegralInRange<Qty>(1, 50);
}
OrderRequest fuzz_request(FuzzedDataProvider& in) {
    OrderRequest r;
    const bool raw = in.ConsumeIntegralInRange<int>(0, 7) == 0; // one in eight ignores every enum's domain
    const auto pick = [&](std::uint8_t hi) { return raw ? in.ConsumeIntegral<std::uint8_t>() : in.ConsumeIntegralInRange<std::uint8_t>(0, hi); };
    r.type = static_cast<ReqType>(pick(4));
    r.ord = static_cast<OrdType>(pick(1));
    r.tif = static_cast<Tif>(pick(1));
    r.side = static_cast<Side>(pick(1));
    r.order_id = raw ? in.ConsumeIntegral<OrderId>() : in.ConsumeIntegralInRange<OrderId>(0, 40);
    if (!raw && r.order_id == 40) r.order_id = kInvalidOrderId;
    r.instr = raw ? in.ConsumeIntegral<InstrumentId>() : in.ConsumeIntegralInRange<InstrumentId>(0, 3);
    r.owner = raw ? in.ConsumeIntegral<OwnerId>() : in.ConsumeIntegralInRange<OwnerId>(0, 3);
    r.price = fuzz_price(in);
    r.qty = fuzz_qty(in);
    return r;
}

void check_engine(const MatchingEngine& e) {
    const char* why = nullptr;
    if (!e.check_invariants(&why)) {
        std::fprintf(stderr, "engine invariant broken: %s\n", why ? why : "?");
        std::abort();
    }
}

void fuzz_engine(FuzzedDataProvider& in) {
    MatchingEngine e(tiny());
    add_instruments(e);
    struct Seen {
        SeqNum next = 1;
        std::uint64_t events = 0;
    } seen;
    const EventSink sink(&seen, [](void* c, const ExecEvent& ev) {
        auto* s = static_cast<Seen*>(c);
        CHECK(ev.seq == s->next);
        ++s->next;
        ++s->events;
    });
    for (std::size_t n = 0; n < kMaxOps && in.remaining_bytes() > 0; ++n) {
        const std::uint64_t before = seen.events;
        const std::size_t live = e.resting_orders();
        e.process(fuzz_request(in), sink);
        CHECK(seen.events > before);                          // every request is answered
        CHECK(seen.events - before <= 2 + 2 * (live + 1));    // and never by more than the book can explain
        check_engine(e);
    }
}

// ---- the venue, with a listener on its public feed ----

struct Rig {
    MatchingEngine engine{tiny()};
    FeedBook feed;
    std::unique_ptr<Venue> venue;
    OrdType sent = OrdType::Limit; // of the order being submitted
    explicit Rig(const RiskLimits& lim) {
        add_instruments(engine);
        venue = std::make_unique<Venue>(engine, kSessions, lim, "",
                                        [this](const FeedMsg& m) { CHECK(feed.apply(m) == FeedBook::Result::Applied); },
                                        [this](const Report& r) {
                                            // The gate prices a market order itself, so a bad price is the venue's bug.
                                            CHECK(sent != OrdType::Market || r.type != ReportType::Rejected ||
                                                  r.reason != static_cast<std::uint8_t>(RejectReason::InvalidPrice));
                                        });
    }
    void check() const {
        check_engine(engine);
        check_feed(feed);
        FeedBook late; // a listener that joins now, from the snapshot alone
        late.load(venue->publisher().snapshot());
        check_feed(late);
    }
    void check_feed(const FeedBook& feed) const {
        CHECK(feed.resting_orders() == engine.resting_orders());
        for (InstrumentId i = 0; i < engine.instrument_count(); ++i) {
            CHECK(feed.in_auction(i) == engine.in_auction(i));
            for (const Side s : {Side::Buy, Side::Sell}) {
                const auto lv = feed.levels(i, s);
                CHECK(lv.size() == engine.depth(i, s));
                for (std::uint32_t k = 0; k < lv.size(); ++k) {
                    const LevelView v = engine.level(i, s, k);
                    CHECK(v.price == lv[k].price && v.qty == lv[k].qty && v.orders == lv[k].orders);
                }
            }
        }
    }
};

// Everything a restart must bring back.
void check_same(Venue& a, MatchingEngine& ea, Sequencer& seq, RiskGate& risk, DurableEngine& durable, Publisher& pub,
                MatchingEngine& eb) {
    CHECK(a.sequencer().in_seq() == seq.in_seq());
    for (std::uint32_t s = 0; s < kSessions; ++s) CHECK(a.sequencer().expected(s) == seq.expected(s));
    CHECK(ea.next_seq() == eb.next_seq() && ea.resting_orders() == eb.resting_orders());
    CHECK(a.publisher().feed_seq() == pub.feed_seq());
    for (OwnerId o = 0; o < 4; ++o) {
        CHECK(a.risk().killed(o) == risk.killed(o) && a.risk().window_count(o) == risk.window_count(o));
        CHECK(a.durable().resting().open_count(o) == durable.resting().open_count(o));
        CHECK(a.publisher().next_report_seq(o) == pub.next_report_seq(o));
    }
    for (InstrumentId i = 0; i < 3; ++i) CHECK(a.risk().last_trade(i) == risk.last_trade(i));
}

RiskLimits fuzz_limits(FuzzedDataProvider& in) {
    RiskLimits l;
    if (in.ConsumeBool()) l.max_order_qty = in.ConsumeIntegral<Qty>();
    if (in.ConsumeBool()) l.max_order_value = in.ConsumeIntegral<std::int64_t>();
    if (in.ConsumeBool()) l.collar = in.ConsumeBool() ? in.ConsumeIntegral<Price>() : in.ConsumeIntegralInRange<Price>(1, 500);
    if (in.ConsumeBool()) l.max_open_orders = in.ConsumeIntegralInRange<std::uint32_t>(0, 8);
    if (in.ConsumeBool()) l.max_messages = in.ConsumeIntegralInRange<std::uint32_t>(0, 8);
    l.throttle_window = in.ConsumeBool() ? in.ConsumeIntegral<std::uint64_t>() : in.ConsumeIntegralInRange<std::uint64_t>(0, 20);
    return l;
}

void fuzz_session(FuzzedDataProvider& in) {
    const RiskLimits lim = fuzz_limits(in);
    Rig rig(lim);
    Venue& v = *rig.venue;
    FrameReader readers[kSessions];
    std::vector<Command> committed;
    const auto note = [&](const Command& c, std::uint64_t before) {
        if (v.sequencer().in_seq() == before + 1) committed.push_back(c);
        else CHECK(v.sequencer().in_seq() == before);
    };
    for (std::size_t n = 0; n < kMaxOps && in.remaining_bytes() > 0; ++n) {
        const std::uint64_t before = v.sequencer().in_seq();
        Command c;
        const int what = in.ConsumeIntegralInRange<int>(0, 15);
        if (what < 5) { // an operator action, on arguments nobody checked
            c.req.owner = in.ConsumeIntegralInRange<OwnerId>(0, 4);
            c.req.instr = in.ConsumeIntegralInRange<InstrumentId>(0, 4);
            switch (what) {
            case 0: c.kind = CmdKind::Kill; v.kill(c.req.owner); break;
            case 1: c.kind = CmdKind::Revive; v.revive(c.req.owner); break;
            case 2: c.kind = CmdKind::PullOrders; v.pull_orders(c.req.owner); break;
            case 3: c.kind = CmdKind::OpenAuction; v.open_auction(c.req.instr); break;
            default: c.kind = CmdKind::Uncross; v.uncross(c.req.instr); break;
            }
            note(c, before);
        } else {
            const std::uint32_t s = in.ConsumeIntegralInRange<std::uint32_t>(0, kSessions - 1);
            const std::uint64_t next = v.sequencer().expected(s);
            std::vector<std::uint8_t> bytes;
            frame_order(bytes, what == 5 ? in.ConsumeIntegral<std::uint64_t>() : next, fuzz_request(in));
            if (what == 6) { // damage one byte anywhere, the length included
                bytes[in.ConsumeIntegralInRange<std::size_t>(0, bytes.size() - 1)] ^= in.ConsumeIntegral<std::uint8_t>();
            }
            const std::size_t cut = in.ConsumeIntegralInRange<std::size_t>(0, bytes.size());
            readers[s].feed(bytes.data(), cut);
            readers[s].feed(bytes.data() + cut, bytes.size() - cut);
            Frame f;
            while (readers[s].next(f)) {
                const std::uint64_t at = v.sequencer().in_seq();
                Validity ok = Validity::Ok;
                std::uint64_t cseq = 0;
                OrderRequest req;
                if (!parse_order_checked(f, cseq, req, ok)) continue;
                rig.sent = req.type == ReqType::New ? req.ord : OrdType::Limit;
                const SubmitResult r = v.submit(s, cseq, req); // malformed ones too: submit() must refuse them itself
                CHECK((r.status == Status::Invalid) == (ok != Validity::Ok));
                c.kind = CmdKind::Order;
                c.session = s;
                c.client_seq = cseq;
                c.req = req;
                note(c, at);
            }
        }
        rig.check();
    }

    MatchingEngine e2(tiny());
    add_instruments(e2);
    Sequencer seq(kSessions);
    RiskGate risk(lim);
    DurableEngine durable(e2, "");
    Publisher pub(nullptr, nullptr);
    Transition tr(risk, durable, pub, nullptr);
    std::uint64_t n = 0;
    for (const Command& c : committed) CHECK(apply_committed(seq, tr, JournalEntry{++n, c}));
    check_same(v, rig.engine, seq, risk, durable, pub, e2);
}

void fuzz_wire(FuzzedDataProvider& in) {
    FrameReader rd;
    std::size_t fed = 0, out = 0;
    while (in.remaining_bytes() > 0) {
        const auto chunk = in.ConsumeBytes<std::uint8_t>(in.ConsumeIntegralInRange<std::size_t>(1, 300));
        rd.feed(chunk.data(), chunk.size());
        fed += chunk.size();
        Frame f;
        while (rd.next(f)) {
            out += 3 + f.body.size();
            CHECK(f.body.size() < kMaxFrame && out <= fed);
            std::uint32_t session = 0;
            OwnerId owner = 0;
            std::uint64_t u = 0;
            OrderRequest req;
            Validity v = Validity::Ok;
            Report rep;
            (void)parse_logon(f, session, owner);
            (void)parse_u64(f, 'A', u);
            (void)parse_u64(f, 'N', u);
            (void)parse_report(f, rep);
            if (parse_order_checked(f, u, req, v)) {
                std::vector<std::uint8_t> again; // decode then encode is the identity
                frame_order(again, u, req);
                CHECK(again.size() == 3 + f.body.size() && std::equal(f.body.begin(), f.body.end(), again.begin() + 3));
            }
        }
    }
}

void fuzz_journal(FuzzedDataProvider& in) {
    constexpr std::uint64_t cfg = 7;
    std::vector<std::uint8_t> file;
    if (in.ConsumeBool()) { // valid framing and checksums around fuzzed commands, then maybe damage
        file.resize(kJournalHeaderBytesV2);
        detail::encode_header_v2(file.data(), cfg);
        std::uint64_t cseq[kSessions] = {}, seq = 0;
        const std::size_t records = in.ConsumeIntegralInRange<std::size_t>(0, 64);
        for (std::size_t i = 0; i < records && in.remaining_bytes() > 0; ++i) {
            JournalEntry e;
            e.in_seq = ++seq;
            e.cmd.kind = static_cast<CmdKind>(in.ConsumeIntegralInRange<std::uint8_t>(0, 6));
            e.cmd.session = in.ConsumeIntegralInRange<std::uint32_t>(0, kSessions);
            e.cmd.client_seq = e.cmd.session < kSessions && e.cmd.kind == CmdKind::Order ? ++cseq[e.cmd.session] : 0;
            e.cmd.req = fuzz_request(in);
            file.resize(file.size() + kJournalRecordBytesV2);
            detail::encode_entry_v2(file.data() + file.size() - kJournalRecordBytesV2, e);
        }
        if (in.ConsumeBool()) file.resize(in.ConsumeIntegralInRange<std::size_t>(0, file.size()));
        if (!file.empty() && in.ConsumeBool())
            file[in.ConsumeIntegralInRange<std::size_t>(0, file.size() - 1)] ^= in.ConsumeIntegral<std::uint8_t>();
    } else {
        file = in.ConsumeRemainingBytes<std::uint8_t>();
    }
    std::vector<JournalEntry> all;
    const detail::ScanResult whole = detail::scan_v2(file.data(), file.size(), &cfg, 0, 0, all);
    CHECK(whole.good_bytes <= file.size() && whole.last_in_seq == all.size());
    CHECK(all.empty() || whole.good_bytes == kJournalHeaderBytesV2 + all.size() * kJournalRecordBytesV2);
    if (whole.good_bytes >= kJournalHeaderBytesV2) { // a follower resuming half way sees the same tail
        std::vector<JournalEntry> rest;
        const std::size_t half = all.size() / 2;
        const detail::ScanResult tail = detail::scan_v2(file.data(), file.size(), &cfg,
                                                       kJournalHeaderBytesV2 + half * kJournalRecordBytesV2, half, rest);
        CHECK(tail.status == whole.status && tail.good_bytes == whole.good_bytes && rest.size() == all.size() - half);
    }
    MatchingEngine e(tiny());
    add_instruments(e);
    Standby fresh(e, kSessions, RiskLimits{}, "");
    Publisher pub(nullptr, nullptr);
    Transition tr(fresh.risk(), fresh.durable(), pub, nullptr);
    for (const JournalEntry& entry : all)
        if (!apply_committed(fresh.sequencer(), tr, entry)) break; // refused is fine; undefined is not
    check_engine(e);
}

void fuzz_snapshot(FuzzedDataProvider& in) {
    static const std::string path = "/dev/shm/px-fuzz-snap-" + std::to_string(::getpid());
    const bool seal = in.ConsumeBool();
    auto b = in.ConsumeRemainingBytes<std::uint8_t>();
    constexpr std::size_t head = sizeof(kSnapshotMagic) + 32;
    if (seal) { // make the frame valid so the contents get past the checksum
        if (b.size() < head + 8) b.resize(head + 8);
        std::copy(std::begin(kSnapshotMagic), std::end(kSnapshotMagic), b.begin());
        const std::size_t body = b.size() - head - 8, orders = body / 27, auctions = (body % 27) / 2;
        b.resize(head + orders * 27 + auctions * 2 + 8);
        std::uint8_t* p = b.data() + sizeof(kSnapshotMagic) + 16;
        detail::put(p, orders, 8);
        detail::put(p, auctions, 8);
        p = b.data() + b.size() - 8;
        detail::put(p, detail::fnv(b.data(), b.size() - 8), 8);
    }
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) return;
    std::fwrite(b.data(), 1, b.size(), f);
    std::fclose(f);
    Snapshot s;
    if (load_snapshot(path, s)) {
        MatchingEngine e(tiny());
        add_instruments(e);
        DurableEngine d(e, "");
        if (d.restore(s)) CHECK(e.resting_orders() == s.orders.size() && d.resting().size() == s.orders.size());
        check_engine(e);
    }
    std::remove(path.c_str());
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size < 2) return 0;
    FuzzedDataProvider in(data + 1, size - 1);
    switch (data[0] % 8) { // the two stateful surfaces get most of the budget
    case 0: case 1: fuzz_engine(in); break;
    case 2: case 3: case 4: fuzz_session(in); break;
    case 5: fuzz_wire(in); break;
    case 6: fuzz_journal(in); break;
    default: fuzz_snapshot(in); break;
    }
    return 0;
}
