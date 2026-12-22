// tools/venuectl.cpp — the venue driven from a script, with a journal you can restart from.
//
// An offline driver over the real Venue class (venue/venue.hpp): no sockets, no
// second engine. It reads one command per line from a file or from stdin, runs
// each through Venue, and prints what happened as plain text that is the same on
// every run. It exists so the restart guarantees can be shown and tested from a
// shell, including across a real process death.
//
//   venuectl --journal PATH [--sessions N] [--max-qty Q] [--max-value V] [--collar C]
//            [--max-open N] [--max-msgs N --window W] [--memory] [FILE]
//
//   --journal PATH   write every command to PATH and recover from it on start.
//                    If PATH cannot be opened or replayed the program prints why
//                    and exits 2. It never falls back to an in-memory venue.
//   --memory         run with no journal at all (no restart guarantee). Exactly
//                    one of --journal and --memory is required.
//   --follow PATH    read-only standby of a live writer's journal (commands: poll, show).
//   --promote PATH   take over as the writer: follow PATH to the end of what the old writer
//                    committed, then become the exclusive writer and run the commands as
//                    --journal would. If the old writer still holds the journal this is
//                    refused with exit 2 and nothing is changed (the lock is the fence).
//   Risk limits and --sessions are fixed for a journal's life: reopening with
//   different values is refused (ConfigMismatch).
//
// There is one instrument, X, with tick 0.01. Prices are decimal (100.50), 0.01 steps.
//
//   order S C new OWNER ID buy|sell limit|market PRICE QTY [ioc]
//   order S C cancel OWNER ID
//   order S C amend OWNER ID PRICE QTY
//   kill OWNER | revive OWNER | pull OWNER | auction | uncross
//   show                       committed sequence numbers, session positions, book
//   crash                      end the process at once with no cleanup (SIGKILL-like)
//   fault nowrite|short|flush  make the NEXT journal append fail that way (test seam)
//
// S is the session, C its client sequence number. Output lines start with the
// command's own line number. A failed storage write is reported as
// "storage-not-written" (retry the same C) or "storage-UNCERTAIN" (the venue is
// halted: reopen the journal to learn whether the record is there).
//
// Two-process restart demo (also run by `make test-venuectl`):
//   venuectl --journal /tmp/x.j <<< 'order 0 1 new 1 1 sell limit 100 140
//                                    order 0 2 new 2 2 buy limit 100 10
//                                    crash'            # dies after the trade
//   venuectl --journal /tmp/x.j <<< 'show'             # 130 left, next C is 3
//
// Scope: process crash only. Flush goes to the operating system; nothing is
// fsynced or replicated.
#include "px/matching_engine.hpp"
#include "venue/venue.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace px;
using namespace px::venue;

namespace {

[[noreturn]] void usage(int code) {
    std::fprintf(stderr, "usage: venuectl (--journal PATH | --memory | --follow PATH | --promote PATH) [--sessions N] [--max-qty Q] [--max-value V]\n"
                         "                [--collar C] [--max-open N] [--max-msgs N] [--window W] [FILE]\n"
                         "see the comment at the top of tools/venuectl.cpp for the command language\n");
    std::exit(code);
}

Price parse_price(const std::string& s) { return static_cast<Price>(std::llround(std::stod(s) * kPriceScale)); }
std::string fmt_price(Price p) {
    char b[48];
    std::snprintf(b, sizeof b, "%lld.%04lld", static_cast<long long>(p / kPriceScale), static_cast<long long>(p % kPriceScale));
    return b;
}

const char* status_name(Status s) {
    switch (s) {
    case Status::Applied: return "applied";
    case Status::Invalid: return "invalid";
    case Status::Duplicate: return "duplicate";
    case Status::Gap: return "gap";
    case Status::UnknownSession: return "unknown-session";
    case Status::StorageNotWritten: return "storage-not-written";
    case Status::StorageUncertain: return "storage-UNCERTAIN";
    case Status::Halted: return "halted";
    }
    return "?";
}
const char* risk_name(RiskReject r) {
    const auto i = static_cast<std::size_t>(r);
    static constexpr const char* n[] = {"none", "order-too-large", "value-too-large", "price-outside-collar",
                                        "too-many-open-orders", "throttled", "killed", "venue-only"};
    return i < sizeof n / sizeof n[0] ? n[i] : "other";
}
const char* report_name(ReportType t) {
    static constexpr const char* n[] = {"accepted", "rejected", "filled", "cancelled", "amended"};
    return n[static_cast<std::size_t>(t)];
}

// Read-only standby (--follow PATH): commands "poll" and "show" on stdin or FILE. It never opens the
// journal for writing and never emits a report. Exit 2 if the journal turned out unusable.
int run_follower(const std::string& path, std::uint32_t sessions, const RiskLimits& lim, const std::string& file) {
    MatchingEngine engine;
    const InstrumentId x = engine.add_instrument("X", 100);
    Standby sb(engine, sessions, lim, path);
    std::ifstream fin;
    if (!file.empty()) {
        fin.open(file);
        if (!fin) { std::fprintf(stderr, "venuectl: cannot read %s\n", file.c_str()); return 2; }
    }
    std::istream& in = file.empty() ? std::cin : fin;
    std::printf("follow %s: read-only, state is journal-committed (writer replies not implied)\n", path.c_str());
    std::string line;
    int bad = 0;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        if (line == "poll") {
            const OpenStatus s = sb.poll();
            std::printf("poll: %s applied=%llu in_seq=%llu good_bytes=%llu waiting=%d\n", open_status_name(s),
                        static_cast<unsigned long long>(sb.applied()), static_cast<unsigned long long>(sb.in_seq()),
                        static_cast<unsigned long long>(sb.good_bytes()), sb.waiting() ? 1 : 0);
        } else if (line == "show") {
            std::printf("show in_seq=%llu resting=%zu\n", static_cast<unsigned long long>(sb.in_seq()), engine.resting_orders());
            for (std::uint32_t s = 0; s < sessions; ++s)
                std::printf("   session %u next_client_seq=%llu\n", s, static_cast<unsigned long long>(sb.sequencer().expected(s)));
            for (const Side sd : {Side::Sell, Side::Buy})
                for (std::uint32_t k = 0; k < engine.depth(x, sd); ++k) {
                    const LevelView lv = engine.level(x, sd, k);
                    std::printf("   %s %s qty=%llu orders=%u\n", sd == Side::Sell ? "ask" : "bid", fmt_price(lv.price).c_str(),
                                static_cast<unsigned long long>(lv.qty), lv.orders);
                }
        } else {
            std::printf("bad command: %s\n", line.c_str());
            ++bad;
        }
        std::fflush(stdout);
    }
    if (!open_status_usable(sb.status())) {
        std::fprintf(stderr, "venuectl: follower stopped: %s at byte %llu (file not touched)\n", open_status_name(sb.status()),
                     static_cast<unsigned long long>(sb.good_bytes()));
        return 2;
    }
    return bad == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    std::string journal, file, follow_path, promote_path;
    bool memory = false;
    std::uint32_t sessions = 2;
    RiskLimits lim;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const auto val = [&]() -> std::string {
            if (i + 1 >= argc) usage(2);
            return argv[++i];
        };
        if (a == "--journal") journal = val();
        else if (a == "--follow") follow_path = val();
        else if (a == "--promote") promote_path = val();
        else if (a == "--memory") memory = true;
        else if (a == "--sessions") sessions = static_cast<std::uint32_t>(std::stoul(val()));
        else if (a == "--max-qty") lim.max_order_qty = static_cast<Qty>(std::stoul(val()));
        else if (a == "--max-value") lim.max_order_value = parse_price(val());
        else if (a == "--collar") lim.collar = parse_price(val());
        else if (a == "--max-open") lim.max_open_orders = static_cast<std::uint32_t>(std::stoul(val()));
        else if (a == "--max-msgs") lim.max_messages = static_cast<std::uint32_t>(std::stoul(val()));
        else if (a == "--window") lim.throttle_window = std::stoull(val());
        else if (a == "--help" || a == "-h") usage(0);
        else if (!a.empty() && a[0] == '-') usage(2);
        else file = a;
    }
    if (!follow_path.empty()) {
        if (memory || !journal.empty()) usage(2);
        return run_follower(follow_path, sessions, lim, file);
    }
    if (!promote_path.empty()) {
        if (memory || !journal.empty()) usage(2);
        journal = promote_path;
    } else if (memory == !journal.empty()) {
        std::fprintf(stderr, "venuectl: give exactly one of --journal PATH, --memory, --follow PATH and --promote PATH\n");
        usage(2);
    }

    MatchingEngine engine;
    const InstrumentId x = engine.add_instrument("X", 100);
    std::vector<Report> out;
    const auto report_sink = [&out](const Report& r) { out.push_back(r); };
    std::unique_ptr<Venue> owned;
    if (!promote_path.empty()) {
        // Takeover: follow to the end of what the old writer committed, then become the writer.
        MatchingEngine standby_engine;
        standby_engine.add_instrument("X", 100);
        Standby sb(standby_engine, sessions, lim, promote_path);
        Takeover t = promote(sb, engine, nullptr, report_sink);
        if (!t.venue) {
            std::fprintf(stderr, "venuectl: takeover of %s refused: %s%s (nothing was changed)\n", promote_path.c_str(),
                         open_status_name(t.status), t.fenced() ? " - the old writer still holds the journal" : "");
            return 2;
        }
        std::printf("promoted %s: standby had applied %llu, took over at in_seq %llu\n", promote_path.c_str(),
                    static_cast<unsigned long long>(t.standby_in_seq),
                    static_cast<unsigned long long>(t.venue->sequencer().in_seq() + 1));
        owned = std::move(t.venue);
    } else {
        owned = std::make_unique<Venue>(engine, sessions, lim, journal, nullptr, report_sink);
    }
    Venue& venue = *owned;
    if (!venue.ok()) {
        std::fprintf(stderr, "venuectl: journal %s refused: %s (nothing was changed; no in-memory fallback)\n",
                     journal.c_str(), open_status_name(venue.open_status()));
        return 2;
    }
    if (!journal.empty())
        std::printf("open %s: %s, replayed %llu commands, next in_seq %llu\n", journal.c_str(), open_status_name(venue.open_status()),
                    static_cast<unsigned long long>(venue.replayed()), static_cast<unsigned long long>(venue.sequencer().in_seq() + 1));
    else
        std::printf("open memory venue: no journal, no restart guarantee\n");

    std::ifstream fin;
    if (!file.empty()) {
        fin.open(file);
        if (!fin) {
            std::fprintf(stderr, "venuectl: cannot read %s\n", file.c_str());
            return 2;
        }
    }
    std::istream& in = file.empty() ? std::cin : fin;

    std::string line;
    int n = 0, bad = 0, appends = 0; // appends: journal append calls so far (the fault seam counts from open)
    while (std::getline(in, line)) {
        ++n;
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ls(line);
        std::string cmd;
        ls >> cmd;
        out.clear();
        const auto fail = [&](const char* why) {
            std::printf("%d: bad command: %s\n", n, why);
            ++bad;
        };
        try {
            if (cmd == "order") {
                std::uint32_t s;
                std::uint64_t c;
                std::string kind;
                ls >> s >> c >> kind;
                OrderRequest r;
                std::uint64_t owner = 0, id = 0;
                if (kind == "new") {
                    std::string side, ord, price, tif;
                    std::uint64_t qty = 0;
                    ls >> owner >> id >> side >> ord >> price >> qty >> tif;
                    r = ord == "market" ? market_order(id, x, static_cast<OwnerId>(owner), side == "buy" ? Side::Buy : Side::Sell,
                                                       static_cast<Qty>(qty))
                                        : limit_order(id, x, static_cast<OwnerId>(owner), side == "buy" ? Side::Buy : Side::Sell,
                                                      parse_price(price), static_cast<Qty>(qty), tif == "ioc" ? Tif::IOC : Tif::GTC);
                } else if (kind == "cancel") {
                    ls >> owner >> id;
                    r = cancel_order(id, x, static_cast<OwnerId>(owner));
                } else if (kind == "amend") {
                    std::string price;
                    std::uint64_t qty = 0;
                    ls >> owner >> id >> price >> qty;
                    r = amend_order(id, x, static_cast<OwnerId>(owner), parse_price(price), static_cast<Qty>(qty));
                } else {
                    fail("order kind");
                    continue;
                }
                if (ls.fail() && !ls.eof()) { fail("fields"); continue; }
                const SubmitResult res = venue.submit(s, c, r);
                appends += res.status == Status::Applied || res.status == Status::StorageNotWritten ||
                           res.status == Status::StorageUncertain;
                std::printf("%d: order s%u c%llu %s risk=%s in_seq=%llu\n", n, s, static_cast<unsigned long long>(c),
                            status_name(res.status), risk_name(res.risk), static_cast<unsigned long long>(res.in_seq));
                for (const Report& rep : out)
                    std::printf("   report owner=%u id=%llu %s price=%s qty=%u leaves=%u reason=%u\n", rep.owner,
                                static_cast<unsigned long long>(rep.order_id), report_name(rep.type), fmt_price(rep.price).c_str(),
                                rep.qty, rep.leaves, rep.reason);
            } else if (cmd == "kill" || cmd == "revive" || cmd == "pull") {
                std::uint64_t o;
                ++appends;
                ls >> o;
                if (cmd == "kill") std::printf("%d: kill %llu pulled %zu\n", n, static_cast<unsigned long long>(o), venue.kill(static_cast<OwnerId>(o)));
                else if (cmd == "pull") std::printf("%d: pull %llu pulled %zu\n", n, static_cast<unsigned long long>(o), venue.pull_orders(static_cast<OwnerId>(o)));
                else { venue.revive(static_cast<OwnerId>(o)); std::printf("%d: revive %llu\n", n, static_cast<unsigned long long>(o)); }
            } else if (cmd == "auction") {
                ++appends;
                std::printf("%d: auction %s\n", n, venue.open_auction(x) ? "opened" : "refused");
            } else if (cmd == "uncross") {
                ++appends;
                std::printf("%d: uncross %s\n", n, venue.uncross(x) ? "done" : "refused");
            } else if (cmd == "show") {
                std::printf("%d: show in_seq=%llu halted=%d resting=%zu\n", n, static_cast<unsigned long long>(venue.sequencer().in_seq()),
                            venue.halted() ? 1 : 0, engine.resting_orders());
                for (std::uint32_t s = 0; s < sessions; ++s)
                    std::printf("   session %u next_client_seq=%llu\n", s, static_cast<unsigned long long>(venue.sequencer().expected(s)));
                for (const Side sd : {Side::Sell, Side::Buy})
                    for (std::uint32_t k = 0; k < engine.depth(x, sd); ++k) {
                        const LevelView lv = engine.level(x, sd, k);
                        std::printf("   %s %s qty=%llu orders=%u\n", sd == Side::Sell ? "ask" : "bid", fmt_price(lv.price).c_str(),
                                    static_cast<unsigned long long>(lv.qty), lv.orders);
                    }
            } else if (cmd == "fault") {
                std::string k;
                ls >> k;
                JournalV2::FaultPlan p;
                if (k == "nowrite") p.fail_write_at = appends;
                else if (k == "short") p.short_write_at = appends;
                else if (k == "flush") p.flush_fail_at = appends;
                else { fail("fault kind"); continue; }
                venue.set_fault_plan(p);
                std::printf("%d: fault %s armed\n", n, k.c_str());
            } else if (cmd == "crash") {
                std::fflush(stdout);
                std::_Exit(137); // no destructors, no atexit: what a kill leaves behind
            } else {
                fail("unknown command");
            }
        } catch (const std::exception&) {
            fail("number");
        }
    }
    return bad == 0 ? 0 : 1;
}
