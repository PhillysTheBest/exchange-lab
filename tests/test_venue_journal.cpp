// tests/test_venue_journal.cpp — journal v2 only: codec, torn-tail repair, corruption refusal,
// storage faults, follower. Uses the real file codec and reader for every case.
#include "test_harness.hpp"
#include "venue/journal.hpp"
#include "venue/venue.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

using namespace px;
using namespace px::venue;

namespace {
constexpr std::uint64_t kCfg = 0xC0FFEEull;

std::string tmp_path(const char* tag) {
    static int n = 0;
    // temp_directory_path(), not "/tmp": a native Windows program cannot open an MSYS-style /tmp path.
    const std::string name = std::string("px_j2_") + tag + "_" + std::to_string(n++) + "_" +
                             std::to_string(reinterpret_cast<std::uintptr_t>(&n) & 0xffff) + ".bin";
    return (std::filesystem::temp_directory_path() / name).string();
}
std::vector<std::uint8_t> slurp(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}
void spit(const std::string& p, const std::vector<std::uint8_t>& b) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

Command order(std::uint32_t session, std::uint64_t cseq, std::uint64_t oid, Price px, Qty q) {
    Command c;
    c.kind = CmdKind::Order;
    c.session = session;
    c.client_seq = cseq;
    c.req.type = ReqType::New;
    c.req.order_id = oid;
    c.req.price = px;
    c.req.qty = q;
    c.req.owner = session + 1;
    c.req.instr = 0;
    c.req.side = (oid & 1) ? Side::Buy : Side::Sell;
    return c;
}
Command kill_cmd(OwnerId o) {
    Command c;
    c.kind = CmdKind::Kill;
    c.req.owner = o;
    return c;
}
bool same(const Command& a, const Command& b) {
    return a.kind == b.kind && a.session == b.session && a.client_seq == b.client_seq &&
           a.req.order_id == b.req.order_id && a.req.price == b.req.price && a.req.qty == b.req.qty &&
           a.req.owner == b.req.owner && a.req.instr == b.req.instr && a.req.type == b.req.type &&
           a.req.ord == b.req.ord && a.req.tif == b.req.tif && a.req.side == b.req.side;
}

std::vector<Command> sample() {
    return {order(0, 1, 1, 10000, 5), order(1, 1, 2, 10000, 7), order(0, 2, 3, 9900, 1),
            kill_cmd(2), order(1, 2, 4, 0, 1000000 /* a business-rejected size, still journaled */)};
}

// Writes `cmds` through the real writer. Returns the file bytes.
std::string write_journal(const std::vector<Command>& cmds) {
    const std::string p = tmp_path("w");
    std::vector<JournalEntry> h;
    JournalV2 j = JournalV2::open_exclusive(p, kCfg, h);
    PX_CHECK(j.status() == OpenStatus::Created && j.writable() && h.empty());
    std::uint64_t s = 0;
    for (const Command& c : cmds) PX_CHECK(j.append(++s, c) == AppendResult::Committed);
    return p;
}

void test_roundtrip_and_config() {
    const auto cmds = sample();
    const std::string p = write_journal(cmds);
    PX_CHECK(slurp(p).size() == kJournalHeaderBytesV2 + cmds.size() * kJournalRecordBytesV2);
    {
        std::vector<JournalEntry> h;
        JournalV2 j = JournalV2::open_exclusive(p, kCfg, h);
        PX_CHECK(j.status() == OpenStatus::Ok && j.last_in_seq() == cmds.size());
        PX_CHECK(h.size() == cmds.size());
        for (std::size_t i = 0; i < h.size() && i < cmds.size(); ++i)
            PX_CHECK(h[i].in_seq == i + 1 && same(h[i].cmd, cmds[i]));
        PX_CHECK(j.append(cmds.size() + 1, order(0, 3, 9, 1, 1)) == AppendResult::Committed);
        PX_CHECK(j.append(cmds.size() + 5, order(0, 4, 9, 1, 1)) == AppendResult::NotWritten); // gap refused
    }
    const auto before = slurp(p);
    std::vector<JournalEntry> h;
    JournalV2 bad = JournalV2::open_exclusive(p, kCfg + 1, h);
    PX_CHECK(bad.status() == OpenStatus::ConfigMismatch && !bad.writable() && h.empty());
    PX_CHECK(bad.append(99, order(0, 1, 1, 1, 1)) == AppendResult::NotWritten);
    PX_CHECK(slurp(p) == before);
    std::remove(p.c_str());
}

void test_torn_tail_every_cut() {
    const auto cmds = sample();
    const std::string src = write_journal(cmds);
    const auto full = slurp(src);
    const std::size_t last_start = kJournalHeaderBytesV2 + (cmds.size() - 1) * kJournalRecordBytesV2;
    for (std::size_t cut = last_start; cut <= full.size(); ++cut) {
        const std::string p = tmp_path("cut");
        spit(p, std::vector<std::uint8_t>(full.begin(), full.begin() + static_cast<long>(cut)));
        std::vector<JournalEntry> h;
        {
            JournalV2 j = JournalV2::open_exclusive(p, kCfg, h);
            const bool complete = cut == full.size();
            const std::size_t want = complete ? cmds.size() : cmds.size() - 1;
            PX_CHECK(h.size() == want);
            PX_CHECK(j.status() == (complete || cut == last_start ? OpenStatus::Ok : OpenStatus::RepairedTail));
            PX_CHECK(j.writable() && j.last_in_seq() == want);
            PX_CHECK(j.append(want + 1, order(1, 9, 77, 5, 5)) == AppendResult::Committed);
        }
        std::vector<JournalEntry> h2;
        JournalV2 j2 = JournalV2::open_exclusive(p, kCfg, h2);
        const std::size_t want2 = (cut == full.size() ? cmds.size() : cmds.size() - 1) + 1;
        PX_CHECK(j2.status() == OpenStatus::Ok && h2.size() == want2 && j2.last_in_seq() == want2);
        PX_CHECK(h2.back().cmd.req.order_id == 77); // the post-repair record survived the restart
        std::remove(p.c_str());
    }
    std::remove(src.c_str());
}

void test_torn_header_and_garbage_tail() {
    {   // a creation interrupted inside the header
        const std::string p = tmp_path("th");
        spit(p, {'P', 'X', 'J', 'R', 'N'});
        std::vector<JournalEntry> h;
        JournalV2 j = JournalV2::open_exclusive(p, kCfg, h);
        PX_CHECK(j.status() == OpenStatus::RepairedTail && j.writable() && j.append(1, kill_cmd(1)) == AppendResult::Committed);
        std::remove(p.c_str());
    }
    {   // short tail whose in_seq is wrong: framing damage, not a torn append
        const std::string src = write_journal(sample());
        auto b = slurp(src);
        b.resize(b.size() + 12, 0xAB);
        const std::string p = tmp_path("gt");
        spit(p, b);
        std::vector<JournalEntry> h;
        JournalV2 j = JournalV2::open_exclusive(p, kCfg, h);
        PX_CHECK(j.status() == OpenStatus::Corrupt && !j.writable() && slurp(p) == b);
        std::remove(p.c_str());
        std::remove(src.c_str());
    }
}

void test_corruption_refused() {
    const auto cmds = sample();
    const std::string src = write_journal(cmds);
    const auto full = slurp(src);
    auto expect_refused = [&](const std::vector<std::uint8_t>& b, OpenStatus want, std::uint64_t fail_at) {
        const std::string p = tmp_path("bad");
        spit(p, b);
        std::vector<JournalEntry> h;
        JournalV2 j = JournalV2::open_exclusive(p, kCfg, h);
        PX_CHECK(j.status() == want);
        PX_CHECK(!j.writable() && h.empty());
        PX_CHECK(j.append(j.last_in_seq() + 1, order(0, 1, 1, 1, 1)) == AppendResult::NotWritten);
        PX_CHECK(j.fail_offset() == fail_at);
        PX_CHECK(slurp(p) == b); // evidence preserved
        std::remove(p.c_str());
    };
    // interior record damaged, valid suffix retained
    auto b = full;
    const std::size_t rec2 = kJournalHeaderBytesV2 + 2 * kJournalRecordBytesV2;
    b[rec2 + 20] ^= 0x40;
    expect_refused(b, OpenStatus::Corrupt, rec2);
    // last complete record damaged
    b = full;
    b[full.size() - 3] ^= 0x01;
    expect_refused(b, OpenStatus::Corrupt, full.size() - kJournalRecordBytesV2);
    // record removed from the middle: whole file still frame-aligned
    b = full;
    b.erase(b.begin() + static_cast<long>(rec2), b.begin() + static_cast<long>(rec2 + kJournalRecordBytesV2));
    expect_refused(b, OpenStatus::SequenceGap, rec2);
    // header damaged / wrong magic / v1 file
    b = full;
    b[10] ^= 1;
    expect_refused(b, OpenStatus::Corrupt, 0);
    b = full;
    b[7] = '1';
    expect_refused(b, OpenStatus::BadFormat, 0);
    std::remove(src.c_str());
}

void test_io_error_and_owner() {
    std::vector<JournalEntry> h;
    JournalV2 j = JournalV2::open_exclusive("/nonexistent_dir_px/j.bin", kCfg, h);
    PX_CHECK(j.status() == OpenStatus::IoError && !j.writable());
#if defined(__unix__) || defined(__APPLE__)
    const std::string p = write_journal(sample());
    const auto before = slurp(p);
    std::vector<JournalEntry> h1, h2;
    JournalV2 a = JournalV2::open_exclusive(p, kCfg, h1);
    PX_CHECK(a.writable());
    JournalV2 b = JournalV2::open_exclusive(p, kCfg, h2);
    PX_CHECK(b.status() == OpenStatus::NotOwner && !b.writable());
    PX_CHECK(slurp(p) == before);
    std::remove(p.c_str());
#endif
}

void test_storage_faults() {
    // 0: committed, 1: nothing written, 2: short write, 3: (never reached) / flush failure
    for (int mode = 0; mode < 3; ++mode) {
        const std::string p = tmp_path("flt");
        std::vector<JournalEntry> h;
        {
            JournalV2 j = JournalV2::open_exclusive(p, kCfg, h);
            JournalV2::FaultPlan plan;
            if (mode == 0) plan.fail_write_at = 1;
            if (mode == 1) plan.short_write_at = 1;
            if (mode == 2) plan.flush_fail_at = 1;
            j.set_fault_plan(plan);
            PX_CHECK(j.append(1, order(0, 1, 1, 10000, 5)) == AppendResult::Committed);
            const AppendResult r = j.append(2, order(0, 2, 2, 10000, 5));
            if (mode == 0) {
                PX_CHECK(r == AppendResult::NotWritten && !j.blocked() && j.writable());
                PX_CHECK(j.append(2, order(0, 2, 2, 10000, 5)) == AppendResult::Committed); // same seq retried
            } else {
                PX_CHECK(r == AppendResult::Indeterminate && j.blocked() && !j.writable());
                PX_CHECK(j.append(3, order(0, 3, 3, 1, 1)) == AppendResult::NotWritten); // frozen
                PX_CHECK(j.last_in_seq() == 1);
            }
        }
        std::vector<JournalEntry> h2;
        JournalV2 j2 = JournalV2::open_exclusive(p, kCfg, h2);
        // A fresh open resolves the ambiguity from the file itself.
        if (mode == 0) PX_CHECK(h2.size() == 2 && j2.status() == OpenStatus::Ok);
        if (mode == 1) PX_CHECK(h2.size() == 1 && j2.status() == OpenStatus::RepairedTail);
        if (mode == 2) PX_CHECK(h2.size() == 2 && j2.status() == OpenStatus::Ok); // complete record present
        PX_CHECK(j2.writable());
        PX_CHECK(j2.append(h2.size() + 1, order(0, 9, 9, 1, 1)) == AppendResult::Committed);
        std::remove(p.c_str());
    }
}

void test_follower() {
    const std::string src = write_journal(sample());
    const auto full = slurp(src);
    const std::string p = tmp_path("fol");
    JournalFollower f(p, kCfg);
    std::vector<JournalEntry> out;
    PX_CHECK(f.read_more(out) == OpenStatus::IoError); // not created yet; not sticky
    const std::size_t mid = kJournalHeaderBytesV2 + 2 * kJournalRecordBytesV2 + 20; // inside record 3
    spit(p, std::vector<std::uint8_t>(full.begin(), full.begin() + static_cast<long>(mid)));
    PX_CHECK(f.read_more(out) == OpenStatus::Ok && out.size() == 2);
    PX_CHECK(slurp(p).size() == mid); // the follower never repaired the writer's file
    PX_CHECK(f.read_more(out) == OpenStatus::Ok && out.size() == 2);
    spit(p, full);
    PX_CHECK(f.read_more(out) == OpenStatus::Ok && out.size() == sample().size() && out.back().in_seq == out.size());
    // corruption after a clean read is reported and sticky
    auto b = full;
    b[full.size() - 2] ^= 1;
    spit(p, b);
    JournalFollower g(p, kCfg);
    std::vector<JournalEntry> o2;
    PX_CHECK(g.read_more(o2) == OpenStatus::Corrupt && o2.size() == sample().size() - 1);
    PX_CHECK(g.read_more(o2) == OpenStatus::Corrupt);
    JournalFollower w(p, kCfg + 1);
    std::vector<JournalEntry> o3;
    PX_CHECK(w.read_more(o3) == OpenStatus::ConfigMismatch && o3.empty());
    std::remove(p.c_str());
    std::remove(src.c_str());
}

void test_v1_v2_isolated() {
    const std::string p = tmp_path("v1");
    {
        JournalWriter w(p);
        PX_CHECK(w.append(1, order(0, 1, 1, 1, 1).req));
    }
    std::vector<JournalEntry> h;
    PX_CHECK(JournalV2::open_exclusive(p, kCfg, h).status() == OpenStatus::BadFormat);
    std::remove(p.c_str());
    const std::string q = write_journal(sample());
    JournalReader r(q);
    std::vector<JournalRecord> recs;
    PX_CHECK(!r.read_more(recs) && recs.empty()); // v1 reader refuses v2
    std::remove(q.c_str());
}

// Standby over the shared ordered path: while a Venue writes (including commands the risk gate
// refuses), a read-only Standby polled at every record boundary has the same sequence positions
// and book as the writer, and an incomplete tail leaves it waiting with the file unchanged.
void test_standby_matches_writer() {
    const std::string p = tmp_path("sby");
    std::remove(p.c_str());
    RiskLimits lim;
    lim.max_order_qty = 100;
    lim.max_messages = 4; // forces throttle refusals into the journal
    lim.throttle_window = 1000;
    MatchingEngine we;
    const InstrumentId wx = we.add_instrument("X", 100);
    (void)wx;
    Venue writer(we, 2, lim, p, nullptr, nullptr);
    PX_CHECK(writer.ok());
    MatchingEngine se;
    se.add_instrument("X", 100);
    Standby sb(se, 2, lim, p);
    PX_CHECK(sb.poll() == OpenStatus::Ok && sb.applied() == 0);
    for (std::uint64_t i = 1; i <= 8; ++i) {
        const Command c = order(0, i, i, 100 * kPriceScale, i % 2 ? 7 : 500); // every other one breaches max_order_qty
        (void)writer.submit(0, i, c.req);
        const auto before = slurp(p);
        PX_CHECK(sb.poll() == OpenStatus::Ok);
        PX_CHECK(slurp(p) == before); // the follower never wrote
        PX_CHECK(sb.in_seq() == writer.sequencer().in_seq());
        PX_CHECK(sb.sequencer().expected(0) == writer.sequencer().expected(0));
        PX_CHECK(se.resting_orders() == we.resting_orders());
    }
    // an incomplete final record: the standby waits, bytes unchanged, then resumes
    const auto full = slurp(p);
    const std::string q = tmp_path("sby2");
    spit(q, std::vector<std::uint8_t>(full.begin(), full.end() - 20));
    MatchingEngine te;
    te.add_instrument("X", 100);
    Standby tb(te, 2, lim, q);
    PX_CHECK(tb.poll() == OpenStatus::Ok && tb.applied() == 7 && tb.waiting());
    PX_CHECK(slurp(q).size() == full.size() - 20);
    spit(q, full);
    PX_CHECK(tb.poll() == OpenStatus::Ok && tb.applied() == 8 && !tb.waiting() && tb.in_seq() == 8);
    std::remove(p.c_str());
    std::remove(q.c_str());
}

// Found by stress/stress_threads.cpp: openers racing to create one journal. The loser used to
// truncate the file before it asked for the lock, which wiped what the winner had committed.
void test_creation_race_keeps_the_winners_records() {
    bool kept = true;
    int owned = 0;
    for (int round = 0; round < 200; ++round) {
        const std::string p = tmp_path("race");
        std::atomic<int> ready{0};
        std::atomic<std::uint64_t> committed{0};
        std::atomic<int> owners{0};
        std::vector<std::thread> t;
        for (int w = 0; w < 4; ++w) {
            t.emplace_back([&] {
                ready.fetch_add(1);
                while (ready.load() < 4) std::this_thread::yield();
                std::vector<JournalEntry> h;
                JournalV2 j = JournalV2::open_exclusive(p, kCfg, h);
                if (!j.writable()) return;
                owners.fetch_add(1);
                if (j.append(j.last_in_seq() + 1, kill_cmd(1)) == AppendResult::Committed) committed.fetch_add(1);
            });
        }
        for (std::thread& x : t) x.join();
        std::vector<JournalEntry> h;
        kept &= JournalV2::open_exclusive(p, kCfg, h).writable() && h.size() == committed.load();
        owned += owners.load() > 0;
        std::remove(p.c_str());
    }
    PX_CHECK(kept);
    PX_CHECK(owned == 200); // somebody always gets it
}
} // namespace

int main() {
    test_roundtrip_and_config();
    test_torn_tail_every_cut();
    test_torn_header_and_garbage_tail();
    test_corruption_refused();
    test_io_error_and_owner();
    test_storage_faults();
    test_follower();
    test_v1_v2_isolated();
    test_standby_matches_writer();
    test_creation_race_keeps_the_winners_records();
    PX_TEST_REPORT_AND_RETURN();
}
