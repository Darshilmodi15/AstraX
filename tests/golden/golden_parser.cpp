#include "golden/golden_parser.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace astrax::golden {

namespace {

[[nodiscard]] std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

[[nodiscard]] std::vector<std::string_view> split_ws(std::string_view line) {
    std::vector<std::string_view> tokens;
    std::size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r')) {
            ++i;
        }
        if (i >= line.size()) {
            break;
        }
        const std::size_t start = i;
        while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != '\r') {
            ++i;
        }
        tokens.push_back(line.substr(start, i - start));
    }
    return tokens;
}

struct FieldMap {
    std::unordered_map<std::string_view, std::string_view> fields;
    std::unordered_set<std::string_view> consumed;

    bool parse(
        const std::vector<std::string_view>& tokens,
        std::size_t start_index,
        std::string& err) {
        fields.clear();
        consumed.clear();
        for (std::size_t i = start_index; i < tokens.size(); ++i) {
            const auto tok = tokens[i];
            const auto eq = tok.find('=');
            if (eq == std::string_view::npos || eq == 0 || eq + 1 >= tok.size()) {
                err = "expected key=value token, got '" + std::string(tok) + "'";
                return false;
            }
            const auto k = tok.substr(0, eq);
            const auto v = tok.substr(eq + 1);
            if (!fields.emplace(k, v).second) {
                err = "duplicate key '" + std::string(k) + "'";
                return false;
            }
        }
        return true;
    }

    bool require_str(std::string_view key, std::string_view& out, std::string& err) {
        const auto it = fields.find(key);
        if (it == fields.end()) {
            err = "missing required key '" + std::string(key) + "'";
            return false;
        }
        consumed.insert(key);
        out = it->second;
        return true;
    }

    template <class IntT>
    bool require_int(std::string_view key, IntT& out, std::string& err) {
        std::string_view raw;
        if (!require_str(key, raw, err)) {
            return false;
        }
        IntT parsed{};
        const char* begin = raw.data();
        const char* end = raw.data() + raw.size();
        const auto res = std::from_chars(begin, end, parsed);
        if (res.ec != std::errc{} || res.ptr != end) {
            err = "invalid integer for key '" + std::string(key) + "': '" + std::string(raw) + "'";
            return false;
        }
        out = parsed;
        return true;
    }

    bool check_all_consumed(std::string& err) const {
        for (const auto& [k, _] : fields) {
            if (!consumed.contains(k)) {
                err = "unknown key '" + std::string(k) + "'";
                return false;
            }
        }
        return true;
    }
};

bool parse_side(std::string_view s, Side& out) noexcept {
    if (s == "BUY") {
        out = Side::Buy;
        return true;
    }
    if (s == "SELL") {
        out = Side::Sell;
        return true;
    }
    return false;
}

bool parse_order_type(std::string_view s, OrderType& out) noexcept {
    if (s == "LIMIT") {
        out = OrderType::Limit;
        return true;
    }
    if (s == "MARKET") {
        out = OrderType::Market;
        return true;
    }
    return false;
}

bool parse_tif(std::string_view s, TimeInForce& out) noexcept {
    if (s == "GTC") {
        out = TimeInForce::GTC;
        return true;
    }
    if (s == "IOC") {
        out = TimeInForce::IOC;
        return true;
    }
    if (s == "FOK") {
        out = TimeInForce::FOK;
        return true;
    }
    return false;
}

bool parse_reject_reason(std::string_view s, RejectReason& out) noexcept {
    if (s == "InvalidSequence") { out = RejectReason::InvalidSequence; return true; }
    if (s == "UnknownInstrument") { out = RejectReason::UnknownInstrument; return true; }
    if (s == "InvalidOwner") { out = RejectReason::InvalidOwner; return true; }
    if (s == "InvalidSide") { out = RejectReason::InvalidSide; return true; }
    if (s == "InvalidOrderType") { out = RejectReason::InvalidOrderType; return true; }
    if (s == "InvalidTimeInForce") { out = RejectReason::InvalidTimeInForce; return true; }
    if (s == "InvalidMarketPrice") { out = RejectReason::InvalidMarketPrice; return true; }
    if (s == "PriceOutOfRange") { out = RejectReason::PriceOutOfRange; return true; }
    if (s == "QuantityOutOfRange") { out = RejectReason::QuantityOutOfRange; return true; }
    if (s == "FokInsufficientLiquidity") { out = RejectReason::FokInsufficientLiquidity; return true; }
    if (s == "InstrumentCapacityFull") { out = RejectReason::InstrumentCapacityFull; return true; }
    if (s == "OrderNotFound") { out = RejectReason::OrderNotFound; return true; }
    if (s == "UnauthorizedOwner") { out = RejectReason::UnauthorizedOwner; return true; }
    if (s == "ModifyNoChange") { out = RejectReason::ModifyNoChange; return true; }
    return false;
}

bool parse_cancel_reason(std::string_view s, CancelReason& out) noexcept {
    if (s == "UserRequested") { out = CancelReason::UserRequested; return true; }
    if (s == "Unfilled") { out = CancelReason::Unfilled; return true; }
    if (s == "SelfTradePrevention") { out = CancelReason::SelfTradePrevention; return true; }
    return false;
}

GoldenParseResult fail(
    std::string_view source_name,
    std::size_t line_no,
    std::string_view msg) {
    GoldenParseResult r;
    r.ok = false;
    r.error_line = line_no;
    std::ostringstream oss;
    oss << source_name << ":" << line_no << ": " << msg;
    r.error_message = oss.str();
    return r;
}

}  // namespace

GoldenParseResult parse_golden_string(
    std::string_view content,
    std::string_view source_name) {
    GoldenFixture fixture;
    fixture.source_path = std::string(source_name);

    bool has_test_name = false;
    bool has_desc = false;
    bool in_snapshot = false;
    InstrumentSnapshot current_snapshot{};

    std::size_t line_no = 0;
    std::size_t pos = 0;

    while (pos <= content.size()) {
        ++line_no;
        const std::size_t nl = content.find('\n', pos);
        const std::string_view raw_line =
            (nl == std::string_view::npos) ? content.substr(pos) : content.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? (content.size() + 1) : (nl + 1);

        const std::string_view line = trim(raw_line);
        if (line.empty() || line.front() == '#') {
            continue;
        }

        const auto tokens = split_ws(line);
        if (tokens.empty()) {
            continue;
        }

        const std::string_view kw = tokens[0];
        std::string err;

        if (in_snapshot) {
            if (kw == "END_SNAPSHOT") {
                if (tokens.size() != 1) {
                    return fail(source_name, line_no, "END_SNAPSHOT takes no arguments");
                }
                fixture.expected_snapshot.instruments.push_back(std::move(current_snapshot));
                current_snapshot = InstrumentSnapshot{};
                in_snapshot = false;
                continue;
            }
            if (kw == "BID" || kw == "ASK") {
                FieldMap fm;
                if (!fm.parse(tokens, 1, err)) {
                    return fail(source_name, line_no, err);
                }
                SnapshotOrder ord{};
                if (!fm.require_int("price", ord.price.value, err) ||
                    !fm.require_int("order_id", ord.order_id.value, err) ||
                    !fm.require_int("client_id", ord.client_id.value, err) ||
                    !fm.require_int("owner", ord.owner.value, err) ||
                    !fm.require_int("orig_qty", ord.orig_qty.value, err) ||
                    !fm.require_int("open_qty", ord.open_qty.value, err) ||
                    !fm.check_all_consumed(err)) {
                    return fail(source_name, line_no, err);
                }
                if (kw == "BID") {
                    current_snapshot.bids.push_back(ord);
                } else {
                    current_snapshot.asks.push_back(ord);
                }
                continue;
            }
            return fail(source_name, line_no,
                        "inside SNAPSHOT block, expected BID, ASK, or END_SNAPSHOT");
        }

        if (kw == "TEST") {
            if (has_test_name) {
                return fail(source_name, line_no, "duplicate TEST directive");
            }
            if (tokens.size() != 2) {
                return fail(source_name, line_no, "TEST requires exactly one identifier");
            }
            fixture.name = std::string(tokens[1]);
            has_test_name = true;
            continue;
        }

        if (kw == "DESC") {
            if (has_desc) {
                return fail(source_name, line_no, "duplicate DESC directive");
            }
            const auto after_kw = trim(line.substr(4));
            if (after_kw.empty()) {
                return fail(source_name, line_no, "DESC requires non-empty text");
            }
            fixture.description = std::string(after_kw);
            has_desc = true;
            continue;
        }

        if (kw == "INSTRUMENT") {
            if (!fixture.steps.empty() || !fixture.expected_snapshot.instruments.empty()) {
                return fail(source_name, line_no,
                            "INSTRUMENT must appear before CMD and SNAPSHOT sections");
            }
            FieldMap fm;
            if (!fm.parse(tokens, 1, err)) {
                return fail(source_name, line_no, err);
            }
            InstrumentConfig cfg{};
            std::string_view sym{};
            if (!fm.require_int("id", cfg.id.value, err) ||
                !fm.require_str("symbol", sym, err) ||
                !fm.require_int("min_price", cfg.min_price.value, err) ||
                !fm.require_int("max_price", cfg.max_price.value, err) ||
                !fm.require_int("min_qty", cfg.min_quantity.value, err) ||
                !fm.require_int("max_qty", cfg.max_quantity.value, err) ||
                !fm.require_int("max_live_orders", cfg.max_live_orders, err) ||
                !fm.check_all_consumed(err)) {
                return fail(source_name, line_no, err);
            }
            cfg.symbol = std::string(sym);
            fixture.config.instruments.push_back(std::move(cfg));
            continue;
        }

        if (kw == "CMD") {
            if (!fixture.expected_snapshot.instruments.empty()) {
                return fail(source_name, line_no, "CMD must appear before SNAPSHOT sections");
            }
            if (tokens.size() < 3) {
                return fail(source_name, line_no, "CMD requires seq=<u64> and action (NEW|CANCEL|MODIFY)");
            }
            FieldMap seq_map;
            std::vector<std::string_view> seq_only{tokens[1]};
            if (!seq_map.parse(seq_only, 0, err)) {
                return fail(source_name, line_no, err);
            }
            SequenceId seq{};
            if (!seq_map.require_int("seq", seq.value, err) || !seq_map.check_all_consumed(err)) {
                return fail(source_name, line_no, err);
            }

            const std::string_view action = tokens[2];
            FieldMap fm;
            if (!fm.parse(tokens, 3, err)) {
                return fail(source_name, line_no, err);
            }

            GoldenCommandStep step;
            step.source_line = line_no;

            if (action == "NEW") {
                NewOrderCommand cmd{};
                cmd.sequence = seq;
                std::string_view side_s;
                std::string_view type_s;
                std::string_view tif_s;
                if (!fm.require_int("inst", cmd.instrument.value, err) ||
                    !fm.require_int("owner", cmd.owner.value, err) ||
                    !fm.require_int("client_id", cmd.client_id.value, err) ||
                    !fm.require_str("side", side_s, err) ||
                    !fm.require_str("type", type_s, err) ||
                    !fm.require_str("tif", tif_s, err) ||
                    !fm.require_int("price", cmd.price.value, err) ||
                    !fm.require_int("qty", cmd.quantity.value, err) ||
                    !fm.check_all_consumed(err)) {
                    return fail(source_name, line_no, err);
                }
                if (!parse_side(side_s, cmd.side)) {
                    return fail(source_name, line_no, "invalid side '" + std::string(side_s) + "'");
                }
                if (!parse_order_type(type_s, cmd.type)) {
                    return fail(source_name, line_no, "invalid type '" + std::string(type_s) + "'");
                }
                if (!parse_tif(tif_s, cmd.tif)) {
                    return fail(source_name, line_no, "invalid tif '" + std::string(tif_s) + "'");
                }
                step.command = cmd;
            } else if (action == "CANCEL") {
                CancelCommand cmd{};
                cmd.sequence = seq;
                if (!fm.require_int("inst", cmd.instrument.value, err) ||
                    !fm.require_int("owner", cmd.owner.value, err) ||
                    !fm.require_int("order_id", cmd.order_id.value, err) ||
                    !fm.check_all_consumed(err)) {
                    return fail(source_name, line_no, err);
                }
                step.command = cmd;
            } else if (action == "MODIFY") {
                ModifyCommand cmd{};
                cmd.sequence = seq;
                if (!fm.require_int("inst", cmd.instrument.value, err) ||
                    !fm.require_int("owner", cmd.owner.value, err) ||
                    !fm.require_int("order_id", cmd.order_id.value, err) ||
                    !fm.require_int("new_price", cmd.new_price.value, err) ||
                    !fm.require_int("new_open_qty", cmd.new_open_quantity.value, err) ||
                    !fm.check_all_consumed(err)) {
                    return fail(source_name, line_no, err);
                }
                step.command = cmd;
            } else {
                return fail(source_name, line_no, "unknown CMD action '" + std::string(action) + "'");
            }

            fixture.steps.push_back(std::move(step));
            continue;
        }

        if (kw == "EXPECT") {
            if (fixture.steps.empty()) {
                return fail(source_name, line_no, "EXPECT encountered before any CMD");
            }
            if (tokens.size() < 3) {
                return fail(source_name, line_no, "EXPECT requires idx=<u64> and event kind");
            }
            FieldMap idx_map;
            std::vector<std::string_view> idx_only{tokens[1]};
            if (!idx_map.parse(idx_only, 0, err)) {
                return fail(source_name, line_no, err);
            }
            EventIndex idx{};
            if (!idx_map.require_int("idx", idx.value, err) || !idx_map.check_all_consumed(err)) {
                return fail(source_name, line_no, err);
            }

            auto& cur_step = fixture.steps.back();
            const EventHeader hdr{command_sequence(cur_step.command), idx};
            const std::string_view kind = tokens[2];
            FieldMap fm;
            if (!fm.parse(tokens, 3, err)) {
                return fail(source_name, line_no, err);
            }

            if (kind == "ACCEPTED") {
                AcceptedEvent ev{};
                ev.header = hdr;
                std::string_view side_s;
                std::string_view type_s;
                std::string_view tif_s;
                if (!fm.require_int("inst", ev.instrument.value, err) ||
                    !fm.require_int("order_id", ev.order_id.value, err) ||
                    !fm.require_int("client_id", ev.client_id.value, err) ||
                    !fm.require_int("owner", ev.owner.value, err) ||
                    !fm.require_str("side", side_s, err) ||
                    !fm.require_str("type", type_s, err) ||
                    !fm.require_str("tif", tif_s, err) ||
                    !fm.require_int("price", ev.price.value, err) ||
                    !fm.require_int("qty", ev.quantity.value, err) ||
                    !fm.check_all_consumed(err)) {
                    return fail(source_name, line_no, err);
                }
                if (!parse_side(side_s, ev.side) ||
                    !parse_order_type(type_s, ev.type) ||
                    !parse_tif(tif_s, ev.tif)) {
                    return fail(source_name, line_no, "invalid enum in ACCEPTED event");
                }
                cur_step.expected_events.emplace_back(ev);
            } else if (kind == "REJECTED") {
                RejectedEvent ev{};
                ev.header = hdr;
                std::string_view reason_s;
                if (!fm.require_int("inst", ev.instrument.value, err) ||
                    !fm.require_int("owner", ev.owner.value, err) ||
                    !fm.require_int("client_id", ev.client_id.value, err) ||
                    !fm.require_int("order_id", ev.order_id.value, err) ||
                    !fm.require_str("reason", reason_s, err) ||
                    !fm.check_all_consumed(err)) {
                    return fail(source_name, line_no, err);
                }
                if (!parse_reject_reason(reason_s, ev.reason)) {
                    return fail(source_name, line_no,
                                "invalid RejectReason '" + std::string(reason_s) + "'");
                }
                cur_step.expected_events.emplace_back(ev);
            } else if (kind == "TRADE") {
                TradeEvent ev{};
                ev.header = hdr;
                std::string_view side_s;
                if (!fm.require_int("inst", ev.instrument.value, err) ||
                    !fm.require_int("maker_id", ev.maker_id.value, err) ||
                    !fm.require_int("taker_id", ev.taker_id.value, err) ||
                    !fm.require_int("maker_owner", ev.maker_owner.value, err) ||
                    !fm.require_int("taker_owner", ev.taker_owner.value, err) ||
                    !fm.require_int("price", ev.price.value, err) ||
                    !fm.require_int("qty", ev.quantity.value, err) ||
                    !fm.require_str("taker_side", side_s, err) ||
                    !fm.check_all_consumed(err)) {
                    return fail(source_name, line_no, err);
                }
                if (!parse_side(side_s, ev.taker_side)) {
                    return fail(source_name, line_no,
                                "invalid taker_side '" + std::string(side_s) + "'");
                }
                cur_step.expected_events.emplace_back(ev);
            } else if (kind == "RESTED") {
                RestedEvent ev{};
                ev.header = hdr;
                std::string_view side_s;
                if (!fm.require_int("inst", ev.instrument.value, err) ||
                    !fm.require_int("order_id", ev.order_id.value, err) ||
                    !fm.require_int("client_id", ev.client_id.value, err) ||
                    !fm.require_int("owner", ev.owner.value, err) ||
                    !fm.require_str("side", side_s, err) ||
                    !fm.require_int("price", ev.price.value, err) ||
                    !fm.require_int("qty", ev.quantity.value, err) ||
                    !fm.check_all_consumed(err)) {
                    return fail(source_name, line_no, err);
                }
                if (!parse_side(side_s, ev.side)) {
                    return fail(source_name, line_no, "invalid side in RESTED event");
                }
                cur_step.expected_events.emplace_back(ev);
            } else if (kind == "REDUCED") {
                ReducedEvent ev{};
                ev.header = hdr;
                if (!fm.require_int("inst", ev.instrument.value, err) ||
                    !fm.require_int("order_id", ev.order_id.value, err) ||
                    !fm.require_int("client_id", ev.client_id.value, err) ||
                    !fm.require_int("owner", ev.owner.value, err) ||
                    !fm.require_int("price", ev.price.value, err) ||
                    !fm.require_int("old_open_qty", ev.old_open_quantity.value, err) ||
                    !fm.require_int("new_open_qty", ev.new_open_quantity.value, err) ||
                    !fm.check_all_consumed(err)) {
                    return fail(source_name, line_no, err);
                }
                cur_step.expected_events.emplace_back(ev);
            } else if (kind == "REPLACED") {
                ReplacedEvent ev{};
                ev.header = hdr;
                std::string_view side_s;
                if (!fm.require_int("inst", ev.instrument.value, err) ||
                    !fm.require_int("old_order_id", ev.old_order_id.value, err) ||
                    !fm.require_int("new_order_id", ev.new_order_id.value, err) ||
                    !fm.require_int("client_id", ev.client_id.value, err) ||
                    !fm.require_int("owner", ev.owner.value, err) ||
                    !fm.require_str("side", side_s, err) ||
                    !fm.require_int("old_price", ev.old_price.value, err) ||
                    !fm.require_int("new_price", ev.new_price.value, err) ||
                    !fm.require_int("old_open_qty", ev.old_open_quantity.value, err) ||
                    !fm.require_int("new_open_qty", ev.new_open_quantity.value, err) ||
                    !fm.check_all_consumed(err)) {
                    return fail(source_name, line_no, err);
                }
                if (!parse_side(side_s, ev.side)) {
                    return fail(source_name, line_no, "invalid side in REPLACED event");
                }
                cur_step.expected_events.emplace_back(ev);
            } else if (kind == "CANCELLED") {
                CancelledEvent ev{};
                ev.header = hdr;
                std::string_view reason_s;
                if (!fm.require_int("inst", ev.instrument.value, err) ||
                    !fm.require_int("order_id", ev.order_id.value, err) ||
                    !fm.require_int("client_id", ev.client_id.value, err) ||
                    !fm.require_int("owner", ev.owner.value, err) ||
                    !fm.require_int("qty", ev.cancelled_quantity.value, err) ||
                    !fm.require_str("reason", reason_s, err) ||
                    !fm.check_all_consumed(err)) {
                    return fail(source_name, line_no, err);
                }
                if (!parse_cancel_reason(reason_s, ev.reason)) {
                    return fail(source_name, line_no,
                                "invalid CancelReason '" + std::string(reason_s) + "'");
                }
                cur_step.expected_events.emplace_back(ev);
            } else if (kind == "COMPLETE") {
                if (!fm.check_all_consumed(err)) {
                    return fail(source_name, line_no, err);
                }
                cur_step.expected_events.emplace_back(CommandCompleteEvent{hdr});
            } else {
                return fail(source_name, line_no, "unknown EXPECT event kind '" + std::string(kind) + "'");
            }
            continue;
        }

        if (kw == "SNAPSHOT") {
            FieldMap fm;
            if (!fm.parse(tokens, 1, err)) {
                return fail(source_name, line_no, err);
            }
            current_snapshot = InstrumentSnapshot{};
            if (!fm.require_int("inst", current_snapshot.instrument.value, err) ||
                !fm.check_all_consumed(err)) {
                return fail(source_name, line_no, err);
            }
            in_snapshot = true;
            continue;
        }

        return fail(source_name, line_no, "unknown directive '" + std::string(kw) + "'");
    }

    if (in_snapshot) {
        return fail(source_name, line_no, "unterminated SNAPSHOT block (missing END_SNAPSHOT)");
    }
    if (!has_test_name) {
        return fail(source_name, 1, "missing required TEST directive");
    }
    if (!has_desc) {
        return fail(source_name, 1, "missing required DESC directive");
    }
    if (fixture.steps.empty()) {
        return fail(source_name, 1, "fixture must contain at least one CMD");
    }

    // Validate EngineConfig using core overflow-safe validation.
    const auto cfg_res = validate_engine_config(fixture.config);
    if (!cfg_res.ok()) {
        return fail(source_name, 1,
                    "invalid instrument configuration (" +
                        std::string(to_string(cfg_res.error)) + "): " +
                        std::string(cfg_res.detail));
    }

    // Map instruments by ID for snapshot validation.
    std::unordered_map<std::uint32_t, const InstrumentConfig*> inst_map;
    for (const auto& inst : fixture.config.instruments) {
        inst_map.emplace(inst.id.value, &inst);
    }

    // Validate expected event stream invariants for every command step.
    for (const auto& step : fixture.steps) {
        if (step.expected_events.empty()) {
            return fail(source_name, step.source_line, "CMD has no EXPECT events");
        }
        for (std::size_t i = 0; i < step.expected_events.size(); ++i) {
            const auto& ev = step.expected_events[i];
            const auto hdr = event_header(ev);
            if (hdr.event_index.value != i) {
                return fail(source_name, step.source_line,
                            "EXPECT event indices must be contiguous starting at 0");
            }
            const bool is_last = (i + 1 == step.expected_events.size());
            if (is_command_complete(ev) != is_last) {
                return fail(source_name, step.source_line,
                            "COMPLETE must appear exactly once as the final EXPECT event of a CMD");
            }
        }
    }

    // Validate SNAPSHOT blocks: exact coverage of all configured instruments,
    // sorted price levels, uncrossed book, valid quantities, and capacity compliance.
    std::unordered_set<std::uint32_t> seen_snapshots;
    std::unordered_set<std::uint64_t> seen_snapshot_order_ids;

    for (const auto& snap : fixture.expected_snapshot.instruments) {
        const auto inst_it = inst_map.find(snap.instrument.value);
        if (inst_it == inst_map.end()) {
            return fail(source_name, line_no,
                        "SNAPSHOT references unconfigured instrument id=" +
                            std::to_string(snap.instrument.value));
        }
        if (!seen_snapshots.insert(snap.instrument.value).second) {
            return fail(source_name, line_no,
                        "duplicate SNAPSHOT for instrument id=" +
                            std::to_string(snap.instrument.value));
        }
        const InstrumentConfig& cfg = *inst_it->second;

        const std::size_t total_live = snap.bids.size() + snap.asks.size();
        if (total_live > cfg.max_live_orders) {
            return fail(source_name, line_no,
                        "SNAPSHOT live order count exceeds instrument max_live_orders");
        }

        auto check_order = [&](const SnapshotOrder& ord) -> std::string {
            if (!is_valid_id(ord.order_id) || !is_valid_id(ord.owner)) {
                return "SNAPSHOT order has invalid zero order_id or owner";
            }
            if (!seen_snapshot_order_ids.insert(ord.order_id.value).second) {
                return "SNAPSHOT contains duplicate order_id=" + std::to_string(ord.order_id.value);
            }
            if (ord.price < cfg.min_price || ord.price > cfg.max_price) {
                return "SNAPSHOT order price out of configured bounds";
            }
            if (ord.open_qty.value == 0 || ord.open_qty > ord.orig_qty ||
                ord.orig_qty > cfg.max_quantity) {
                return "SNAPSHOT order quantities violate 0 < open_qty <= orig_qty <= max_quantity";
            }
            return {};
        };

        for (std::size_t i = 0; i < snap.bids.size(); ++i) {
            if (const auto e = check_order(snap.bids[i]); !e.empty()) {
                return fail(source_name, line_no, e);
            }
            if (i > 0 && snap.bids[i].price > snap.bids[i - 1].price) {
                return fail(source_name, line_no,
                            "SNAPSHOT BID orders must be ordered by descending price");
            }
        }
        for (std::size_t i = 0; i < snap.asks.size(); ++i) {
            if (const auto e = check_order(snap.asks[i]); !e.empty()) {
                return fail(source_name, line_no, e);
            }
            if (i > 0 && snap.asks[i].price < snap.asks[i - 1].price) {
                return fail(source_name, line_no,
                            "SNAPSHOT ASK orders must be ordered by ascending price");
            }
        }
        if (!snap.bids.empty() && !snap.asks.empty() &&
            snap.bids.front().price >= snap.asks.front().price) {
            return fail(source_name, line_no,
                        "SNAPSHOT book is crossed (best_bid >= best_ask)");
        }
    }

    if (seen_snapshots.size() != fixture.config.instruments.size()) {
        return fail(source_name, line_no,
                    "every configured INSTRUMENT must have a corresponding SNAPSHOT block");
    }

    GoldenParseResult ok_res;
    ok_res.ok = true;
    ok_res.fixture = std::move(fixture);
    return ok_res;
}

GoldenParseResult parse_golden_file(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        return fail(path.string(), 0, "unable to open golden fixture file");
    }
    std::ostringstream buffer;
    buffer << ifs.rdbuf();
    return parse_golden_string(buffer.str(), path.filename().string());
}

}  // namespace astrax::golden
