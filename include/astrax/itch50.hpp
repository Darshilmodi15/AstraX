#pragma once

#include "astrax/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace astrax::itch {

// All ITCH 5.0 prices use 4 implied decimal places ($0.0001 ticks).
inline constexpr std::uint32_t kItchPriceScale = 10000U;

struct SystemEventMsg {
    std::uint16_t stock_locate{0};
    std::uint16_t tracking_number{0};
    std::uint64_t timestamp_ns{0};
    char event_code{'\0'};
};

struct StockDirectoryMsg {
    std::uint16_t stock_locate{0};
    std::uint16_t tracking_number{0};
    std::uint64_t timestamp_ns{0};
    std::array<char, 8> stock{};
    std::uint32_t round_lot_size{100};
};

struct AddOrderMsg {
    std::uint16_t stock_locate{0};
    std::uint16_t tracking_number{0};
    std::uint64_t timestamp_ns{0};
    std::uint64_t order_ref{0};
    Side side{Side::Buy};
    std::uint32_t shares{0};
    std::array<char, 8> stock{};
    std::uint32_t price_4{0};
    std::array<char, 4> mpid{};  // All NUL/space when unattributed ('A')
    bool has_mpid{false};
};

struct OrderExecutedMsg {
    std::uint16_t stock_locate{0};
    std::uint16_t tracking_number{0};
    std::uint64_t timestamp_ns{0};
    std::uint64_t order_ref{0};
    std::uint32_t executed_shares{0};
    std::uint64_t match_number{0};
    bool has_explicit_price{false};
    char printable{'Y'};
    std::uint32_t execution_price_4{0};
};

struct OrderCancelMsg {
    std::uint16_t stock_locate{0};
    std::uint16_t tracking_number{0};
    std::uint64_t timestamp_ns{0};
    std::uint64_t order_ref{0};
    std::uint32_t cancelled_shares{0};
};

struct OrderDeleteMsg {
    std::uint16_t stock_locate{0};
    std::uint16_t tracking_number{0};
    std::uint64_t timestamp_ns{0};
    std::uint64_t order_ref{0};
};

struct OrderReplaceMsg {
    std::uint16_t stock_locate{0};
    std::uint16_t tracking_number{0};
    std::uint64_t timestamp_ns{0};
    std::uint64_t original_order_ref{0};
    std::uint64_t new_order_ref{0};
    std::uint32_t shares{0};
    std::uint32_t price_4{0};
};

struct OtherMsg {
    char msg_type{'\0'};
    std::uint16_t stock_locate{0};
    std::uint16_t length{0};
};

using ItchMessage = std::variant<
    SystemEventMsg,
    StockDirectoryMsg,
    AddOrderMsg,
    OrderExecutedMsg,
    OrderCancelMsg,
    OrderDeleteMsg,
    OrderReplaceMsg,
    OtherMsg>;

enum class DecodeStatus : std::uint8_t {
    Ok = 0,
    InvalidLength = 1,
    InvalidBuySellIndicator = 2,
};

struct DecodeResult {
    DecodeStatus status{DecodeStatus::Ok};
    ItchMessage message{OtherMsg{}};

    [[nodiscard]] bool ok() const noexcept { return status == DecodeStatus::Ok; }
};

// Trims trailing spaces/NULs from fixed-width ITCH ASCII stock symbol.
[[nodiscard]] std::string trim_stock_symbol(const std::array<char, 8>& raw);
[[nodiscard]] std::array<char, 8> pad_stock_symbol(std::string_view sym) noexcept;

// Encodes a 4-byte ASCII MPID into a non-zero ParticipantId (high bit set to avoid
// colliding with synthetic unique IDs when mixed). Returns 0 if blank.
[[nodiscard]] std::uint64_t encode_mpid_participant(const std::array<char, 4>& mpid) noexcept;

// Decodes a single unframed ITCH 5.0 message payload (starting at message type byte).
[[nodiscard]] DecodeResult decode_message(std::span<const std::uint8_t> payload) noexcept;

// Big-endian length-prefixed ITCH 5.0 frame encoders (for synthetic feed generation & tests).
void append_frame(std::vector<std::uint8_t>& out, std::span<const std::uint8_t> payload);
void encode_system_event(std::vector<std::uint8_t>& out, const SystemEventMsg& msg);
void encode_stock_directory(std::vector<std::uint8_t>& out, const StockDirectoryMsg& msg);
void encode_add_order(std::vector<std::uint8_t>& out, const AddOrderMsg& msg);
void encode_order_executed(std::vector<std::uint8_t>& out, const OrderExecutedMsg& msg);
void encode_order_cancel(std::vector<std::uint8_t>& out, const OrderCancelMsg& msg);
void encode_order_delete(std::vector<std::uint8_t>& out, const OrderDeleteMsg& msg);
void encode_order_replace(std::vector<std::uint8_t>& out, const OrderReplaceMsg& msg);

// Streaming framed reader over a contiguous byte buffer (2-byte BE length + payload).
// Calls callback(const ItchMessage&) for each decoded message.
// Returns number of bytes consumed from buf; sets truncated_error if trailing bytes
// cannot form a complete frame when at_eof == true, or decode_error on bad payload.
struct StreamParseOutcome {
    std::size_t bytes_consumed{0};
    std::uint64_t messages_decoded{0};
    bool format_error{false};
    std::string error_detail{};
};

template <class Callback>
[[nodiscard]] StreamParseOutcome parse_framed_buffer(
    std::span<const std::uint8_t> buf,
    bool at_eof,
    Callback&& on_message) {
    StreamParseOutcome outcome{};
    std::size_t offset = 0;

    while (offset < buf.size()) {
        if (buf.size() - offset < 2U) {
            if (at_eof) {
                outcome.format_error = true;
                outcome.error_detail = "truncated 2-byte ITCH length prefix at EOF";
            }
            break;
        }
        const std::uint16_t msg_len = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(buf[offset]) << 8U) |
            static_cast<std::uint16_t>(buf[offset + 1U]));
        if (msg_len == 0U) {
            outcome.format_error = true;
            outcome.error_detail = "zero-length ITCH frame";
            break;
        }
        if (buf.size() - offset - 2U < msg_len) {
            if (at_eof) {
                outcome.format_error = true;
                outcome.error_detail = "truncated ITCH message payload at EOF";
            }
            break;
        }

        const auto payload = buf.subspan(offset + 2U, msg_len);
        const DecodeResult decoded = decode_message(payload);
        if (!decoded.ok()) {
            outcome.format_error = true;
            outcome.error_detail =
                (decoded.status == DecodeStatus::InvalidLength)
                    ? "ITCH message length mismatch for message type"
                    : "invalid buy/sell indicator in ITCH Add Order";
            break;
        }

        offset += 2U + msg_len;
        ++outcome.messages_decoded;
        if (!on_message(decoded.message)) {
            break;
        }
    }

    outcome.bytes_consumed = offset;
    return outcome;
}

}  // namespace astrax::itch
