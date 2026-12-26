#include "astrax/v1_engine.hpp"
#include "astrax/v2_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace astrax;
using Clock = std::chrono::steady_clock;

EngineConfig make_bench_config() {
    EngineConfig cfg;
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{1}, "RELIANCE", Price{40000}, Price{60000}, Quantity{1}, Quantity{10000}, 16384});
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{2}, "TCS", Price{60000}, Price{80000}, Quantity{1}, Quantity{10000}, 16384});
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{3}, "HDFCBANK", Price{20000}, Price{40000}, Quantity{1}, Quantity{10000}, 16384});
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{4}, "INFY", Price{25000}, Price{45000}, Quantity{1}, Quantity{10000}, 16384});
    return cfg;
}

std::vector<Command> generate_workload(
    const EngineConfig& cfg,
    std::size_t count,
    std::uint64_t seed,
    std::int64_t spread_half_width = 12) {
    std::mt19937_64 rng(seed);
    std::vector<Command> cmds;
    cmds.reserve(count);

    // Track per-instrument mid-price random walk + realistic resting order IDs.
    std::vector<std::int64_t> mid_prices;
    for (const auto& ic : cfg.instruments) {
        mid_prices.push_back((ic.min_price.value + ic.max_price.value) / 2);
    }

    struct LiveHint {
        InstrumentId inst{};
        ParticipantId owner{};
        OrderId oid{};
    };
    std::vector<LiveHint> hints;
    hints.reserve(16384);

    const std::uint64_t spread_span = static_cast<std::uint64_t>(spread_half_width * 2 + 1);
    std::uint64_t est_oid = 1;
    for (std::size_t i = 0; i < count; ++i) {
        const SequenceId seq{i + 1};
        const std::size_t inst_idx = static_cast<std::size_t>(rng() % cfg.instruments.size());
        const InstrumentConfig& ic = cfg.instruments[inst_idx];
        const ParticipantId owner{1 + (rng() % 32)};
        const std::uint64_t roll = rng() % 100;

        // Slight random walk on mid price
        if ((i & 63U) == 0U) {
            const std::int64_t step = static_cast<std::int64_t>(rng() % 3U) - 1;
            mid_prices[inst_idx] = std::clamp(
                mid_prices[inst_idx] + step, ic.min_price.value + 50, ic.max_price.value - 50);
        }

        if (!hints.empty() && roll < 25) {
            // Cancel
            const std::size_t h_idx = static_cast<std::size_t>(rng() % hints.size());
            const LiveHint h = hints[h_idx];
            hints[h_idx] = hints.back();
            hints.pop_back();
            cmds.emplace_back(CancelCommand{seq, h.inst, h.owner, h.oid});
        } else if (!hints.empty() && roll < 37) {
            // Modify (mix of reduce and price-change replace)
            const std::size_t h_idx = static_cast<std::size_t>(rng() % hints.size());
            const LiveHint h = hints[h_idx];
            const std::int64_t p = std::clamp(
                mid_prices[inst_idx] + static_cast<std::int64_t>(rng() % spread_span) - spread_half_width,
                ic.min_price.value, ic.max_price.value);
            const std::uint64_t q = 1 + (rng() % 50);
            cmds.emplace_back(ModifyCommand{seq, h.inst, h.owner, h.oid, Price{p}, Quantity{q}});
            hints[h_idx].oid = OrderId{est_oid++};
        } else {
            const Side side = (rng() % 2 == 0) ? Side::Buy : Side::Sell;
            const std::int64_t spread_offset =
                static_cast<std::int64_t>(rng() % spread_span) - spread_half_width;
            const Price price{std::clamp(
                mid_prices[inst_idx] + spread_offset, ic.min_price.value, ic.max_price.value)};
            const Quantity qty{1 + (rng() % 100)};

            OrderType type = OrderType::Limit;
            TimeInForce tif = TimeInForce::GTC;
            Price final_price = price;
            if (roll >= 97) {
                type = OrderType::Market;
                tif = TimeInForce::IOC;
                final_price = Price{0};
            } else if (roll >= 94) {
                tif = TimeInForce::FOK;
            } else if (roll >= 89) {
                tif = TimeInForce::IOC;
            }

            cmds.emplace_back(NewOrderCommand{
                seq, ic.id, owner, ClientOrderId{i + 1}, side, type, tif, final_price, qty});
            if (tif == TimeInForce::GTC) {
                if (hints.size() < 12288) {
                    hints.push_back(LiveHint{ic.id, owner, OrderId{est_oid}});
                }
                ++est_oid;
            }
        }
    }
    return cmds;
}

template <class Engine>
void run_closed_loop(
    std::string_view name,
    const EngineConfig& cfg,
    const std::vector<Command>& warmup,
    const std::vector<Command>& cmds) {
    // Warmup run (untimed)
    {
        auto ec = Engine::create(cfg);
        NullSink sink;
        for (const auto& c : warmup) {
            ec.engine->apply(c, sink);
        }
    }

    auto ec = Engine::create(cfg);
    Engine& engine = *ec.engine;
    NullSink sink;

    const auto t0 = Clock::now();
    for (const auto& c : cmds) {
        engine.apply(c, sink);
    }
    const auto t1 = Clock::now();

    const double elapsed_ns =
        static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    const double ns_per_cmd = elapsed_ns / static_cast<double>(cmds.size());
    const double mops = (static_cast<double>(cmds.size()) / elapsed_ns) * 1000.0;

    std::cout << std::left << std::setw(26) << name
              << " | " << std::right << std::fixed << std::setprecision(1)
              << std::setw(8) << ns_per_cmd << " ns/cmd"
              << " | " << std::setprecision(2) << std::setw(7) << mops << " M cmds/s"
              << " | events=" << sink.count << "\n";
}

struct LatencySummary {
    double p50{0};
    double p99{0};
    double p999{0};
    double max_ns{0};
};

LatencySummary summarize(std::vector<std::int64_t>& samples) {
    std::sort(samples.begin(), samples.end());
    auto pct = [&](double p) -> double {
        const std::size_t idx = static_cast<std::size_t>(
            p * static_cast<double>(samples.size() - 1));
        return static_cast<double>(samples[idx]);
    };
    return {pct(0.50), pct(0.99), pct(0.999), static_cast<double>(samples.back())};
}

// Open-loop arrival-scheduled benchmark (Blueprint v2 Review §8):
// Arrivals are scheduled independently of operation completion, reporting
// queueing delay, service time, and end-to-end latency separately.
template <class Engine>
void run_open_loop(
    std::string_view name,
    const EngineConfig& cfg,
    const std::vector<Command>& cmds,
    std::int64_t target_interval_ns) {
    auto ec = Engine::create(cfg);
    Engine& engine = *ec.engine;
    NullSink sink;

    const std::size_t n = cmds.size();
    std::vector<std::int64_t> queue_ns;
    std::vector<std::int64_t> service_ns;
    std::vector<std::int64_t> e2e_ns;
    queue_ns.reserve(n);
    service_ns.reserve(n);
    e2e_ns.reserve(n);

    const auto origin = Clock::now();
    for (std::size_t i = 0; i < n; ++i) {
        const auto scheduled = origin + std::chrono::nanoseconds(
                                            static_cast<std::int64_t>(i) * target_interval_ns);
        auto start = Clock::now();
        while (start < scheduled) {
            start = Clock::now();
        }
        engine.apply(cmds[i], sink);
        const auto done = Clock::now();

        queue_ns.push_back(
            std::chrono::duration_cast<std::chrono::nanoseconds>(start - scheduled).count());
        service_ns.push_back(
            std::chrono::duration_cast<std::chrono::nanoseconds>(done - start).count());
        e2e_ns.push_back(
            std::chrono::duration_cast<std::chrono::nanoseconds>(done - scheduled).count());
    }

    const auto q = summarize(queue_ns);
    const auto s = summarize(service_ns);
    const auto e = summarize(e2e_ns);

    std::cout << name << " (target rate=" << std::fixed << std::setprecision(2)
              << (1000.0 / static_cast<double>(target_interval_ns)) << " M cmds/s, n=" << n << ")\n"
              << "  queueing delay (ns): p50=" << std::setprecision(0) << q.p50
              << "  p99=" << q.p99 << "  p99.9=" << q.p999 << "  max=" << q.max_ns << "\n"
              << "  service time   (ns): p50=" << s.p50
              << "  p99=" << s.p99 << "  p99.9=" << s.p999 << "  max=" << s.max_ns << "\n"
              << "  end-to-end     (ns): p50=" << e.p50
              << "  p99=" << e.p99 << "  p99.9=" << e.p999 << "  max=" << e.max_ns << "\n";
}

// Engine-only profiling loop for Instruments Time Profiler / Linux perf:
// Pre-loads all commands into memory once, then repeatedly executes rounds on a fresh
// V2Engine for at least `min_seconds` (default 12s) and reports per-round median ns/cmd.
void run_profile_v2_loop(double min_seconds, std::size_t cmds_per_round) {
    const EngineConfig cfg = make_bench_config();
    const auto cmds = generate_workload(cfg, cmds_per_round, 0x9F0F11E1ULL, 12);

    std::vector<double> round_ns_per_cmd;
    round_ns_per_cmd.reserve(512);
    std::uint64_t total_events = 0;

    const auto wall_start = Clock::now();
    while (true) {
        auto ec = V2Engine::create(cfg);
        V2Engine& engine = *ec.engine;
        NullSink sink;

        const auto r0 = Clock::now();
        for (const auto& c : cmds) {
            engine.apply(c, sink);
        }
        const auto r1 = Clock::now();

        const double round_ns = static_cast<double>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(r1 - r0).count());
        round_ns_per_cmd.push_back(round_ns / static_cast<double>(cmds.size()));
        total_events += sink.count;

        const double elapsed_s = std::chrono::duration<double>(r1 - wall_start).count();
        if (elapsed_s >= min_seconds) {
            break;
        }
    }

    const double total_s = std::chrono::duration<double>(Clock::now() - wall_start).count();
    std::sort(round_ns_per_cmd.begin(), round_ns_per_cmd.end());
    const double median_ns = round_ns_per_cmd[round_ns_per_cmd.size() / 2U];
    const double min_ns = round_ns_per_cmd.front();
    const double max_ns = round_ns_per_cmd.back();

    std::cout << std::fixed << std::setprecision(2)
              << "V2Engine profile loop: " << round_ns_per_cmd.size() << " rounds x "
              << cmds_per_round << " cmds in " << total_s << " s"
              << " | median=" << median_ns << " ns/cmd"
              << " (min=" << min_ns << ", max=" << max_ns << ")"
              << " | events=" << total_events << "\n";
}

// Batched sub-tick latency measurement: times 100-command windows to reduce Apple Silicon's
// 41.67 ns steady_clock tick quantization down to ~0.42 ns/cmd effective resolution.
template <class Engine>
void run_batched_latency(
    std::string_view name,
    const EngineConfig& cfg,
    const std::vector<Command>& cmds,
    std::size_t batch_size = 100U) {
    auto ec = Engine::create(cfg);
    Engine& engine = *ec.engine;
    NullSink sink;

    const std::size_t num_batches = cmds.size() / batch_size;
    std::vector<double> per_cmd_ns;
    per_cmd_ns.reserve(num_batches);

    for (std::size_t b = 0; b < num_batches; ++b) {
        const std::size_t base = b * batch_size;
        const auto t0 = Clock::now();
        for (std::size_t i = 0; i < batch_size; ++i) {
            engine.apply(cmds[base + i], sink);
        }
        const auto t1 = Clock::now();
        const double ns = static_cast<double>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        per_cmd_ns.push_back(ns / static_cast<double>(batch_size));
    }

    std::sort(per_cmd_ns.begin(), per_cmd_ns.end());
    auto pct = [&](double p) -> double {
        const std::size_t idx =
            static_cast<std::size_t>(p * static_cast<double>(per_cmd_ns.size() - 1));
        return per_cmd_ns[idx];
    };

    std::cout << std::left << std::setw(26) << name
              << " | p50=" << std::right << std::fixed << std::setprecision(1)
              << std::setw(5) << pct(0.50) << " ns"
              << " | p90=" << std::setw(5) << pct(0.90) << " ns"
              << " | p99=" << std::setw(5) << pct(0.99) << " ns"
              << " | p99.9=" << std::setw(6) << pct(0.999) << " ns"
              << " (batches=" << num_batches << " x " << batch_size << ")\n";
}

}  // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--profile-v2") {
            double secs = 12.0;
            if (i + 1 < argc) {
                secs = std::stod(std::string(argv[++i]));
            }
            run_profile_v2_loop(secs, 2000000U);
            return 0;
        }
    }

    std::cout << "=== AstraX Comparative Microbenchmark (V1 vs V2StdMap vs V2FlatMap) ===\n"
              << "Note: Local dev comparative measurements only; publish serious latency claims\n"
              << "from controlled bare-metal Linux hardware (Blueprint v2 Review §8).\n\n";

    const EngineConfig cfg = make_bench_config();
    const auto warmup = generate_workload(cfg, 25000, 0x1111ULL, 12);
    const auto tight_cmds = generate_workload(cfg, 500000, 0x2222ULL, 12);
    const auto deep_cmds = generate_workload(cfg, 500000, 0x4444ULL, 2500);
    const auto open_cmds = generate_workload(cfg, 100000, 0x3333ULL, 12);

    std::cout << "--- Closed-Loop 1: Tight Top-of-Book (500k cmds, 4 instruments, +/-12 ticks) ---\n";
    run_closed_loop<V1Engine>("V1Engine (map+list)", cfg, warmup, tight_cmds);
    run_closed_loop<V2EngineStdMap>("V2Engine (bitmap+stdmap)", cfg, warmup, tight_cmds);
    run_closed_loop<V2Engine>("V2Engine (bitmap+flatmap)", cfg, warmup, tight_cmds);

    std::cout << "\n--- Closed-Loop 2: Deep Book (500k cmds, 4 instruments, +/-2500 ticks) ---\n";
    run_closed_loop<V1Engine>("V1Engine (map+list)", cfg, warmup, deep_cmds);
    run_closed_loop<V2EngineStdMap>("V2Engine (bitmap+stdmap)", cfg, warmup, deep_cmds);
    run_closed_loop<V2Engine>("V2Engine (bitmap+flatmap)", cfg, warmup, deep_cmds);

    std::cout << "\n--- Batched Sub-Tick Service Time (500k cmds, 100-cmd windows = 0.42 ns clock res) ---\n";
    run_batched_latency<V1Engine>("V1Engine (map+list)", cfg, tight_cmds, 100U);
    run_batched_latency<V2EngineStdMap>("V2Engine (bitmap+stdmap)", cfg, tight_cmds, 100U);
    run_batched_latency<V2Engine>("V2Engine (bitmap+flatmap)", cfg, tight_cmds, 100U);

    std::cout << "\n--- Open-Loop Arrival-Scheduled Latency (100k cmds, 1000 ns interval = 1.00 M/s) ---\n";
    run_open_loop<V1Engine>("V1Engine (map+list)", cfg, open_cmds, 1000);
    run_open_loop<V2EngineStdMap>("V2Engine (bitmap+stdmap)", cfg, open_cmds, 1000);
    run_open_loop<V2Engine>("V2Engine (bitmap+flatmap)", cfg, open_cmds, 1000);

    return 0;
}
