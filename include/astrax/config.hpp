#pragma once

#include "astrax/types.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace astrax {

inline constexpr std::uint64_t kBitmapBranchFactor = 64ULL;
inline constexpr std::uint64_t kMaxBitmapPriceLevels =
    kBitmapBranchFactor * kBitmapBranchFactor * kBitmapBranchFactor;  // 262,144
inline constexpr std::size_t kMaxSymbolLength = 32;

enum class ConfigError : std::uint8_t {
    None = 0,
    EmptyInstrumentList = 1,
    InvalidInstrumentId = 2,
    DuplicateInstrumentId = 3,
    InvalidSymbol = 4,
    DuplicateInstrumentSymbol = 5,
    InvalidPriceBounds = 6,
    PriceRangeExceedsBitmapCapacity = 7,
    InvalidQuantityBounds = 8,
    InvalidCapacity = 9,
    AggregateQuantityOverflowRisk = 10,
};

[[nodiscard]] constexpr std::string_view to_string(ConfigError err) noexcept {
    switch (err) {
        case ConfigError::None: return "None";
        case ConfigError::EmptyInstrumentList: return "EmptyInstrumentList";
        case ConfigError::InvalidInstrumentId: return "InvalidInstrumentId";
        case ConfigError::DuplicateInstrumentId: return "DuplicateInstrumentId";
        case ConfigError::InvalidSymbol: return "InvalidSymbol";
        case ConfigError::DuplicateInstrumentSymbol: return "DuplicateInstrumentSymbol";
        case ConfigError::InvalidPriceBounds: return "InvalidPriceBounds";
        case ConfigError::PriceRangeExceedsBitmapCapacity: return "PriceRangeExceedsBitmapCapacity";
        case ConfigError::InvalidQuantityBounds: return "InvalidQuantityBounds";
        case ConfigError::InvalidCapacity: return "InvalidCapacity";
        case ConfigError::AggregateQuantityOverflowRisk: return "AggregateQuantityOverflowRisk";
    }
    return "INVALID_CONFIG_ERROR";
}

struct ConfigValidationResult {
    ConfigError error{ConfigError::None};
    std::size_t instrument_index{0};
    std::string_view detail{};

    [[nodiscard]] constexpr bool ok() const noexcept { return error == ConfigError::None; }
};

// Core instrument configuration.
// Note: lot_size is deliberately excluded — physical unit -> integer lot
// conversion and lot-size checks occur strictly at the input adapter boundary.
struct InstrumentConfig {
    InstrumentId id{};
    std::string symbol{};
    Price min_price{};
    Price max_price{};
    Quantity min_quantity{};
    Quantity max_quantity{};
    std::uint32_t max_live_orders{0};

    friend bool operator==(const InstrumentConfig&, const InstrumentConfig&) = default;
};

struct EngineConfig {
    std::vector<InstrumentConfig> instruments{};

    friend bool operator==(const EngineConfig&, const EngineConfig&) = default;
};

[[nodiscard]] ConfigValidationResult validate_instrument_config(
    const InstrumentConfig& cfg,
    std::size_t instrument_index = 0) noexcept;

[[nodiscard]] ConfigValidationResult validate_engine_config(const EngineConfig& cfg);

// Precondition: validate_instrument_config(cfg).ok() == true.
// Computes level count without any signed overflow or +1 wrap-around.
[[nodiscard]] constexpr std::uint32_t price_level_count(const InstrumentConfig& cfg) noexcept {
    const std::uint64_t min_u = static_cast<std::uint64_t>(cfg.min_price.value);
    const std::uint64_t max_u = static_cast<std::uint64_t>(cfg.max_price.value);
    const std::uint64_t span = max_u - min_u;
    return static_cast<std::uint32_t>(span + 1ULL);
}

// Precondition: validate_instrument_config(cfg).ok() == true and
// cfg.min_price <= price <= cfg.max_price.
[[nodiscard]] constexpr std::uint32_t price_to_bitmap_index(
    const InstrumentConfig& cfg,
    Price price) noexcept {
    const std::uint64_t min_u = static_cast<std::uint64_t>(cfg.min_price.value);
    const std::uint64_t p_u = static_cast<std::uint64_t>(price.value);
    return static_cast<std::uint32_t>(p_u - min_u);
}

}  // namespace astrax
