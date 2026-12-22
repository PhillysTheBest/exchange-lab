// venue/transition.hpp — the one function that turns a committed command into venue state.
//
// Live submission and journal replay both call Transition::apply, in the same
// order, so the same committed commands give the same decisions before and after
// a restart. It is the only place that runs the risk gate, the kill switch, the
// engine and the publisher. It does no file or network I/O and never calls back
// into the Venue.
//
// replay = true mutes the publisher's external sinks (reports, feed). Everything
// internal still advances exactly as live: last trade prices, kill list, throttle
// windows, open-order counts, feed sequence, per-owner report numbers and feed refs.
//
// Pending deliveries: the publisher keeps no history of sent reports. After a
// restart the feed snapshot (resting orders by ref) is rebuilt and a listener
// resynchronises from it; an old private report whose delivery was lost is not
// resent. Callers retry by client sequence number and get the duplicate answer.
#pragma once

#include "venue/command.hpp"
#include "venue/feed.hpp"
#include "venue/recovery.hpp"
#include "venue/risk.hpp"

#include <cstdint>
#include <utility>

namespace px::venue {

// Report::reason for a command the risk gate refused: this plus the RiskReject.
inline constexpr std::uint8_t kRiskReasonBase = 100;

struct Applied {
    RiskReject risk = RiskReject::None;
    bool engine_ran = false; // at least one request reached the engine
};

class Transition {
public:
    Transition(RiskGate& risk, DurableEngine& durable, Publisher& pub, Publisher::ReportFn report)
        : risk_(risk), durable_(durable), pub_(pub), report_(std::move(report)) {}

    // `in_seq` is the committed inbound sequence number of `cmd`.
    Applied apply(std::uint64_t in_seq, const Command& cmd, bool replay) {
        Applied out;
        if (busy_) { // re-entered from a callback: refuse, touch nothing
            out.risk = RiskReject::BadRequest;
            return out;
        }
        busy_ = true;
        pub_.set_mute(replay);
        switch (cmd.kind) {
        case CmdKind::Order: {
            OrderRequest req = cmd.req; // the gate may rewrite it
            const MatchingEngine& engine = durable_.engine();
            const Price tick = req.instr < engine.instrument_count() ? engine.tick_size(req.instr) : 1;
            out.risk = risk_.check(in_seq, req, durable_.resting(), tick);
            if (out.risk != RiskReject::None) {
                if (!replay && report_) {
                    Report rep;
                    rep.order_id = req.order_id;
                    rep.owner = req.owner;
                    rep.type = ReportType::Rejected;
                    rep.reason = static_cast<std::uint8_t>(kRiskReasonBase + static_cast<std::uint8_t>(out.risk));
                    report_(rep); // refused before the engine: outside the numbered report stream
                }
            } else {
                out.engine_ran = match(req);
            }
            break;
        }
        case CmdKind::Kill: {
            const auto cancels = risk_.kill(cmd.req.owner, durable_.resting());
            for (const OrderRequest& c : cancels) out.engine_ran = match(c) || out.engine_ran;
            break;
        }
        case CmdKind::Revive:
            risk_.revive(cmd.req.owner);
            break;
        case CmdKind::PullOrders: {
            const auto resting = durable_.resting().of_owner(cmd.req.owner);
            for (const RestingOrder& o : resting) out.engine_ran = match(cancel_order(o.id, o.instr, o.owner)) || out.engine_ran;
            break;
        }
        case CmdKind::OpenAuction:
            out.engine_ran = match(px::open_auction(cmd.req.instr));
            break;
        case CmdKind::Uncross:
            out.engine_ran = match(px::uncross(cmd.req.instr));
            break;
        default:
            out.risk = RiskReject::BadRequest; // unknown kind: no state change
            break;
        }
        pub_.set_mute(false);
        busy_ = false;
        return out;
    }

    // True while apply() runs: a report/feed callback must not submit (A1 checks this).
    [[nodiscard]] bool in_apply() const noexcept { return busy_; }

private:
    bool match(const OrderRequest& req) {
        pub_.begin(req);
        const bool ok = durable_.process(req, EventSink(this, [](void* c, const ExecEvent& e) {
            auto* t = static_cast<Transition*>(c);
            t->risk_.on_event(e);
            t->pub_.on_event(e);
        }));
        pub_.end();
        return ok;
    }

    RiskGate& risk_;
    DurableEngine& durable_;
    Publisher& pub_;
    Publisher::ReportFn report_;
    bool busy_ = false;
};

} // namespace px::venue
