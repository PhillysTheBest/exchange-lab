// venue/standby.hpp — a read-only follower of a live writer's v2 journal.
//
// The shared ordered path: apply_committed() is the one function that turns a journal entry
// into venue state, with outputs muted. Venue recovery and this standby both call it, so the same
// committed commands give the same decisions in both.
//
// What the standby reads: the JournalFollower returns an entry only once all 59 bytes are in the
// file and its checksum and sequence number are right. That is "committed to the journal", NOT
// "confirmed to the client". The writer appends before it applies and replies, so the standby may
// hold a command the writer never answered (crash, or reply still in flight). It never sends
// reports or feed messages, and its state is journal-committed state, not acknowledged state.
//
// It never opens the file for writing, never takes the writer's lock, never repairs or truncates.
// An incomplete final record is waited on with the file unchanged. Interior corruption, a sequence
// gap, a wrong configuration or a v1 file stops it, stickily, with a status. Legacy v1 journals are
// not read here: a v1 file reports BadFormat (open one with the legacy reader explicitly).
// Takeover: promote() (in venue/venue.hpp) turns a standby into the writer. The fence is the
// journal's exclusive lock: a takeover while the old writer still holds it is refused
// (NotOwner) and changes nothing. It is manual, not automatic: nothing here detects a dead
// writer or elects a new one, and the journal is a local file, not a replicated log.
#pragma once

#include "px/matching_engine.hpp"
#include "venue/command.hpp"
#include "venue/journal.hpp"
#include "venue/recovery.hpp"
#include "venue/risk.hpp"
#include "venue/sequencer.hpp"
#include "venue/transition.hpp"

#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace px::venue {

// Commits the sequence numbers for a journal entry and applies it with outputs muted.
// False if the entry does not fit the venue (wrong order, wrong session, bad client sequence).
inline bool apply_committed(Sequencer& seq, Transition& tr, const JournalEntry& e) {
    if (e.in_seq != seq.in_seq() + 1) return false;
    if (e.cmd.kind == CmdKind::Order) {
        std::uint64_t cand = 0;
        if (seq.preview(e.cmd.session, e.cmd.client_seq, cand) != Admit::Accepted || cand != e.in_seq) return false;
        seq.commit(e.cmd.session, e.cmd.client_seq, e.in_seq);
    } else {
        seq.commit_admin(e.in_seq);
    }
    tr.apply(e.in_seq, e.cmd, true);
    return true;
}

class Standby {
public:
    // The engine must have its instruments added. sessions, limits and the config id must be
    // the writer's: the journal header carries their fingerprint (use config_fingerprint()).
    Standby(MatchingEngine& engine, std::uint32_t sessions, const RiskLimits& limits, const std::string& journal_path)
        : seq_(sessions), risk_(limits), durable_(engine, ""), pub_(nullptr, nullptr),
          tr_(risk_, durable_, pub_, nullptr), follower_(journal_path, config_fingerprint(sessions, limits)), path_(journal_path),
          sessions_(sessions), limits_(limits) {}

    // Reads what the writer has committed since the last call and applies it. Never writes.
    // Returns the follower's status. Ok with nothing applied means "nothing new" or "waiting for
    // the rest of a record" (see waiting()).
    OpenStatus poll() {
        if (retired_ || !open_status_usable(status_)) return status_;
        std::vector<JournalEntry> fresh;
        const OpenStatus s = follower_.read_more(fresh);
        for (const JournalEntry& e : fresh) {
            if (!apply_committed(seq_, tr_, e)) return status_ = OpenStatus::Corrupt;
            ++applied_;
        }
        if (s == OpenStatus::IoError) return s; // file not there (yet) or unreadable now: not sticky
        return status_ = s;
    }

    [[nodiscard]] std::uint64_t applied() const noexcept { return applied_; }
    [[nodiscard]] std::uint64_t in_seq() const noexcept { return seq_.in_seq(); }
    [[nodiscard]] std::uint64_t good_bytes() const noexcept { return follower_.good_bytes(); }
    [[nodiscard]] std::uint64_t fail_offset() const noexcept { return follower_.fail_offset(); }
    // True when the last poll stopped at an incomplete final record (bytes after good_bytes()).
    [[nodiscard]] bool waiting() const {
        std::ifstream f(path_, std::ios::binary | std::ios::ate);
        return f && open_status_usable(status_) && static_cast<std::uint64_t>(f.tellg()) > follower_.good_bytes();
    }
    [[nodiscard]] OpenStatus status() const noexcept { return status_; }
    [[nodiscard]] const std::string& path() const noexcept { return path_; }
    [[nodiscard]] std::uint32_t sessions() const noexcept { return sessions_; }
    [[nodiscard]] const RiskLimits& limits() const noexcept { return limits_; }
    // After a takeover this standby no longer follows: poll() reads nothing more.
    void retire() noexcept { retired_ = true; }
    [[nodiscard]] bool retired() const noexcept { return retired_; }
    [[nodiscard]] Sequencer& sequencer() noexcept { return seq_; }
    [[nodiscard]] RiskGate& risk() noexcept { return risk_; }
    [[nodiscard]] DurableEngine& durable() noexcept { return durable_; }

    static std::uint64_t config_fingerprint(std::uint32_t sessions, const RiskLimits& l) noexcept {
        std::uint64_t h = 1469598103934665603ull;
        auto mix = [&h](std::uint64_t v) {
            for (int i = 0; i < 8; ++i) { h ^= (v >> (8 * i)) & 0xff; h *= 1099511628211ull; }
        };
        mix(sessions);
        mix(l.max_order_qty);
        mix(static_cast<std::uint64_t>(l.max_order_value));
        mix(static_cast<std::uint64_t>(l.collar));
        mix(l.max_open_orders);
        mix(l.max_messages);
        mix(l.throttle_window);
        return h;
    }

private:
    Sequencer seq_;
    RiskGate risk_;
    DurableEngine durable_;
    Publisher pub_;
    Transition tr_;
    JournalFollower follower_;
    std::string path_;
    std::uint32_t sessions_;
    RiskLimits limits_;
    bool retired_ = false;
    OpenStatus status_ = OpenStatus::Ok;
    std::uint64_t applied_ = 0;
};

} // namespace px::venue
