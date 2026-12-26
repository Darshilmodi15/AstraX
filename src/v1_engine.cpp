#include "astrax/v1_engine.hpp"

#include <utility>

namespace astrax {

V1EngineCreateResult V1Engine::create(EngineConfig config) {
    V1EngineCreateResult result;
    result.validation = validate_engine_config(config);
    if (!result.validation.ok()) {
        return result;
    }
    result.engine.emplace(V1Engine(std::move(config)));
    return result;
}

V1Engine::V1Engine(EngineConfig validated_config) {
    books_.reserve(validated_config.instruments.size());
    instrument_index_.reserve(validated_config.instruments.size());
    for (std::size_t i = 0; i < validated_config.instruments.size(); ++i) {
        InstrumentBook book;
        book.config = std::move(validated_config.instruments[i]);
        book.live_orders.reserve(std::min<std::size_t>(book.config.max_live_orders, 1024U));
        instrument_index_.emplace(book.config.id, i);
        books_.push_back(std::move(book));
    }
}

V1Engine::InstrumentBook* V1Engine::find_book(InstrumentId id) noexcept {
    const auto it = instrument_index_.find(id);
    if (it == instrument_index_.end()) {
        return nullptr;
    }
    return &books_[it->second];
}

const V1Engine::InstrumentBook* V1Engine::find_book(InstrumentId id) const noexcept {
    const auto it = instrument_index_.find(id);
    if (it == instrument_index_.end()) {
        return nullptr;
    }
    return &books_[it->second];
}

std::size_t V1Engine::live_order_count(InstrumentId inst) const noexcept {
    const InstrumentBook* book = find_book(inst);
    return (book == nullptr) ? 0U : book->live_orders.size();
}

EngineSnapshot V1Engine::snapshot() const {
    EngineSnapshot snap;
    snap.instruments.reserve(books_.size());
    for (const auto& book : books_) {
        InstrumentSnapshot is;
        is.instrument = book.config.id;
        for (const auto& [price, level] : book.bids) {
            for (const auto& ord : level.orders) {
                is.bids.push_back(SnapshotOrder{
                    ord.price,
                    ord.order_id,
                    ord.client_id,
                    ord.owner,
                    ord.orig_qty,
                    ord.open_qty,
                });
            }
        }
        for (const auto& [price, level] : book.asks) {
            for (const auto& ord : level.orders) {
                is.asks.push_back(SnapshotOrder{
                    ord.price,
                    ord.order_id,
                    ord.client_id,
                    ord.owner,
                    ord.orig_qty,
                    ord.open_qty,
                });
            }
        }
        snap.instruments.push_back(std::move(is));
    }
    return snap;
}

bool V1Engine::check_invariants() const noexcept {
    for (const auto& book : books_) {
        const InstrumentConfig& cfg = book.config;
        if (book.live_orders.size() > cfg.max_live_orders) {
            return false;
        }
        if (!book.bids.empty() && !book.asks.empty() &&
            book.bids.begin()->first >= book.asks.begin()->first) {
            return false;
        }

        std::size_t counted = 0;

        auto verify_side = [&](const auto& side_book, Side expected_side) noexcept -> bool {
            for (const auto& [lvl_price, level] : side_book) {
                if (level.orders.empty()) {
                    return false;
                }
                if (lvl_price < cfg.min_price || lvl_price > cfg.max_price) {
                    return false;
                }
                std::uint64_t sum = 0;
                for (auto it = level.orders.begin(); it != level.orders.end(); ++it) {
                    const RestingOrder& ord = *it;
                    if (!is_valid_id(ord.order_id) || !is_valid_id(ord.owner)) {
                        return false;
                    }
                    if (ord.side != expected_side || ord.price != lvl_price) {
                        return false;
                    }
                    if (ord.open_qty.value == 0 || ord.open_qty > ord.orig_qty ||
                        ord.orig_qty > cfg.max_quantity) {
                        return false;
                    }
                    const auto loc_it = book.live_orders.find(ord.order_id);
                    if (loc_it == book.live_orders.end()) {
                        return false;
                    }
                    if (loc_it->second.side != expected_side ||
                        loc_it->second.price != lvl_price ||
                        loc_it->second.iter != it) {
                        return false;
                    }
                    sum += ord.open_qty.value;
                    ++counted;
                }
                if (sum != level.total_open_qty.value) {
                    return false;
                }
            }
            return true;
        };

        if (!verify_side(book.bids, Side::Buy) || !verify_side(book.asks, Side::Sell)) {
            return false;
        }
        if (counted != book.live_orders.size()) {
            return false;
        }
    }
    return true;
}

}  // namespace astrax
