#pragma once

#include "astrax/bitmap.hpp"
#include "astrax/checkpoint.hpp"
#include "astrax/commands.hpp"
#include "astrax/config.hpp"
#include "astrax/engine_contract.hpp"
#include "astrax/events.hpp"
#include "astrax/flat_order_map.hpp"
#include "astrax/sink.hpp"
#include "astrax/slab_pool.hpp"
#include "astrax/snapshot.hpp"
#include "astrax/types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace astrax {

struct PriceLevelHead {
    Quantity total_open_qty{0};
    std::uint32_t head{kNullNode};
    std::uint32_t tail{kNullNode};
};
static_assert(sizeof(PriceLevelHead) == 16);

// Policy 1 (Default): Pre-allocated zero-tombstone open-addressed flat hash map.
// Guarantees strictly ZERO dynamic allocations on the hot path.
class FlatOrderMapPolicy {
public:
    static constexpr std::uint32_t kNotFound = FlatUint64Map::kNotFound;

    explicit FlatOrderMapPolicy(std::size_t max_entries = 0) : map_(max_entries) {}

    [[nodiscard]] std::size_t size() const noexcept { return map_.size(); }
    [[nodiscard]] std::uint32_t find(std::uint64_t key) const noexcept { return map_.find(key); }
    void insert(std::uint64_t key, std::uint32_t value) noexcept { map_.insert(key, value); }
    bool erase(std::uint64_t key) noexcept { return map_.erase(key); }
    [[nodiscard]] bool check_invariants() const noexcept { return map_.check_invariants(); }

private:
    FlatUint64Map map_;
};

// Policy 2 (Experiment): std::unordered_map reserved up front for A/B benchmarking
// against FlatOrderMapPolicy (Blueprint v2 Review §10).
class StdOrderMapPolicy {
public:
    static constexpr std::uint32_t kNotFound = std::numeric_limits<std::uint32_t>::max();

    explicit StdOrderMapPolicy(std::size_t max_entries = 0) {
        map_.max_load_factor(0.5F);
        map_.reserve(max_entries);
    }

    [[nodiscard]] std::size_t size() const noexcept { return map_.size(); }
    [[nodiscard]] std::uint32_t find(std::uint64_t key) const noexcept {
        const auto it = map_.find(key);
        return (it == map_.end()) ? kNotFound : it->second;
    }
    void insert(std::uint64_t key, std::uint32_t value) noexcept { map_[key] = value; }
    bool erase(std::uint64_t key) noexcept { return map_.erase(key) > 0U; }
    [[nodiscard]] bool check_invariants() const noexcept { return true; }

private:
    std::unordered_map<std::uint64_t, std::uint32_t> map_;
};

template <class OrderMapPolicy>
struct V2EngineCreateResult;

// Milestone 2 High-Performance Matching Engine:
//   - 3-level 64-ary occupancy bitmap (up to 262,144 price levels, O(1) best bid/ask)
//   - Direct-indexed 16-byte price level array with intrusive doubly-linked FIFO queues
//   - Per-instrument fixed-capacity 64-byte cache-line-aligned order slab pool
//   - Zero heap allocations on apply() and apply_external_execution() under FlatOrderMapPolicy
template <class OrderMapPolicy = FlatOrderMapPolicy>
class V2EngineImpl {
public:
    [[nodiscard]] static V2EngineCreateResult<OrderMapPolicy> create(EngineConfig config) {
        V2EngineCreateResult<OrderMapPolicy> result;
        result.validation = validate_engine_config(config);
        if (!result.validation.ok()) {
            return result;
        }
        result.engine.emplace(V2EngineImpl(std::move(config)));
        return result;
    }

    [[nodiscard]] static V2EngineCreateResult<OrderMapPolicy> from_checkpoint(
        EngineConfig config,
        const EngineCheckpoint& checkpoint) {
        V2EngineCreateResult<OrderMapPolicy> result;
        result.validation = validate_engine_config(config);
        if (!result.validation.ok()) {
            return result;
        }
        if (!validate_checkpoint_for_config(config, checkpoint)) {
            return result;
        }

        V2EngineImpl eng(std::move(config));
        eng.last_seen_sequence_ = checkpoint.last_seen_sequence;
        eng.next_order_id_ = checkpoint.next_order_id;

        for (std::size_t i = 0; i < checkpoint.snapshot.instruments.size(); ++i) {
            InstrumentBook& book = eng.books_[i];
            const InstrumentConfig& cfg = book.config;
            const InstrumentSnapshot& is = checkpoint.snapshot.instruments[i];
            for (const auto& o : is.bids) {
                const std::uint32_t p_idx = price_to_bitmap_index(cfg, o.price);
                push_back_order(book, o.order_id, o.client_id, o.owner, Side::Buy,
                                o.price, p_idx, o.orig_qty, o.open_qty);
            }
            for (const auto& o : is.asks) {
                const std::uint32_t p_idx = price_to_bitmap_index(cfg, o.price);
                push_back_order(book, o.order_id, o.client_id, o.owner, Side::Sell,
                                o.price, p_idx, o.orig_qty, o.open_qty);
            }
        }

        result.engine.emplace(std::move(eng));
        return result;
    }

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

        const std::uint32_t node_idx =
            is_valid_id(exec.order_id) ? book->live_orders.find(exec.order_id.value)
                                       : OrderMapPolicy::kNotFound;
        if (node_idx == OrderMapPolicy::kNotFound) {
            emitter.emit(RejectedEvent{
                {}, exec.instrument, ParticipantId{0}, ClientOrderId{0}, exec.order_id,
                RejectReason::OrderNotFound});
            emitter.finish();
            return;
        }

        OrderNode& resting = book->pool[node_idx];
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
        PriceLevelHead& lvl = (resting.side == Side::Buy)
                                  ? book->bid_levels[resting.price_index]
                                  : book->ask_levels[resting.price_index];
        lvl.total_open_qty.value -= fill;

        if (resting.open_qty.value == 0) {
            unlink_zero_qty_node(*book, node_idx);
            book->live_orders.erase(exec.order_id.value);
            book->pool.deallocate(node_idx);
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

    [[nodiscard]] EngineSnapshot snapshot() const {
        EngineSnapshot snap;
        snap.instruments.reserve(books_.size());
        for (const auto& book : books_) {
            InstrumentSnapshot is;
            is.instrument = book.config.id;

            // Descending Bids
            for (std::uint32_t idx = book.bid_bitmap.find_max();
                 idx != OccupancyBitmap::kInvalidIndex;
                 idx = book.bid_bitmap.find_prev_below(idx)) {
                std::uint32_t cur = book.bid_levels[idx].head;
                while (cur != kNullNode) {
                    const OrderNode& ord = book.pool[cur];
                    is.bids.push_back(SnapshotOrder{
                        ord.price,
                        ord.order_id,
                        ord.client_id,
                        ord.owner,
                        ord.orig_qty,
                        ord.open_qty,
                    });
                    cur = ord.next;
                }
            }

            // Ascending Asks
            for (std::uint32_t idx = book.ask_bitmap.find_min();
                 idx != OccupancyBitmap::kInvalidIndex;
                 idx = book.ask_bitmap.find_next_above(idx)) {
                std::uint32_t cur = book.ask_levels[idx].head;
                while (cur != kNullNode) {
                    const OrderNode& ord = book.pool[cur];
                    is.asks.push_back(SnapshotOrder{
                        ord.price,
                        ord.order_id,
                        ord.client_id,
                        ord.owner,
                        ord.orig_qty,
                        ord.open_qty,
                    });
                    cur = ord.next;
                }
            }

            snap.instruments.push_back(std::move(is));
        }
        return snap;
    }

    [[nodiscard]] EngineCheckpoint export_checkpoint() const {
        return EngineCheckpoint{last_seen_sequence_, next_order_id_, snapshot()};
    }

    [[nodiscard]] bool check_invariants() const noexcept {
        if (!instrument_index_.check_invariants()) {
            return false;
        }
        for (const auto& book : books_) {
            const InstrumentConfig& cfg = book.config;
            if (!book.bid_bitmap.check_invariants() ||
                !book.ask_bitmap.check_invariants() ||
                !book.pool.check_invariants() ||
                !book.live_orders.check_invariants()) {
                return false;
            }
            if (book.pool.live_count() != book.live_orders.size() ||
                book.pool.live_count() > cfg.max_live_orders) {
                return false;
            }

            const std::uint32_t best_bid = book.bid_bitmap.find_max();
            const std::uint32_t best_ask = book.ask_bitmap.find_min();
            if (best_bid != OccupancyBitmap::kInvalidIndex &&
                best_ask != OccupancyBitmap::kInvalidIndex &&
                best_bid >= best_ask) {
                return false;
            }

            std::uint32_t counted = 0;
            auto verify_side = [&](const OccupancyBitmap& bm,
                                   const std::vector<PriceLevelHead>& levels,
                                   Side expected_side) noexcept -> bool {
                for (std::uint32_t i = 0; i < book.num_levels; ++i) {
                    const PriceLevelHead& lvl = levels[i];
                    const bool bit = bm.test(i);
                    if (lvl.head == kNullNode) {
                        if (bit || lvl.tail != kNullNode || lvl.total_open_qty.value != 0) {
                            return false;
                        }
                        continue;
                    }
                    if (!bit || lvl.tail == kNullNode) {
                        return false;
                    }

                    const Price expected_price{
                        static_cast<std::int64_t>(static_cast<std::uint64_t>(cfg.min_price.value) + i)};
                    std::uint64_t sum = 0;
                    std::uint32_t prev = kNullNode;
                    std::uint32_t cur = lvl.head;
                    while (cur != kNullNode) {
                        if (cur >= book.pool.capacity() || counted > book.pool.capacity()) {
                            return false;
                        }
                        const OrderNode& ord = book.pool[cur];
                        if (!ord.active || ord.prev != prev || ord.side != expected_side ||
                            ord.price_index != i || ord.price != expected_price) {
                            return false;
                        }
                        if (!is_valid_id(ord.order_id) || !is_valid_id(ord.owner)) {
                            return false;
                        }
                        if (ord.open_qty.value == 0 || ord.open_qty > ord.orig_qty ||
                            ord.orig_qty > cfg.max_quantity) {
                            return false;
                        }
                        if (book.live_orders.find(ord.order_id.value) != cur) {
                            return false;
                        }
                        sum += ord.open_qty.value;
                        ++counted;
                        prev = cur;
                        cur = ord.next;
                    }
                    if (prev != lvl.tail || sum != lvl.total_open_qty.value) {
                        return false;
                    }
                }
                return true;
            };

            if (!verify_side(book.bid_bitmap, book.bid_levels, Side::Buy) ||
                !verify_side(book.ask_bitmap, book.ask_levels, Side::Sell)) {
                return false;
            }
            if (counted != book.pool.live_count()) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] SequenceId last_seen_sequence() const noexcept { return last_seen_sequence_; }
    [[nodiscard]] std::uint64_t next_order_id() const noexcept { return next_order_id_; }

    [[nodiscard]] std::size_t live_order_count(InstrumentId inst) const noexcept {
        const InstrumentBook* book = find_book(inst);
        return (book == nullptr) ? 0U : book->pool.live_count();
    }

    [[nodiscard]] ExecutionPriorityStatus classify_order_priority(
        InstrumentId inst,
        OrderId order_id) const noexcept {
        const InstrumentBook* book = find_book(inst);
        if (book == nullptr || !is_valid_id(order_id)) {
            return ExecutionPriorityStatus::NotFound;
        }
        const std::uint32_t node_idx = book->live_orders.find(order_id.value);
        if (node_idx == OrderMapPolicy::kNotFound) {
            return ExecutionPriorityStatus::NotFound;
        }
        const OrderNode& node = book->pool[node_idx];
        if (node.side == Side::Buy) {
            const std::uint32_t best_idx = book->bid_bitmap.find_max();
            if (best_idx == OccupancyBitmap::kInvalidIndex || node.price_index != best_idx) {
                return ExecutionPriorityStatus::WorseThanBestPrice;
            }
            return (book->bid_levels[best_idx].head == node_idx)
                       ? ExecutionPriorityStatus::AtBestPriceFifoHead
                       : ExecutionPriorityStatus::AtBestPriceBehindHead;
        }
        const std::uint32_t best_idx = book->ask_bitmap.find_min();
        if (best_idx == OccupancyBitmap::kInvalidIndex || node.price_index != best_idx) {
            return ExecutionPriorityStatus::WorseThanBestPrice;
        }
        return (book->ask_levels[best_idx].head == node_idx)
                   ? ExecutionPriorityStatus::AtBestPriceFifoHead
                   : ExecutionPriorityStatus::AtBestPriceBehindHead;
    }

private:
    struct InstrumentBook {
        InstrumentConfig config{};
        std::uint32_t num_levels{0};
        OccupancyBitmap bid_bitmap{};
        OccupancyBitmap ask_bitmap{};
        std::vector<PriceLevelHead> bid_levels{};
        std::vector<PriceLevelHead> ask_levels{};
        OrderSlabPool pool{};
        OrderMapPolicy live_orders{};

        explicit InstrumentBook(InstrumentConfig cfg)
            : config(std::move(cfg)),
              num_levels(price_level_count(config)),
              bid_bitmap(num_levels),
              ask_bitmap(num_levels),
              bid_levels(num_levels),
              ask_levels(num_levels),
              pool(config.max_live_orders),
              live_orders(config.max_live_orders) {}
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

    explicit V2EngineImpl(EngineConfig validated_config)
        : instrument_index_(validated_config.instruments.size()) {
        books_.reserve(validated_config.instruments.size());
        for (std::size_t i = 0; i < validated_config.instruments.size(); ++i) {
            const InstrumentId id = validated_config.instruments[i].id;
            books_.emplace_back(std::move(validated_config.instruments[i]));
            instrument_index_.insert(id.value, static_cast<std::uint32_t>(i));
        }
    }

    [[nodiscard]] InstrumentBook* find_book(InstrumentId id) noexcept {
        const std::uint32_t idx = instrument_index_.find(id.value);
        return (idx == FlatUint64Map::kNotFound) ? nullptr : &books_[idx];
    }

    [[nodiscard]] const InstrumentBook* find_book(InstrumentId id) const noexcept {
        const std::uint32_t idx = instrument_index_.find(id.value);
        return (idx == FlatUint64Map::kNotFound) ? nullptr : &books_[idx];
    }

    [[nodiscard]] static bool fok_preflight(
        const InstrumentBook& book,
        Side incoming_side,
        ParticipantId owner,
        std::uint32_t limit_idx,
        std::uint64_t needed_qty) noexcept {
        std::uint64_t available = 0;

        if (incoming_side == Side::Buy) {
            for (std::uint32_t idx = book.ask_bitmap.find_min();
                 idx != OccupancyBitmap::kInvalidIndex && idx <= limit_idx;
                 idx = book.ask_bitmap.find_next_above(idx)) {
                std::uint32_t cur = book.ask_levels[idx].head;
                while (cur != kNullNode) {
                    if (available >= needed_qty) {
                        return true;
                    }
                    const OrderNode& maker = book.pool[cur];
                    if (maker.owner == owner) {
                        return false;
                    }
                    const std::uint64_t deficit = needed_qty - available;
                    available += (maker.open_qty.value >= deficit) ? deficit : maker.open_qty.value;
                    if (available >= needed_qty) {
                        return true;
                    }
                    cur = maker.next;
                }
            }
            return available >= needed_qty;
        }

        for (std::uint32_t idx = book.bid_bitmap.find_max();
             idx != OccupancyBitmap::kInvalidIndex && idx >= limit_idx;
             idx = book.bid_bitmap.find_prev_below(idx)) {
            std::uint32_t cur = book.bid_levels[idx].head;
            while (cur != kNullNode) {
                if (available >= needed_qty) {
                    return true;
                }
                const OrderNode& maker = book.pool[cur];
                if (maker.owner == owner) {
                    return false;
                }
                const std::uint64_t deficit = needed_qty - available;
                available += (maker.open_qty.value >= deficit) ? deficit : maker.open_qty.value;
                if (available >= needed_qty) {
                    return true;
                }
                cur = maker.next;
            }
        }
        return available >= needed_qty;
    }

    // O(1) exact full-book capacity preflight for Limit GTC orders (ADR-003).
    [[nodiscard]] static bool has_capacity_for_gtc(
        const InstrumentBook& book,
        Side incoming_side,
        std::uint32_t limit_idx) noexcept {
        if (!book.pool.full()) {
            return true;
        }
        if (incoming_side == Side::Buy) {
            const std::uint32_t best_ask = book.ask_bitmap.find_min();
            return best_ask != OccupancyBitmap::kInvalidIndex && best_ask <= limit_idx;
        }
        const std::uint32_t best_bid = book.bid_bitmap.find_max();
        return best_bid != OccupancyBitmap::kInvalidIndex && best_bid >= limit_idx;
    }

    static void push_back_order(
        InstrumentBook& book,
        OrderId oid,
        ClientOrderId cid,
        ParticipantId owner,
        Side side,
        Price price,
        std::uint32_t price_idx,
        Quantity orig_qty,
        Quantity open_qty) noexcept {
        const std::uint32_t node_idx = book.pool.allocate();
        OrderNode& node = book.pool[node_idx];
        node.order_id = oid;
        node.client_id = cid;
        node.owner = owner;
        node.price = price;
        node.orig_qty = orig_qty;
        node.open_qty = open_qty;
        node.price_index = price_idx;
        node.side = side;

        PriceLevelHead& lvl =
            (side == Side::Buy) ? book.bid_levels[price_idx] : book.ask_levels[price_idx];
        node.prev = lvl.tail;
        node.next = kNullNode;
        if (lvl.tail != kNullNode) {
            book.pool[lvl.tail].next = node_idx;
        } else {
            lvl.head = node_idx;
            if (side == Side::Buy) {
                book.bid_bitmap.set(price_idx);
            } else {
                book.ask_bitmap.set(price_idx);
            }
        }
        lvl.tail = node_idx;
        lvl.total_open_qty.value += open_qty.value;
        book.live_orders.insert(oid.value, node_idx);
    }

    // Unlinks node whose open_qty has already been subtracted from level.total_open_qty.
    static void unlink_zero_qty_node(InstrumentBook& book, std::uint32_t node_idx) noexcept {
        OrderNode& node = book.pool[node_idx];
        const std::uint32_t p_idx = node.price_index;
        PriceLevelHead& lvl =
            (node.side == Side::Buy) ? book.bid_levels[p_idx] : book.ask_levels[p_idx];

        if (node.prev != kNullNode) {
            book.pool[node.prev].next = node.next;
        } else {
            lvl.head = node.next;
        }
        if (node.next != kNullNode) {
            book.pool[node.next].prev = node.prev;
        } else {
            lvl.tail = node.prev;
        }

        if (lvl.head == kNullNode) {
            if (node.side == Side::Buy) {
                book.bid_bitmap.clear(p_idx);
            } else {
                book.ask_bitmap.clear(p_idx);
            }
        }
    }

    static void remove_resting_node(InstrumentBook& book, std::uint32_t node_idx) noexcept {
        OrderNode& node = book.pool[node_idx];
        const std::uint32_t p_idx = node.price_index;
        PriceLevelHead& lvl =
            (node.side == Side::Buy) ? book.bid_levels[p_idx] : book.ask_levels[p_idx];
        lvl.total_open_qty.value -= node.open_qty.value;
        const OrderId oid = node.order_id;
        unlink_zero_qty_node(book, node_idx);
        book.live_orders.erase(oid.value);
        book.pool.deallocate(node_idx);
    }

    template <EventSink Sink>
    MatchResult match_incoming(
        InstrumentBook& book,
        Side incoming_side,
        OrderId taker_id,
        ParticipantId taker_owner,
        std::uint32_t limit_idx,
        std::uint64_t qty,
        CommandEmitter<Sink>& emitter) noexcept {
        MatchResult result{qty, false};
        const bool is_buy = (incoming_side == Side::Buy);
        OccupancyBitmap& opp_bm = is_buy ? book.ask_bitmap : book.bid_bitmap;
        std::vector<PriceLevelHead>& opp_levels = is_buy ? book.ask_levels : book.bid_levels;

        while (result.remaining > 0) {
            const std::uint32_t best_idx = is_buy ? opp_bm.find_min() : opp_bm.find_max();
            if (best_idx == OccupancyBitmap::kInvalidIndex) {
                break;
            }
            if (is_buy ? (best_idx > limit_idx) : (best_idx < limit_idx)) {
                break;
            }

            PriceLevelHead& lvl = opp_levels[best_idx];
            const std::uint32_t maker_idx = lvl.head;
            OrderNode& maker = book.pool[maker_idx];
            if (maker.owner == taker_owner) {
                result.stopped_by_stp = true;
                break;
            }

            const std::uint64_t fill = std::min(result.remaining, maker.open_qty.value);
            result.remaining -= fill;
            maker.open_qty.value -= fill;
            lvl.total_open_qty.value -= fill;

            const OrderId maker_id = maker.order_id;
            const ParticipantId maker_owner = maker.owner;
            const Price exec_price = maker.price;
            const bool maker_exhausted = (maker.open_qty.value == 0);

            if (maker_exhausted) {
                unlink_zero_qty_node(book, maker_idx);
                book.live_orders.erase(maker_id.value);
                book.pool.deallocate(maker_idx);
            }

            emitter.emit(TradeEvent{
                {},
                book.config.id,
                maker_id,
                taker_id,
                maker_owner,
                taker_owner,
                exec_price,
                Quantity{fill},
                incoming_side,
            });
        }

        return result;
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
        const std::uint32_t limit_idx = price_to_bitmap_index(cfg, effective_limit);

        if (cmd.tif == TimeInForce::FOK) {
            if (!fok_preflight(*book, cmd.side, cmd.owner, limit_idx, cmd.quantity.value)) {
                reject(RejectReason::FokInsufficientLiquidity);
                return;
            }
        } else if (cmd.tif == TimeInForce::GTC) {
            if (!has_capacity_for_gtc(*book, cmd.side, limit_idx)) {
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
            *book, cmd.side, oid, cmd.owner, limit_idx, cmd.quantity.value, emitter);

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
            push_back_order(
                *book,
                oid,
                cmd.client_id,
                cmd.owner,
                cmd.side,
                cmd.price,
                limit_idx,
                cmd.quantity,
                Quantity{res.remaining});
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
        const std::uint32_t node_idx =
            is_valid_id(cmd.order_id) ? book->live_orders.find(cmd.order_id.value)
                                      : OrderMapPolicy::kNotFound;
        if (node_idx == OrderMapPolicy::kNotFound) {
            reject(RejectReason::OrderNotFound);
            return;
        }

        const OrderNode& resting = book->pool[node_idx];
        if (resting.owner != cmd.owner) {
            reject(RejectReason::UnauthorizedOwner);
            return;
        }

        const ClientOrderId cid = resting.client_id;
        const Quantity cancelled_qty = resting.open_qty;
        remove_resting_node(*book, node_idx);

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
        const std::uint32_t node_idx =
            is_valid_id(cmd.order_id) ? book->live_orders.find(cmd.order_id.value)
                                      : OrderMapPolicy::kNotFound;
        if (node_idx == OrderMapPolicy::kNotFound) {
            reject(RejectReason::OrderNotFound);
            return;
        }

        OrderNode& resting = book->pool[node_idx];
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

        // Path A: Same-price strict quantity reduction preserves OrderId and FIFO priority.
        if (cmd.new_price == resting.price && cmd.new_open_quantity < resting.open_qty) {
            const Quantity old_open = resting.open_qty;
            const std::uint64_t delta = old_open.value - cmd.new_open_quantity.value;
            resting.open_qty = cmd.new_open_quantity;
            PriceLevelHead& lvl = (resting.side == Side::Buy)
                                      ? book->bid_levels[resting.price_index]
                                      : book->ask_levels[resting.price_index];
            lvl.total_open_qty.value -= delta;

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

        remove_resting_node(*book, node_idx);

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

        const std::uint32_t new_price_idx = price_to_bitmap_index(cfg, cmd.new_price);
        const MatchResult res = match_incoming(
            *book, side, new_oid, owner, new_price_idx, cmd.new_open_quantity.value, emitter);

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

        push_back_order(
            *book,
            new_oid,
            cid,
            owner,
            side,
            cmd.new_price,
            new_price_idx,
            cmd.new_open_quantity,
            Quantity{res.remaining});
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
    FlatUint64Map instrument_index_{};
    SequenceId last_seen_sequence_{0};
    std::uint64_t next_order_id_{1};
};

template <class OrderMapPolicy>
struct V2EngineCreateResult {
    ConfigValidationResult validation{};
    std::optional<V2EngineImpl<OrderMapPolicy>> engine{};

    [[nodiscard]] bool ok() const noexcept { return validation.ok() && engine.has_value(); }
};

using V2Engine = V2EngineImpl<FlatOrderMapPolicy>;
using V2EngineStdMap = V2EngineImpl<StdOrderMapPolicy>;

static_assert(MatchingEngine<V2Engine, NullSink>);
static_assert(MatchingEngine<V2Engine, VectorSink>);
static_assert(MatchingEngine<V2Engine, StreamValidatorSink<VectorSink>>);
static_assert(ReplayMatchingEngine<V2Engine, NullSink>);
static_assert(ReplayMatchingEngine<V2Engine, StreamValidatorSink<VectorSink>>);
static_assert(MatchingEngine<V2EngineStdMap, NullSink>);
static_assert(ReplayMatchingEngine<V2EngineStdMap, StreamValidatorSink<VectorSink>>);

}  // namespace astrax
