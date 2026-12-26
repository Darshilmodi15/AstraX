#include "astrax/journal.hpp"
#include "astrax/v2_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <random>
#include <vector>

namespace {

using namespace astrax;
using Clock = std::chrono::steady_clock;

EngineConfig make_config() {
    EngineConfig cfg;
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{1}, "AAPL", Price{30000}, Price{35000}, Quantity{1}, Quantity{10000}, 16384});
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{2}, "MSFT", Price{15000}, Price{20000}, Quantity{1}, Quantity{10000}, 16384});
    return cfg;
}

std::vector<Command> make_commands(const EngineConfig& cfg, std::size_t n) {
    std::mt19937_64 rng(0xB30C4001ULL);
    std::vector<Command> cmds;
    cmds.reserve(n);
    std::uint64_t est_oid = 1;
    for (std::size_t i = 0; i < n; ++i) {
        const SequenceId seq{i + 1};
        const auto& ic = cfg.instruments[rng() % cfg.instruments.size()];
        const ParticipantId owner{1 + (rng() % 16)};
        const std::int64_t mid = (ic.min_price.value + ic.max_price.value) / 2;
        if (est_oid > 10 && (rng() % 4 == 0)) {
            const std::uint64_t oid = est_oid - 1 - (rng() % std::min<std::uint64_t>(est_oid - 1, 1024));
            cmds.emplace_back(CancelCommand{seq, ic.id, owner, OrderId{oid}});
        } else {
            const Side side = (rng() % 2 == 0) ? Side::Buy : Side::Sell;
            const Price p{mid + static_cast<std::int64_t>(rng() % 21U) - 10};
            const Quantity q{1 + (rng() % 100)};
            cmds.emplace_back(NewOrderCommand{
                seq, ic.id, owner, ClientOrderId{i + 1}, side, OrderType::Limit,
                TimeInForce::GTC, p, q});
            ++est_oid;
        }
    }
    return cmds;
}

}  // namespace

int main() {
    std::cout << "=== AstraX Binary Journal Durability & Cold Recovery Benchmark ===\n";

    const auto tmp_dir = std::filesystem::temp_directory_path() / "astrax_bench_journal";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);

    const EngineConfig cfg = make_config();
    constexpr std::size_t kBufferedCount = 200000;
    const auto cmds = make_commands(cfg, kBufferedCount);

    // 1. Buffered Command Journal Write (200k commands)
    const auto cmd_path = tmp_dir / "commands_buffered.jrn";
    {
        BinaryJournalWriter writer;
        if (writer.open_or_create(cmd_path, JournalStreamKind::CommandStream,
                                  DurabilityMode::Buffered) != JournalStatus::Ok) {
            std::cerr << "Failed to open command journal\n";
            return 1;
        }
        const auto t0 = Clock::now();
        for (const auto& c : cmds) {
            (void)writer.append_command(c);
        }
        (void)writer.sync();
        const auto t1 = Clock::now();
        const double sec = std::chrono::duration<double>(t1 - t0).count();
        const double mb = static_cast<double>(writer.bytes_written()) / (1024.0 * 1024.0);
        std::cout << std::fixed << std::setprecision(2)
                  << "Write (Buffered + final fsync) : " << kBufferedCount << " cmds ("
                  << mb << " MiB) in " << std::setprecision(3) << sec << " s | "
                  << std::setprecision(2) << (static_cast<double>(kBufferedCount) / sec / 1e6)
                  << " M cmds/s | " << (mb / sec) << " MiB/s\n";
    }

    // 2. Cold Crash Recovery into V2Engine (read + CRC32 + decode + match replay)
    {
        auto v2c = V2Engine::create(cfg);
        NullSink null_sink;
        const auto t0 = Clock::now();
        const auto rec = recover_engine_from_command_journal(cmd_path, *v2c.engine, null_sink);
        const auto t1 = Clock::now();
        if (!rec.ok() || rec.commands_replayed != kBufferedCount) {
            std::cerr << "Recovery failed: " << rec.detail << "\n";
            return 1;
        }
        const double sec = std::chrono::duration<double>(t1 - t0).count();
        std::cout << "Cold Recovery (CRC32 + V2)     : " << rec.commands_replayed
                  << " cmds in " << std::setprecision(3) << sec << " s | "
                  << std::setprecision(2) << (static_cast<double>(rec.commands_replayed) / sec / 1e6)
                  << " M cmds/s | invariants=" << (v2c.engine->check_invariants() ? "PASS" : "FAIL")
                  << "\n";
    }

    // 3. SyncPerBatch fsync durability (100 batches of 256 commands = 25,600 commands)
    const auto sync_path = tmp_dir / "commands_sync_batch.jrn";
    {
        BinaryJournalWriter writer;
        (void)writer.open_or_create(sync_path, JournalStreamKind::CommandStream,
                                    DurabilityMode::Buffered);
        constexpr std::size_t kBatches = 100;
        constexpr std::size_t kPerBatch = 256;
        const auto t0 = Clock::now();
        for (std::size_t b = 0; b < kBatches; ++b) {
            for (std::size_t i = 0; i < kPerBatch; ++i) {
                (void)writer.append_command(cmds[b * kPerBatch + i]);
            }
            (void)writer.sync();
        }
        const auto t1 = Clock::now();
        const double sec = std::chrono::duration<double>(t1 - t0).count();
        const double total = static_cast<double>(kBatches * kPerBatch);
        std::cout << "Write (fsync per 256-cmd batch): " << (kBatches * kPerBatch)
                  << " cmds in " << std::setprecision(3) << sec << " s | "
                  << std::setprecision(2) << (total / sec / 1e3) << " K cmds/s | "
                  << (sec * 1e3 / static_cast<double>(kBatches)) << " ms/fsync\n";
    }

    std::filesystem::remove_all(tmp_dir);
    return 0;
}
