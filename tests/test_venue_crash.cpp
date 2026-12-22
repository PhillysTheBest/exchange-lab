// tests/test_venue_crash.cpp — the crash window: killed after the journal append, before any response.
//
// The venuectl demo kills the process after it printed a fill. That shows restart after a
// response. This test kills the process while it holds a command that is already recoverable
// and has produced no external output, in real child processes:
//
//   target child   builds a journal venue, rests 140, then submits ONE valid crossing buy for 10.
//                  It stops at a chosen boundary, tells the parent over a pipe, and blocks on
//                  a second pipe the parent never writes to. No sleep guesses any timing.
//   parent         waits (poll, timeout) for the boundary byte, checks that no external report for
//                  the target command has left the child, then SIGKILLs it (no cleanup runs) and
//                  checks the exact termination status.
//   verify child   a freshly exec'd process reopens the journal and checks the recovered state
//                  against an uninterrupted in-memory control that ran the same commands.
//
// Boundaries tested (and no others):
//   append   venue/venue.hpp test hook, straight after the v2 append + flush returned Committed
//            and before the sequence commit, the transition or any external output.
//   report   inside the external report callback, at the first report of the target command:
//            the command is journaled, sequenced and applied internally (book, risk, publisher
//            state), but nothing has been delivered. Reports for it are not yet written.
// Not tested: a kill after some of a command's reports were delivered and before the rest.
//
// Scope: process kill (SIGKILL). The journal is flushed to the OS, not fsynced; nothing here
// says anything about power loss, and a lost response is never re-sent.
//
// POSIX only (fork, exec, pipes, signals). Built with -DPX_TEST_HOOKS, only for this test.
#include "px/matching_engine.hpp"
#include "test_harness.hpp"
#include "venue/venue.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if !defined(PX_TEST_HOOKS) || !(defined(__unix__) || defined(__APPLE__))
int main() {
    std::printf("SKIP test_venue_crash: needs POSIX and PX_TEST_HOOKS (not built or run on this platform)\n");
    return 0;
}
#else
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace px;
using namespace px::venue;

namespace {

constexpr Price kTick = 100;
constexpr Price kP = 100 * kPriceScale;

RiskLimits limits() {
    RiskLimits l;
    l.max_order_qty = 200;
    l.collar = 50 * kTick;
    l.max_open_orders = 5;
    return l;
}

// The three commands. c1 and c2 run in the target child; c3 runs after recovery.
//   session 0, owner 1: c1 sell 140 @ P      session 1, owner 2: c1 buy 10 @ P (the target)
//   session 0, owner 3: c2 buy 5 @ P
struct Cmd {
    std::uint32_t session;
    std::uint64_t cseq;
    OrderRequest req;
};
Cmd rest140(InstrumentId x) { return {0, 1, limit_order(1, x, 1, Side::Sell, kP, 140)}; }
Cmd target10(InstrumentId x) { return {1, 1, limit_order(2, x, 2, Side::Buy, kP, 10)}; }
Cmd after5(InstrumentId x) { return {0, 2, limit_order(3, x, 3, Side::Buy, kP, 5)}; }

struct RepRec { // what crosses the pipe for every external report
    std::uint64_t owner, order_id, seq, qty, leaves;
    std::int64_t price;
    std::uint8_t type;
};

bool write_all(int fd, const void* p, std::size_t n) {
    const char* c = static_cast<const char*>(p);
    while (n > 0) {
        const ssize_t w = ::write(fd, c, n);
        if (w <= 0) return false;
        c += w;
        n -= static_cast<std::size_t>(w);
    }
    return true;
}

// ---- target child ---------------------------------------------------------------------------
struct Target {
    int ready_fd = -1, go_fd = -1, rep_fd = -1;
    bool at_report = false; // false: block after the append; true: block at the first report
    bool blocked = false;
};
Target g;

[[noreturn]] void block_forever(const char* tag) {
    (void)write_all(g.ready_fd, tag, 1); // "the boundary is reached"
    char b;
    if (::read(g.go_fd, &b, 1) < 0) _exit(71); // the parent never writes: this returns only when killed (or on EOF)
    _exit(70);                   // the parent closed its end without killing: wrong, and visible
}

void on_report(const Report& r) {
    if (g.at_report && r.order_id == 2) block_forever("R"); // the target's first external report
    const RepRec rec{r.owner, r.order_id, r.seq, r.qty, r.leaves, r.price, static_cast<std::uint8_t>(r.type)};
    (void)write_all(g.rep_fd, &rec, sizeof rec);
}
void after_append(void*, std::uint64_t in_seq, const Command&) {
    if (!g.at_report && in_seq == 2) block_forever("A");
}

int run_target(const std::string& path, const std::string& boundary, int ready, int go, int rep) {
    ::alarm(60); // a stuck child cannot outlive the test
    g = Target{ready, go, rep, boundary == "report", false};
    MatchingEngine e;
    const InstrumentId x = e.add_instrument("X", kTick);
    Venue v(e, 2, limits(), path, nullptr, on_report);
    if (!v.ok()) return 3;
    v.set_after_append_hook(after_append, nullptr);
    const Cmd a = rest140(x), b = target10(x);
    if (v.submit(a.session, a.cseq, a.req).status != Status::Applied) return 4;
    (void)v.submit(b.session, b.cseq, b.req); // blocks inside, at the chosen boundary, and never returns
    return 5; // reaching here means the boundary never fired
}

// ---- verify child ---------------------------------------------------------------------------
struct Seen {
    std::vector<RepRec> reports;
    std::vector<std::uint8_t> feed; // encoded feed messages, in order
    void on_report(const Report& r) {
        reports.push_back({r.owner, r.order_id, r.seq, r.qty, r.leaves, r.price, static_cast<std::uint8_t>(r.type)});
    }
    void on_feed(const FeedMsg& m) {
        std::uint8_t buf[kFeedMsgBytes];
        encode_feed(buf, m);
        feed.insert(feed.end(), buf, buf + kFeedMsgBytes);
    }
};
bool same_reports(const std::vector<RepRec>& a, const std::vector<RepRec>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (a[i].owner != b[i].owner || a[i].order_id != b[i].order_id || a[i].seq != b[i].seq || a[i].qty != b[i].qty ||
            a[i].leaves != b[i].leaves || a[i].price != b[i].price || a[i].type != b[i].type)
            return false;
    return true;
}
std::vector<RepRec> tail(const std::vector<RepRec>& v, std::size_t from) {
    return std::vector<RepRec>(v.begin() + static_cast<std::ptrdiff_t>(from), v.end());
}

int run_verify(const std::string& path, const std::string& boundary) {
    // Control: the same three commands, uninterrupted, in memory.
    MatchingEngine ce;
    const InstrumentId cx = ce.add_instrument("X", kTick);
    Seen cs;
    Venue cv(ce, 2, limits(), "", [&cs](const FeedMsg& m) { cs.on_feed(m); }, [&cs](const Report& r) { cs.on_report(r); });
    PX_CHECK(cv.submit(0, 1, rest140(cx).req).status == Status::Applied);
    PX_CHECK(cv.submit(1, 1, target10(cx).req).status == Status::Applied);
    const std::size_t creports_before = cs.reports.size(), cfeed_before = cs.feed.size();
    const SeqNum cnext_before = ce.next_seq();
    const std::uint64_t cfeed_seq_before = cv.publisher().feed_seq();
    std::uint64_t crep_seq_before[4] = {};
    for (OwnerId o = 1; o <= 3; ++o) crep_seq_before[o] = cv.publisher().next_report_seq(o);
    const SubmitResult cr = cv.submit(0, 2, after5(cx).req);

    // Recovered venue, in a process that has never seen the journal.
    MatchingEngine e;
    const InstrumentId x = e.add_instrument("X", kTick);
    Seen s;
    Venue v(e, 2, limits(), path, [&s](const FeedMsg& m) { s.on_feed(m); }, [&s](const Report& r) { s.on_report(r); });
    PX_CHECK(v.ok());
    PX_CHECK(v.replayed() == 2); // the target command is in the journal, once
    PX_CHECK(s.reports.empty() && s.feed.empty()); // replay delivered nothing historical
    PX_CHECK(e.resting_orders() == 1 && e.depth(x, Side::Sell) == 1 && e.level(x, Side::Sell, 0).qty == 130);
    PX_CHECK(e.next_seq() == cnext_before); // engine event ids: exactly one execution's worth were consumed
    PX_CHECK(v.sequencer().expected(0) == 2 && v.sequencer().expected(1) == 2 && v.sequencer().in_seq() == 2);
    PX_CHECK(v.risk().last_trade(x) == kP); // the reference price came back from the replayed trade
    PX_CHECK(v.publisher().feed_seq() == cfeed_seq_before); // numbering restored without delivering anything
    for (OwnerId o = 1; o <= 3; ++o) PX_CHECK(v.publisher().next_report_seq(o) == crep_seq_before[o]);

    // The client that never saw a response resends the identical command: a duplicate, no second fill.
    const Cmd t = target10(x);
    const SubmitResult dup = v.submit(t.session, t.cseq, t.req);
    PX_CHECK(dup.status == Status::Duplicate);
    PX_CHECK(s.reports.empty() && s.feed.empty());
    PX_CHECK(e.level(x, Side::Sell, 0).qty == 130 && e.resting_orders() == 1);

    // The next valid request must behave exactly as in the uninterrupted control.
    const Cmd c3 = after5(x);
    const SubmitResult r3 = v.submit(c3.session, c3.cseq, c3.req);
    PX_CHECK(r3.status == cr.status && r3.status == Status::Applied && r3.risk == cr.risk && r3.in_seq == cr.in_seq && r3.in_seq == 3);
    PX_CHECK(same_reports(s.reports, tail(cs.reports, creports_before)));
    PX_CHECK(s.feed.size() == cs.feed.size() - cfeed_before &&
             std::memcmp(s.feed.data(), cs.feed.data() + cfeed_before, s.feed.size()) == 0);
    // One trade is two reports: the buyer's and the resting seller's.
    std::size_t fills = 0;
    std::uint64_t filled_qty = 0;
    for (const RepRec& r : s.reports)
        if (r.type == static_cast<std::uint8_t>(ReportType::Filled)) {
            ++fills;
            filled_qty += r.qty;
        }
    PX_CHECK(fills == 2 && filled_qty == 10); // 5 for the buyer, 5 for the maker, one economic execution
    PX_CHECK(e.level(x, Side::Sell, 0).qty == 125 && e.resting_orders() == 1);
    PX_CHECK(e.level(x, Side::Sell, 0).qty == ce.level(cx, Side::Sell, 0).qty && e.next_seq() == ce.next_seq());
    PX_CHECK(v.publisher().feed_seq() == cv.publisher().feed_seq());
    for (OwnerId o = 1; o <= 3; ++o) PX_CHECK(v.publisher().next_report_seq(o) == cv.publisher().next_report_seq(o));
    PX_CHECK(v.sequencer().expected(0) == 3 && v.sequencer().in_seq() == 3);

    std::printf("verify[%s]: recovered 130 resting, replay delivered 0 reports and 0 feed messages, retry of the target is a duplicate,\n"
                "            next request in_seq=%llu fills=%zu (2 sides of 1 trade), 125 left, engine next_seq=%llu == control\n",
                boundary.c_str(), static_cast<unsigned long long>(r3.in_seq), fills, static_cast<unsigned long long>(e.next_seq()));
    return px::test::g_failures == 0 ? 0 : 1;
}

// ---- the parent -----------------------------------------------------------------------------
std::string self;

pid_t spawn(const std::vector<std::string>& args) {
    const pid_t pid = ::fork();
    if (pid == 0) {
        std::vector<char*> av;
        for (const std::string& a : args) av.push_back(const_cast<char*>(a.c_str()));
        av.push_back(nullptr);
        ::execv(av[0], av.data());
        _exit(127);
    }
    return pid;
}

bool wait_readable(int fd, int ms) {
    pollfd p{fd, POLLIN, 0};
    return ::poll(&p, 1, ms) == 1 && (p.revents & POLLIN) != 0;
}

void one_boundary(const std::string& boundary) {
    char tmpl[] = "/tmp/px-crash-XXXXXX";
    const char* dir = ::mkdtemp(tmpl);
    PX_CHECK(dir != nullptr);
    if (dir == nullptr) return;
    const std::string path = std::string(dir) + "/venue.jrnl";
    int ready[2], go[2], rep[2];
    PX_CHECK(::pipe(ready) == 0 && ::pipe(go) == 0 && ::pipe(rep) == 0);

    const pid_t child = spawn({self, "--target", path, boundary, std::to_string(ready[1]), std::to_string(go[0]), std::to_string(rep[1])});
    PX_CHECK(child > 0);
    // The parent keeps go[1] open and never writes: the child blocks on go[0] until it is killed.
    ::close(ready[1]);
    ::close(go[0]);
    ::close(rep[1]);

    const bool reached = wait_readable(ready[0], 15000);
    PX_CHECK(reached); // the boundary byte, or the test fails: no sleeping, no guessing
    char tag = 0;
    if (reached) PX_CHECK(::read(ready[0], &tag, 1) == 1 && tag == (boundary == "report" ? 'R' : 'A'));

    // Before the kill: what had left the child. The setup command's reports, and none for the target.
    std::vector<RepRec> out;
    while (wait_readable(rep[0], 0)) {
        RepRec r;
        if (::read(rep[0], &r, sizeof r) != static_cast<ssize_t>(sizeof r)) break;
        out.push_back(r);
    }
    bool any_target = false, any_setup = false;
    for (const RepRec& r : out) {
        if (r.order_id == 2) any_target = true;
        if (r.order_id == 1) any_setup = true;
    }
    PX_CHECK(any_setup && !any_target); // reports flow, and none for the target command had gone out

    PX_CHECK(::kill(child, SIGKILL) == 0);
    int st = 0;
    PX_CHECK(::waitpid(child, &st, 0) == child);
    PX_CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL && !WIFEXITED(st)); // killed, no normal exit, no cleanup
    std::printf("[%s] target child: reached boundary '%c', %zu external reports out (setup order 1 yes, target order 2 none); "
                "terminated by signal %d (SIGKILL)\n", boundary.c_str(), tag, out.size(), WIFSIGNALED(st) ? WTERMSIG(st) : -1);
    ::close(ready[0]);
    ::close(go[1]);
    ::close(rep[0]);

    const pid_t v = spawn({self, "--verify", path, boundary});
    int vs = 0;
    PX_CHECK(::waitpid(v, &vs, 0) == v);
    PX_CHECK(WIFEXITED(vs) && WEXITSTATUS(vs) == 0);
    if (!(WIFEXITED(vs) && WEXITSTATUS(vs) == 0)) std::printf("[%s] verify child failed (status %d)\n", boundary.c_str(), vs);

    std::remove(path.c_str());
    ::rmdir(dir);
}

} // namespace

int main(int argc, char** argv) {
    self = argv[0];
    if (argc == 7 && std::string(argv[1]) == "--target")
        return run_target(argv[2], argv[3], std::atoi(argv[4]), std::atoi(argv[5]), std::atoi(argv[6]));
    if (argc == 4 && std::string(argv[1]) == "--verify") {
        const int rc = run_verify(argv[2], argv[3]);
        return rc;
    }
    one_boundary("append");
    one_boundary("report");
    PX_TEST_REPORT_AND_RETURN();
}
#endif
