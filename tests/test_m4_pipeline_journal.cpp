#include "astrax/journal.hpp"
#include "astrax/pipeline.hpp"
#include "astrax/spsc_ring.hpp"
#include "astrax/v2_engine.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace astrax;

int g_failures = 0;

void check(bool cond, std::string_view expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] test_m4_pipeline_journal.cpp:" << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

EngineConfig make_test_config() {
    EngineConfig cfg;
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{1}, "ABC", Price{90}, Price{130}, Quantity{1}, Quantity{1000}, 256});
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{2}, "XYZ", Price{200}, Price{240}, Quantity{1}, Quantity{1000}, 256});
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
        const ParticipantId owner{1 + (rng() % 5)};
        const std::uint64_t span =
            static_cast<std::uint64_t>(ic.max_price.value - ic.min_price.value) + 1ULL;
        const std::uint64_t roll = rng() % 100;

        if (est_oid > 2 && roll < 20) {
            const std::uint64_t win = std::min<std::uint64_t>(est_oid, 32);
            const std::uint64_t oid = (est_oid - win) + 1 + (rng() % win);
            cmds.emplace_back(CancelCommand{seq, ic.id, owner, OrderId{oid}});
        } else if (est_oid > 2 && roll < 40) {
            const std::uint64_t win = std::min<std::uint64_t>(est_oid, 32);
            const std::uint64_t oid = (est_oid - win) + 1 + (rng() % win);
            const Price p{ic.min_price.value + static_cast<std::int64_t>(rng() % span)};
            const Quantity q{1 + (rng() % 40)};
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
            const Quantity qty{1 + (rng() % 40)};
            cmds.emplace_back(NewOrderCommand{
                seq, ic.id, owner, ClientOrderId{i % 3 == 0 ? 0 : (1000 + i)},
                side, type, tif, price, qty});
            ++est_oid;
        }
    }
    return cmds;
}

void test_spsc_ring_concurrent() {
    constexpr std::uint64_t kItems = 200000ULL;
    SpscRing<std::uint64_t> ring(8);
    CHECK(ring.capacity() == 8U);

    std::atomic<bool> consumer_ok{true};
    std::thread consumer([&]() {
        std::uint64_t expected = 1;
        while (expected <= kItems) {
            std::uint64_t val = 0;
            if (ring.try_pop(val)) {
                if (val != expected) {
                    consumer_ok.store(false, std::memory_order_relaxed);
                    return;
                }
                ++expected;
            } else {
                cpu_relax();
            }
        }
    });

    for (std::uint64_t v = 1; v <= kItems; ++v) {
        (void)ring.push_blocking(v);
    }
    consumer.join();
    CHECK(consumer_ok.load());
    CHECK(ring.empty());
}

void test_pipeline_tiny_ring_backpressure_and_batch_atomicity() {
    const EngineConfig cfg = make_test_config();
    auto v2_pipe = V2Engine::create(cfg);
    auto v2_ref = V2Engine::create(cfg);
    CHECK(v2_pipe.ok() && v2_ref.ok());

    // Build 20 resting asks at prices 100..119, then ONE buy sweeping all 20 (22 events!).
    std::vector<Command> cmds;
    for (std::uint64_t i = 0; i < 20; ++i) {
        cmds.emplace_back(NewOrderCommand{
            SequenceId{i + 1}, InstrumentId{1}, ParticipantId{10 + i}, ClientOrderId{100 + i},
            Side::Sell, OrderType::Limit, TimeInForce::GTC,
            Price{static_cast<std::int64_t>(100 + i)}, Quantity{10}});
    }
    // Sweeps all 20 asks -> emits Accepted + 20 Trades + CommandComplete = 22 events through 4-slot ring!
    cmds.emplace_back(NewOrderCommand{
        SequenceId{21}, InstrumentId{1}, ParticipantId{99}, ClientOrderId{999},
        Side::Buy, OrderType::Limit, TimeInForce::GTC, Price{120}, Quantity{200}});

    std::vector<Event> pipe_events;
    std::vector<std::size_t> batch_sizes;
    bool all_batches_valid = true;

    // Deliberately tiny outbound ring (4 slots) to force mid-command blocking backpressure!
    MatchingPipeline<V2Engine> pipeline(
        std::move(*v2_pipe.engine),
        PipelineConfig{/*inbound=*/8, /*outbound=*/4},
        [&](SequenceId seq, std::span<const Event> batch) {
            if (batch.empty() || !is_command_complete(batch.back())) {
                all_batches_valid = false;
            }
            for (std::size_t idx = 0; idx < batch.size(); ++idx) {
                const auto hdr = event_header(batch[idx]);
                if (hdr.sequence != seq || hdr.event_index.value != idx) {
                    all_batches_valid = false;
                }
            }
            batch_sizes.push_back(batch.size());
            pipe_events.insert(pipe_events.end(), batch.begin(), batch.end());
            // Artificial consumer delay on sweep command to guarantee ring-full backpressure
            if (seq.value == 20) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        });

    pipeline.start();
    for (const auto& cmd : cmds) {
        pipeline.submit_blocking(cmd);
    }
    pipeline.stop_and_drain();

    const PipelineStats st = pipeline.stats();
    CHECK(st.clean_shutdown);
    CHECK(all_batches_valid);
    CHECK(st.commands_submitted == 21U);
    CHECK(st.commands_matched == 21U);
    CHECK(st.commands_published == 21U);
    CHECK(st.outbound_backpressure_stalls > 0U);
    CHECK(batch_sizes.size() == 21U);
    CHECK(batch_sizes.back() == 22U);  // 1 Accepted + 20 Trades + 1 CommandComplete

    VectorSink ref_events;
    for (const auto& cmd : cmds) {
        v2_ref.engine->apply(cmd, ref_events);
    }
    CHECK(pipe_events == ref_events.events());
    CHECK(pipeline.snapshot() == v2_ref.engine->snapshot());
    CHECK(pipeline.engine().check_invariants());

    std::cout << "[M4 BACKPRESSURE] 22-event sweep through 4-slot outbound ring passed "
              << "(outbound_stalls=" << st.outbound_backpressure_stalls << ", 0 drops).\n";
}

void test_pipeline_concurrent_50k_parity() {
    const EngineConfig cfg = make_test_config();
    const auto cmds = generate_commands(cfg, 1, 50000, 0x919E5000ULL);

    auto v2_pipe = V2Engine::create(cfg);
    auto v2_ref = V2Engine::create(cfg);
    CHECK(v2_pipe.ok() && v2_ref.ok());

    std::vector<Event> pipe_events;
    pipe_events.reserve(150000);

    MatchingPipeline<V2Engine> pipeline(
        std::move(*v2_pipe.engine),
        PipelineConfig{256, 512},
        [&](SequenceId, std::span<const Event> batch) {
            pipe_events.insert(pipe_events.end(), batch.begin(), batch.end());
        });

    pipeline.start();
    for (const auto& c : cmds) {
        pipeline.submit_blocking(c);
    }
    pipeline.stop_and_drain();

    const PipelineStats st = pipeline.stats();
    CHECK(st.clean_shutdown);
    CHECK(st.commands_published == 50000U);

    VectorSink ref_sink;
    ref_sink.reserve(150000);
    for (const auto& c : cmds) {
        v2_ref.engine->apply(c, ref_sink);
    }

    CHECK(pipe_events == ref_sink.events());
    CHECK(pipeline.snapshot() == v2_ref.engine->snapshot());
    CHECK(pipeline.engine().check_invariants());

    std::cout << "[M4 PIPELINE] 50,000 concurrent commands matched synchronous V2Engine "
              << "(events=" << st.events_published << ", clean_shutdown=true).\n";
}

void test_journal_crc_and_crash_recovery() {
    // 1. Standard IEEE 802.3 CRC-32 test vector: "123456789" -> 0xCBF43926
    const std::string_view vec = "123456789";
    const std::uint32_t crc = crc32_ieee(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(vec.data()), vec.size()));
    CHECK(crc == 0xCBF43926U);

    const auto tmp_dir = std::filesystem::temp_directory_path() / "astrax_m4_journal_tests";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);
    const auto cmd_jrn_path = tmp_dir / "commands.jrn";
    const auto ev_jrn_path = tmp_dir / "events.jrn";

    const EngineConfig cfg = make_test_config();
    const auto part1_cmds = generate_commands(cfg, 1, 5000, 0xC0A54001ULL);
    const auto part2_cmds = generate_commands(cfg, 5001, 1000, 0xC0A54002ULL);

    auto live_v2 = V2Engine::create(cfg);
    CHECK(live_v2.ok());

    BinaryJournalWriter cmd_writer;
    BinaryJournalWriter ev_writer;
    CHECK(cmd_writer.open_or_create(cmd_jrn_path, JournalStreamKind::CommandStream,
                                    DurabilityMode::Buffered) == JournalStatus::Ok);
    CHECK(ev_writer.open_or_create(ev_jrn_path, JournalStreamKind::EventStream,
                                   DurabilityMode::Buffered) == JournalStatus::Ok);

    // Also test SyncPerBatch durability on first 5 commands (ensuring fsync path executes cleanly).
    BinaryJournalWriter sync_probe;
    const auto sync_path = tmp_dir / "sync_probe.jrn";
    CHECK(sync_probe.open_or_create(sync_path, JournalStreamKind::EventStream,
                                    DurabilityMode::SyncPerBatch) == JournalStatus::Ok);
    std::array<Event, 2> sync_batch = {
        Event{RejectedEvent{{SequenceId{1}, EventIndex{0}}, InstrumentId{1}, ParticipantId{0},
                            ClientOrderId{0}, OrderId{0}, RejectReason::InvalidOwner}},
        Event{CommandCompleteEvent{{SequenceId{1}, EventIndex{1}}}},
    };
    CHECK(sync_probe.append_event_batch(sync_batch) == JournalStatus::Ok);
    sync_probe.close();
    const auto sync_read = read_event_journal(sync_path);
    CHECK(sync_read.ok() && sync_read.events.size() == 2U);

    // Run 5,000 commands through pipeline journaling every command and every atomic event batch.
    MatchingPipeline<V2Engine> pipeline(
        std::move(*live_v2.engine),
        PipelineConfig{256, 512},
        [&](SequenceId, std::span<const Event> batch) {
            CHECK(ev_writer.append_event_batch(batch) == JournalStatus::Ok);
        });

    pipeline.start();
    for (const auto& c : part1_cmds) {
        CHECK(cmd_writer.append_command(c) == JournalStatus::Ok);
        pipeline.submit_blocking(c);
    }
    pipeline.stop_and_drain();
    CHECK(pipeline.stats().clean_shutdown);
    CHECK(cmd_writer.sync() == JournalStatus::Ok);
    CHECK(ev_writer.sync() == JournalStatus::Ok);
    const EngineSnapshot pre_crash_snapshot = pipeline.snapshot();

    // 2. Simulate crash mid-write:
    //    - Append 11 garbage bytes (torn tail) to commands.jrn
    //    - Append 2 uncommitted events (Accepted + Trade WITHOUT CommandComplete) + 7 garbage bytes to events.jrn
    CHECK(ev_writer.append_event(AcceptedEvent{
              {SequenceId{999999}, EventIndex{0}}, InstrumentId{1}, OrderId{999999},
              ClientOrderId{1}, ParticipantId{1}, Side::Buy, OrderType::Limit,
              TimeInForce::GTC, Price{100}, Quantity{10}}) == JournalStatus::Ok);
    CHECK(ev_writer.append_event(TradeEvent{
              {SequenceId{999999}, EventIndex{1}}, InstrumentId{1}, OrderId{1}, OrderId{999999},
              ParticipantId{2}, ParticipantId{1}, Price{100}, Quantity{5}, Side::Buy}) ==
          JournalStatus::Ok);
    cmd_writer.close();
    ev_writer.close();

    {
        std::ofstream f(cmd_jrn_path, std::ios::binary | std::ios::app);
        const char torn_cmd[11] = {'\x10', '\x00', '\x00', '\x00', '\x01', '\x00', '\x00', '\x00', 'B', 'A', 'D'};
        f.write(torn_cmd, sizeof(torn_cmd));
    }
    {
        std::ofstream f(ev_jrn_path, std::ios::binary | std::ios::app);
        const char torn_ev[7] = {'\x20', '\x00', '\x00', '\x00', '\x0A', '\x00', '\xFF'};
        f.write(torn_ev, sizeof(torn_ev));
    }

    // Wrong stream kind must fail
    CHECK(read_event_journal(cmd_jrn_path).status == JournalStatus::StreamKindMismatch);

    // Strict mode (allow_torn_tail = false) must reject torn command journal
    CHECK(read_command_journal(cmd_jrn_path, JournalReadOptions{false, false, true}).status ==
          JournalStatus::CorruptRecord);

    // 3. Crash-recover a brand-new V2Engine from torn commands.jrn (repairing tail in place)
    auto recovered_v2 = V2Engine::create(cfg);
    CHECK(recovered_v2.ok());
    VectorSink replayed_events;
    const auto rec_res = recover_engine_from_command_journal(
        cmd_jrn_path, *recovered_v2.engine, replayed_events,
        JournalReadOptions{/*allow_torn_tail=*/true, /*repair_in_place=*/true, true});
    CHECK(rec_res.ok());
    CHECK(rec_res.commands_replayed == 5000U);
    CHECK(rec_res.truncated_tail_bytes == 11U);
    CHECK(recovered_v2.engine->snapshot() == pre_crash_snapshot);
    CHECK(recovered_v2.engine->check_invariants());

    // Recover events.jrn: strips 7 torn bytes AND discards 2 uncommitted trailing events!
    const auto ev_rec = read_event_journal(
        ev_jrn_path, JournalReadOptions{true, true, true});
    CHECK(ev_rec.ok());
    CHECK(ev_rec.discarded_uncommitted_events == 2U);
    CHECK(ev_rec.events == replayed_events.events());

    // 4. Resume appending 1,000 post-crash commands to repaired commands.jrn and verify continuous parity
    CHECK(cmd_writer.open_or_create(cmd_jrn_path, JournalStreamKind::CommandStream,
                                    DurabilityMode::Buffered) == JournalStatus::Ok);
    for (const auto& c : part2_cmds) {
        CHECK(cmd_writer.append_command(c) == JournalStatus::Ok);
    }
    cmd_writer.close();

    auto recovered_full = V2Engine::create(cfg);
    auto continuous_ref = V2Engine::create(cfg);
    CHECK(recovered_full.ok() && continuous_ref.ok());

    NullSink null_sink;
    const auto rec_full_res = recover_engine_from_command_journal(
        cmd_jrn_path, *recovered_full.engine, null_sink, JournalReadOptions{false, false, true});
    CHECK(rec_full_res.ok());
    CHECK(rec_full_res.commands_replayed == 6000U);
    CHECK(rec_full_res.truncated_tail_bytes == 0U);

    for (const auto& c : part1_cmds) continuous_ref.engine->apply(c, null_sink);
    for (const auto& c : part2_cmds) continuous_ref.engine->apply(c, null_sink);
    CHECK(recovered_full.engine->snapshot() == continuous_ref.engine->snapshot());

    // 5. Mid-file 1-bit corruption MUST be caught by CRC32 even when allow_torn_tail = true!
    {
        std::fstream f(cmd_jrn_path, std::ios::binary | std::ios::in | std::ios::out);
        f.seekg(64);
        char b = 0;
        f.read(&b, 1);
        b = static_cast<char>(static_cast<unsigned char>(b) ^ 0x01U);  // flip 1 bit inside an early record
        f.seekp(64);
        f.write(&b, 1);
    }
    const auto corrupt_res = read_command_journal(cmd_jrn_path, JournalReadOptions{true, false, true});
    CHECK(corrupt_res.status == JournalStatus::CorruptRecord);

    std::filesystem::remove_all(tmp_dir);
    std::cout << "[M4 JOURNAL] 5,000+1,000 cmd crash recovery, torn-tail repair, uncommitted-batch "
              << "discard, and mid-file CRC32 tamper detection PASSED.\n";
}

}  // namespace

int main() {
    test_spsc_ring_concurrent();
    test_pipeline_tiny_ring_backpressure_and_batch_atomicity();
    test_pipeline_concurrent_50k_parity();
    test_journal_crc_and_crash_recovery();

    if (g_failures != 0) {
        std::cerr << "Milestone 4 tests FAILED with " << g_failures << " failure(s).\n";
        return 1;
    }

    std::cout << "Milestone 4 concurrency pipeline & journal recovery suite PASSED.\n";
    return 0;
}
