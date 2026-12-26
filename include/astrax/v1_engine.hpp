#pragma once

#include "astrax/checkpoint.hpp"
#include "astrax/commands.hpp"
#include "astrax/config.hpp"
#include "astrax/engine_contract.hpp"
#include "astrax/events.hpp"
#include "astrax/sink.hpp"
#include "astrax/snapshot.hpp"
#include "astrax/types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <optional>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace astrax {

struct V1EngineCreateResult;

// Milestone 1 V1 Reference Matching Engine (std::map + std::list).
// Prioritizes absolute clarity and normative fidelity to MATCHING_RULES.md;
// serves as the differential oracle for the Milestone 2 V2 engine.
class V1Engine {
public:
    [[nodiscard]] static V1EngineCreateResult create(EngineConfig config);
    [[nodiscard]] static V1EngineCreateResult from_checkpoint(
        EngineConfig config,
        const EngineCheckpoint& checkpoint);

    template <EventSink Sink>
    void apply(const Command& cmd, Sink& sink) noexcept {
        const SequenceId seq = command_sequence(cmd);
        CommandEmitter<Sink> emitter(seq, sink);

        if (seq.value == 0 || seq.value <= last_seen_sequence_.value) {
            emit_rejected_for_command(cmd, RejectReason::InvalidSequence, emitter);
            emitter.finish();
            return;
        }
        last_seen_sequence_ = seq;

        std::visit(
            [&](const auto& concrete_cmd) noexcept {
                handle_command(concrete_cmd, emitter);
            },
            cmd);
        emitter.finish();
    }

    template <EventSink Sink>
    void apply_external_execution(const ExternalExecutionCommand& exec, Sink& sink) noexcept {
        CommandEmitter<Sink> emitter(exec.sequence, sink);

        if (exec.sequence.value == 0 || exec.sequence.value <= last_seen_sequence_.value) {
            emitter.emit(RejectedEvent{
                {}, exec.instrument, ParticipantId{0}, ClientOrderId{0}, exec.order_id,
                RejectReason::InvalidSequence});
            emitter.finish();
            return;
        }
        last_seen_sequence_ = exec.sequence;

        InstrumentBook* book = find_book(exec.instrument);
        if (book == nullptr) {
            emitter.emit(RejectedEvent{
                {}, exec.instrument, ParticipantId{0}, ClientOrderId{0}, exec.order_id,
                RejectReason::UnknownInstrument});
            emitter.finish();
            return;
        }

        const auto loc_it = book->live_orders.find(exec.order_id);
        if (!is_valid_id(exec.order_id) || loc_it == book->live_orders.end()) {
            emitter.emit(RejectedEvent{
                {}, exec.instrument, ParticipantId{0}, ClientOrderId{0}, exec.order_id,
                RejectReason::OrderNotFound});
            emitter.finish();
            return;
        }

        OrderLocator loc = loc_it->second;
        RestingOrder& resting = *loc.iter;
        const InstrumentConfig& cfg = book->config;

        if (exec.executed_quantity.value == 0 || exec.executed_quantity > resting.open_qty) {
            emitter.emit(RejectedEvent{
                {}, exec.instrument, resting.owner, resting.client_id, exec.order_id,
                RejectReason::QuantityOutOfRange});
            emitter.finish();
            return;
        }
        if (exec.execution_price < cfg.min_price || exec.execution_price > cfg.max_price) {
            emitter.emit(RejectedEvent{
                {}, exec.instrument, resting.owner, resting.client_id, exec.order_id,
                RejectReason::PriceOutOfRange});
            emitter.finish();
            return;
        }

        const ParticipantId maker_owner = resting.owner;
        const Side taker_side = (resting.side == Side::Buy) ? Side::Sell : Side::Buy;
        const std::uint64_t fill = exec.executed_quantity.value;

        resting.open_qty.value -= fill;
        const bool fully_filled = (resting.open_qty.value == 0);

        if (resting.side == Side::Buy) {
            auto lvl_it = book->bids.find(loc.price);
            lvl_it->second.total_open_qty.value -= fill;
            if (fully_filled) {
                lvl_it->second.orders.erase(loc.iter);
                if (lvl_it->second.orders.empty()) {
                    book->bids.erase(lvl_it);
                }
                book->live_orders.erase(loc_it);
            }
        } else {
            auto lvl_it = book->asks.find(loc.price);
            lvl_it->second.total_open_qty.value -= fill;
            if (fully_filled) {
                lvl_it->second.orders.erase(loc.iter);
                if (lvl_it->second.orders.empty()) {
                    book->asks.erase(lvl_it);
                }
                book->live_orders.erase(loc_it);
            }
        }

        emitter.emit(TradeEvent{
            {},
            exec.instrument,
            exec.order_id,
            OrderId{0},
            maker_owner,
            ParticipantId{0},
            exec.execution_price,
            exec.executed_quantity,
            taker_side,
        });
        emitter.finish();
    }

    [[nodiscard]] EngineSnapshot snapshot() const;
    [[nodiscard]] EngineCheckpoint export_checkpoint() const;
    [[nodiscard]] bool check_invariants() const noexcept;
    [[nodiscard]] SequenceId last_seen_sequence() const noexcept { return last_seen_sequence_; }
    [[nodiscard]] std::uint64_t next_order_id() const noexcept { return next_order_id_; }
    [[nodiscard]] std::size_t live_order_count(InstrumentId inst) const noexcept;
    [[nodiscard]] ExecutionPriorityStatus classify_order_priority(
        InstrumentId inst,
        OrderId order_id) const noexcept;

private:
    struct RestingOrder {
        OrderId order_id{};
        ClientOrderId client_id{};
        ParticipantId owner{};
        Side side{Side::Buy};
        Price price{};
        Quantity orig_qty{};
        Quantity open_qty{};
    };

    struct PriceLevel {
        std::list<RestingOrder> orders{};
        Quantity total_open_qty{0};
    };

    struct OrderLocator {
        Side side{Side::Buy};
        Price price{};
        std::list<RestingOrder>::iterator iter{};
    };

    using BidBook = std::map<Price, PriceLevel, std::greater<Price>>;
    using AskBook = std::map<Price, PriceLevel, std::less<Price>>;

    struct InstrumentBook {
        InstrumentConfig config{};
        BidBook bids{};
        AskBook asks{};
        std::unordered_map<OrderId, OrderLocator> live_orders{};
    };

    template <EventSink Sink>
    class CommandEmitter {
    public:
        CommandEmitter(SequenceId seq, Sink& sink) noexcept : seq_(seq), sink_(sink) {}

        template <class Ev>
        void emit(Ev ev) noexcept {
            ev.header = EventHeader{seq_, EventIndex{next_idx_++}};
            sink_.on_event(Event{ev});
        }

        void finish() noexcept {
            sink_.on_event(Event{CommandCompleteEvent{EventHeader{seq_, EventIndex{next_idx_++}}}});
        }

    private:
        SequenceId seq_;
        std::uint64_t next_idx_{0};
        Sink& sink_;
    };

    struct MatchResult {
        std::uint64_t remaining{0};
        bool stopped_by_stp{false};
    };

    explicit V1Engine(EngineConfig validated_config);

    [[nodiscard]] InstrumentBook* find_book(InstrumentId id) noexcept;
    [[nodiscard]] const InstrumentBook* find_book(InstrumentId id) const noexcept;

    [[nodiscard]] static constexpr bool price_crosses(
        Side incoming_side,
        Price effective_limit,
        Price resting_price) noexcept {
        return (incoming_side == Side::Buy)
                   ? (resting_price <= effective_limit)
                   : (resting_price >= effective_limit);
    }

    template <class OppBook>
    [[nodiscard]] static bool fok_preflight_book(
        const OppBook& opp_book,
        Side incoming_side,
        ParticipantId owner,
        Price effective_limit,
        std::uint64_t needed_qty) noexcept {
        std::uint64_t available = 0;
        for (const auto& [level_price, level] : opp_book) {
            if (!price_crosses(incoming_side, effective_limit, level_price)) {
                break;
            }
            for (const auto& maker : level.orders) {
                if (available >= needed_qty) {
                    return true;
                }
                if (maker.owner == owner) {
                    return false;
                }
                const std::uint64_t deficit = needed_qty - available;
                available += (maker.open_qty.value >= deficit) ? deficit : maker.open_qty.value;
                if (available >= needed_qty) {
                    return true;
                }
            }
        }
        return available >= needed_qty;
    }

    [[nodiscard]] static bool fok_preflight(
        const InstrumentBook& book,
        Side incoming_side,
        ParticipantId owner,
        Price effective_limit,
        std::uint64_t needed_qty) noexcept {
        if (incoming_side == Side::Buy) {
            return fok_preflight_book(book.asks, incoming_side, owner, effective_limit, needed_qty);
        }
        return fok_preflight_book(book.bids, incoming_side, owner, effective_limit, needed_qty);
    }

    // O(1) exact full-book capacity preflight for Limit GTC orders (ADR-003).
    [[nodiscard]] static bool has_capacity_for_gtc(
        const InstrumentBook& book,
        Side incoming_side,
        Price limit_price) noexcept {
        if (book.live_orders.size() < book.config.max_live_orders) {
            return true;
        }
        if (incoming_side == Side::Buy) {
            if (book.asks.empty()) {
                return false;
            }
            return price_crosses(Side::Buy, limit_price, book.asks.begin()->first);
        }
        if (book.bids.empty()) {
            return false;
        }
        return price_crosses(Side::Sell, limit_price, book.bids.begin()->first);
    }

    template <class OppBook, EventSink Sink>
    MatchResult match_against_book(
        InstrumentBook& book,
        OppBook& opp_book,
        Side incoming_side,
        OrderId taker_id,
        ParticipantId taker_owner,
        Price effective_limit,
        std::uint64_t qty,
        CommandEmitter<Sink>& emitter) noexcept {
        MatchResult result{qty, false};

        while (result.remaining > 0 && !opp_book.empty()) {
            auto level_it = opp_book.begin();
            const Price level_price = level_it->first;
            if (!price_crosses(incoming_side, effective_limit, level_price)) {
                break;
            }

            PriceLevel& level = level_it->second;
            RestingOrder& maker = level.orders.front();
            if (maker.owner == taker_owner) {
                result.stopped_by_stp = true;
                break;
            }

            const std::uint64_t fill = std::min(result.remaining, maker.open_qty.value);
            result.remaining -= fill;
            maker.open_qty.value -= fill;
            level.total_open_qty.value -= fill;

            const OrderId maker_id = maker.order_id;
            const ParticipantId maker_owner = maker.owner;
            const bool maker_exhausted = (maker.open_qty.value == 0);

            if (maker_exhausted) {
                book.live_orders.erase(maker_id);
                level.orders.pop_front();
                if (level.orders.empty()) {
                    opp_book.erase(level_it);
                }
            }

            emitter.emit(TradeEvent{
                {},
                book.config.id,
                maker_id,
                taker_id,
                maker_owner,
                taker_owner,
                level_price,
                Quantity{fill},
                incoming_side,
            });
        }

        return result;
    }

    template <EventSink Sink>
    MatchResult match_incoming(
        InstrumentBook& book,
        Side incoming_side,
        OrderId taker_id,
        ParticipantId taker_owner,
        Price effective_limit,
        std::uint64_t qty,
        CommandEmitter<Sink>& emitter) noexcept {
        if (incoming_side == Side::Buy) {
            return match_against_book(
                book, book.asks, incoming_side, taker_id, taker_owner, effective_limit, qty, emitter);
        }
        return match_against_book(
            book, book.bids, incoming_side, taker_id, taker_owner, effective_limit, qty, emitter);
    }

    static void rest_order(InstrumentBook& book, const RestingOrder& ord) noexcept {
        if (ord.side == Side::Buy) {
            PriceLevel& lvl = book.bids[ord.price];
            lvl.orders.push_back(ord);
            lvl.total_open_qty.value += ord.open_qty.value;
            auto it = std::prev(lvl.orders.end());
            book.live_orders.emplace(ord.order_id, OrderLocator{Side::Buy, ord.price, it});
        } else {
            PriceLevel& lvl = book.asks[ord.price];
            lvl.orders.push_back(ord);
            lvl.total_open_qty.value += ord.open_qty.value;
            auto it = std::prev(lvl.orders.end());
            book.live_orders.emplace(ord.order_id, OrderLocator{Side::Sell, ord.price, it});
        }
    }

    static void remove_order(
        InstrumentBook& book,
        std::unordered_map<OrderId, OrderLocator>::iterator loc_it) noexcept {
        const OrderLocator loc = loc_it->second;
        const std::uint64_t open_qty = loc.iter->open_qty.value;
        if (loc.side == Side::Buy) {
            auto lvl_it = book.bids.find(loc.price);
            lvl_it->second.total_open_qty.value -= open_qty;
            lvl_it->second.orders.erase(loc.iter);
            if (lvl_it->second.orders.empty()) {
                book.bids.erase(lvl_it);
            }
        } else {
            auto lvl_it = book.asks.find(loc.price);
            lvl_it->second.total_open_qty.value -= open_qty;
            lvl_it->second.orders.erase(loc.iter);
            if (lvl_it->second.orders.empty()) {
                book.asks.erase(lvl_it);
            }
        }
        book.live_orders.erase(loc_it);
    }

    template <EventSink Sink>
    static void emit_rejected_for_command(
        const Command& cmd,
        RejectReason reason,
        CommandEmitter<Sink>& emitter) noexcept {
        std::visit(
            [&](const auto& c) noexcept {
                using T = std::decay_t<decltype(c)>;
                if constexpr (std::is_same_v<T, NewOrderCommand>) {
                    emitter.emit(RejectedEvent{
                        {}, c.instrument, c.owner, c.client_id, OrderId{0}, reason});
                } else {
                    emitter.emit(RejectedEvent{
                        {}, c.instrument, c.owner, ClientOrderId{0}, c.order_id, reason});
                }
            },
            cmd);
    }

    template <EventSink Sink>
    void handle_command(const NewOrderCommand& cmd, CommandEmitter<Sink>& emitter) noexcept {
        auto reject = [&](RejectReason r) noexcept {
            emitter.emit(RejectedEvent{
                {}, cmd.instrument, cmd.owner, cmd.client_id, OrderId{0}, r});
        };

        InstrumentBook* book = find_book(cmd.instrument);
        if (book == nullptr) {
            reject(RejectReason::UnknownInstrument);
            return;
        }
        if (!is_valid_id(cmd.owner)) {
            reject(RejectReason::InvalidOwner);
            return;
        }
        if (!is_valid_side(cmd.side)) {
            reject(RejectReason::InvalidSide);
            return;
        }
        if (!is_valid_order_type(cmd.type)) {
            reject(RejectReason::InvalidOrderType);
            return;
        }
        if (!is_valid_tif(cmd.tif)) {
            reject(RejectReason::InvalidTimeInForce);
            return;
        }
        // Type/TIF compatibility strictly precedes price rules (MATCHING_RULES.md §4.1).
        if (cmd.type == OrderType::Market && cmd.tif == TimeInForce::GTC) {
            reject(RejectReason::InvalidTimeInForce);
            return;
        }

        const InstrumentConfig& cfg = book->config;
        if (cmd.type == OrderType::Market) {
            if (cmd.price.value != 0) {
                reject(RejectReason::InvalidMarketPrice);
                return;
            }
        } else {
            if (cmd.price < cfg.min_price || cmd.price > cfg.max_price) {
                reject(RejectReason::PriceOutOfRange);
                return;
            }
        }

        if (cmd.quantity < cfg.min_quantity || cmd.quantity > cfg.max_quantity) {
            reject(RejectReason::QuantityOutOfRange);
            return;
        }

        const Price effective_limit =
            (cmd.type == OrderType::Limit)
                ? cmd.price
                : ((cmd.side == Side::Buy) ? cfg.max_price : cfg.min_price);

        if (cmd.tif == TimeInForce::FOK) {
            if (!fok_preflight(*book, cmd.side, cmd.owner, effective_limit, cmd.quantity.value)) {
                reject(RejectReason::FokInsufficientLiquidity);
                return;
            }
        } else if (cmd.tif == TimeInForce::GTC) {
            if (!has_capacity_for_gtc(*book, cmd.side, cmd.price)) {
                reject(RejectReason::InstrumentCapacityFull);
                return;
            }
        }

        const OrderId oid{next_order_id_++};
        emitter.emit(AcceptedEvent{
            {},
            cmd.instrument,
            oid,
            cmd.client_id,
            cmd.owner,
            cmd.side,
            cmd.type,
            cmd.tif,
            cmd.price,
            cmd.quantity,
        });

        const MatchResult res = match_incoming(
            *book, cmd.side, oid, cmd.owner, effective_limit, cmd.quantity.value, emitter);

        if (res.remaining == 0) {
            return;
        }
        if (res.stopped_by_stp) {
            emitter.emit(CancelledEvent{
                {},
                cmd.instrument,
                oid,
                cmd.client_id,
                cmd.owner,
                Quantity{res.remaining},
                CancelReason::SelfTradePrevention,
            });
            return;
        }
        if (cmd.tif == TimeInForce::GTC) {
            rest_order(
                *book,
                RestingOrder{
                    oid,
                    cmd.client_id,
                    cmd.owner,
                    cmd.side,
                    cmd.price,
                    cmd.quantity,
                    Quantity{res.remaining},
                });
            emitter.emit(RestedEvent{
                {},
                cmd.instrument,
                oid,
                cmd.client_id,
                cmd.owner,
                cmd.side,
                cmd.price,
                Quantity{res.remaining},
            });
            return;
        }

        emitter.emit(CancelledEvent{
            {},
            cmd.instrument,
            oid,
            cmd.client_id,
            cmd.owner,
            Quantity{res.remaining},
            CancelReason::Unfilled,
        });
    }

    template <EventSink Sink>
    void handle_command(const CancelCommand& cmd, CommandEmitter<Sink>& emitter) noexcept {
        auto reject = [&](RejectReason r) noexcept {
            emitter.emit(RejectedEvent{
                {}, cmd.instrument, cmd.owner, ClientOrderId{0}, cmd.order_id, r});
        };

        InstrumentBook* book = find_book(cmd.instrument);
        if (book == nullptr) {
            reject(RejectReason::UnknownInstrument);
            return;
        }
        if (!is_valid_id(cmd.owner)) {
            reject(RejectReason::InvalidOwner);
            return;
        }
        const auto loc_it = book->live_orders.find(cmd.order_id);
        if (!is_valid_id(cmd.order_id) || loc_it == book->live_orders.end()) {
            reject(RejectReason::OrderNotFound);
            return;
        }

        const RestingOrder& resting = *loc_it->second.iter;
        if (resting.owner != cmd.owner) {
            reject(RejectReason::UnauthorizedOwner);
            return;
        }

        const ClientOrderId cid = resting.client_id;
        const Quantity cancelled_qty = resting.open_qty;
        remove_order(*book, loc_it);

        emitter.emit(CancelledEvent{
            {},
            cmd.instrument,
            cmd.order_id,
            cid,
            cmd.owner,
            cancelled_qty,
            CancelReason::UserRequested,
        });
    }

    template <EventSink Sink>
    void handle_command(const ModifyCommand& cmd, CommandEmitter<Sink>& emitter) noexcept {
        auto reject = [&](RejectReason r) noexcept {
            emitter.emit(RejectedEvent{
                {}, cmd.instrument, cmd.owner, ClientOrderId{0}, cmd.order_id, r});
        };

        InstrumentBook* book = find_book(cmd.instrument);
        if (book == nullptr) {
            reject(RejectReason::UnknownInstrument);
            return;
        }
        if (!is_valid_id(cmd.owner)) {
            reject(RejectReason::InvalidOwner);
            return;
        }
        const auto loc_it = book->live_orders.find(cmd.order_id);
        if (!is_valid_id(cmd.order_id) || loc_it == book->live_orders.end()) {
            reject(RejectReason::OrderNotFound);
            return;
        }

        RestingOrder& resting = *loc_it->second.iter;
        if (resting.owner != cmd.owner) {
            reject(RejectReason::UnauthorizedOwner);
            return;
        }

        const InstrumentConfig& cfg = book->config;
        if (cmd.new_price < cfg.min_price || cmd.new_price > cfg.max_price) {
            reject(RejectReason::PriceOutOfRange);
            return;
        }
        if (cmd.new_open_quantity < cfg.min_quantity || cmd.new_open_quantity > cfg.max_quantity) {
            reject(RejectReason::QuantityOutOfRange);
            return;
        }
        if (cmd.new_price == resting.price && cmd.new_open_quantity == resting.open_qty) {
            reject(RejectReason::ModifyNoChange);
            return;
        }

        // Path A: Only same-price strict quantity reduction preserves OrderId and FIFO priority.
        if (cmd.new_price == resting.price && cmd.new_open_quantity < resting.open_qty) {
            const Quantity old_open = resting.open_qty;
            const std::uint64_t delta = old_open.value - cmd.new_open_quantity.value;
            resting.open_qty = cmd.new_open_quantity;
            if (resting.side == Side::Buy) {
                book->bids.find(resting.price)->second.total_open_qty.value -= delta;
            } else {
                book->asks.find(resting.price)->second.total_open_qty.value -= delta;
            }
            emitter.emit(ReducedEvent{
                {},
                cmd.instrument,
                resting.order_id,
                resting.client_id,
                resting.owner,
                resting.price,
                old_open,
                cmd.new_open_quantity,
            });
            return;
        }

        // Path B: Atomic replacement (fresh OrderId, preserved ClientOrderId, lost priority).
        const OrderId old_oid = resting.order_id;
        const ClientOrderId cid = resting.client_id;
        const ParticipantId owner = resting.owner;
        const Side side = resting.side;
        const Price old_price = resting.price;
        const Quantity old_open = resting.open_qty;

        remove_order(*book, loc_it);

        const OrderId new_oid{next_order_id_++};
        emitter.emit(ReplacedEvent{
            {},
            cmd.instrument,
            old_oid,
            new_oid,
            cid,
            owner,
            side,
            old_price,
            cmd.new_price,
            old_open,
            cmd.new_open_quantity,
        });

        const MatchResult res = match_incoming(
            *book, side, new_oid, owner, cmd.new_price, cmd.new_open_quantity.value, emitter);

        if (res.remaining == 0) {
            return;
        }
        if (res.stopped_by_stp) {
            emitter.emit(CancelledEvent{
                {},
                cmd.instrument,
                new_oid,
                cid,
                owner,
                Quantity{res.remaining},
                CancelReason::SelfTradePrevention,
            });
            return;
        }

        rest_order(
            *book,
            RestingOrder{
                new_oid,
                cid,
                owner,
                side,
                cmd.new_price,
                cmd.new_open_quantity,
                Quantity{res.remaining},
            });
        emitter.emit(RestedEvent{
            {},
            cmd.instrument,
            new_oid,
            cid,
            owner,
            side,
            cmd.new_price,
            Quantity{res.remaining},
        });
    }

    std::vector<InstrumentBook> books_{};
    std::unordered_map<InstrumentId, std::size_t> instrument_index_{};
    SequenceId last_seen_sequence_{0};
    std::uint64_t next_order_id_{1};
};

struct V1EngineCreateResult {
    ConfigValidationResult validation{};
    std::optional<V1Engine> engine{};

    [[nodiscard]] bool ok() const noexcept { return validation.ok() && engine.has_value(); }
};

static_assert(MatchingEngine<V1Engine, NullSink>);
static_assert(MatchingEngine<V1Engine, VectorSink>);
static_assert(MatchingEngine<V1Engine, StreamValidatorSink<VectorSink>>);
static_assert(ReplayMatchingEngine<V1Engine, NullSink>);
static_assert(ReplayMatchingEngine<V1Engine, StreamValidatorSink<VectorSink>>);

}  // namespace astrax
