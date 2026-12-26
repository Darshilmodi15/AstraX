#pragma once

#include "astrax/types.hpp"

#include <variant>

namespace astrax {

struct NewOrderCommand {
    SequenceId sequence{};
    InstrumentId instrument{};
    ParticipantId owner{};
    ClientOrderId client_id{};
    Side side{Side::Buy};
    OrderType type{OrderType::Limit};
    TimeInForce tif{TimeInForce::GTC};
    Price price{};
    Quantity quantity{};

    friend constexpr bool operator==(const NewOrderCommand&, const NewOrderCommand&) noexcept = default;
};

struct CancelCommand {
    SequenceId sequence{};
    InstrumentId instrument{};
    ParticipantId owner{};
    OrderId order_id{};

    friend constexpr bool operator==(const CancelCommand&, const CancelCommand&) noexcept = default;
};

struct ModifyCommand {
    SequenceId sequence{};
    InstrumentId instrument{};
    ParticipantId owner{};
    OrderId order_id{};
    Price new_price{};
    Quantity new_open_quantity{};

    friend constexpr bool operator==(const ModifyCommand&, const ModifyCommand&) noexcept = default;
};

using Command = std::variant<NewOrderCommand, CancelCommand, ModifyCommand>;

[[nodiscard]] constexpr SequenceId command_sequence(const Command& cmd) noexcept {
    return std::visit([](const auto& c) noexcept { return c.sequence; }, cmd);
}

[[nodiscard]] constexpr InstrumentId command_instrument(const Command& cmd) noexcept {
    return std::visit([](const auto& c) noexcept { return c.instrument; }, cmd);
}

// Replay-only external execution command (e.g., ITCH Order Executed).
// Deliberately excluded from the normal client Command variant.
struct ExternalExecutionCommand {
    SequenceId sequence{};
    InstrumentId instrument{};
    OrderId order_id{};
    Quantity executed_quantity{};
    Price execution_price{};

    friend constexpr bool operator==(
        const ExternalExecutionCommand&,
        const ExternalExecutionCommand&) noexcept = default;
};

}  // namespace astrax
