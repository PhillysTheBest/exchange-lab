// venue/command.hpp — the one canonical command every venue decision starts from.
//
// A Command is what the journal stores and what recovery replays. It holds the
// inputs to the risk gate (the request before the gate may rewrite it) plus the
// session identity, so live traffic and replay run the very same transition.
#pragma once

#include "px/messages.hpp"

#include <cstdint>

namespace px::venue {

// What a journal record asks the venue to do.
enum class CmdKind : std::uint8_t {
    Order = 0,       // a session's request (New, Cancel or Amend): session, client_seq, req
    Kill = 1,        // operator: block req.owner and pull its resting orders
    Revive = 2,      // operator: unblock req.owner
    OpenAuction = 3, // operator: req.instr
    Uncross = 4,     // operator: req.instr
    PullOrders = 5,  // operator: cancel on disconnect for req.owner (owner stays unblocked)
};

inline constexpr std::uint32_t kAdminSession = 0xFFFFFFFFu; // session field of every non-Order command

struct Command {
    CmdKind kind = CmdKind::Order;
    std::uint32_t session = kAdminSession;
    std::uint64_t client_seq = 0; // 0 for operator commands
    OrderRequest req;             // pre-risk
};

// The commands take in_seq from the venue's single sequencer, one per committed
// command (operator commands too), so a journal's records are gapless from 1.
// Valid values for the reserved-but-unused Command fields: see handoff.
} // namespace px::venue
