#pragma once

#include "astrax/commands.hpp"
#include "astrax/config.hpp"
#include "astrax/engine_contract.hpp"
#include "astrax/events.hpp"
#include "astrax/itch50.hpp"
#include "astrax/sink.hpp"
#include "astrax/snapshot.hpp"
#include "astrax/types.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace astrax::itch {

enum class ReplayOwnerMode : std::uint8_t {
    // Assigns a distinct synthetic ParticipantId per order so STP never interferes
    // with authoritative book-state reconstruction (Blueprint v2 Review §4.3).
    // Limitation: does not exercise participant-level STP.
    UniquePerOrder = 0,
    // Uses encoded 4-byte MPID when present on 'F' messages; falls back to unique
    // synthetic ParticipantId for unattributed 'A' orders.
    PreserveMpidWhenPresent = 1,
};

struct ItchReplayOptions {
    // Divides ITCH Price(4) ($0.0001) into engine integer ticks.
    // Default 100 => $0.01 penny ticks (262,144 levels = $0.01 .. $2,621.44).
    std::uint32_t price_divisor{100U};
    // Boundary lot-size conversion: shares -> integer lots (core never stores lot_size).
    std::uint32_t lot_size{1U};
    ReplayOwnerMode owner_mode{ReplayOwnerMode::UniquePerOrder};
};

struct ReplayStats {
    std::uint64_t total_itch_messages{0};
    std::uint64_t system_events{0};
    std::uint64_t stock_directories{0};
    std::uint64_t add_msgs{0};
    std::uint64_t add_mpid_msgs{0};
    std::uint64_t exec_msgs{0};
    std::uint64_t exec_price_msgs{0};
    std::uint64_t partial_cancel_msgs{0};
    std::uint64_t delete_msgs{0};
    std::uint64_t replace_msgs{0};
    std::uint64_t other_msgs{0};

    std::uint64_t engine_commands_applied{0};
    std::uint64_t engine_external_execs_applied{0};
    std::uint64_t engine_rejects{0};

    std::uint64_t skipped_unconfigured_symbol{0};
    std::uint64_t skipped_subtick_price{0};
    std::uint64_t skipped_out_of_band_price{0};
    std::uint64_t skipped_invalid_lot_qty{0};
    std::uint64_t skipped_untracked_ref{0};

    std::uint64_t replace_via_atomic_modify{0};
    std::uint64_t replace_same_price_decrease_reset{0};
    std::uint64_t replace_same_price_noop_reset{0};
    std::uint64_t replaced_to_out_of_band_cancels{0};
    std::uint64_t exec_price_fallback_to_order_price{0};
    std::uint64_t unexpected_crosses_on_add{0};
    std::uint64_t unexpected_crosses_on_replace{0};

    // Execution queue-position priority audit (evaluated right before apply_external_execution):
    std::uint64_t exec_at_best_price_fifo_head{0};
    std::uint64_t exec_at_best_price_behind_head{0};
    std::uint64_t exec_worse_than_best_price{0};

    // Observed ITCH feed time bounds (nanoseconds since midnight US Eastern Time):
    bool has_timestamps{false};
    std::uint64_t first_timestamp_ns{0};
    std::uint64_t last_timestamp_ns{0};
    std::vector<std::pair<char, std::uint64_t>> system_event_log{};
};

// Independent book-state oracle built strictly from filtered ITCH messages,
// sharing zero data structures or matching code with V1Engine/V2Engine.
class ItchReferenceBook {
public:
    explicit ItchReferenceBook(const EngineConfig& cfg) {
        for (const auto& ic : cfg.instruments) {
            instruments_order_.push_back(ic.id);
            books_[ic.id.value] = Book{};
        }
    }

    void on_add(
        InstrumentId inst,
        std::uint64_t order_ref,
        Side side,
        Price price,
        Quantity qty) {
        Book& b = books_[inst.value];
        RefOrder ord{order_ref, side, price, qty};
        if (side == Side::Buy) {
            auto& lst = b.bids[price];
            lst.push_back(ord);
            b.loc[order_ref] = Loc{side, price, std::prev(lst.end())};
        } else {
            auto& lst = b.asks[price];
            lst.push_back(ord);
            b.loc[order_ref] = Loc{side, price, std::prev(lst.end())};
        }
    }

    void on_reduce(InstrumentId inst, std::uint64_t order_ref, Quantity new_open_qty) {
        Book& b = books_[inst.value];
        const auto it = b.loc.find(order_ref);
        if (it == b.loc.end()) {
            return;
        }
        it->second.iter->open_qty = new_open_qty;
    }

    void on_delete(InstrumentId inst, std::uint64_t order_ref) {
        Book& b = books_[inst.value];
        const auto it = b.loc.find(order_ref);
        if (it == b.loc.end()) {
            return;
        }
        erase_loc(b, it);
    }

    void on_replace(
        InstrumentId inst,
        std::uint64_t old_ref,
        std::uint64_t new_ref,
        Price new_price,
        Quantity new_open_qty) {
        Book& b = books_[inst.value];
        const auto it = b.loc.find(old_ref);
        if (it == b.loc.end()) {
            return;
        }
        // Per NASDAQ TotalView-ITCH 5.0 spec, 'U' Order Replace ALWAYS loses
        // time priority and appends the replacement at the back of the FIFO queue,
        // even when price and/or quantity are unchanged or reduced.
        const Side side = it->second.side;
        erase_loc(b, it);
        on_add(inst, new_ref, side, new_price, new_open_qty);
    }

    void on_execute(InstrumentId inst, std::uint64_t order_ref, Quantity exec_qty) {
        Book& b = books_[inst.value];
        const auto it = b.loc.find(order_ref);
        if (it == b.loc.end()) {
            return;
        }
        if (exec_qty >= it->second.iter->open_qty) {
            erase_loc(b, it);
        } else {
            it->second.iter->open_qty.value -= exec_qty.value;
        }
    }

    struct ParityResult {
        bool ok{true};
        std::string diff{};
    };

    // Verifies exact resting-order parity (instrument order, price levels, FIFO order,
    // and remaining open_qty for every resting order) against an EngineSnapshot.
    [[nodiscard]] ParityResult verify_against_snapshot(const EngineSnapshot& snap) const {
        if (snap.instruments.size() != instruments_order_.size()) {
            return {false, "instrument count mismatch between snapshot and reference book"};
        }

        for (std::size_t idx = 0; idx < instruments_order_.size(); ++idx) {
            const InstrumentId inst = instruments_order_[idx];
            const auto& actual = snap.instruments[idx];
            if (actual.instrument != inst) {
                return {false, "instrument ordering mismatch"};
            }
            const Book& expected = books_.at(inst.value);

            std::vector<RefOrder> exp_bids;
            for (const auto& [p, lst] : expected.bids) {
                for (const auto& o : lst) {
                    exp_bids.push_back(o);
                }
            }
            std::vector<RefOrder> exp_asks;
            for (const auto& [p, lst] : expected.asks) {
                for (const auto& o : lst) {
                    exp_asks.push_back(o);
                }
            }

            auto compare_side = [&](const char* side_name,
                                    const std::vector<RefOrder>& exp,
                                    const std::vector<SnapshotOrder>& act) -> ParityResult {
                if (exp.size() != act.size()) {
                    std::ostringstream oss;
                    oss << "inst=" << inst.value << " " << side_name
                        << " resting count mismatch: expected=" << exp.size()
                        << " actual=" << act.size();
                    return {false, oss.str()};
                }
                for (std::size_t i = 0; i < exp.size(); ++i) {
                    if (exp[i].price != act[i].price || exp[i].open_qty != act[i].open_qty) {
                        std::ostringstream oss;
                        oss << "inst=" << inst.value << " " << side_name << " mismatch at pos "
                            << i << ": expected(price=" << exp[i].price.value
                            << ", qty=" << exp[i].open_qty.value
                            << ") actual(price=" << act[i].price.value
                            << ", qty=" << act[i].open_qty.value << ")";
                        return {false, oss.str()};
                    }
                }
                return {true, {}};
            };

            if (auto r = compare_side("BID", exp_bids, actual.bids); !r.ok) {
                return r;
            }
            if (auto r = compare_side("ASK", exp_asks, actual.asks); !r.ok) {
                return r;
            }
        }
        return {true, {}};
    }

private:
    struct RefOrder {
        std::uint64_t order_ref{0};
        Side side{Side::Buy};
        Price price{};
        Quantity open_qty{};
    };

    struct Loc {
        Side side{Side::Buy};
        Price price{};
        std::list<RefOrder>::iterator iter{};
    };

    struct Book {
        std::map<Price, std::list<RefOrder>, std::greater<Price>> bids{};
        std::map<Price, std::list<RefOrder>, std::less<Price>> asks{};
        std::unordered_map<std::uint64_t, Loc> loc{};
    };

    static void erase_loc(Book& b, std::unordered_map<std::uint64_t, Loc>::iterator it) {
        const Loc l = it->second;
        if (l.side == Side::Buy) {
            auto lvl = b.bids.find(l.price);
            lvl->second.erase(l.iter);
            if (lvl->second.empty()) {
                b.bids.erase(lvl);
            }
        } else {
            auto lvl = b.asks.find(l.price);
            lvl->second.erase(l.iter);
            if (lvl->second.empty()) {
                b.asks.erase(lvl);
            }
        }
        b.loc.erase(it);
    }

    std::vector<InstrumentId> instruments_order_{};
    std::unordered_map<std::uint32_t, Book> books_{};
};

// Translates ITCH 5.0 messages into AstraX commands and replay-only external executions.
// - 'A'/'F' -> NewOrderCommand (Limit GTC)
// - 'X'     -> ModifyCommand (same-price reduction) or CancelCommand if remaining == 0
// - 'D'     -> CancelCommand
// - 'U'     -> single atomic ModifyCommand (1 AstraX sequence, preserving owner)
// - 'E'/'C' -> apply_external_execution (targeting exact resting OrderId, never synthetic IOC)
template <ReplayMatchingEngine<NullSink> Engine, EventSink DownstreamSink = NullSink>
class ItchReplayAdapter {
public:
    ItchReplayAdapter(
        const EngineConfig& config,
        Engine& engine,
        ItchReplayOptions options,
        DownstreamSink& downstream,
        ItchReferenceBook* reference_book = nullptr)
        : engine_(engine),
          options_(options),
          downstream_(downstream),
          reference_book_(reference_book) {
        for (const auto& ic : config.instruments) {
            symbol_to_config_.emplace(ic.symbol, ic);
            inst_to_config_.emplace(ic.id.value, ic);
        }
    }

    // Optional manual stock_locate binding when replaying snippets without 'R' Stock Directory.
    void bind_stock_locate(std::uint16_t stock_locate, std::string_view symbol) {
        const auto it = symbol_to_config_.find(std::string(symbol));
        if (it != symbol_to_config_.end()) {
            locate_to_inst_[stock_locate] = it->second.id;
        }
    }

    void on_message(const ItchMessage& msg) {
        ++stats_.total_itch_messages;
        std::visit([&](const auto& m) { this->handle(m); }, msg);
    }

    [[nodiscard]] const ReplayStats& stats() const noexcept { return stats_; }
    [[nodiscard]] std::size_t tracked_order_count() const noexcept { return by_ref_.size(); }

private:
    struct TrackedOrder {
        InstrumentId instrument{};
        OrderId order_id{};
        ParticipantId owner{};
        Side side{Side::Buy};
        Price price{};
        Quantity open_qty{};
    };

    // Zero-allocation per-command observer sink capturing engine outcomes cleanly.
    struct ObserverSink {
        DownstreamSink& downstream;
        bool rejected{false};
        RejectReason reject_reason{RejectReason::InvalidSequence};
        bool rested{false};
        OrderId rested_oid{};
        Quantity rested_qty{};
        bool replaced{false};
        OrderId replaced_new_oid{};
        bool reduced{false};
        Quantity reduced_new_qty{};
        std::uint32_t trade_count{0};
        // Track up to 16 makers consumed in an unexpected cross; rare overflow falls back to vector.
        std::vector<std::pair<OrderId, Quantity>> maker_fills{};

        void reset() noexcept {
            rejected = false;
            rested = false;
            replaced = false;
            reduced = false;
            trade_count = 0;
            maker_fills.clear();
        }

        void on_event(const Event& ev) noexcept {
            if (const auto* r = std::get_if<RejectedEvent>(&ev)) {
                rejected = true;
                reject_reason = r->reason;
            } else if (const auto* rst = std::get_if<RestedEvent>(&ev)) {
                rested = true;
                rested_oid = rst->order_id;
                rested_qty = rst->quantity;
            } else if (const auto* rep = std::get_if<ReplacedEvent>(&ev)) {
                replaced = true;
                replaced_new_oid = rep->new_order_id;
            } else if (const auto* red = std::get_if<ReducedEvent>(&ev)) {
                reduced = true;
                reduced_new_qty = red->new_open_quantity;
            } else if (const auto* tr = std::get_if<TradeEvent>(&ev)) {
                ++trade_count;
                if (tr->taker_id.value != 0) {
                    maker_fills.emplace_back(tr->maker_id, tr->quantity);
                }
            }
            downstream.on_event(ev);
        }
    };

    [[nodiscard]] bool convert_price(
        const InstrumentConfig& cfg,
        std::uint32_t price_4,
        Price& out_price) noexcept {
        if (options_.price_divisor == 0U || (price_4 % options_.price_divisor) != 0U) {
            ++stats_.skipped_subtick_price;
            return false;
        }
        const Price p{static_cast<std::int64_t>(price_4 / options_.price_divisor)};
        if (p < cfg.min_price || p > cfg.max_price) {
            ++stats_.skipped_out_of_band_price;
            return false;
        }
        out_price = p;
        return true;
    }

    [[nodiscard]] bool convert_qty(
        const InstrumentConfig& cfg,
        std::uint32_t shares,
        Quantity& out_qty) noexcept {
        if (options_.lot_size == 0U || shares == 0U || (shares % options_.lot_size) != 0U) {
            ++stats_.skipped_invalid_lot_qty;
            return false;
        }
        const Quantity q{static_cast<std::uint64_t>(shares / options_.lot_size)};
        if (q < cfg.min_quantity || q > cfg.max_quantity) {
            ++stats_.skipped_invalid_lot_qty;
            return false;
        }
        out_qty = q;
        return true;
    }

    void apply_maker_fills_from_cross(const ObserverSink& obs) {
        for (const auto& [maker_oid, fill_qty] : obs.maker_fills) {
            const auto rev_it = engine_id_to_ref_.find(maker_oid.value);
            if (rev_it == engine_id_to_ref_.end()) {
                continue;
            }
            const std::uint64_t maker_ref = rev_it->second;
            const auto ord_it = by_ref_.find(maker_ref);
            if (ord_it == by_ref_.end()) {
                engine_id_to_ref_.erase(rev_it);
                continue;
            }
            if (fill_qty >= ord_it->second.open_qty) {
                engine_id_to_ref_.erase(rev_it);
                by_ref_.erase(ord_it);
            } else {
                ord_it->second.open_qty.value -= fill_qty.value;
            }
        }
    }

    void record_timestamp(std::uint64_t ts_ns) noexcept {
        if (!stats_.has_timestamps) {
            stats_.has_timestamps = true;
            stats_.first_timestamp_ns = ts_ns;
        }
        stats_.last_timestamp_ns = ts_ns;
    }

    void handle(const SystemEventMsg& msg) {
        ++stats_.system_events;
        record_timestamp(msg.timestamp_ns);
        stats_.system_event_log.emplace_back(msg.event_code, msg.timestamp_ns);
    }

    void handle(const OtherMsg&) noexcept { ++stats_.other_msgs; }

    void handle(const StockDirectoryMsg& msg) {
        ++stats_.stock_directories;
        record_timestamp(msg.timestamp_ns);
        const std::string sym = trim_stock_symbol(msg.stock);
        const auto it = symbol_to_config_.find(sym);
        if (it != symbol_to_config_.end()) {
            locate_to_inst_[msg.stock_locate] = it->second.id;
        }
    }

    void handle(const AddOrderMsg& msg) {
        record_timestamp(msg.timestamp_ns);
        if (msg.has_mpid) {
            ++stats_.add_mpid_msgs;
        } else {
            ++stats_.add_msgs;
        }

        // Resolve instrument via Stock Directory binding or inline 8-byte stock symbol.
        InstrumentId inst{};
        const auto loc_it = locate_to_inst_.find(msg.stock_locate);
        if (loc_it != locate_to_inst_.end()) {
            inst = loc_it->second;
        } else {
            const std::string sym = trim_stock_symbol(msg.stock);
            const auto sym_it = symbol_to_config_.find(sym);
            if (sym_it == symbol_to_config_.end()) {
                ++stats_.skipped_unconfigured_symbol;
                return;
            }
            inst = sym_it->second.id;
            locate_to_inst_[msg.stock_locate] = inst;
        }

        const InstrumentConfig& cfg = inst_to_config_.at(inst.value);
        Price tick_price{};
        Quantity lot_qty{};
        if (!convert_price(cfg, msg.price_4, tick_price) || !convert_qty(cfg, msg.shares, lot_qty)) {
            return;
        }

        ParticipantId owner{};
        if (options_.owner_mode == ReplayOwnerMode::PreserveMpidWhenPresent && msg.has_mpid) {
            const std::uint64_t encoded = encode_mpid_participant(msg.mpid);
            owner = ParticipantId{(encoded != 0ULL) ? encoded : next_synthetic_owner_++};
        } else {
            owner = ParticipantId{next_synthetic_owner_++};
        }

        const Command cmd = NewOrderCommand{
            SequenceId{next_sequence_++},
            inst,
            owner,
            ClientOrderId{msg.order_ref},
            msg.side,
            OrderType::Limit,
            TimeInForce::GTC,
            tick_price,
            lot_qty,
        };

        observer_.reset();
        engine_.apply(cmd, observer_);
        ++stats_.engine_commands_applied;

        if (observer_.rejected) {
            ++stats_.engine_rejects;
            return;
        }
        if (observer_.trade_count > 0) {
            stats_.unexpected_crosses_on_add += observer_.trade_count;
            apply_maker_fills_from_cross(observer_);
        }
        if (observer_.rested) {
            by_ref_[msg.order_ref] = TrackedOrder{
                inst, observer_.rested_oid, owner, msg.side, tick_price, observer_.rested_qty};
            engine_id_to_ref_[observer_.rested_oid.value] = msg.order_ref;
        }
        if (reference_book_ != nullptr) {
            reference_book_->on_add(inst, msg.order_ref, msg.side, tick_price, lot_qty);
        }
    }

    void handle(const OrderExecutedMsg& msg) {
        record_timestamp(msg.timestamp_ns);
        if (msg.has_explicit_price) {
            ++stats_.exec_price_msgs;
        } else {
            ++stats_.exec_msgs;
        }

        const auto it = by_ref_.find(msg.order_ref);
        if (it == by_ref_.end()) {
            ++stats_.skipped_untracked_ref;
            return;
        }

        TrackedOrder& tracked = it->second;
        const InstrumentConfig& cfg = inst_to_config_.at(tracked.instrument.value);

        if (options_.lot_size == 0U || msg.executed_shares == 0U ||
            (msg.executed_shares % options_.lot_size) != 0U) {
            ++stats_.skipped_invalid_lot_qty;
            return;
        }
        const Quantity exec_qty{static_cast<std::uint64_t>(msg.executed_shares / options_.lot_size)};
        if (exec_qty > tracked.open_qty) {
            ++stats_.skipped_invalid_lot_qty;
            return;
        }

        Price exec_price = tracked.price;
        if (msg.has_explicit_price) {
            if (options_.price_divisor > 0U &&
                (msg.execution_price_4 % options_.price_divisor) == 0U) {
                const Price candidate{
                    static_cast<std::int64_t>(msg.execution_price_4 / options_.price_divisor)};
                if (candidate >= cfg.min_price && candidate <= cfg.max_price) {
                    exec_price = candidate;
                } else {
                    ++stats_.exec_price_fallback_to_order_price;
                }
            } else {
                ++stats_.exec_price_fallback_to_order_price;
            }
        }

        // Audit whether the executed resting order was strictly first in price-time priority.
        const ExecutionPriorityStatus prio =
            engine_.classify_order_priority(tracked.instrument, tracked.order_id);
        if (prio == ExecutionPriorityStatus::AtBestPriceFifoHead) {
            ++stats_.exec_at_best_price_fifo_head;
        } else if (prio == ExecutionPriorityStatus::AtBestPriceBehindHead) {
            ++stats_.exec_at_best_price_behind_head;
        } else if (prio == ExecutionPriorityStatus::WorseThanBestPrice) {
            ++stats_.exec_worse_than_best_price;
        }

        const ExternalExecutionCommand exec_cmd{
            SequenceId{next_sequence_++},
            tracked.instrument,
            tracked.order_id,
            exec_qty,
            exec_price,
        };

        observer_.reset();
        engine_.apply_external_execution(exec_cmd, observer_);
        ++stats_.engine_external_execs_applied;

        if (observer_.rejected) {
            ++stats_.engine_rejects;
            return;
        }

        const InstrumentId inst = tracked.instrument;
        if (exec_qty == tracked.open_qty) {
            engine_id_to_ref_.erase(tracked.order_id.value);
            by_ref_.erase(it);
        } else {
            tracked.open_qty.value -= exec_qty.value;
        }

        if (reference_book_ != nullptr) {
            reference_book_->on_execute(inst, msg.order_ref, exec_qty);
        }
    }

    void handle(const OrderCancelMsg& msg) {
        record_timestamp(msg.timestamp_ns);
        ++stats_.partial_cancel_msgs;
        const auto it = by_ref_.find(msg.order_ref);
        if (it == by_ref_.end()) {
            ++stats_.skipped_untracked_ref;
            return;
        }

        TrackedOrder& tracked = it->second;
        if (options_.lot_size == 0U || msg.cancelled_shares == 0U ||
            (msg.cancelled_shares % options_.lot_size) != 0U) {
            ++stats_.skipped_invalid_lot_qty;
            return;
        }
        const Quantity cancel_qty{
            static_cast<std::uint64_t>(msg.cancelled_shares / options_.lot_size)};
        const InstrumentId inst = tracked.instrument;

        if (cancel_qty >= tracked.open_qty) {
            const Command cmd = CancelCommand{
                SequenceId{next_sequence_++}, inst, tracked.owner, tracked.order_id};
            observer_.reset();
            engine_.apply(cmd, observer_);
            ++stats_.engine_commands_applied;
            if (observer_.rejected) {
                ++stats_.engine_rejects;
                return;
            }
            engine_id_to_ref_.erase(tracked.order_id.value);
            by_ref_.erase(it);
            if (reference_book_ != nullptr) {
                reference_book_->on_delete(inst, msg.order_ref);
            }
            return;
        }

        const Quantity new_open{tracked.open_qty.value - cancel_qty.value};
        const Command cmd = ModifyCommand{
            SequenceId{next_sequence_++}, inst, tracked.owner, tracked.order_id,
            tracked.price, new_open};
        observer_.reset();
        engine_.apply(cmd, observer_);
        ++stats_.engine_commands_applied;

        if (observer_.rejected) {
            ++stats_.engine_rejects;
            return;
        }
        tracked.open_qty = new_open;
        if (reference_book_ != nullptr) {
            reference_book_->on_reduce(inst, msg.order_ref, new_open);
        }
    }

    void handle(const OrderDeleteMsg& msg) {
        record_timestamp(msg.timestamp_ns);
        ++stats_.delete_msgs;
        const auto it = by_ref_.find(msg.order_ref);
        if (it == by_ref_.end()) {
            ++stats_.skipped_untracked_ref;
            return;
        }

        const TrackedOrder tracked = it->second;
        const Command cmd = CancelCommand{
            SequenceId{next_sequence_++}, tracked.instrument, tracked.owner, tracked.order_id};
        observer_.reset();
        engine_.apply(cmd, observer_);
        ++stats_.engine_commands_applied;

        if (observer_.rejected) {
            ++stats_.engine_rejects;
            return;
        }

        engine_id_to_ref_.erase(tracked.order_id.value);
        by_ref_.erase(it);
        if (reference_book_ != nullptr) {
            reference_book_->on_delete(tracked.instrument, msg.order_ref);
        }
    }

    void handle(const OrderReplaceMsg& msg) {
        record_timestamp(msg.timestamp_ns);
        ++stats_.replace_msgs;
        const auto it = by_ref_.find(msg.original_order_ref);
        if (it == by_ref_.end()) {
            ++stats_.skipped_untracked_ref;
            return;
        }

        const TrackedOrder old_tracked = it->second;
        const InstrumentConfig& cfg = inst_to_config_.at(old_tracked.instrument.value);

        Price new_price{};
        Quantity new_qty{};
        if (!convert_price(cfg, msg.price_4, new_price) || !convert_qty(cfg, msg.shares, new_qty)) {
            // Order moved outside configured price/qty band -> remove old order cleanly.
            const Command cancel_cmd = CancelCommand{
                SequenceId{next_sequence_++}, old_tracked.instrument,
                old_tracked.owner, old_tracked.order_id};
            observer_.reset();
            engine_.apply(cancel_cmd, observer_);
            ++stats_.engine_commands_applied;
            ++stats_.replaced_to_out_of_band_cancels;
            engine_id_to_ref_.erase(old_tracked.order_id.value);
            by_ref_.erase(it);
            if (reference_book_ != nullptr) {
                reference_book_->on_delete(old_tracked.instrument, msg.original_order_ref);
            }
            return;
        }

        // NASDAQ ITCH 'U' ALWAYS loses FIFO queue priority and assigns a new order ref.
        // AstraX's ModifyCommand preserves priority on same-price reductions and rejects
        // same-price no-ops (ModifyNoChange). Therefore:
        //   - Price change OR qty increase -> single atomic ModifyCommand (loses priority).
        //   - Same price AND new_qty <= old_open_qty -> Cancel + NewOrder to faithfully
        //     move the order to the back of the FIFO queue with a fresh OrderId.
        if (new_price == old_tracked.price && new_qty <= old_tracked.open_qty) {
            if (new_qty == old_tracked.open_qty) {
                ++stats_.replace_same_price_noop_reset;
            } else {
                ++stats_.replace_same_price_decrease_reset;
            }

            const Command cancel_cmd = CancelCommand{
                SequenceId{next_sequence_++},
                old_tracked.instrument,
                old_tracked.owner,
                old_tracked.order_id,
            };
            observer_.reset();
            engine_.apply(cancel_cmd, observer_);
            ++stats_.engine_commands_applied;
            if (observer_.rejected) {
                ++stats_.engine_rejects;
                return;
            }
            engine_id_to_ref_.erase(old_tracked.order_id.value);
            by_ref_.erase(it);

            const Command add_cmd = NewOrderCommand{
                SequenceId{next_sequence_++},
                old_tracked.instrument,
                old_tracked.owner,
                ClientOrderId{msg.new_order_ref},
                old_tracked.side,
                OrderType::Limit,
                TimeInForce::GTC,
                new_price,
                new_qty,
            };
            observer_.reset();
            engine_.apply(add_cmd, observer_);
            ++stats_.engine_commands_applied;
            if (observer_.rejected) {
                ++stats_.engine_rejects;
                return;
            }
            if (observer_.trade_count > 0) {
                stats_.unexpected_crosses_on_replace += observer_.trade_count;
                apply_maker_fills_from_cross(observer_);
            }
            if (observer_.rested) {
                by_ref_[msg.new_order_ref] = TrackedOrder{
                    old_tracked.instrument,
                    observer_.rested_oid,
                    old_tracked.owner,
                    old_tracked.side,
                    new_price,
                    observer_.rested_qty,
                };
                engine_id_to_ref_[observer_.rested_oid.value] = msg.new_order_ref;
            }
            if (reference_book_ != nullptr) {
                reference_book_->on_replace(
                    old_tracked.instrument, msg.original_order_ref, msg.new_order_ref,
                    new_price, new_qty);
            }
            return;
        }

        // Price change or quantity increase -> single atomic ModifyCommand (1 sequence,
        // loses FIFO priority, fresh OrderId, preserved owner).
        ++stats_.replace_via_atomic_modify;
        const Command cmd = ModifyCommand{
            SequenceId{next_sequence_++},
            old_tracked.instrument,
            old_tracked.owner,
            old_tracked.order_id,
            new_price,
            new_qty,
        };

        observer_.reset();
        engine_.apply(cmd, observer_);
        ++stats_.engine_commands_applied;

        if (observer_.rejected) {
            ++stats_.engine_rejects;
            return;
        }

        engine_id_to_ref_.erase(old_tracked.order_id.value);
        by_ref_.erase(it);

        if (observer_.trade_count > 0) {
            stats_.unexpected_crosses_on_replace += observer_.trade_count;
            apply_maker_fills_from_cross(observer_);
        }
        if (observer_.rested) {
            by_ref_[msg.new_order_ref] = TrackedOrder{
                old_tracked.instrument,
                observer_.rested_oid,
                old_tracked.owner,
                old_tracked.side,
                new_price,
                observer_.rested_qty,
            };
            engine_id_to_ref_[observer_.rested_oid.value] = msg.new_order_ref;
        }
        if (reference_book_ != nullptr) {
            reference_book_->on_replace(
                old_tracked.instrument, msg.original_order_ref, msg.new_order_ref,
                new_price, new_qty);
        }
    }

    Engine& engine_;
    ItchReplayOptions options_{};
    DownstreamSink& downstream_;
    ItchReferenceBook* reference_book_{nullptr};
    ObserverSink observer_{downstream_};

    std::unordered_map<std::string, InstrumentConfig> symbol_to_config_{};
    std::unordered_map<std::uint32_t, InstrumentConfig> inst_to_config_{};
    std::unordered_map<std::uint16_t, InstrumentId> locate_to_inst_{};
    std::unordered_map<std::uint64_t, TrackedOrder> by_ref_{};
    std::unordered_map<std::uint64_t, std::uint64_t> engine_id_to_ref_{};

    std::uint64_t next_sequence_{1};
    std::uint64_t next_synthetic_owner_{1};
    ReplayStats stats_{};
};

}  // namespace astrax::itch
