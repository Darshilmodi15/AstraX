#include "astrax/checkpoint.hpp"
#include "astrax/journal.hpp"
#include "astrax/v1_engine.hpp"
#include "astrax/v2_engine.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <random>
#include <string_view>
#include <vector>

namespace {

using namespace astrax;

int g_failures = 0;

void check(bool cond, std::string_view expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] test_m5_checkpoint_recovery.cpp:" << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

EngineConfig make_config() {
    EngineConfig cfg;
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{1}, "AAPL", Price{100}, Price{140}, Quantity{1}, Quantity{500}, 128});
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{2}, "MSFT", Price{200}, Price{240}, Quantity{1}, Quantity{500}, 128});
    return cfg;
}

std::vector<Command> generate_commands(
    const EngineConfig& cfg,
    std::uint64_t start_seq,
    std::size_t count,
    std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::vector<Command> cmds;
    cmds.reserve(count);
    std::uint64_t est_oid = 1;
    for (std::size_t i = 0; i < count; ++i) {
        const SequenceId seq{start_seq + i};
        const auto& ic = cfg.instruments[rng() % cfg.instruments.size()];
        const ParticipantId owner{1 + (rng() % 6)};
        const std::uint64_t span =
            static_cast<std::uint64_t>(ic.max_price.value - ic.min_price.value) + 1ULL;
        const std::uint64_t roll = rng() % 100;

        if (est_oid > 4 && roll < 22) {
            const std::uint64_t win = std::min<std::uint64_t>(est_oid, 40);
            const std::uint64_t oid = (est_oid - win) + 1 + (rng() % win);
            cmds.emplace_back(CancelCommand{seq, ic.id, owner, OrderId{oid}});
        } else if (est_oid > 4 && roll < 42) {
            const std::uint64_t win = std::min<std::uint64_t>(est_oid, 40);
            const std::uint64_t oid = (est_oid - win) + 1 + (rng() % win);
            const Price p{ic.min_price.value + static_cast<std::int64_t>(rng() % span)};
            const Quantity q{1 + (rng() % 30)};
            cmds.emplace_back(ModifyCommand{seq, ic.id, owner, OrderId{oid}, p, q});
            ++est_oid;
        } else {
            const Side side = (rng() % 2 == 0) ? Side::Buy : Side::Sell;
            const OrderType type = (rng() % 10 < 2) ? OrderType::Market : OrderType::Limit;
            TimeInForce tif = TimeInForce::GTC;
            const std::uint64_t r = rng() % 10;
            if (r < 5) tif = TimeInForce::GTC;
            else if (r < 8) tif = TimeInForce::IOC;
            else tif = TimeInForce::FOK;

            const Price price = (type == OrderType::Market)
                                    ? Price{0}
                                    : Price{ic.min_price.value +
                                            static_cast<std::int64_t>(rng() % span)};
            const Quantity qty{1 + (rng() % 30)};
            cmds.emplace_back(NewOrderCommand{
                seq, ic.id, owner, ClientOrderId{i % 3 == 0 ? 0 : (10000 + i)},
                side, type, tif, price, qty});
            ++est_oid;
        }
    }
    return cmds;
}

void test_checkpoint_plus_incremental_journal_recovery() {
    const auto tmp_dir = std::filesystem::temp_directory_path() / "astrax_m5_checkpoint_tests";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);
    const auto cp_path = tmp_dir / "state_6000.chk";
    const auto jrn_path = tmp_dir / "commands.jrn";

    const EngineConfig cfg = make_config();
    const auto all_cmds = generate_commands(cfg, 1, 12000, 0xC4EC4001ULL);

    // 1. Run uninterrupted reference V2Engine across all 12,000 commands;
    //    take atomic checkpoint at command 6,000 and record commands 1..10,000 to journal.
    auto ref_v2 = V2Engine::create(cfg);
    CHECK(ref_v2.ok());
    BinaryJournalWriter jrn_writer;
    CHECK(jrn_writer.open_or_create(jrn_path, JournalStreamKind::CommandStream,
                                    DurabilityMode::Buffered) == JournalStatus::Ok);

    NullSink null_sink;
    VectorSink post_10k_ref_events;
    EngineSnapshot snap_at_10k;
    std::uint64_t next_oid_at_10k = 0;

    for (std::size_t i = 0; i < 12000; ++i) {
        if (i < 10000) {
            CHECK(jrn_writer.append_command(all_cmds[i]) == JournalStatus::Ok);
            ref_v2.engine->apply(all_cmds[i], null_sink);
        } else {
            ref_v2.engine->apply(all_cmds[i], post_10k_ref_events);
        }

        if (i == 5999) {
            const EngineCheckpoint cp = ref_v2.engine->export_checkpoint();
            CHECK(cp.last_seen_sequence == SequenceId{6000});
            CHECK(write_checkpoint(cp_path, cp, /*sync_to_disk=*/true) == JournalStatus::Ok);
        }
        if (i == 9999) {
            snap_at_10k = ref_v2.engine->snapshot();
            next_oid_at_10k = ref_v2.engine->next_order_id();
        }
    }
    CHECK(jrn_writer.sync() == JournalStatus::Ok);
    jrn_writer.close();

    // Simulate crash by appending 9 torn bytes to command journal tail!
    {
        std::ofstream f(jrn_path, std::ios::binary | std::ios::app);
        const char torn[9] = {'\x18', '\x00', '\x00', '\x00', '\x01', '\x00', '\x00', '\x00', 'X'};
        f.write(torn, sizeof(torn));
    }

    // 2. Recover BOTH V2Engine AND V1Engine incrementally from checkpoint(6000) + journal delta(6001..10000)
    std::optional<V2Engine> rec_v2;
    const auto res_v2 = recover_engine_from_checkpoint_and_journal<V2Engine>(
        cfg, cp_path, jrn_path, rec_v2, null_sink, JournalReadOptions{true, false, true});
    CHECK(res_v2.ok());
    CHECK(res_v2.checkpoint_sequence == 6000U);
    CHECK(res_v2.skipped_checkpointed_commands == 6000U);
    CHECK(res_v2.replayed_delta_commands == 4000U);
    CHECK(res_v2.truncated_tail_bytes == 9U);
    CHECK(rec_v2.has_value());
    CHECK(rec_v2->check_invariants());
    CHECK(rec_v2->last_seen_sequence() == SequenceId{10000});
    CHECK(rec_v2->next_order_id() == next_oid_at_10k);
    CHECK(rec_v2->snapshot() == snap_at_10k);

    std::optional<V1Engine> rec_v1;
    const auto res_v1 = recover_engine_from_checkpoint_and_journal<V1Engine>(
        cfg, cp_path, jrn_path, rec_v1, null_sink, JournalReadOptions{true, false, true});
    CHECK(res_v1.ok());
    CHECK(rec_v1.has_value());
    CHECK(rec_v1->check_invariants());
    CHECK(rec_v1->snapshot() == snap_at_10k);

    // 3. Continue processing commands 10,001..12,000 on recovered V2Engine and V1Engine:
    //    MUST match uninterrupted reference engine event-for-event and final snapshot!
    VectorSink post_10k_rec_v2_events;
    VectorSink post_10k_rec_v1_events;
    for (std::size_t i = 10000; i < 12000; ++i) {
        rec_v2->apply(all_cmds[i], post_10k_rec_v2_events);
        rec_v1->apply(all_cmds[i], post_10k_rec_v1_events);
    }
    CHECK(post_10k_rec_v2_events.events() == post_10k_ref_events.events());
    CHECK(post_10k_rec_v1_events.events() == post_10k_ref_events.events());
    CHECK(rec_v2->snapshot() == ref_v2.engine->snapshot());
    CHECK(rec_v1->snapshot() == ref_v2.engine->snapshot());
    CHECK(rec_v2->check_invariants() && rec_v1->check_invariants());

    // 4. Corrupt 1 bit inside checkpoint file -> MUST fail CRC32 check!
    {
        std::fstream f(cp_path, std::ios::binary | std::ios::in | std::ios::out);
        f.seekg(24);
        char b = 0;
        f.read(&b, 1);
        b = static_cast<char>(static_cast<unsigned char>(b) ^ 0x80U);
        f.seekp(24);
        f.write(&b, 1);
    }
    const auto bad_cp = read_checkpoint(cp_path);
    CHECK(bad_cp.status == JournalStatus::CorruptRecord);

    std::filesystem::remove_all(tmp_dir);
    std::cout << "[M5 CHECKPOINT] Atomic CRC32 checkpoint (seq=6000) + 4,000-cmd incremental delta "
              << "recovery + 2,000 post-recovery cmds matched uninterrupted V1/V2 100%, "
              << "and 1-bit tamper detected.\n";
}

}  // namespace

int main() {
    test_checkpoint_plus_incremental_journal_recovery();

    if (g_failures != 0) {
        std::cerr << "Milestone 5 checkpoint tests FAILED with " << g_failures << " failure(s).\n";
        return 1;
    }
    std::cout << "Milestone 5 checkpoint & incremental recovery suite PASSED.\n";
    return 0;
}
