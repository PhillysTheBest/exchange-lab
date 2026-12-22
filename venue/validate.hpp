// venue/validate.hpp — is this input well-formed? Nothing more.
//
// Validity answers one question: could this request exist at all? An enum byte
// outside its domain, or a price no engine arithmetic can hold, is malformed.
// A well-formed request the venue declines (unknown instrument, zero quantity,
// off-tick price, risk limits) is a business rejection and is NOT decided here.
// A malformed input is never journaled and consumes no sequence number.
//
// The wire decoder and the typed client entry point both call these, so the two
// paths cannot disagree. Clients may send New, Cancel and Amend only; OpenAuction
// and Uncross are operator requests and arrive as non-Order commands.
#pragma once

#include "px/messages.hpp"
#include "venue/command.hpp"

#include <cstdint>

namespace px::venue {

enum class Validity : std::uint8_t { Ok, BadType, BadOrdType, BadTif, BadSide, BadQty, BadPrice, BadOwner };

// Only the fields an operation reads are checked: a Cancel names an order, so
// its price, qty, tif, ord and side may hold anything.
[[nodiscard]] inline Validity validate_request(const OrderRequest& r) noexcept {
    switch (r.type) {
    case ReqType::New:
        if (r.ord != OrdType::Limit && r.ord != OrdType::Market) return Validity::BadOrdType;
        if (r.tif != Tif::GTC && r.tif != Tif::IOC) return Validity::BadTif;
        if (r.side != Side::Buy && r.side != Side::Sell) return Validity::BadSide;
        // A market order's price is unused. A limit price outside [0, kMaxPrice]
        // would overflow price * qty downstream; 0 and off-tick stay engine rejections.
        if (r.ord == OrdType::Limit && (r.price < 0 || r.price > kMaxPrice)) return Validity::BadPrice;
        return Validity::Ok;
    case ReqType::Amend:
        if (r.price < 0 || r.price > kMaxPrice) return Validity::BadPrice;
        return Validity::Ok;
    case ReqType::Cancel:
        return Validity::Ok;
    default: // OpenAuction, Uncross (operator only) and every unknown value
        return Validity::BadType;
    }
}

// What a session may send: an Order command carrying a client request.
[[nodiscard]] inline Validity validate_client_command(const Command& c) noexcept {
    if (c.kind != CmdKind::Order) return Validity::BadType;
    return validate_request(c.req);
}

} // namespace px::venue
