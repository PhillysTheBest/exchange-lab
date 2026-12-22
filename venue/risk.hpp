// venue/risk.hpp — the checks an order passes before it may reach the book.
//
// The engine checks that an order is well formed. It does not ask whether the
// order is sane: a size a hundred times too large, a price far from the market,
// a member sending in a loop. A venue asks those questions first, per member,
// in a gate ahead of the engine, and can shut one member off by hand.
//
//   size and value     one order may not exceed a quantity or a notional
//   price collar       a limit price may not be further than `collar` from the
//                      last trade; a market order becomes an IOC limit at the
//                      collar, so it cannot sweep the book to any price
//   open orders        a cap on how many orders one owner may have resting
//   throttle           a cap on one owner's messages per window. The window is
//                      counted in venue messages, never in wall-clock time, so
//                      a replay of the journal makes the same decisions
//   kill switch        blocks an owner and hands back a cancel for every order
//                      the owner has resting
//
// Cancels are never refused: a member must always be able to get out. An amend
// is checked like a new limit order at its new price and size, except against
// the open-order cap, since it adds no order.
//
// Value cap (max_order_value) is a limit on the value the venue ADMITS, measured
// at the order's own price bound. It is not a promise about realised notional.
//   limit order        price * qty
//   market buy         collared to hi = last + collar: hi * qty. Trades never
//                      exceed hi, so this does bound the notional.
//   market sell        becomes an IOC limit at lo = last - collar, but proceeds
//                      are not bounded by lo (resting bids may sit above it), so
//                      the admitted value is measured at hi * qty, the highest
//                      price a collared limit order may have. Admitted value only.
//   market, no bound   no collar or no last trade yet, and a value cap is set:
//                      rejected as NoPriceBound. Never silently uncapped.
// With the cap off (0) a market order with no reference passes unchanged, as before.
// price * qty is compared by division and last +/- collar saturates: nothing wraps.
//
// Everything here is integer and deterministic. The gate is given the inbound
// sequence number and the list of resting orders; it reads no clock.
#pragma once

#include "px/messages.hpp"
#include "venue/book_state.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace px::venue {

enum class RiskReject : std::uint8_t {
    None = 0,
    OrderTooLarge,
    ValueTooLarge,
    PriceOutsideCollar,
    TooManyOpenOrders,
    Throttled,
    Killed,
    VenueOnly, // an auction request from a session: only the venue opens or uncrosses one
    NoPriceBound, // a market order under a value cap, with no collar bound to measure it against
    BadRequest,   // a request type the gate does not know: nothing may reach the engine
};
inline constexpr const char* kRiskRejectNames[] = {"none",
                                                   "order too large",
                                                   "value too large",
                                                   "price outside collar",
                                                   "too many open orders",
                                                   "throttled",
                                                   "killed",
                                                   "venue only",
                                                   "no price bound",
                                                   "bad request"};

struct RiskLimits {
    Qty max_order_qty = 0;               // 0 = no limit, here and below
    std::int64_t max_order_value = 0;    // price * qty, in price units
    Price collar = 0;                    // distance from the last trade, in price units
    std::uint32_t max_open_orders = 0;
    std::uint32_t max_messages = 0;      // per owner, per window
    std::uint64_t throttle_window = 1000; // venue messages per window
};

class RiskGate {
public:
    explicit RiskGate(const RiskLimits& limits) : lim_(limits) {
        if (lim_.throttle_window == 0) lim_.throttle_window = 1; // 0 would divide by zero
    }

    // May rewrite `req` (a market order under a collar). `resting` is the
    // venue's list of what rests, for the open-order cap.
    // `tick` is the instrument's: a rewritten price has to be one the engine will take.
    [[nodiscard]] RiskReject check(std::uint64_t in_seq, OrderRequest& req, const RestingBook& resting, Price tick = 1) {
        switch (req.type) {
        case ReqType::OpenAuction:
        case ReqType::Uncross:
            return RiskReject::VenueOnly; // the venue's to do, never a session's
        case ReqType::Cancel:
            return RiskReject::None;
        case ReqType::New:
        case ReqType::Amend:
            break;
        default:
            return RiskReject::BadRequest;
        }
        if (killed_.count(req.owner) != 0) return RiskReject::Killed;
        if (lim_.max_messages != 0) {
            Window& w = window_[req.owner];
            const std::uint64_t idx = in_seq / lim_.throttle_window;
            if (w.index != idx) w = Window{idx, 0};
            if (++w.count > lim_.max_messages) return RiskReject::Throttled;
        }
        if (lim_.max_order_qty != 0 && req.qty > lim_.max_order_qty) return RiskReject::OrderTooLarge;
        const auto ref = last_trade_.find(req.instr);
        const bool bounded = lim_.collar != 0 && ref != last_trade_.end();
        Price lo = 0, hi = 0;
        if (bounded) {
            lo = sub_sat(ref->second, lim_.collar);
            hi = add_sat(ref->second, lim_.collar);
        }
        Price value_price = req.price; // the price the value cap is measured at
        if (req.ord == OrdType::Market) {
            if (bounded) {
                req.ord = OrdType::Limit; // protection: trade no further than the collar
                req.tif = Tif::IOC;
                req.price = protection_price(req.side, lo, hi, tick);
                value_price = hi; // see the header: a sell's proceeds are not bounded by lo
            } else if (lim_.max_order_value != 0) {
                return RiskReject::NoPriceBound;
            }
        } else if (bounded && (req.price < lo || req.price > hi)) {
            return RiskReject::PriceOutsideCollar;
        }
        if (lim_.max_order_value != 0 &&
            value_exceeds(value_price, req.qty, lim_.max_order_value))
            return RiskReject::ValueTooLarge;
        if (lim_.max_open_orders != 0 && req.type == ReqType::New && req.tif == Tif::GTC && req.ord == OrdType::Limit &&
            resting.open_count(req.owner) >= lim_.max_open_orders)
            return RiskReject::TooManyOpenOrders;
        return RiskReject::None;
    }

    // Fed every engine event, to know the last trade price.
    void on_event(const ExecEvent& e) {
        if (e.type == EventType::Trade) last_trade_[e.instr] = e.price;
    }
    // Blocks `owner` and returns the cancels that pull every order it has resting.
    [[nodiscard]] std::vector<OrderRequest> kill(OwnerId owner, const RestingBook& resting) {
        killed_.insert(owner);
        std::vector<OrderRequest> out;
        for (const RestingOrder& o : resting.of_owner(owner)) out.push_back(cancel_order(o.id, o.instr, o.owner));
        return out;
    }
    void revive(OwnerId owner) { killed_.erase(owner); }
    [[nodiscard]] bool killed(OwnerId owner) const { return killed_.count(owner) != 0; }
    // Observation points (read-only): the reference price of one instrument
    // (0 = none yet) and the owner's message count in its current window.
    [[nodiscard]] Price last_trade(InstrumentId instr) const {
        const auto it = last_trade_.find(instr);
        return it == last_trade_.end() ? 0 : it->second;
    }
    [[nodiscard]] std::uint32_t window_count(OwnerId owner) const {
        const auto it = window_.find(owner);
        return it == window_.end() ? 0 : it->second.count;
    }

private:
    // The furthest price inside the collar that an order may carry: on the tick and within
    // [tick, kMaxPrice]. The raw bound is often neither (a collar that is not a whole number of
    // ticks, or a last trade closer to zero than the collar), and the engine would refuse it.
    static Price protection_price(Side side, Price lo, Price hi, Price tick) noexcept {
        if (side == Side::Buy) {
            hi = std::clamp(hi, tick, kMaxPrice);
            return hi - hi % tick;
        }
        lo = std::clamp(lo, tick, kMaxPrice);
        return lo % tick == 0 ? lo : lo + (tick - lo % tick);
    }
    // price * qty > cap, without wrapping (portable: no 128-bit type).
    static bool value_exceeds(Price price, Qty qty, std::int64_t cap) noexcept {
        if (price <= 0 || qty == 0) return false;
        if (cap < 0) return true;
        return price > cap / static_cast<std::int64_t>(qty); // price*qty > cap  <=>  price > floor(cap/qty)
    }
    static Price add_sat(Price a, Price b) noexcept {
        constexpr Price mx = std::numeric_limits<Price>::max(), mn = std::numeric_limits<Price>::min();
        if (b > 0 && a > mx - b) return mx;
        if (b < 0 && a < mn - b) return mn;
        return a + b;
    }
    static Price sub_sat(Price a, Price b) noexcept {
        constexpr Price mx = std::numeric_limits<Price>::max(), mn = std::numeric_limits<Price>::min();
        if (b > 0 && a < mn + b) return mn;
        if (b < 0 && a > mx + b) return mx;
        return a - b;
    }
    struct Window {
        std::uint64_t index = 0;
        std::uint32_t count = 0;
    };
    RiskLimits lim_;
    std::unordered_map<InstrumentId, Price> last_trade_;
    std::unordered_map<OwnerId, Window> window_;
    std::unordered_set<OwnerId> killed_;
};

} // namespace px::venue
