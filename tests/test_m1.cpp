#include "astrax/v1_engine.hpp"
#include "golden/golden_harness.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace {

using namespace astrax;

int g_failures = 0;

void check(bool cond, std::string_view expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] test_m1.cpp:" << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void test_all_golden_fixtures(const std::filesystem::path& fixtures_dir) {
    const auto loaded = golden::load_fixtures_from_directory(fixtures_dir);
    if (!loaded.ok) {
        for (const auto& err : loaded.errors) {
            std::cerr << "[GOLDEN LOAD FAIL] " << err << "\n";
        }
        ++g_failures;
        return;
    }

    CHECK(loaded.fixtures.size() >= 23);

    std::size_t passed_count = 0;
    for (const auto& fixture : loaded.fixtures) {
        auto created = V1Engine::create(fixture.config);
        CHECK(created.ok());
        if (!created.ok()) {
            continue;
        }
        V1Engine& engine = *created.engine;
        const auto res = golden::verify_fixture_against_engine(fixture, engine);
        if (!res.passed) {
            std::cerr << "[GOLDEN FAIL] " << res.fixture_name << ": " << res.failure_detail << "\n";
            ++g_failures;
            continue;
        }
        CHECK(engine.check_invariants());
        ++passed_count;
    }

    std::cout << "[M1 GOLDEN] Passed " << passed_count << "/" << loaded.fixtures.size()
              << " golden fixtures against V1Engine.\n";
}

void test_replay_external_execution() {
    EngineConfig cfg;
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{1}, "ABC", Price{90}, Price{110}, Quantity{1}, Quantity{1000}, 2});
    auto created = V1Engine::create(cfg);
    CHECK(created.ok());
    V1Engine& engine = *created.engine;

    VectorSink raw;
    StreamValidatorSink<VectorSink> sink(raw);

    // Rest two asks at the exact same price level 100: Order 1 (FIFO #1), Order 2 (FIFO #2).
    engine.apply(
        NewOrderCommand{
            SequenceId{1}, InstrumentId{1}, ParticipantId{10}, ClientOrderId{1001},
            Side::Sell, OrderType::Limit, TimeInForce::GTC, Price{100}, Quantity{50}},
        sink);
    engine.apply(
        NewOrderCommand{
            SequenceId{2}, InstrumentId{1}, ParticipantId{11}, ClientOrderId{1002},
            Side::Sell, OrderType::Limit, TimeInForce::GTC, Price{100}, Quantity{50}},
        sink);
    CHECK(engine.live_order_count(InstrumentId{1}) == 2);
    CHECK(engine.check_invariants());

    // Section 4.2 adversarial replay case: ITCH execution specifically fills Order 2 (FIFO #2),
    // NOT Order 1 (FIFO #1).
    raw.clear();
    engine.apply_external_execution(
        ExternalExecutionCommand{
            SequenceId{3}, InstrumentId{1}, OrderId{2}, Quantity{20}, Price{100}},
        sink);
    CHECK(sink.clean());
    CHECK(raw.events().size() == 2);
    CHECK(std::holds_alternative<TradeEvent>(raw.events()[0]));
    if (const auto* tr = std::get_if<TradeEvent>(&raw.events()[0])) {
        CHECK(tr->maker_id == OrderId{2});
        CHECK(tr->taker_id == OrderId{0});
        CHECK(tr->maker_owner == ParticipantId{11});
        CHECK(tr->taker_owner == ParticipantId{0});
        CHECK(tr->price == Price{100});
        CHECK(tr->quantity == Quantity{20});
        CHECK(tr->taker_side == Side::Buy);
    }
    CHECK(is_command_complete(raw.events()[1]));
    CHECK(engine.check_invariants());

    // Verify Order 1 is completely untouched at 50 and Order 2 is now 30.
    auto snap = engine.snapshot();
    CHECK(snap.instruments[0].asks.size() == 2);
    CHECK(snap.instruments[0].asks[0].order_id == OrderId{1});
    CHECK(snap.instruments[0].asks[0].open_qty == Quantity{50});
    CHECK(snap.instruments[0].asks[1].order_id == OrderId{2});
    CHECK(snap.instruments[0].asks[1].open_qty == Quantity{30});

    // Rejections on external execution: over-execution, zero quantity, out-of-band price, bad seq.
    raw.clear();
    engine.apply_external_execution(
        ExternalExecutionCommand{
            SequenceId{4}, InstrumentId{1}, OrderId{2}, Quantity{31}, Price{100}},
        sink);
    CHECK(std::holds_alternative<RejectedEvent>(raw.events()[0]));
    CHECK(std::get<RejectedEvent>(raw.events()[0]).reason == RejectReason::QuantityOutOfRange);

    raw.clear();
    engine.apply_external_execution(
        ExternalExecutionCommand{
            SequenceId{5}, InstrumentId{1}, OrderId{2}, Quantity{10}, Price{111}},
        sink);
    CHECK(std::holds_alternative<RejectedEvent>(raw.events()[0]));
    CHECK(std::get<RejectedEvent>(raw.events()[0]).reason == RejectReason::PriceOutOfRange);

    raw.clear();
    engine.apply_external_execution(
        ExternalExecutionCommand{
            SequenceId{5}, InstrumentId{1}, OrderId{2}, Quantity{10}, Price{100}},
        sink);
    CHECK(std::holds_alternative<RejectedEvent>(raw.events()[0]));
    CHECK(std::get<RejectedEvent>(raw.events()[0]).reason == RejectReason::InvalidSequence);

    // Exhaust Order 2 completely -> frees its capacity slot.
    raw.clear();
    engine.apply_external_execution(
        ExternalExecutionCommand{
            SequenceId{6}, InstrumentId{1}, OrderId{2}, Quantity{30}, Price{100}},
        sink);
    CHECK(sink.clean());
    CHECK(std::holds_alternative<TradeEvent>(raw.events()[0]));
    CHECK(engine.live_order_count(InstrumentId{1}) == 1);
    CHECK(engine.check_invariants());

    // Now Order 3 can rest into the freed slot.
    raw.clear();
    engine.apply(
        NewOrderCommand{
            SequenceId{7}, InstrumentId{1}, ParticipantId{12}, ClientOrderId{0},
            Side::Buy, OrderType::Limit, TimeInForce::GTC, Price{95}, Quantity{10}},
        sink);
    CHECK(sink.clean());
    CHECK(engine.live_order_count(InstrumentId{1}) == 2);
    CHECK(engine.check_invariants());
}

void test_invalid_wire_enums() {
    EngineConfig cfg;
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{1}, "ABC", Price{90}, Price{110}, Quantity{1}, Quantity{1000}, 10});
    auto created = V1Engine::create(cfg);
    CHECK(created.ok());
    V1Engine& engine = *created.engine;

    VectorSink raw;
    StreamValidatorSink<VectorSink> sink(raw);

    auto run = [&](NewOrderCommand cmd, RejectReason expected) {
        raw.clear();
        engine.apply(cmd, sink);
        CHECK(sink.clean());
        CHECK(raw.events().size() == 2);
        CHECK(std::holds_alternative<RejectedEvent>(raw.events()[0]));
        CHECK(std::get<RejectedEvent>(raw.events()[0]).reason == expected);
        CHECK(is_command_complete(raw.events()[1]));
    };

    run(NewOrderCommand{
            SequenceId{1}, InstrumentId{1}, ParticipantId{1}, ClientOrderId{1},
            static_cast<Side>(99), OrderType::Limit, TimeInForce::GTC, Price{100}, Quantity{10}},
        RejectReason::InvalidSide);
    run(NewOrderCommand{
            SequenceId{2}, InstrumentId{1}, ParticipantId{1}, ClientOrderId{2},
            Side::Buy, static_cast<OrderType>(99), TimeInForce::GTC, Price{100}, Quantity{10}},
        RejectReason::InvalidOrderType);
    run(NewOrderCommand{
            SequenceId{3}, InstrumentId{1}, ParticipantId{1}, ClientOrderId{3},
            Side::Buy, OrderType::Limit, static_cast<TimeInForce>(99), Price{100}, Quantity{10}},
        RejectReason::InvalidTimeInForce);
}

void run_fuzz_regime(
    std::string_view label,
    const EngineConfig& cfg,
    std::uint64_t seed,
    std::uint64_t participant_count,
    std::size_t command_count,
    bool verify_zero_mutation_on_reject,
    bool verify_replay_determinism) {
    auto created = V1Engine::create(cfg);
    CHECK(created.ok());
    if (!created.ok()) {
        return;
    }
    V1Engine& engine = *created.engine;

    std::mt19937_64 rng(seed);
    std::vector<Command> recorded_cmds;
    std::vector<Event> recorded_all_events;
    if (verify_replay_determinism) {
        recorded_cmds.reserve(command_count);
    }

    struct LiveOrderInfo {
        InstrumentId inst{};
        ParticipantId owner{};
    };
    std::unordered_map<std::uint64_t, LiveOrderInfo> tracked_live;
    std::vector<std::uint64_t> live_id_pool;

    VectorSink raw;
    StreamValidatorSink<VectorSink> sink(raw);

    std::uint64_t seq_val = 0;
    std::uint64_t total_trades = 0;
    std::uint64_t total_rejects = 0;

    for (std::size_t step = 0; step < command_count; ++step) {
        // Occasionally inject duplicate / zero sequence numbers (~2%).
        const std::uint64_t seq_roll = rng() % 100;
        SequenceId cmd_seq{};
        if (seq_roll == 0) {
            cmd_seq = SequenceId{0};
        } else if (seq_roll == 1 && seq_val > 0) {
            cmd_seq = SequenceId{seq_val};
        } else {
            ++seq_val;
            cmd_seq = SequenceId{seq_val};
        }

        const std::size_t inst_idx = static_cast<std::size_t>(rng() % cfg.instruments.size());
        const InstrumentConfig& ic = cfg.instruments[inst_idx];
        const std::uint64_t owner_id = 1 + (rng() % participant_count);
        const std::uint64_t action_roll = rng() % 100;

        Command cmd = NewOrderCommand{};
        if (!live_id_pool.empty() && action_roll < 22) {
            // Cancel an existing (or occasionally wrong-owner / already-dead) order
            const std::uint64_t pick = live_id_pool[rng() % live_id_pool.size()];
            const auto it = tracked_live.find(pick);
            InstrumentId c_inst = (it != tracked_live.end()) ? it->second.inst : ic.id;
            ParticipantId c_owner = (it != tracked_live.end() && (rng() % 5 != 0))
                                        ? it->second.owner
                                        : ParticipantId{owner_id};
            cmd = CancelCommand{cmd_seq, c_inst, c_owner, OrderId{pick}};
        } else if (!live_id_pool.empty() && action_roll < 48) {
            // Modify an existing order (reduce, no-op, increase, price change, or invalid)
            const std::uint64_t pick = live_id_pool[rng() % live_id_pool.size()];
            const auto it = tracked_live.find(pick);
            InstrumentId m_inst = (it != tracked_live.end()) ? it->second.inst : ic.id;
            ParticipantId m_owner = (it != tracked_live.end() && (rng() % 6 != 0))
                                        ? it->second.owner
                                        : ParticipantId{owner_id};
            const InstrumentConfig* mic = &ic;
            for (const auto& c : cfg.instruments) {
                if (c.id == m_inst) {
                    mic = &c;
                    break;
                }
            }
            const std::int64_t span = mic->max_price.value - mic->min_price.value + 1;
            const std::int64_t p =
                (rng() % 15 == 0)
                    ? (mic->max_price.value + 2)  // occasional out-of-range
                    : (mic->min_price.value + static_cast<std::int64_t>(rng() % static_cast<std::uint64_t>(span)));
            const std::uint64_t q = 1 + (rng() % std::min<std::uint64_t>(mic->max_quantity.value, 25));
            cmd = ModifyCommand{cmd_seq, m_inst, m_owner, OrderId{pick}, Price{p}, Quantity{q}};
        } else {
            // NewOrder across Limit/Market and GTC/IOC/FOK
            const Side side = (rng() % 2 == 0) ? Side::Buy : Side::Sell;
            const std::uint64_t type_roll = rng() % 10;
            const OrderType type = (type_roll < 2) ? OrderType::Market : OrderType::Limit;
            TimeInForce tif = TimeInForce::GTC;
            const std::uint64_t tif_roll = rng() % 10;
            if (tif_roll < 5) {
                tif = TimeInForce::GTC;
            } else if (tif_roll < 8) {
                tif = TimeInForce::IOC;
            } else {
                tif = TimeInForce::FOK;
            }
            const std::int64_t span = ic.max_price.value - ic.min_price.value + 1;
            std::int64_t price = 0;
            if (type == OrderType::Limit) {
                price = (rng() % 20 == 0)
                            ? (ic.min_price.value - 1)
                            : (ic.min_price.value +
                               static_cast<std::int64_t>(rng() % static_cast<std::uint64_t>(span)));
            } else {
                price = (rng() % 12 == 0) ? ic.min_price.value : 0;  // occasional invalid market price
            }
            const std::uint64_t qty =
                (rng() % 25 == 0)
                    ? 0
                    : (1 + (rng() % std::min<std::uint64_t>(ic.max_quantity.value, 25)));
            const std::uint64_t cid = (rng() % 4 == 0) ? 0 : (10000 + step);

            cmd = NewOrderCommand{
                cmd_seq, ic.id, ParticipantId{owner_id}, ClientOrderId{cid},
                side, type, tif, Price{price}, Quantity{qty}};
        }

        EngineSnapshot snap_before;
        if (verify_zero_mutation_on_reject) {
            snap_before = engine.snapshot();
        }

        if (verify_replay_determinism) {
            recorded_cmds.push_back(cmd);
        }

        raw.clear();
        engine.apply(cmd, sink);

        CHECK(sink.clean());
        CHECK(engine.check_invariants());

        const auto& evs = raw.events();
        CHECK(!evs.empty());
        CHECK(is_command_complete(evs.back()));

        if (verify_replay_determinism) {
            recorded_all_events.insert(recorded_all_events.end(), evs.begin(), evs.end());
        }

        if (std::holds_alternative<RejectedEvent>(evs.front())) {
            ++total_rejects;
            CHECK(evs.size() == 2);
            if (verify_zero_mutation_on_reject) {
                CHECK(engine.snapshot() == snap_before);
            }
            continue;
        }

        // Verify quantity conservation, zero self-trades, and track live order pool.
        std::uint64_t traded_qty = 0;
        std::uint64_t rested_qty = 0;
        std::uint64_t cancelled_qty = 0;

        for (const auto& ev : evs) {
            if (const auto* tr = std::get_if<TradeEvent>(&ev)) {
                ++total_trades;
                CHECK(tr->maker_owner != tr->taker_owner);
                CHECK(tr->quantity.value > 0);
                traded_qty += tr->quantity.value;
            } else if (const auto* rst = std::get_if<RestedEvent>(&ev)) {
                rested_qty += rst->quantity.value;
                tracked_live[rst->order_id.value] = LiveOrderInfo{rst->instrument, rst->owner};
                live_id_pool.push_back(rst->order_id.value);
            } else if (const auto* rep = std::get_if<ReplacedEvent>(&ev)) {
                tracked_live.erase(rep->old_order_id.value);
            } else if (const auto* can = std::get_if<CancelledEvent>(&ev)) {
                cancelled_qty += can->cancelled_quantity.value;
                if (can->reason == CancelReason::UserRequested) {
                    tracked_live.erase(can->order_id.value);
                }
            }
        }

        if (const auto* nc = std::get_if<NewOrderCommand>(&cmd)) {
            CHECK(std::holds_alternative<AcceptedEvent>(evs.front()));
            CHECK(traded_qty + rested_qty + cancelled_qty == nc->quantity.value);
            if (nc->tif == TimeInForce::FOK) {
                CHECK(traded_qty == nc->quantity.value);
                CHECK(rested_qty == 0);
                CHECK(cancelled_qty == 0);
            } else if (nc->tif == TimeInForce::IOC) {
                CHECK(rested_qty == 0);
            }
        } else if (const auto* mc = std::get_if<ModifyCommand>(&cmd)) {
            if (std::holds_alternative<ReplacedEvent>(evs.front())) {
                CHECK(traded_qty + rested_qty + cancelled_qty == mc->new_open_quantity.value);
            }
        }

        if (live_id_pool.size() > 512) {
            live_id_pool.clear();
            for (const auto& [oid, _] : tracked_live) {
                live_id_pool.push_back(oid);
            }
        }
    }

    if (verify_replay_determinism) {
        auto replay_created = V1Engine::create(cfg);
        CHECK(replay_created.ok());
        V1Engine& replay_engine = *replay_created.engine;
        VectorSink replay_raw;
        StreamValidatorSink<VectorSink> replay_sink(replay_raw);
        for (const auto& c : recorded_cmds) {
            replay_engine.apply(c, replay_sink);
        }
        CHECK(replay_sink.clean());
        CHECK(replay_raw.events() == recorded_all_events);
        CHECK(replay_engine.snapshot() == engine.snapshot());
    }

    std::cout << "[M1 FUZZ] " << label << ": " << command_count << " cmds, "
              << total_trades << " trades, " << total_rejects << " rejects — all invariants held.\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::filesystem::path fixtures_dir = "tests/golden/fixtures";
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--fixtures-dir" && i + 1 < argc) {
            fixtures_dir = argv[++i];
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            return 2;
        }
    }

    test_all_golden_fixtures(fixtures_dir);
    test_replay_external_execution();
    test_invalid_wire_enums();

    // Regime A: Ultra-tight capacity (max_live_orders=3), tight price band, 3 participants
    // maximizing STP + capacity preflight + FOK + replacement collisions, with zero-mutation-on-reject
    // and exact replay determinism checks.
    {
        EngineConfig cfg;
        cfg.instruments.push_back(InstrumentConfig{
            InstrumentId{1}, "TIGHT1", Price{100}, Price{104}, Quantity{1}, Quantity{100}, 3});
        cfg.instruments.push_back(InstrumentConfig{
            InstrumentId{2}, "TIGHT2", Price{200}, Price{204}, Quantity{1}, Quantity{100}, 3});
        run_fuzz_regime("regime_a_tight_capacity_stp", cfg, 0xA57A2026ULL, 3, 15000, true, true);
    }

    // Regime B: Multi-instrument broader stress
    {
        EngineConfig cfg;
        cfg.instruments.push_back(InstrumentConfig{
            InstrumentId{10}, "SYM1", Price{1000}, Price{1030}, Quantity{1}, Quantity{500}, 25});
        cfg.instruments.push_back(InstrumentConfig{
            InstrumentId{20}, "SYM2", Price{5000}, Price{5030}, Quantity{1}, Quantity{500}, 25});
        cfg.instruments.push_back(InstrumentConfig{
            InstrumentId{30}, "SYM3", Price{9000}, Price{9030}, Quantity{1}, Quantity{500}, 25});
        run_fuzz_regime("regime_b_multi_instrument", cfg, 0xCAFEBABE1234ULL, 8, 10000, false, true);
    }

    if (g_failures != 0) {
        std::cerr << "Milestone 1 tests FAILED with " << g_failures << " failure(s).\n";
        return 1;
    }

    std::cout << "Milestone 1 V1 reference engine suite PASSED.\n";
    return 0;
}
