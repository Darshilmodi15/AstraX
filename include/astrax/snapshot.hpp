#pragma once

#include "astrax/types.hpp"

#include <sstream>
#include <string>
#include <vector>

namespace astrax {

struct SnapshotOrder {
    Price price{};
    OrderId order_id{};
    ClientOrderId client_id{};
    ParticipantId owner{};
    Quantity orig_qty{};
    Quantity open_qty{};

    friend constexpr bool operator==(const SnapshotOrder&, const SnapshotOrder&) noexcept = default;
};

struct InstrumentSnapshot {
    InstrumentId instrument{};
    std::vector<SnapshotOrder> bids{};  // Descending price, FIFO within price level
    std::vector<SnapshotOrder> asks{};  // Ascending price, FIFO within price level

    friend bool operator==(const InstrumentSnapshot&, const InstrumentSnapshot&) = default;
};

struct EngineSnapshot {
    std::vector<InstrumentSnapshot> instruments{};

    friend bool operator==(const EngineSnapshot&, const EngineSnapshot&) = default;
};

[[nodiscard]] inline std::string format_snapshot_order(Side side, const SnapshotOrder& ord) {
    std::ostringstream oss;
    oss << to_string(side)
        << " price=" << ord.price.value
        << " order_id=" << ord.order_id.value
        << " client_id=" << ord.client_id.value
        << " owner=" << ord.owner.value
        << " orig_qty=" << ord.orig_qty.value
        << " open_qty=" << ord.open_qty.value;
    return oss.str();
}

}  // namespace astrax
