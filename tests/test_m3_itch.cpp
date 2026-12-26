#include "astrax/itch50.hpp"
#include "astrax/itch_replay.hpp"
#include "astrax/v1_engine.hpp"
#include "astrax/v2_engine.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <random>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using namespace astrax;
using namespace astrax::itch;

int g_failures = 0;

void check(bool cond, std::string_view expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] test_m3_itch.cpp:" << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void test_itch50_binary_codec() {
    std::vector<std::uint8_t> stream;

    encode_system_event(stream, SystemEventMsg{0, 1, 34200000000000ULL, 'Q'});
    encode_stock_directory(stream, StockDirectoryMsg{14, 2, 34200000001000ULL, pad_stock_symbol("AAPL"), 100});
    encode_add_order(stream, AddOrderMsg{
        14, 3, 34200000002000ULL, 1000001ULL, Side::Buy, 500, pad_stock_symbol("AAPL"),
        3200000U, {}, false});
    encode_add_order(stream, AddOrderMsg{
        14, 4, 34200000003000ULL, 1000002ULL, Side::Sell, 300, pad_stock_symbol("AAPL"),
        3200500U, {'N', 'S', 'D', 'Q'}, true});
    encode_order_executed(stream, OrderExecutedMsg{
        14, 5, 34200000004000ULL, 1000001ULL, 100, 9001ULL, false, 'Y', 0});
    encode_order_executed(stream, OrderExecutedMsg{
        14, 6, 34200000005000ULL, 1000002ULL, 50, 9002ULL, true, 'Y', 3200400U});
    encode_order_cancel(stream, OrderCancelMsg{14, 7, 34200000006000ULL, 1000001ULL, 150});
    encode_order_replace(stream, OrderReplaceMsg{
        14, 8, 34200000007000ULL, 1000002ULL, 1000009ULL, 400, 3201000U});
    encode_order_delete(stream, OrderDeleteMsg{14, 9, 34200000008000ULL, 1000009ULL});

    // Add a non-book 'P' trade message (44 bytes) to confirm clean framing skip.
    std::vector<std::uint8_t> trade_p(44U, 0U);
    trade_p[0] = static_cast<std::uint8_t>('P');
    append_frame(stream, trade_p);

    std::vector<ItchMessage> decoded;
    // Test chunked streaming (7-byte arbitrary chunks!) to verify partial-frame reassembly.
    std::vector<std::uint8_t> accum;
    std::size_t pos = 0;
    while (pos < stream.size()) {
        const std::size_t step = std::min<std::size_t>(7U, stream.size() - pos);
        accum.insert(accum.end(), stream.begin() + static_cast<std::ptrdiff_t>(pos),
                     stream.begin() + static_cast<std::ptrdiff_t>(pos + step));
        pos += step;
        const bool at_eof = (pos == stream.size());
        const auto res = parse_framed_buffer(accum, at_eof, [&](const ItchMessage& m) {
            decoded.push_back(m);
            return true;
        });
        CHECK(!res.format_error);
        accum.erase(accum.begin(), accum.begin() + static_cast<std::ptrdiff_t>(res.bytes_consumed));
    }
    CHECK(accum.empty());
    CHECK(decoded.size() == 10U);

    // Spot-check exact decoded fields
    CHECK(std::holds_alternative<SystemEventMsg>(decoded[0]));
    CHECK(std::get<SystemEventMsg>(decoded[0]).event_code == 'Q');
    CHECK(std::get<SystemEventMsg>(decoded[0]).timestamp_ns == 34200000000000ULL);

    CHECK(std::holds_alternative<StockDirectoryMsg>(decoded[1]));
    CHECK(trim_stock_symbol(std::get<StockDirectoryMsg>(decoded[1]).stock) == "AAPL");
    CHECK(std::get<StockDirectoryMsg>(decoded[1]).stock_locate == 14U);

    CHECK(std::holds_alternative<AddOrderMsg>(decoded[2]));
    CHECK(!std::get<AddOrderMsg>(decoded[2]).has_mpid);
    CHECK(std::get<AddOrderMsg>(decoded[2]).price_4 == 3200000U);

    CHECK(std::holds_alternative<AddOrderMsg>(decoded[3]));
    CHECK(std::get<AddOrderMsg>(decoded[3]).has_mpid);
    CHECK(encode_mpid_participant(std::get<AddOrderMsg>(decoded[3]).mpid) != 0ULL);

    CHECK(std::holds_alternative<OrderExecutedMsg>(decoded[5]));
    CHECK(std::get<OrderExecutedMsg>(decoded[5]).has_explicit_price);
    CHECK(std::get<OrderExecutedMsg>(decoded[5]).execution_price_4 == 3200400U);

    CHECK(std::holds_alternative<OrderReplaceMsg>(decoded[7]));
    CHECK(std::get<OrderReplaceMsg>(decoded[7]).original_order_ref == 1000002ULL);
    CHECK(std::get<OrderReplaceMsg>(decoded[7]).new_order_ref == 1000009ULL);

    CHECK(std::holds_alternative<OtherMsg>(decoded[9]));
    CHECK(std::get<OtherMsg>(decoded[9]).msg_type == 'P');
    CHECK(std::get<OtherMsg>(decoded[9]).length == 44U);

    // Truncated trailing frame at EOF must report format_error
    std::vector<std::uint8_t> truncated = {0x00, 0x10, 'D', 0x00};
    const auto bad = parse_framed_buffer(truncated, true, [](const ItchMessage&) { return true; });
    CHECK(bad.format_error);
}

void test_adversarial_itch_replay_edge_cases() {
    EngineConfig cfg;
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{1}, "AAPL", Price{1}, Price{262144}, Quantity{1}, Quantity{1000000}, 1024});

    auto v1c = V1Engine::create(cfg);
    auto v2c = V2Engine::create(cfg);
    CHECK(v1c.ok() && v2c.ok());

    VectorSink ev1;
    VectorSink ev2;
    StreamValidatorSink<VectorSink> s1(ev1);
    StreamValidatorSink<VectorSink> s2(ev2);
    ItchReferenceBook ref_book(cfg);

    ItchReplayOptions opts{};
    opts.price_divisor = 100U;  // $0.01 ticks
    opts.lot_size = 1U;
    opts.owner_mode = ReplayOwnerMode::UniquePerOrder;

    ItchReplayAdapter<V1Engine, StreamValidatorSink<VectorSink>> ad1(cfg, *v1c.engine, opts, s1);
    ItchReplayAdapter<V2Engine, StreamValidatorSink<VectorSink>> ad2(cfg, *v2c.engine, opts, s2, &ref_book);

    auto send = [&](const ItchMessage& m) {
        ad1.on_message(m);
        ad2.on_message(m);
    };

    // Stock directory binds locate 14 -> AAPL
    send(StockDirectoryMsg{14, 1, 1000ULL, pad_stock_symbol("AAPL"), 100});

    // 1. Add two asks at exact same price $100.00 (1,000,000 Price(4) = 10,000 ticks):
    //    ref 101 (FIFO #1, qty 50) and ref 102 (FIFO #2, qty 50).
    send(AddOrderMsg{14, 2, 2000ULL, 101ULL, Side::Sell, 50, pad_stock_symbol("AAPL"), 1000000U, {}, false});
    send(AddOrderMsg{14, 3, 3000ULL, 102ULL, Side::Sell, 50, pad_stock_symbol("AAPL"), 1000000U, {}, false});

    // 2. Execute FIFO #2 (ref 102) directly via 'E' — MUST NOT touch FIFO #1 (ref 101)!
    //    Also verify execution priority audit detects it was behind FIFO head.
    send(OrderExecutedMsg{14, 4, 4000ULL, 102ULL, 20, 5001ULL, false, 'Y', 0});
    CHECK(ad2.stats().exec_at_best_price_behind_head == 1U);
    CHECK(ad2.stats().exec_at_best_price_fifo_head == 0U);

    // 3. Execute FIFO #2 with explicit price improvement 'C' at $99.99 (999,900 Price(4))
    send(OrderExecutedMsg{14, 5, 5000ULL, 102ULL, 10, 5002ULL, true, 'Y', 999900U});
    CHECK(ad2.stats().exec_at_best_price_behind_head == 2U);

    // 4. Partial cancel 'X' on FIFO #1 (ref 101): cancel 15 shares -> 35 remaining, keeps FIFO #1
    send(OrderCancelMsg{14, 6, 6000ULL, 101ULL, 15});

    // 5. Same-price identical-qty Replace 'U' on FIFO #1 (ref 101 -> ref 201, qty 35 @ $100.00):
    //    Per NASDAQ ITCH 5.0 spec, 'U' MUST lose priority and move behind ref 102!
    send(OrderReplaceMsg{14, 7, 7000ULL, 101ULL, 201ULL, 35, 1000000U});
    CHECK(ad2.stats().replace_same_price_noop_reset == 1U);
    {
        const auto mid_snap = v2c.engine->snapshot();
        CHECK(mid_snap.instruments[0].asks.size() == 2U);
        // ref 102 (qty 20) is now FIFO #1; ref 201 (qty 35) moved to back of queue (FIFO #2)!
        CHECK(mid_snap.instruments[0].asks[0].client_id == ClientOrderId{102ULL});
        CHECK(mid_snap.instruments[0].asks[0].open_qty == Quantity{20});
        CHECK(mid_snap.instruments[0].asks[1].client_id == ClientOrderId{201ULL});
        CHECK(mid_snap.instruments[0].asks[1].open_qty == Quantity{35});
    }

    // 6. Same-price smaller-qty Replace 'U' on current FIFO #1 (ref 102 -> ref 202, qty 20 -> 12):
    //    Per NASDAQ ITCH 5.0 spec, 'U' MUST lose priority and move behind ref 201!
    send(OrderReplaceMsg{14, 8, 8000ULL, 102ULL, 202ULL, 12, 1000000U});
    CHECK(ad2.stats().replace_same_price_decrease_reset == 1U);
    {
        const auto mid_snap = v2c.engine->snapshot();
        CHECK(mid_snap.instruments[0].asks.size() == 2U);
        // ref 201 (qty 35) is now FIFO #1; ref 202 (qty 12) moved to back of queue (FIFO #2)!
        CHECK(mid_snap.instruments[0].asks[0].client_id == ClientOrderId{201ULL});
        CHECK(mid_snap.instruments[0].asks[1].client_id == ClientOrderId{202ULL});
        CHECK(mid_snap.instruments[0].asks[1].open_qty == Quantity{12});
    }

    // Execute current FIFO #1 (ref 201) -> priority audit MUST record AtBestPriceFifoHead!
    send(OrderExecutedMsg{14, 8, 8500ULL, 201ULL, 5, 5003ULL, false, 'Y', 0});
    CHECK(ad2.stats().exec_at_best_price_fifo_head == 1U);

    // 7. Price-changing Replace 'U' on ref 201 -> ref 301 ($100.00 -> $100.05, qty 60) -> single atomic Modify!
    send(OrderReplaceMsg{14, 9, 9000ULL, 201ULL, 301ULL, 60, 1000500U});
    CHECK(ad2.stats().replace_via_atomic_modify == 1U);

    // 8. Stub quote ($199,999.99 -> out of band) and sub-penny quote ($100.0050) cleanly filtered
    send(AddOrderMsg{14, 10, 10000ULL, 901ULL, Side::Sell, 100, pad_stock_symbol("AAPL"), 1999999900U, {}, false});
    send(AddOrderMsg{14, 11, 11000ULL, 902ULL, Side::Buy, 100, pad_stock_symbol("AAPL"), 1000050U, {}, false});
    send(OrderDeleteMsg{14, 12, 12000ULL, 901ULL});
    send(OrderDeleteMsg{14, 13, 13000ULL, 902ULL});
    CHECK(ad2.stats().skipped_out_of_band_price == 1U);
    CHECK(ad2.stats().skipped_subtick_price == 1U);
    CHECK(ad2.stats().skipped_untracked_ref == 2U);

    // 9. Replace tracked order ref 301 out of band ($199,999.99) -> cleanly cancelled!
    send(OrderReplaceMsg{14, 14, 14000ULL, 301ULL, 302ULL, 60, 1999999900U});
    CHECK(ad2.stats().replaced_to_out_of_band_cancels == 1U);

    // 10. Add a bid at $99.50 with MPID attribution ('F')
    send(AddOrderMsg{14, 15, 15000ULL, 401ULL, Side::Buy, 80, pad_stock_symbol("AAPL"),
                     995000U, {'G', 'S', 'C', 'O'}, true});

    CHECK(s1.clean() && s2.clean());
    CHECK(ev1.events() == ev2.events());
    CHECK(v1c.engine->check_invariants() && v2c.engine->check_invariants());
    CHECK(v1c.engine->snapshot() == v2c.engine->snapshot());

    const auto parity = ref_book.verify_against_snapshot(v2c.engine->snapshot());
    if (!parity.ok) {
        std::cerr << "[PARITY FAIL] " << parity.diff << "\n";
    }
    CHECK(parity.ok);
    CHECK(v2c.engine->live_order_count(InstrumentId{1}) == 2U);
}

void test_mpid_preservation_mode() {
    EngineConfig cfg;
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{1}, "MSFT", Price{1}, Price{262144}, Quantity{1}, Quantity{1000000}, 128});
    auto v2c = V2Engine::create(cfg);
    CHECK(v2c.ok());

    NullSink sink;
    ItchReplayOptions opts{};
    opts.owner_mode = ReplayOwnerMode::PreserveMpidWhenPresent;

    ItchReplayAdapter<V2Engine, NullSink> ad(cfg, *v2c.engine, opts, sink);
    ad.on_message(StockDirectoryMsg{7, 1, 100ULL, pad_stock_symbol("MSFT"), 100});
    ad.on_message(AddOrderMsg{7, 2, 200ULL, 1ULL, Side::Buy, 100, pad_stock_symbol("MSFT"),
                              1720000U, {'N', 'S', 'D', 'Q'}, true});
    ad.on_message(AddOrderMsg{7, 3, 300ULL, 2ULL, Side::Sell, 100, pad_stock_symbol("MSFT"),
                              1720500U, {'N', 'S', 'D', 'Q'}, true});

    const auto snap = v2c.engine->snapshot();
    CHECK(snap.instruments[0].bids.size() == 1U);
    CHECK(snap.instruments[0].asks.size() == 1U);
    // Both 'F' orders from MPID "NSDQ" carry the exact same encoded ParticipantId!
    CHECK(snap.instruments[0].bids[0].owner == snap.instruments[0].asks[0].owner);
    CHECK(snap.instruments[0].bids[0].owner.value == encode_mpid_participant({'N', 'S', 'D', 'Q'}));
}

void test_synthetic_binary_stream_differential_replay() {
    EngineConfig cfg;
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{1}, "AAPL", Price{1}, Price{262144}, Quantity{1}, Quantity{1000000}, 4096});
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{2}, "MSFT", Price{1}, Price{262144}, Quantity{1}, Quantity{1000000}, 4096});
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{3}, "NVDA", Price{1}, Price{262144}, Quantity{1}, Quantity{1000000}, 4096});

    // Generate a realistic 10,000-message uncrossed binary ITCH 5.0 stream across 3 symbols + 1 noise symbol.
    std::vector<std::uint8_t> binary_feed;
    encode_system_event(binary_feed, SystemEventMsg{0, 1, 34200000000000ULL, 'Q'});
    encode_stock_directory(binary_feed, StockDirectoryMsg{10, 2, 34200000000100ULL, pad_stock_symbol("AAPL"), 100});
    encode_stock_directory(binary_feed, StockDirectoryMsg{20, 3, 34200000000200ULL, pad_stock_symbol("MSFT"), 100});
    encode_stock_directory(binary_feed, StockDirectoryMsg{30, 4, 34200000000300ULL, pad_stock_symbol("NVDA"), 100});
    encode_stock_directory(binary_feed, StockDirectoryMsg{99, 5, 34200000000400ULL, pad_stock_symbol("NOISE"), 100});

    struct LiveSimOrder {
        std::uint16_t locate;
        std::string sym;
        std::uint64_t ref;
        Side side;
        std::uint32_t price_4;
        std::uint32_t open_shares;
    };

    const std::array<std::uint16_t, 3> locates = {10, 20, 30};
    const std::array<std::string, 3> syms = {"AAPL", "MSFT", "NVDA"};
    // Keep bids strictly <= mid - 100 and asks strictly >= mid + 100 so synthetic stream is uncrossed.
    const std::array<std::uint32_t, 3> mids = {3200000U, 1720000U, 2450000U};

    std::vector<LiveSimOrder> live;
    std::mt19937_64 rng(0x17C45000ULL);
    std::uint64_t next_ref = 1000;
    std::uint64_t match_no = 1;

    for (std::size_t i = 0; i < 10000; ++i) {
        const std::uint64_t ts = 34200000001000ULL + i * 1000ULL;
        const std::uint64_t roll = rng() % 100;

        if (roll < 8) {
            // Unconfigured symbol noise
            encode_add_order(binary_feed, AddOrderMsg{
                99, 0, ts, next_ref++, Side::Buy, 100, pad_stock_symbol("NOISE"), 500000U, {}, false});
            continue;
        }

        if (live.empty() || roll < 52) {
            const std::size_t si = static_cast<std::size_t>(rng() % 3U);
            const Side side = (rng() % 2 == 0) ? Side::Buy : Side::Sell;
            const std::uint32_t offset_ticks = static_cast<std::uint32_t>(1 + (rng() % 40));
            const std::uint32_t px4 = (side == Side::Buy)
                                          ? (mids[si] - offset_ticks * 100U)
                                          : (mids[si] + offset_ticks * 100U);
            const std::uint32_t qty = static_cast<std::uint32_t>(10 + (rng() % 500));
            const std::uint64_t ref = next_ref++;
            const bool with_mpid = (rng() % 5 == 0);
            encode_add_order(binary_feed, AddOrderMsg{
                locates[si], 0, ts, ref, side, qty, pad_stock_symbol(syms[si]),
                px4, {'A', 'R', 'C', 'A'}, with_mpid});
            live.push_back(LiveSimOrder{locates[si], syms[si], ref, side, px4, qty});
        } else {
            const std::size_t idx = static_cast<std::size_t>(rng() % live.size());
            LiveSimOrder& o = live[idx];
            if (roll < 68) {
                // Execution ('E' or 'C') targeting arbitrary resting order
                const std::uint32_t exec = static_cast<std::uint32_t>(1 + (rng() % o.open_shares));
                const bool explicit_px = (rng() % 4 == 0);
                encode_order_executed(binary_feed, OrderExecutedMsg{
                    o.locate, 0, ts, o.ref, exec, match_no++, explicit_px, 'Y', o.price_4});
                o.open_shares -= exec;
                if (o.open_shares == 0) {
                    live[idx] = live.back();
                    live.pop_back();
                }
            } else if (roll < 78) {
                // Partial cancel ('X')
                if (o.open_shares > 1) {
                    const std::uint32_t can = static_cast<std::uint32_t>(1 + (rng() % (o.open_shares - 1)));
                    encode_order_cancel(binary_feed, OrderCancelMsg{o.locate, 0, ts, o.ref, can});
                    o.open_shares -= can;
                } else {
                    encode_order_delete(binary_feed, OrderDeleteMsg{o.locate, 0, ts, o.ref});
                    live[idx] = live.back();
                    live.pop_back();
                }
            } else if (roll < 90) {
                // Replace ('U') staying uncrossed
                const std::size_t si = (o.locate == 10) ? 0U : (o.locate == 20 ? 1U : 2U);
                const std::uint32_t offset_ticks = static_cast<std::uint32_t>(1 + (rng() % 40));
                const std::uint32_t new_px4 = (o.side == Side::Buy)
                                                  ? (mids[si] - offset_ticks * 100U)
                                                  : (mids[si] + offset_ticks * 100U);
                const std::uint32_t new_qty = static_cast<std::uint32_t>(10 + (rng() % 500));
                const std::uint64_t new_ref = next_ref++;
                encode_order_replace(binary_feed, OrderReplaceMsg{
                    o.locate, 0, ts, o.ref, new_ref, new_qty, new_px4});
                o.ref = new_ref;
                o.price_4 = new_px4;
                o.open_shares = new_qty;
            } else {
                // Delete ('D')
                encode_order_delete(binary_feed, OrderDeleteMsg{o.locate, 0, ts, o.ref});
                live[idx] = live.back();
                live.pop_back();
            }
        }
    }

    auto v1c = V1Engine::create(cfg);
    auto v2c = V2Engine::create(cfg);
    CHECK(v1c.ok() && v2c.ok());

    VectorSink ev1;
    VectorSink ev2;
    StreamValidatorSink<VectorSink> s1(ev1);
    StreamValidatorSink<VectorSink> s2(ev2);
    ItchReferenceBook ref_book(cfg);

    ItchReplayOptions opts{};
    ItchReplayAdapter<V1Engine, StreamValidatorSink<VectorSink>> ad1(cfg, *v1c.engine, opts, s1);
    ItchReplayAdapter<V2Engine, StreamValidatorSink<VectorSink>> ad2(cfg, *v2c.engine, opts, s2, &ref_book);

    const auto parsed = parse_framed_buffer(binary_feed, true, [&](const ItchMessage& m) {
        ad1.on_message(m);
        ad2.on_message(m);
        return true;
    });
    CHECK(!parsed.format_error);
    CHECK(parsed.bytes_consumed == binary_feed.size());
    CHECK(parsed.messages_decoded == 10005U);
    CHECK(s1.clean() && s2.clean());
    CHECK(ev1.events() == ev2.events());
    CHECK(v1c.engine->check_invariants() && v2c.engine->check_invariants());
    CHECK(v1c.engine->snapshot() == v2c.engine->snapshot());
    CHECK(ad2.stats().engine_rejects == 0U);
    CHECK(ad2.stats().unexpected_crosses_on_add == 0U);
    CHECK(ad2.stats().unexpected_crosses_on_replace == 0U);

    const auto parity = ref_book.verify_against_snapshot(v2c.engine->snapshot());
    if (!parity.ok) {
        std::cerr << "[SYNTH PARITY FAIL] " << parity.diff << "\n";
    }
    CHECK(parity.ok);

    std::cout << "[M3 ITCH] 10,005 synthetic ITCH 5.0 binary msgs replayed: "
              << ad2.stats().engine_commands_applied << " cmds, "
              << ad2.stats().engine_external_execs_applied << " external execs, "
              << "V1==V2==ItchReferenceBook 100% parity.\n";
}

}  // namespace

int main() {
    test_itch50_binary_codec();
    test_adversarial_itch_replay_edge_cases();
    test_mpid_preservation_mode();
    test_synthetic_binary_stream_differential_replay();

    if (g_failures != 0) {
        std::cerr << "Milestone 3 ITCH tests FAILED with " << g_failures << " failure(s).\n";
        return 1;
    }

    std::cout << "Milestone 3 ITCH 5.0 decoder & replay suite PASSED.\n";
    return 0;
}
