#include "astrax/config.hpp"

#include <limits>
#include <string_view>
#include <unordered_set>

namespace astrax {

namespace {

[[nodiscard]] bool is_valid_symbol(std::string_view symbol) noexcept {
    if (symbol.empty() || symbol.size() > kMaxSymbolLength) {
        return false;
    }
    for (char raw_ch : symbol) {
        const auto ch = static_cast<unsigned char>(raw_ch);
        // Printable non-whitespace ASCII: 0x21 ('!') .. 0x7E ('~')
        if (ch < 0x21U || ch > 0x7EU) {
            return false;
        }
    }
    return true;
}

}  // namespace

ConfigValidationResult validate_instrument_config(
    const InstrumentConfig& cfg,
    std::size_t instrument_index) noexcept {
    if (!is_valid_id(cfg.id)) {
        return {ConfigError::InvalidInstrumentId, instrument_index,
                "instrument id must be >= 1"};
    }
    if (!is_valid_symbol(cfg.symbol)) {
        return {ConfigError::InvalidSymbol, instrument_index,
                "symbol must be 1..32 printable non-whitespace ASCII characters"};
    }
    if (cfg.min_price.value <= 0 || cfg.max_price.value <= 0 ||
        cfg.max_price.value < cfg.min_price.value) {
        return {ConfigError::InvalidPriceBounds, instrument_index,
                "price bounds must satisfy 0 < min_price <= max_price"};
    }

    // Overflow-safe span calculation: both bounds are proven strictly positive
    // and ordered, so conversion to uint64_t and subtraction cannot overflow.
    // Checking span >= kMaxBitmapPriceLevels avoids computing (span + 1) first.
    const std::uint64_t min_u = static_cast<std::uint64_t>(cfg.min_price.value);
    const std::uint64_t max_u = static_cast<std::uint64_t>(cfg.max_price.value);
    const std::uint64_t span = max_u - min_u;
    if (span >= kMaxBitmapPriceLevels) {
        return {ConfigError::PriceRangeExceedsBitmapCapacity, instrument_index,
                "price level count exceeds 3-level bitmap capacity (262,144)"};
    }

    if (cfg.min_quantity.value == 0 || cfg.max_quantity.value < cfg.min_quantity.value) {
        return {ConfigError::InvalidQuantityBounds, instrument_index,
                "quantity bounds must satisfy 1 <= min_quantity <= max_quantity"};
    }
    if (cfg.max_live_orders == 0) {
        return {ConfigError::InvalidCapacity, instrument_index,
                "max_live_orders must be >= 1"};
    }

    // Overflow-safe check of max_quantity * max_live_orders <= UINT64_MAX.
    const std::uint64_t max_allowed_qty =
        std::numeric_limits<std::uint64_t>::max() /
        static_cast<std::uint64_t>(cfg.max_live_orders);
    if (cfg.max_quantity.value > max_allowed_qty) {
        return {ConfigError::AggregateQuantityOverflowRisk, instrument_index,
                "max_quantity * max_live_orders exceeds UINT64_MAX"};
    }

    return {ConfigError::None, instrument_index, ""};
}

ConfigValidationResult validate_engine_config(const EngineConfig& cfg) {
    if (cfg.instruments.empty()) {
        return {ConfigError::EmptyInstrumentList, 0,
                "engine configuration must declare at least one instrument"};
    }

    std::unordered_set<std::uint32_t> seen_ids;
    seen_ids.reserve(cfg.instruments.size());

    std::unordered_set<std::string_view> seen_symbols;
    seen_symbols.reserve(cfg.instruments.size());

    for (std::size_t i = 0; i < cfg.instruments.size(); ++i) {
        const auto& inst = cfg.instruments[i];
        const auto single = validate_instrument_config(inst, i);
        if (!single.ok()) {
            return single;
        }
        if (!seen_ids.insert(inst.id.value).second) {
            return {ConfigError::DuplicateInstrumentId, i,
                    "duplicate instrument id in engine configuration"};
        }
        if (!seen_symbols.insert(inst.symbol).second) {
            return {ConfigError::DuplicateInstrumentSymbol, i,
                    "duplicate instrument symbol in engine configuration"};
        }
    }

    return {ConfigError::None, 0, ""};
}

}  // namespace astrax
