// tests/test_venue_throttle_restart.cpp — a throttle window survives a venue restart.
//
// The same command stream runs two ways against the real journal-enabled Venue:
//   control  one process takes all 22 messages;
//   restart  one process takes messages 1..11 and exits, a fresh process reopens the
//            journal and takes 12..22 (one counted message before the boundary).
// Both must give identical decisions, sequence positions and risk state, and both
// must resume accepting at the same reset point. Two sessions test isolation.
//
// Counting rules (venue/risk.hpp): the window is in_seq / throttle_window; every
// New/Amend counts against its owner, accepted or not; in_seq counts every committed
// command of every session. Limits: window 10, 3 messages per owner.
//   in_seq   1..9   session 1 (owner 2): 1-3 accepted, 4-9 throttled (window 0)
//   in_seq  10..12  session 0 (owner 1): accepted      <- 12 is the boundary message
//   in_seq  13      session 0: first throttled message
//   in_seq  14..16  session 1: accepted (its own count, reset by the new window)
//   in_seq  17      session 0 throttled; 18 session 1 throttled (its 4th); 19 session 0 throttled
//   in_seq  20..22  window 2: session 0 accepted (reset point), session 1 accepted, session 0 accepted
// The restart child is a re-execution of this binary, so it is a genuinely fresh process.
#include "px/matching_engine.hpp"
#include "test_harness.hpp"
#include "venue/venue.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace px;
using namespace px::venue;

namespace {

constexpr std::uint64_t kLast = 22, kSplit = 11; // restart after message 11 (boundary is 12)

RiskLimits limits() {
    RiskLimits l;
    l.max_messages = 3;
    l.throttle_window = 10;
    return l;
}

std::uint32_t session_of(std::uint64_t n) {
    if (n <= 9) return 1;
    if (n <= 13) return 0;
    if (n <= 16) return 1;
    if (n == 17 || n == 19) return 0;
    if (n == 18) return 1;
    if (n == 20 || n == 22) return 0;
    return 1; // 21
}
bool expect_throttled(std::uint64_t n) { return (n >= 4 && n <= 9) || n == 13 || n == 17 || n == 18 || n == 19; }

// Child: open the journal, submit messages [from, to], write one line per message and
// state lines to `out`. A state line is also written after message kSplit and at the end.
int child(const std::string& journal, std::uint64_t from, std::uint64_t to, const std::string& out) {
    MatchingEngine eng;
    eng.add_instrument("AAA", 1);
    Venue v(eng, 2, limits(), journal, [](const FeedMsg&) {}, [](const Report&) {});
    std::ofstream f(out);
    const auto state = [&](const char* tag) {
        f << "STATE " << tag << " in=" << v.sequencer().in_seq() << " next0=" << v.sequencer().expected(0)
          << " next1=" << v.sequencer().expected(1) << " win1=" << v.risk().window_count(1)
          << " win2=" << v.risk().window_count(2) << " rest1=" << v.durable().resting().of_owner(1).size()
          << " rest2=" << v.durable().resting().of_owner(2).size() << " ok=" << v.ok() << "\n";
    };
    if (!v.ok()) { f << "NOTOK\n"; return 2; }
    state("start");
    for (std::uint64_t n = from; n <= to; ++n) {
        const std::uint32_t s = session_of(n);
        const OwnerId owner = s == 0 ? 1 : 2;
        const std::uint64_t cseq = v.sequencer().expected(s);
        const OrderRequest r = s == 0 ? limit_order(n, 0, owner, Side::Buy, 100, 1) : limit_order(n, 0, owner, Side::Sell, 200, 1);
        const SubmitResult res = v.submit(s, cseq, r);
        f << "MSG " << n << " s=" << s << " cseq=" << cseq << " status=" << static_cast<int>(res.status)
          << " risk=" << static_cast<int>(res.risk) << " in_seq=" << res.in_seq << "\n";
        if (n == kSplit) state("after11");
    }
    state("end");
    return 0;
}

std::string slurp(const std::string& p) {
    std::ifstream f(p);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}
std::vector<std::string> lines(const std::string& s) {
    std::vector<std::string> v;
    std::string cur;
    for (char c : s) { if (c == '\n') { v.push_back(cur); cur.clear(); } else cur += c; }
    return v;
}
std::string field(const std::string& line, const std::string& key) {
    const auto p = line.find(" " + key + "=");
    if (p == std::string::npos) return "";
    const auto b = p + key.size() + 2;
    return line.substr(b, line.find(' ', b) - b);
}

int run_child(const std::string& exe, const std::string& j, std::uint64_t a, std::uint64_t b, const std::string& out) {
    const std::string cmd = "\"" + exe + "\" --child \"" + j + "\" " + std::to_string(a) + " " + std::to_string(b) + " \"" + out + "\"";
    return std::system(cmd.c_str());
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 6 && std::string(argv[1]) == "--child")
        return child(argv[2], std::strtoull(argv[3], nullptr, 10), std::strtoull(argv[4], nullptr, 10), argv[5]);
#ifdef _WIN32
    std::printf("SKIP throttle restart: needs POSIX process re-execution\n");
    return 0;
#else
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("px_throttle_restart_" + std::to_string(std::rand()) + "_" + std::to_string(static_cast<long>(std::time(nullptr))));
    fs::create_directories(dir);
    const std::string exe = argv[0];
    const std::string jc = (dir / "control.jrnl").string(), jr = (dir / "restart.jrnl").string();
    const std::string oc = (dir / "control.txt").string(), oa = (dir / "a.txt").string(), ob = (dir / "b.txt").string();

    PX_CHECK(run_child(exe, jc, 1, kLast, oc) == 0);
    PX_CHECK(run_child(exe, jr, 1, kSplit, oa) == 0);
    PX_CHECK(run_child(exe, jr, kSplit + 1, kLast, ob) == 0);

    const auto C = lines(slurp(oc)), A = lines(slurp(oa)), B = lines(slurp(ob));
    // control: start + 11 msgs + after11 + 11 msgs + end = 25 lines
    PX_CHECK(C.size() == 25);
    PX_CHECK(A.size() == 14); // start, 11 msgs, after11, end
    PX_CHECK(B.size() == 13); // start, 11 msgs, end

    // Expected decisions under the counting rules, on the control run.
    std::size_t msgs = 0;
    std::string ctl_msgs, rst_msgs;
    for (const auto& l : C) {
        if (l.rfind("MSG ", 0) != 0) continue;
        ++msgs;
        const std::uint64_t n = std::strtoull(l.c_str() + 4, nullptr, 10);
        PX_CHECK(field(l, "in_seq") == std::to_string(n));       // positions gapless
        PX_CHECK(field(l, "status") == "0");                     // every message is committed (Applied)
        PX_CHECK(field(l, "s") == std::to_string(session_of(n)));
        const bool throttled = field(l, "risk") == std::to_string(static_cast<int>(RiskReject::Throttled));
        PX_CHECK(throttled == expect_throttled(n));
        ctl_msgs += l + "\n";
    }
    PX_CHECK(msgs == kLast);
    for (const auto& l : A) if (l.rfind("MSG ", 0) == 0) rst_msgs += l + "\n";
    for (const auto& l : B) if (l.rfind("MSG ", 0) == 0) rst_msgs += l + "\n";
    PX_CHECK(rst_msgs == ctl_msgs); // decisions, client seqs and in_seq identical across the restart

    // The boundary: message 12 accepted, 13 throttled, in both runs; reset at 20.
    const auto msg_line = [](const std::vector<std::string>& v, std::uint64_t n) {
        for (const auto& l : v) if (l.rfind("MSG " + std::to_string(n) + " ", 0) == 0) return l;
        return std::string();
    };
    const std::string thr = std::to_string(static_cast<int>(RiskReject::Throttled));
    PX_CHECK(field(msg_line(B, 12), "risk") != thr);
    PX_CHECK(field(msg_line(B, 13), "risk") == thr);
    PX_CHECK(field(msg_line(B, 20), "risk") != thr); // reset point: same message index as control
    PX_CHECK(field(msg_line(C, 20), "risk") != thr);
    PX_CHECK(field(msg_line(B, 21), "risk") != thr); // second session isolated
    PX_CHECK(field(msg_line(B, 22), "risk") != thr);

    // State: recovered state at restart == control's state after message 11 == run A's; finals match.
    const auto state = [](const std::vector<std::string>& v, const std::string& tag) {
        for (const auto& l : v) if (l.rfind("STATE " + tag + " ", 0) == 0) return l.substr(6 + tag.size());
        return std::string("<none>");
    };
    PX_CHECK(state(C, "after11") != "<none>");
    PX_CHECK(state(A, "after11") == state(C, "after11"));
    PX_CHECK(state(B, "start") == state(C, "after11"));
    PX_CHECK(state(B, "end") == state(C, "end"));
    PX_CHECK(state(C, "after11").find("in=11") != std::string::npos);
    PX_CHECK(state(B, "end").find("in=22") != std::string::npos);
    PX_CHECK(state(B, "end").find("ok=1") != std::string::npos);

    std::error_code ec;
    fs::remove_all(dir, ec);
    PX_TEST_REPORT_AND_RETURN();
#endif
}
