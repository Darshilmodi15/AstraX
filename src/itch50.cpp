#include "astrax/itch50.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace astrax::itch {

namespace {

[[nodiscard]] std::uint16_t read_be16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(p[0]) << 8U) |
        static_cast<std::uint16_t>(p[1]));
}

[[nodiscard]] std::uint32_t read_be32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24U) |
           (static_cast<std::uint32_t>(p[1]) << 16U) |
           (static_cast<std::uint32_t>(p[2]) << 8U) |
           static_cast<std::uint32_t>(p[3]);
}

[[nodiscard]] std::uint64_t read_be48(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint64_t>(p[0]) << 40U) |
           (static_cast<std::uint64_t>(p[1]) << 32U) |
           (static_cast<std::uint64_t>(p[2]) << 24U) |
           (static_cast<std::uint64_t>(p[3]) << 16U) |
           (static_cast<std::uint64_t>(p[4]) << 8U) |
           static_cast<std::uint64_t>(p[5]);
}

[[nodiscard]] std::uint64_t read_be64(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint64_t>(p[0]) << 56U) |
           (static_cast<std::uint64_t>(p[1]) << 48U) |
           (static_cast<std::uint64_t>(p[2]) << 40U) |
           (static_cast<std::uint64_t>(p[3]) << 32U) |
           (static_cast<std::uint64_t>(p[4]) << 24U) |
           (static_cast<std::uint64_t>(p[5]) << 16U) |
           (static_cast<std::uint64_t>(p[6]) << 8U) |
           static_cast<std::uint64_t>(p[7]);
}

void write_be16(std::uint8_t* p, std::uint16_t v) noexcept {
    p[0] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
    p[1] = static_cast<std::uint8_t>(v & 0xFFU);
}

void write_be32(std::uint8_t* p, std::uint32_t v) noexcept {
    p[0] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
    p[1] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
    p[2] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
    p[3] = static_cast<std::uint8_t>(v & 0xFFU);
}

void write_be48(std::uint8_t* p, std::uint64_t v) noexcept {
    p[0] = static_cast<std::uint8_t>((v >> 40U) & 0xFFU);
    p[1] = static_cast<std::uint8_t>((v >> 32U) & 0xFFU);
    p[2] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
    p[3] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
    p[4] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
    p[5] = static_cast<std::uint8_t>(v & 0xFFU);
}

void write_be64(std::uint8_t* p, std::uint64_t v) noexcept {
    p[0] = static_cast<std::uint8_t>((v >> 56U) & 0xFFU);
    p[1] = static_cast<std::uint8_t>((v >> 48U) & 0xFFU);
    p[2] = static_cast<std::uint8_t>((v >> 40U) & 0xFFU);
    p[3] = static_cast<std::uint8_t>((v >> 32U) & 0xFFU);
    p[4] = static_cast<std::uint8_t>((v >> 24U) & 0xFFU);
    p[5] = static_cast<std::uint8_t>((v >> 16U) & 0xFFU);
    p[6] = static_cast<std::uint8_t>((v >> 8U) & 0xFFU);
    p[7] = static_cast<std::uint8_t>(v & 0xFFU);
}

}  // namespace

std::string trim_stock_symbol(const std::array<char, 8>& raw) {
    std::size_t end = raw.size();
    while (end > 0 && (raw[end - 1] == ' ' || raw[end - 1] == '\0')) {
        --end;
    }
    return std::string(raw.data(), end);
}

std::array<char, 8> pad_stock_symbol(std::string_view sym) noexcept {
    std::array<char, 8> out;
    out.fill(' ');
    const std::size_t n = std::min<std::size_t>(sym.size(), out.size());
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = sym[i];
    }
    return out;
}

std::uint64_t encode_mpid_participant(const std::array<char, 4>& mpid) noexcept {
    bool all_blank = true;
    std::uint32_t packed = 0;
    for (char raw_ch : mpid) {
        const auto ch = static_cast<std::uint8_t>(raw_ch);
        if (ch != 0U && ch != static_cast<std::uint8_t>(' ')) {
            all_blank = false;
        }
        packed = (packed << 8U) | ch;
    }
    if (all_blank) {
        return 0ULL;
    }
    // High bit distinguishes MPID-derived ParticipantIds from synthetic per-order IDs.
    return (1ULL << 63U) | static_cast<std::uint64_t>(packed);
}

DecodeResult decode_message(std::span<const std::uint8_t> payload) noexcept {
    if (payload.empty()) {
        return {DecodeStatus::InvalidLength, OtherMsg{}};
    }

    const std::uint8_t* p = payload.data();
    const std::size_t len = payload.size();
    const char type = static_cast<char>(p[0]);

    switch (type) {
        case 'S': {
            if (len != 12U) {
                return {DecodeStatus::InvalidLength, OtherMsg{}};
            }
            SystemEventMsg m{};
            m.stock_locate = read_be16(p + 1);
            m.tracking_number = read_be16(p + 3);
            m.timestamp_ns = read_be48(p + 5);
            m.event_code = static_cast<char>(p[11]);
            return {DecodeStatus::Ok, m};
        }
        case 'R': {
            if (len != 39U) {
                return {DecodeStatus::InvalidLength, OtherMsg{}};
            }
            StockDirectoryMsg m{};
            m.stock_locate = read_be16(p + 1);
            m.tracking_number = read_be16(p + 3);
            m.timestamp_ns = read_be48(p + 5);
            std::memcpy(m.stock.data(), p + 11, 8U);
            m.round_lot_size = read_be32(p + 21);
            return {DecodeStatus::Ok, m};
        }
        case 'A':
        case 'F': {
            const std::size_t expected_len = (type == 'A') ? 36U : 40U;
            if (len != expected_len) {
                return {DecodeStatus::InvalidLength, OtherMsg{}};
            }
            const char side_ch = static_cast<char>(p[19]);
            if (side_ch != 'B' && side_ch != 'S') {
                return {DecodeStatus::InvalidBuySellIndicator, OtherMsg{}};
            }
            AddOrderMsg m{};
            m.stock_locate = read_be16(p + 1);
            m.tracking_number = read_be16(p + 3);
            m.timestamp_ns = read_be48(p + 5);
            m.order_ref = read_be64(p + 11);
            m.side = (side_ch == 'B') ? Side::Buy : Side::Sell;
            m.shares = read_be32(p + 20);
            std::memcpy(m.stock.data(), p + 24, 8U);
            m.price_4 = read_be32(p + 32);
            if (type == 'F') {
                std::memcpy(m.mpid.data(), p + 36, 4U);
                m.has_mpid = true;
            }
            return {DecodeStatus::Ok, m};
        }
        case 'E':
        case 'C': {
            const std::size_t expected_len = (type == 'E') ? 31U : 36U;
            if (len != expected_len) {
                return {DecodeStatus::InvalidLength, OtherMsg{}};
            }
            OrderExecutedMsg m{};
            m.stock_locate = read_be16(p + 1);
            m.tracking_number = read_be16(p + 3);
            m.timestamp_ns = read_be48(p + 5);
            m.order_ref = read_be64(p + 11);
            m.executed_shares = read_be32(p + 19);
            m.match_number = read_be64(p + 23);
            if (type == 'C') {
                m.has_explicit_price = true;
                m.printable = static_cast<char>(p[31]);
                m.execution_price_4 = read_be32(p + 32);
            }
            return {DecodeStatus::Ok, m};
        }
        case 'X': {
            if (len != 23U) {
                return {DecodeStatus::InvalidLength, OtherMsg{}};
            }
            OrderCancelMsg m{};
            m.stock_locate = read_be16(p + 1);
            m.tracking_number = read_be16(p + 3);
            m.timestamp_ns = read_be48(p + 5);
            m.order_ref = read_be64(p + 11);
            m.cancelled_shares = read_be32(p + 19);
            return {DecodeStatus::Ok, m};
        }
        case 'D': {
            if (len != 19U) {
                return {DecodeStatus::InvalidLength, OtherMsg{}};
            }
            OrderDeleteMsg m{};
            m.stock_locate = read_be16(p + 1);
            m.tracking_number = read_be16(p + 3);
            m.timestamp_ns = read_be48(p + 5);
            m.order_ref = read_be64(p + 11);
            return {DecodeStatus::Ok, m};
        }
        case 'U': {
            if (len != 35U) {
                return {DecodeStatus::InvalidLength, OtherMsg{}};
            }
            OrderReplaceMsg m{};
            m.stock_locate = read_be16(p + 1);
            m.tracking_number = read_be16(p + 3);
            m.timestamp_ns = read_be48(p + 5);
            m.original_order_ref = read_be64(p + 11);
            m.new_order_ref = read_be64(p + 19);
            m.shares = read_be32(p + 27);
            m.price_4 = read_be32(p + 31);
            return {DecodeStatus::Ok, m};
        }
        default: {
            OtherMsg m{};
            m.msg_type = type;
            m.stock_locate = (len >= 3U) ? read_be16(p + 1) : 0U;
            m.length = static_cast<std::uint16_t>(len);
            return {DecodeStatus::Ok, m};
        }
    }
}

void append_frame(std::vector<std::uint8_t>& out, std::span<const std::uint8_t> payload) {
    const std::size_t base = out.size();
    out.resize(base + 2U + payload.size());
    write_be16(out.data() + base, static_cast<std::uint16_t>(payload.size()));
    std::memcpy(out.data() + base + 2U, payload.data(), payload.size());
}

void encode_system_event(std::vector<std::uint8_t>& out, const SystemEventMsg& msg) {
    std::array<std::uint8_t, 12> buf{};
    buf[0] = static_cast<std::uint8_t>('S');
    write_be16(buf.data() + 1, msg.stock_locate);
    write_be16(buf.data() + 3, msg.tracking_number);
    write_be48(buf.data() + 5, msg.timestamp_ns);
    buf[11] = static_cast<std::uint8_t>(msg.event_code);
    append_frame(out, buf);
}

void encode_stock_directory(std::vector<std::uint8_t>& out, const StockDirectoryMsg& msg) {
    std::array<std::uint8_t, 39> buf{};
    buf[0] = static_cast<std::uint8_t>('R');
    write_be16(buf.data() + 1, msg.stock_locate);
    write_be16(buf.data() + 3, msg.tracking_number);
    write_be48(buf.data() + 5, msg.timestamp_ns);
    std::memcpy(buf.data() + 11, msg.stock.data(), 8U);
    buf[19] = static_cast<std::uint8_t>('Q');
    buf[20] = static_cast<std::uint8_t>('N');
    write_be32(buf.data() + 21, msg.round_lot_size);
    buf[25] = static_cast<std::uint8_t>('N');
    append_frame(out, buf);
}

void encode_add_order(std::vector<std::uint8_t>& out, const AddOrderMsg& msg) {
    std::array<std::uint8_t, 40> buf{};
    buf[0] = static_cast<std::uint8_t>(msg.has_mpid ? 'F' : 'A');
    write_be16(buf.data() + 1, msg.stock_locate);
    write_be16(buf.data() + 3, msg.tracking_number);
    write_be48(buf.data() + 5, msg.timestamp_ns);
    write_be64(buf.data() + 11, msg.order_ref);
    buf[19] = static_cast<std::uint8_t>(msg.side == Side::Buy ? 'B' : 'S');
    write_be32(buf.data() + 20, msg.shares);
    std::memcpy(buf.data() + 24, msg.stock.data(), 8U);
    write_be32(buf.data() + 32, msg.price_4);
    if (msg.has_mpid) {
        std::memcpy(buf.data() + 36, msg.mpid.data(), 4U);
        append_frame(out, std::span<const std::uint8_t>(buf.data(), 40U));
    } else {
        append_frame(out, std::span<const std::uint8_t>(buf.data(), 36U));
    }
}

void encode_order_executed(std::vector<std::uint8_t>& out, const OrderExecutedMsg& msg) {
    std::array<std::uint8_t, 36> buf{};
    buf[0] = static_cast<std::uint8_t>(msg.has_explicit_price ? 'C' : 'E');
    write_be16(buf.data() + 1, msg.stock_locate);
    write_be16(buf.data() + 3, msg.tracking_number);
    write_be48(buf.data() + 5, msg.timestamp_ns);
    write_be64(buf.data() + 11, msg.order_ref);
    write_be32(buf.data() + 19, msg.executed_shares);
    write_be64(buf.data() + 23, msg.match_number);
    if (msg.has_explicit_price) {
        buf[31] = static_cast<std::uint8_t>(msg.printable);
        write_be32(buf.data() + 32, msg.execution_price_4);
        append_frame(out, std::span<const std::uint8_t>(buf.data(), 36U));
    } else {
        append_frame(out, std::span<const std::uint8_t>(buf.data(), 31U));
    }
}

void encode_order_cancel(std::vector<std::uint8_t>& out, const OrderCancelMsg& msg) {
    std::array<std::uint8_t, 23> buf{};
    buf[0] = static_cast<std::uint8_t>('X');
    write_be16(buf.data() + 1, msg.stock_locate);
    write_be16(buf.data() + 3, msg.tracking_number);
    write_be48(buf.data() + 5, msg.timestamp_ns);
    write_be64(buf.data() + 11, msg.order_ref);
    write_be32(buf.data() + 19, msg.cancelled_shares);
    append_frame(out, buf);
}

void encode_order_delete(std::vector<std::uint8_t>& out, const OrderDeleteMsg& msg) {
    std::array<std::uint8_t, 19> buf{};
    buf[0] = static_cast<std::uint8_t>('D');
    write_be16(buf.data() + 1, msg.stock_locate);
    write_be16(buf.data() + 3, msg.tracking_number);
    write_be48(buf.data() + 5, msg.timestamp_ns);
    write_be64(buf.data() + 11, msg.order_ref);
    append_frame(out, buf);
}

void encode_order_replace(std::vector<std::uint8_t>& out, const OrderReplaceMsg& msg) {
    std::array<std::uint8_t, 35> buf{};
    buf[0] = static_cast<std::uint8_t>('U');
    write_be16(buf.data() + 1, msg.stock_locate);
    write_be16(buf.data() + 3, msg.tracking_number);
    write_be48(buf.data() + 5, msg.timestamp_ns);
    write_be64(buf.data() + 11, msg.original_order_ref);
    write_be64(buf.data() + 19, msg.new_order_ref);
    write_be32(buf.data() + 27, msg.shares);
    write_be32(buf.data() + 31, msg.price_4);
    append_frame(out, buf);
}

}  // namespace astrax::itch
