#pragma once

#include "astrax/types.hpp"

#include <sstream>
#include <string>
#include <string_view>
#include <variant>

namespace astrax {

struct EventHeader {
    SequenceId sequence{};
    EventIndex event_index{};  // 0-based contiguous index per command

    friend constexpr bool operator==(const EventHeader&, const EventHeader&) noexcept = default;
};

struct AcceptedEvent {
    EventHeader header{};
    InstrumentId instrument{};
    OrderId order_id{};
    ClientOrderId client_id{};
    ParticipantId owner{};
    Side side{Side::Buy};
    OrderType type{OrderType::Limit};
    TimeInForce tif{TimeInForce::GTC};
    Price price{};
    Quantity quantity{};

    friend constexpr bool operator==(const AcceptedEvent&, const AcceptedEvent&) noexcept = default;
};

struct RejectedEvent {
    EventHeader header{};
    InstrumentId instrument{};
    ParticipantId owner{};
    ClientOrderId client_id{};
    OrderId order_id{};
    RejectReason reason{RejectReason::InvalidSequence};

    friend constexpr bool operator==(const RejectedEvent&, const RejectedEvent&) noexcept = default;
};

struct TradeEvent {
    EventHeader header{};
    InstrumentId instrument{};
    OrderId maker_id{};
    OrderId taker_id{};
    ParticipantId maker_owner{};
    ParticipantId taker_owner{};
    Price price{};
    Quantity quantity{};
    Side taker_side{Side::Buy};

    friend constexpr bool operator==(const TradeEvent&, const TradeEvent&) noexcept = default;
};

struct RestedEvent {
    EventHeader header{};
    InstrumentId instrument{};
    OrderId order_id{};
    ClientOrderId client_id{};
    ParticipantId owner{};
    Side side{Side::Buy};
    Price price{};
    Quantity quantity{};

    friend constexpr bool operator==(const RestedEvent&, const RestedEvent&) noexcept = default;
};

struct ReducedEvent {
    EventHeader header{};
    InstrumentId instrument{};
    OrderId order_id{};
    ClientOrderId client_id{};
    ParticipantId owner{};
    Price price{};
    Quantity old_open_quantity{};
    Quantity new_open_quantity{};

    friend constexpr bool operator==(const ReducedEvent&, const ReducedEvent&) noexcept = default;
};

struct ReplacedEvent {
    EventHeader header{};
    InstrumentId instrument{};
    OrderId old_order_id{};
    OrderId new_order_id{};
    ClientOrderId client_id{};
    ParticipantId owner{};
    Side side{Side::Buy};
    Price old_price{};
    Price new_price{};
    Quantity old_open_quantity{};
    Quantity new_open_quantity{};

    friend constexpr bool operator==(const ReplacedEvent&, const ReplacedEvent&) noexcept = default;
};

struct CancelledEvent {
    EventHeader header{};
    InstrumentId instrument{};
    OrderId order_id{};
    ClientOrderId client_id{};
    ParticipantId owner{};
    Quantity cancelled_quantity{};
    CancelReason reason{CancelReason::UserRequested};

    friend constexpr bool operator==(const CancelledEvent&, const CancelledEvent&) noexcept = default;
};

struct CommandCompleteEvent {
    EventHeader header{};

    friend constexpr bool operator==(
        const CommandCompleteEvent&,
        const CommandCompleteEvent&) noexcept = default;
};

using Event = std::variant<
    AcceptedEvent,
    RejectedEvent,
    TradeEvent,
    RestedEvent,
    ReducedEvent,
    ReplacedEvent,
    CancelledEvent,
    CommandCompleteEvent>;

[[nodiscard]] constexpr EventHeader event_header(const Event& ev) noexcept {
    return std::visit([](const auto& e) noexcept { return e.header; }, ev);
}

[[nodiscard]] constexpr bool is_command_complete(const Event& ev) noexcept {
    return std::holds_alternative<CommandCompleteEvent>(ev);
}

[[nodiscard]] constexpr std::string_view event_kind_name(const Event& ev) noexcept {
    return std::visit(
        [](const auto& e) noexcept -> std::string_view {
            using T = std::decay_t<decltype(e)>;
            if constexpr (std::is_same_v<T, AcceptedEvent>) return "ACCEPTED";
            else if constexpr (std::is_same_v<T, RejectedEvent>) return "REJECTED";
            else if constexpr (std::is_same_v<T, TradeEvent>) return "TRADE";
            else if constexpr (std::is_same_v<T, RestedEvent>) return "RESTED";
            else if constexpr (std::is_same_v<T, ReducedEvent>) return "REDUCED";
            else if constexpr (std::is_same_v<T, ReplacedEvent>) return "REPLACED";
            else if constexpr (std::is_same_v<T, CancelledEvent>) return "CANCELLED";
            else if constexpr (std::is_same_v<T, CommandCompleteEvent>) return "COMPLETE";
        },
        ev);
}

[[nodiscard]] inline std::string format_event(const Event& ev) {
    std::ostringstream oss;
    const auto hdr = event_header(ev);
    oss << "(seq=" << hdr.sequence.value << ", idx=" << hdr.event_index.value << ") "
        << event_kind_name(ev);

    std::visit(
        [&](const auto& e) {
            using T = std::decay_t<decltype(e)>;
            if constexpr (std::is_same_v<T, AcceptedEvent>) {
                oss << " inst=" << e.instrument.value
                    << " order_id=" << e.order_id.value
                    << " client_id=" << e.client_id.value
                    << " owner=" << e.owner.value
                    << " side=" << to_string(e.side)
                    << " type=" << to_string(e.type)
                    << " tif=" << to_string(e.tif)
                    << " price=" << e.price.value
                    << " qty=" << e.quantity.value;
            } else if constexpr (std::is_same_v<T, RejectedEvent>) {
                oss << " inst=" << e.instrument.value
                    << " owner=" << e.owner.value
                    << " client_id=" << e.client_id.value
                    << " order_id=" << e.order_id.value
                    << " reason=" << to_string(e.reason);
            } else if constexpr (std::is_same_v<T, TradeEvent>) {
                oss << " inst=" << e.instrument.value
                    << " maker_id=" << e.maker_id.value
                    << " taker_id=" << e.taker_id.value
                    << " maker_owner=" << e.maker_owner.value
                    << " taker_owner=" << e.taker_owner.value
                    << " price=" << e.price.value
                    << " qty=" << e.quantity.value
                    << " taker_side=" << to_string(e.taker_side);
            } else if constexpr (std::is_same_v<T, RestedEvent>) {
                oss << " inst=" << e.instrument.value
                    << " order_id=" << e.order_id.value
                    << " client_id=" << e.client_id.value
                    << " owner=" << e.owner.value
                    << " side=" << to_string(e.side)
                    << " price=" << e.price.value
                    << " qty=" << e.quantity.value;
            } else if constexpr (std::is_same_v<T, ReducedEvent>) {
                oss << " inst=" << e.instrument.value
                    << " order_id=" << e.order_id.value
                    << " client_id=" << e.client_id.value
                    << " owner=" << e.owner.value
                    << " price=" << e.price.value
                    << " old_open_qty=" << e.old_open_quantity.value
                    << " new_open_qty=" << e.new_open_quantity.value;
            } else if constexpr (std::is_same_v<T, ReplacedEvent>) {
                oss << " inst=" << e.instrument.value
                    << " old_order_id=" << e.old_order_id.value
                    << " new_order_id=" << e.new_order_id.value
                    << " client_id=" << e.client_id.value
                    << " owner=" << e.owner.value
                    << " side=" << to_string(e.side)
                    << " old_price=" << e.old_price.value
                    << " new_price=" << e.new_price.value
                    << " old_open_qty=" << e.old_open_quantity.value
                    << " new_open_qty=" << e.new_open_quantity.value;
            } else if constexpr (std::is_same_v<T, CancelledEvent>) {
                oss << " inst=" << e.instrument.value
                    << " order_id=" << e.order_id.value
                    << " client_id=" << e.client_id.value
                    << " owner=" << e.owner.value
                    << " qty=" << e.cancelled_quantity.value
                    << " reason=" << to_string(e.reason);
            }
        },
        ev);

    return oss.str();
}

}  // namespace astrax
