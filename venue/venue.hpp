// venue/venue.hpp — the stages in order, around one engine.
//
//   Command -> validate -> Sequencer (preview) -> journal -> Sequencer (commit) -> Transition
//                                                                                   |-> RiskGate
//                                                                                   |-> MatchingEngine
//                                                                                   '-> Publisher (reports, feed)
//
// Every decision starts as one Command (venue/command.hpp): a session's order or
// an operator action. Live traffic and recovery run the same ordered steps:
//
//   1. Validate and preview the sequence numbers. Nothing is consumed yet, so a
//      malformed, duplicate or gapped message changes nothing and is never journaled.
//   2. Append the command to the journal and flush it. Only a command that is
//      recorded is applied. A definite no-write consumes nothing, so the client
//      retries with the same number. An uncertain write halts the venue until it
//      is reopened and the journal says whether the record is there.
//   3. Commit the sequence numbers, then run Transition::apply: risk gate, engine,
//      publisher. A business rejection is still a recorded command and advances
//      the sequence and the throttle exactly once.
//
// Recovery reads the journal and runs step 3 for every record with the outputs
// muted (no report, feed message or callback leaves), so the book, the risk
// gate's memory (last trade, kill list, throttle windows) and every counter come
// back exactly as the lost process had them. A journal that was asked for and
// cannot be opened is an error (ok() is false), never an in-memory venue.
//
// Scope: process crash. The journal is flushed to the operating system, not
// fsynced, and nothing here replicates it. Whether a response reached a client
// before a crash is unknowable; a retry of a recorded command is a Duplicate and
// never trades twice. The risk limits and the session count are fixed for a
// journal's lifetime: the journal header carries their fingerprint and a
// different one fails the open.
//
// Takeover: promote() turns a Standby into the writer; the journal lock is the fence.
//
// Modes: with journal_path empty the same path runs without I/O (no restart
// guarantee). The engine alone (bench/) and the arena skip this class entirely.
#pragma once

#include "px/matching_engine.hpp"
#include "venue/command.hpp"
#include "venue/feed.hpp"
#include "venue/journal.hpp"
#include "venue/recovery.hpp"
#include "venue/risk.hpp"
#include "venue/sequencer.hpp"
#include "venue/standby.hpp"
#include "venue/transition.hpp"
#include "venue/validate.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace px::venue {

enum class Status : std::uint8_t {
    Applied,           // recorded (if journaling) and run; see `risk` for a business rejection
    Invalid,           // malformed or not allowed from a session: nothing changed
    Duplicate,         // already committed: not run again
    Gap,               // a number was skipped: nothing changed
    UnknownSession,
    StorageNotWritten, // the journal definitely wrote nothing: nothing changed, retry the same number
    StorageUncertain,  // the write may or may not be there: the venue is halted until reopened
    Halted,            // not ok, halted, or called from inside a callback
};

struct SubmitResult {
    Admit admit = Admit::Accepted;
    RiskReject risk = RiskReject::None;
    std::uint64_t in_seq = 0;
    Status status = Status::Applied;
    Validity validity = Validity::Ok;
};

class Venue {
public:
    // Instruments must already be added to `engine`: recovery replays into it.
    Venue(MatchingEngine& engine, std::uint32_t sessions, const RiskLimits& limits, const std::string& journal_path,
          Publisher::FeedFn feed, Publisher::ReportFn report)
        : seq_(sessions), risk_(limits), durable_(engine, ""), pub_(std::move(feed), report),
          tr_(risk_, durable_, pub_, std::move(report)), config_id_(fingerprint(sessions, limits)) {
        if (!journal_path.empty()) recover(journal_path);
    }

    SubmitResult submit(std::uint32_t session, std::uint64_t client_seq, const OrderRequest& request) {
        Command c;
        c.kind = CmdKind::Order;
        c.session = session;
        c.client_seq = client_seq;
        c.req = request;
        return run(c);
    }

    // The operator's kill switch: blocks the owner and pulls its resting orders.
    std::size_t kill(OwnerId owner) {
        const std::size_t n = durable_.resting().of_owner(owner).size();
        return operate(CmdKind::Kill, cancel_order(0, 0, owner), n);
    }
    void revive(OwnerId owner) { operate(CmdKind::Revive, cancel_order(0, 0, owner), 0); }
    // Cancel on disconnect: pulls an owner's resting orders without blocking it.
    std::size_t pull_orders(OwnerId owner) {
        const std::size_t n = durable_.resting().of_owner(owner).size();
        return operate(CmdKind::PullOrders, cancel_order(0, 0, owner), n);
    }
    // The operator's auction controls. Both are recorded like any command.
    bool open_auction(InstrumentId instr) { return operate(CmdKind::OpenAuction, px::open_auction(instr), 1) == 1; }
    bool uncross(InstrumentId instr) { return operate(CmdKind::Uncross, px::uncross(instr), 1) == 1; }

    // Optional: tie a session to the owner that logged on there. A later order from that
    // session naming another owner is Invalid (BadOwner) and changes nothing. A session
    // never bound is not checked. Bindings are connection state, not journaled.
    void bind_owner(std::uint32_t session, OwnerId owner) {
        if (bound_.size() <= session) bound_.resize(session + 1, kUnbound);
        bound_[session] = owner;
    }

    // True if the venue is running: a requested journal opened and replayed cleanly.
    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] OpenStatus open_status() const noexcept { return open_status_; }
    [[nodiscard]] bool halted() const noexcept { return halted_; }
    // Operator commands refused since start (storage failure, halted).
    [[nodiscard]] std::uint64_t operator_refused() const noexcept { return refused_; }
    [[nodiscard]] std::uint64_t replayed() const noexcept { return replayed_; }
    void set_fault_plan(const JournalV2::FaultPlan& p) {
        if (journal_) journal_->set_fault_plan(p);
    }

#ifdef PX_TEST_HOOKS
    // Test builds only (never defined in a release build): `hook` runs on the live path right after a
    // command's journal append and flush returned Committed and before the sequence commit, the
    // transition or any external output. A crash test blocks here and kills the process.
    using AfterAppendHook = void (*)(void* ctx, std::uint64_t in_seq, const Command& cmd);
    void set_after_append_hook(AfterAppendHook h, void* ctx) noexcept {
        hook_ = h;
        hook_ctx_ = ctx;
    }
#endif

    [[nodiscard]] Sequencer& sequencer() noexcept { return seq_; }
    [[nodiscard]] RiskGate& risk() noexcept { return risk_; }
    [[nodiscard]] DurableEngine& durable() noexcept { return durable_; }
    [[nodiscard]] Publisher& publisher() noexcept { return pub_; }

private:
    static std::uint64_t fingerprint(std::uint32_t sessions, const RiskLimits& l) noexcept {
        return Standby::config_fingerprint(sessions, l);
    }

    void recover(const std::string& path) {
        ok_ = false; // until the journal opens and replays cleanly
        std::vector<JournalEntry> history;
        journal_ = std::make_unique<JournalV2>(JournalV2::open_exclusive(path, config_id_, history));
        open_status_ = journal_->status();
        if (!journal_->writable()) { // damaged, mismatched or unreadable: refuse, leave the file alone
            journal_.reset();
            return;
        }
        pub_.set_mute(true);
        busy_ = true;
        bool good = true;
        for (const JournalEntry& e : history) {
            if (!apply_committed(seq_, tr_, e)) { good = false; break; }
            ++replayed_;
        }
        busy_ = false;
        pub_.set_mute(false);
        if (!good) { // the journal does not fit this venue: do not trade on a half-rebuilt state
            open_status_ = OpenStatus::Corrupt;
            journal_.reset();
            return;
        }
        ok_ = true;
    }


    // The one path every command takes.
    SubmitResult run(const Command& c) {
        SubmitResult r;
        if (!usable()) {
            r.status = Status::Halted;
            return r;
        }
        busy_ = true;
        struct Guard {
            bool& b;
            ~Guard() { b = false; }
        } guard{busy_};
        if (c.kind == CmdKind::Order) {
            r.validity = validate_client_command(c);
            if (r.validity == Validity::Ok && c.session < bound_.size() && bound_[c.session] != kUnbound &&
                bound_[c.session] != c.req.owner)
                r.validity = Validity::BadOwner;
            if (r.validity != Validity::Ok) {
                r.status = Status::Invalid;
                return r;
            }
            r.admit = seq_.preview(c.session, c.client_seq, r.in_seq);
            if (r.admit != Admit::Accepted) {
                r.status = r.admit == Admit::Duplicate ? Status::Duplicate
                           : r.admit == Admit::Gap     ? Status::Gap
                                                       : Status::UnknownSession;
                return r;
            }
        } else {
            r.in_seq = seq_.next_in_seq();
        }
        if (journal_) {
            switch (journal_->append(r.in_seq, c)) {
            case AppendResult::Committed:
                break;
            case AppendResult::NotWritten:
                r.status = Status::StorageNotWritten;
                if (journal_->blocked()) { halted_ = true; r.status = Status::StorageUncertain; }
                return r;
            case AppendResult::Indeterminate:
                halted_ = true;
                r.status = Status::StorageUncertain;
                return r;
            }
        }
#ifdef PX_TEST_HOOKS
        if (journal_ && hook_ != nullptr) hook_(hook_ctx_, r.in_seq, c);
#endif
        if (c.kind == CmdKind::Order) seq_.commit(c.session, c.client_seq, r.in_seq);
        else seq_.commit_admin(r.in_seq);
        r.risk = tr_.apply(r.in_seq, c, false).risk;
        r.status = Status::Applied;
        return r;
    }

    std::size_t operate(CmdKind kind, const OrderRequest& req, std::size_t count) {
        Command c;
        c.kind = kind;
        c.req = req;
        if (run(c).status != Status::Applied) {
            ++refused_;
            return 0;
        }
        return count;
    }

    [[nodiscard]] bool usable() const noexcept { return ok_ && !halted_ && !busy_ && !tr_.in_apply(); }

    Sequencer seq_;
    RiskGate risk_;
    DurableEngine durable_;
    Publisher pub_;
    Transition tr_;
    std::uint64_t config_id_;
    std::unique_ptr<JournalV2> journal_;
    OpenStatus open_status_ = OpenStatus::Ok;
    bool ok_ = true;
    bool halted_ = false;
    bool busy_ = false;
    static constexpr OwnerId kUnbound = ~OwnerId{0};
    std::vector<OwnerId> bound_;
#ifdef PX_TEST_HOOKS
    AfterAppendHook hook_ = nullptr;
    void* hook_ctx_ = nullptr;
#endif
    std::uint64_t refused_ = 0, replayed_ = 0;
};

// Takeover: the standby becomes the writer.
//
//   1. The standby reads whatever the old writer committed (a last poll).
//   2. A new Venue opens the journal exclusively. If the old writer still holds the lock this
//      is refused with NotOwner, the file is untouched and the standby keeps following: the
//      lock is the fence, so two writers cannot both append. If the old writer is gone, an
//      incomplete final record is cut off (RepairedTail) before any append, exactly as a restart.
//   3. The new venue replays the whole journal into `engine` with every output muted, so report
//      and feed numbering carry on from where the old writer's committed history ends.
//
// `engine` must be a fresh engine with the instruments already added; the standby's own engine
// is not reused (promotion costs a replay of the journal, which is the same cost as a restart).
// Anything the old writer applied but never journaled does not exist; anything it journaled but
// never answered does, and a retry of it is a Duplicate. Takeover is manual: nothing detects a
// dead writer, and the journal is one local file, not a replicated log.
struct Takeover {
    std::unique_ptr<Venue> venue; // null if refused
    OpenStatus status = OpenStatus::Ok;
    std::uint64_t standby_in_seq = 0; // what the standby had applied just before
    [[nodiscard]] bool fenced() const noexcept { return status == OpenStatus::NotOwner; }
};

inline Takeover promote(Standby& sb, MatchingEngine& engine, Publisher::FeedFn feed, Publisher::ReportFn report) {
    Takeover t;
    if (sb.retired()) { t.status = OpenStatus::NotOwner; return t; }
    const OpenStatus polled = sb.poll();
    t.standby_in_seq = sb.in_seq();
    if (!open_status_usable(polled)) { t.status = polled; return t; } // damaged history: do not take over
    auto v = std::make_unique<Venue>(engine, sb.sessions(), sb.limits(), sb.path(), std::move(feed), std::move(report));
    t.status = v->open_status();
    if (!v->ok()) return t;
    if (v->sequencer().in_seq() < t.standby_in_seq) { // the file got shorter than what we had applied
        t.status = OpenStatus::Corrupt;
        return t;
    }
    sb.retire();
    t.venue = std::move(v);
    return t;
}

} // namespace px::venue
