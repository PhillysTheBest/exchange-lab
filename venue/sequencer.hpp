// venue/sequencer.hpp — many senders, one order of events.
//
// The engine takes requests from one caller, so by itself it never has to say
// which of two orders came first. A venue with many connections does. The
// sequencer is the single place where that is decided: it takes messages from
// every session, puts them in one line, and gives each a number. Everything
// downstream (risk, the journal, the engine, a standby) sees that one numbered
// stream and nothing else, which is why they can all agree.
//
// Two rules are enforced here.
//
//   Each session numbers its own messages from 1. A message that repeats a
//   number already taken is a resend and is dropped, so a client that retries
//   after a timeout cannot enter the same order twice. A message that skips a
//   number is refused, so the client knows to resend what was lost.
//
//   Fairness between sessions is round-robin: each pass takes at most one
//   message from each session's ring, and the session a pass starts with moves
//   on by one each time. No session can starve another by sending faster. This
//   is a stated rule, not a claim about arrival time: two messages in different
//   rings have no order until the sequencer gives them one.
//
// MergeSequencer is the threaded form: one lock-free ring per session (the
// engine's own SpscRing), one sequencer thread polling them.
#pragma once

#include "px/messages.hpp"
#include "px/spsc_ring.hpp"

#include <cstdint>
#include <memory>
#include <type_traits>
#include <vector>

namespace px::venue {

struct Inbound {
    OrderRequest req;
    std::uint64_t client_seq = 0; // the session's own message number, from 1
    std::uint32_t session = 0;
};
static_assert(std::is_trivially_copyable_v<Inbound>);

enum class Admit : std::uint8_t { Accepted, Duplicate, Gap, UnknownSession };

class Sequencer {
public:
    explicit Sequencer(std::uint32_t sessions) : last_(sessions, 0) {}

    // Read-only: what admit() would say, and the number a message would get.
    // Nothing moves until commit(), so a message that is never committed (its
    // journal append failed) can be offered again with the same client_seq.
    [[nodiscard]] Admit preview(std::uint32_t session, std::uint64_t client_seq, std::uint64_t& in_seq) const noexcept {
        if (session >= last_.size()) return Admit::UnknownSession;
        if (client_seq <= last_[session]) return Admit::Duplicate;
        if (client_seq != last_[session] + 1) return Admit::Gap;
        in_seq = in_seq_ + 1;
        return Admit::Accepted;
    }
    // Takes the numbers a preview() offered. Called once per command, by the one
    // ordered path, after the command is durable. Recovery calls the same
    // function (restore) for each journal record. An unknown session is ignored.
    void commit(std::uint32_t session, std::uint64_t client_seq, std::uint64_t in_seq) noexcept {
        if (session < last_.size()) last_[session] = client_seq;
        in_seq_ = in_seq;
    }
    void restore(std::uint32_t session, std::uint64_t client_seq, std::uint64_t in_seq) noexcept {
        commit(session, client_seq, in_seq);
    }
    // Operator commands carry no client number but still take the next place in the stream.
    [[nodiscard]] std::uint64_t next_in_seq() const noexcept { return in_seq_ + 1; }
    void commit_admin(std::uint64_t in_seq) noexcept { in_seq_ = in_seq; }

    // preview + commit in one step, for callers with no journal between them.
    [[nodiscard]] Admit admit(std::uint32_t session, std::uint64_t client_seq, std::uint64_t& in_seq) noexcept {
        const Admit a = preview(session, client_seq, in_seq);
        if (a == Admit::Accepted) commit(session, client_seq, in_seq);
        return a;
    }
    // The next number `session` must send: what a client is told when it reconnects.
    [[nodiscard]] std::uint64_t expected(std::uint32_t session) const noexcept {
        return session < last_.size() ? last_[session] + 1 : 0;
    }
    [[nodiscard]] std::uint64_t in_seq() const noexcept { return in_seq_; }
    [[nodiscard]] std::uint32_t sessions() const noexcept { return static_cast<std::uint32_t>(last_.size()); }

private:
    std::vector<std::uint64_t> last_;
    std::uint64_t in_seq_ = 0;
};

// What the consumer of MergeSequencer::poll did with a message it was offered.
//   Committed: the consumer applied it and called Sequencer::commit.
//   Retry:     not applied and nothing was consumed (storage said NotWritten, or
//              the venue is frozen). The message waits in a one-slot holding place
//              for its session and is offered again first on the next poll: no loss,
//              no reorder, no second owner of the cursor.
enum class Disposition : std::uint8_t { Committed, Retry };

template <std::size_t Capacity = std::size_t{1} << 12>
class MergeSequencer {
public:
    using Ring = SpscRing<Inbound, Capacity>;
    explicit MergeSequencer(std::uint32_t sessions) : seq_(sessions), pending_(sessions) {
        for (std::uint32_t i = 0; i < sessions; ++i) rings_.push_back(std::make_unique<Ring>());
    }
    // The producer side of session `i`: exactly one thread may push to it.
    [[nodiscard]] Ring& ring(std::uint32_t i) noexcept { return *rings_[i]; }

    // One round-robin pass; returns how many messages were newly taken off the rings.
    //
    // Two forms of `out`:
    //   out(const Inbound&, std::uint64_t candidate_in_seq) -> Disposition
    //       The candidate is a preview. The consumer must call sequencer().commit()
    //       itself before returning Committed (the venue does, after its append);
    //       poll never commits on this path, so there is one owner of the cursor.
    //   out(std::uint64_t in_seq, const Inbound&) -> void   (the original form)
    //       For callers with nothing between sequencing and use: poll commits.
    template <typename Out>
    std::size_t poll(Out&& out) {
        const std::uint32_t n = seq_.sessions();
        std::size_t taken = 0;
        for (std::uint32_t k = 0; k < n; ++k) {
            const std::uint32_t s = (start_ + k) % n;
            Inbound in;
            if (pending_[s].held) {
                in = pending_[s].in;
                pending_[s].held = false;
            } else {
                if (!rings_[s]->try_pop(in)) continue;
                ++taken;
            }
            in.session = s; // the ring a message came in on is its session
            std::uint64_t num = 0;
            const Admit a = seq_.preview(s, in.client_seq, num);
            if (a == Admit::Duplicate) {
                ++duplicates_;
            } else if (a != Admit::Accepted) {
                ++gaps_;
            } else if constexpr (std::is_invocable_v<Out&, const Inbound&, std::uint64_t>) {
                const Disposition d = out(in, num);
                if (d == Disposition::Retry) {
                    pending_[s].in = in;
                    pending_[s].held = true;
                } else if (seq_.expected(s) != in.client_seq + 1) {
                    ++uncommitted_; // consumer said Committed but never called commit()
                }
            } else {
                seq_.commit(s, in.client_seq, num);
                out(num, in);
            }
        }
        start_ = (start_ + 1) % n;
        return taken;
    }
    [[nodiscard]] const Sequencer& sequencer() const noexcept { return seq_; }
    [[nodiscard]] Sequencer& sequencer() noexcept { return seq_; }
    [[nodiscard]] std::uint64_t duplicates() const noexcept { return duplicates_; }
    [[nodiscard]] std::uint64_t gaps() const noexcept { return gaps_; }
    [[nodiscard]] std::uint64_t uncommitted() const noexcept { return uncommitted_; } // consumer contract violations
    [[nodiscard]] bool holding(std::uint32_t session) const noexcept { return pending_[session].held; }

private:
    struct Held {
        Inbound in;
        bool held = false;
    };
    Sequencer seq_;
    std::vector<std::unique_ptr<Ring>> rings_;
    std::vector<Held> pending_;
    std::uint32_t start_ = 0;
    std::uint64_t duplicates_ = 0, gaps_ = 0, uncommitted_ = 0;
};

} // namespace px::venue
