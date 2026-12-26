#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string_view>
#include <type_traits>

namespace astrax {

template <class Tag, class T>
struct StrongType {
    using value_type = T;
    T value{};

    constexpr StrongType() noexcept = default;
    constexpr explicit StrongType(T v) noexcept : value(v) {}

    friend constexpr auto operator<=>(const StrongType&, const StrongType&) noexcept = default;
    friend constexpr bool operator==(const StrongType&, const StrongType&) noexcept = default;
};

struct InstrumentIdTag {};
struct ParticipantIdTag {};
struct ClientOrderIdTag {};
struct OrderIdTag {};
struct SequenceIdTag {};
struct EventIndexTag {};
struct PriceTag {};
struct QuantityTag {};

using InstrumentId = StrongType<InstrumentIdTag, std::uint32_t>;
using ParticipantId = StrongType<ParticipantIdTag, std::uint64_t>;
using ClientOrderId = StrongType<ClientOrderIdTag, std::uint64_t>;
using OrderId = StrongType<OrderIdTag, std::uint64_t>;
using SequenceId = StrongType<SequenceIdTag, std::uint64_t>;
using EventIndex = StrongType<EventIndexTag, std::uint64_t>;
using Price = StrongType<PriceTag, std::int64_t>;
using Quantity = StrongType<QuantityTag, std::uint64_t>;

static_assert(std::is_trivially_copyable_v<InstrumentId> && sizeof(InstrumentId) == sizeof(std::uint32_t));
static_assert(std::is_trivially_copyable_v<ParticipantId> && sizeof(ParticipantId) == sizeof(std::uint64_t));
static_assert(std::is_trivially_copyable_v<ClientOrderId> && sizeof(ClientOrderId) == sizeof(std::uint64_t));
static_assert(std::is_trivially_copyable_v<OrderId> && sizeof(OrderId) == sizeof(std::uint64_t));
static_assert(std::is_trivially_copyable_v<SequenceId> && sizeof(SequenceId) == sizeof(std::uint64_t));
static_assert(std::is_trivially_copyable_v<EventIndex> && sizeof(EventIndex) == sizeof(std::uint64_t));
static_assert(std::is_trivially_copyable_v<Price> && sizeof(Price) == sizeof(std::int64_t));
static_assert(std::is_trivially_copyable_v<Quantity> && sizeof(Quantity) == sizeof(std::uint64_t));

[[nodiscard]] constexpr bool is_valid_id(InstrumentId id) noexcept { return id.value != 0; }
[[nodiscard]] constexpr bool is_valid_id(ParticipantId id) noexcept { return id.value != 0; }
[[nodiscard]] constexpr bool is_valid_id(OrderId id) noexcept { return id.value != 0; }
[[nodiscard]] constexpr bool is_valid_id(SequenceId id) noexcept { return id.value != 0; }

enum class Side : std::uint8_t {
    Buy = 0,
    Sell = 1,
};

enum class OrderType : std::uint8_t {
    Limit = 0,
    Market = 1,
};

enum class TimeInForce : std::uint8_t {
    GTC = 0,
    IOC = 1,
    FOK = 2,
};

enum class RejectReason : std::uint8_t {
    InvalidSequence = 0,
    UnknownInstrument = 1,
    InvalidOwner = 2,
    InvalidSide = 3,
    InvalidOrderType = 4,
    InvalidTimeInForce = 5,
    InvalidMarketPrice = 6,
    PriceOutOfRange = 7,
    QuantityOutOfRange = 8,
    FokInsufficientLiquidity = 9,
    InstrumentCapacityFull = 10,
    OrderNotFound = 11,
    UnauthorizedOwner = 12,
    ModifyNoChange = 13,
};

enum class CancelReason : std::uint8_t {
    UserRequested = 0,
    Unfilled = 1,
    SelfTradePrevention = 2,
};

// Classification of a resting order's book position prior to an external execution
// (used by ITCH replay diagnostics to audit price-time queue priority).
enum class ExecutionPriorityStatus : std::uint8_t {
    NotFound = 0,
    AtBestPriceFifoHead = 1,
    AtBestPriceBehindHead = 2,
    WorseThanBestPrice = 3,
};

[[nodiscard]] constexpr bool is_valid_side(Side s) noexcept {
    return s == Side::Buy || s == Side::Sell;
}

[[nodiscard]] constexpr bool is_valid_order_type(OrderType t) noexcept {
    return t == OrderType::Limit || t == OrderType::Market;
}

[[nodiscard]] constexpr bool is_valid_tif(TimeInForce tif) noexcept {
    return tif == TimeInForce::GTC || tif == TimeInForce::IOC || tif == TimeInForce::FOK;
}

[[nodiscard]] constexpr std::string_view to_string(Side s) noexcept {
    switch (s) {
        case Side::Buy: return "BUY";
        case Side::Sell: return "SELL";
    }
    return "INVALID_SIDE";
}

[[nodiscard]] constexpr std::string_view to_string(OrderType t) noexcept {
    switch (t) {
        case OrderType::Limit: return "LIMIT";
        case OrderType::Market: return "MARKET";
    }
    return "INVALID_ORDER_TYPE";
}

[[nodiscard]] constexpr std::string_view to_string(TimeInForce tif) noexcept {
    switch (tif) {
        case TimeInForce::GTC: return "GTC";
        case TimeInForce::IOC: return "IOC";
        case TimeInForce::FOK: return "FOK";
    }
    return "INVALID_TIF";
}

[[nodiscard]] constexpr std::string_view to_string(RejectReason r) noexcept {
    switch (r) {
        case RejectReason::InvalidSequence: return "InvalidSequence";
        case RejectReason::UnknownInstrument: return "UnknownInstrument";
        case RejectReason::InvalidOwner: return "InvalidOwner";
        case RejectReason::InvalidSide: return "InvalidSide";
        case RejectReason::InvalidOrderType: return "InvalidOrderType";
        case RejectReason::InvalidTimeInForce: return "InvalidTimeInForce";
        case RejectReason::InvalidMarketPrice: return "InvalidMarketPrice";
        case RejectReason::PriceOutOfRange: return "PriceOutOfRange";
        case RejectReason::QuantityOutOfRange: return "QuantityOutOfRange";
        case RejectReason::FokInsufficientLiquidity: return "FokInsufficientLiquidity";
        case RejectReason::InstrumentCapacityFull: return "InstrumentCapacityFull";
        case RejectReason::OrderNotFound: return "OrderNotFound";
        case RejectReason::UnauthorizedOwner: return "UnauthorizedOwner";
        case RejectReason::ModifyNoChange: return "ModifyNoChange";
    }
    return "INVALID_REJECT_REASON";
}

[[nodiscard]] constexpr std::string_view to_string(CancelReason r) noexcept {
    switch (r) {
        case CancelReason::UserRequested: return "UserRequested";
        case CancelReason::Unfilled: return "Unfilled";
        case CancelReason::SelfTradePrevention: return "SelfTradePrevention";
    }
    return "INVALID_CANCEL_REASON";
}

}  // namespace astrax

template <class Tag, class T>
struct std::hash<astrax::StrongType<Tag, T>> {
    [[nodiscard]] std::size_t operator()(const astrax::StrongType<Tag, T>& v) const noexcept {
        return std::hash<T>{}(v.value);
    }
};
