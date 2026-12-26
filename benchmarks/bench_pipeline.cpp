#include "astrax/pipeline.hpp"
#include "astrax/v2_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <random>
#include <span>
#include <utility>
#include <vector>

namespace {

using namespace astrax;
using Clock = std::chrono::steady_clock;

EngineConfig make_config() {
    EngineConfig cfg;
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{1}, "RELIANCE", Price{40000}, Price{60000}, Quantity{1}, Quantity{10000}, 16384});
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{2}, "TCS", Price{60000}, Price{80000}, Quantity{1}, Quantity{10000}, 16384});
    return cfg;
}

std::vector<Command> make_commands(const EngineConfig& cfg, std::size_t n) {
    std::mt19937_64 rng(0x919E2026ULL);
    std::vector<Command> cmds;
    cmds.reserve(n);
    std::uint64_t est_oid = 1;

    for (std::size_t i = 0; i < n; ++i) {
        const SequenceId seq{i + 1};
        const auto& ic = cfg.instruments[rng() % cfg.instruments.size()];
        const ParticipantId owner{1 + (rng() % 32)};
        const std::int64_t mid = (ic.min_price.value + ic.max_price.value) / 2;
        const std::uint64_t roll = rng() % 100;

        if (est_oid > 10 && roll < 25) {
            const std::uint64_t oid = est_oid - 1 - (rng() % std::min<std::uint64_t>(est_oid - 1, 2048));
            cmds.emplace_back(CancelCommand{seq, ic.id, owner, OrderId{oid}});
        } else {
            const Side side = (rng() % 2 == 0) ? Side::Buy : Side::Sell;
            const Price p{mid + static_cast<std::int64_t>(rng() % 25U) - 12};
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
    std::cout << "=== AstraX 3-Stage SPSC Concurrency Pipeline Benchmark ===\n"
              << "Note: Local comparative dev run; pin threads on bare-metal Linux (taskset -c 2,3,4)\n"
              << "for publication latency claims (docs/LINUX_BENCHMARK_SETUP.md).\n\n";

    constexpr std::size_t kCount = 500000;
    const EngineConfig cfg = make_config();
    const auto cmds = make_commands(cfg, kCount);

    auto v2c = V2Engine::create(cfg);
    std::uint64_t batches_seen = 0;

    MatchingPipeline<V2Engine> pipeline(
        std::move(*v2c.engine),
        PipelineConfig{/*inbound=*/16384, /*outbound=*/65536},
        [&](SequenceId, std::span<const Event>) { ++batches_seen; });

    pipeline.start();
    const auto t0 = Clock::now();
    for (const auto& c : cmds) {
        pipeline.submit_blocking(c);
    }
    pipeline.stop_and_drain();
    const auto t1 = Clock::now();

    const PipelineStats st = pipeline.stats();
    const double elapsed_s = std::chrono::duration<double>(t1 - t0).count();
    const double mops = (static_cast<double>(kCount) / elapsed_s) / 1e6;
    const double ev_mops = (static_cast<double>(st.events_published) / elapsed_s) / 1e6;

    std::cout << std::fixed << std::setprecision(3)
              << "Commands processed (3 threads) : " << st.commands_published
              << " in " << elapsed_s << " s (" << std::setprecision(2) << mops << " M cmds/s)\n"
              << "Events published               : " << st.events_published
              << " (" << ev_mops << " M events/s)\n"
              << "Inbound / Outbound stalls      : " << st.inbound_backpressure_stalls
              << " / " << st.outbound_backpressure_stalls << "\n"
              << "Framing violations / Clean     : " << st.stream_framing_violations
              << " / " << (st.clean_shutdown && batches_seen == kCount ? "YES" : "NO") << "\n";

    return st.clean_shutdown ? 0 : 1;
}
