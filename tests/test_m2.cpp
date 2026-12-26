#include "astrax/bitmap.hpp"
#include "astrax/flat_order_map.hpp"
#include "astrax/slab_pool.hpp"
#include "astrax/v1_engine.hpp"
#include "astrax/v2_engine.hpp"
#include "golden/golden_harness.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <new>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

// Zero-allocation verification hook (disabled under ASan, which owns operator new).
#if defined(__SANITIZE_ADDRESS__)
#define ASTRAX_HAS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define ASTRAX_HAS_ASAN 1
#else
#define ASTRAX_HAS_ASAN 0
#endif
#else
#define ASTRAX_HAS_ASAN 0
#endif

#if !ASTRAX_HAS_ASAN
namespace {
std::atomic<bool> g_track_allocs{false};
std::atomic<std::uint64_t> g_alloc_count{0};
}  // namespace

[[gnu::noinline]] void* operator new(std::size_t size) {
    if (g_track_allocs.load(std::memory_order_relaxed)) {
        g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* p = std::malloc(size == 0 ? 1U : size)) {
        return p;
    }
    throw std::bad_alloc{};
}

[[gnu::noinline]] void* operator new[](std::size_t size) {
    if (g_track_allocs.load(std::memory_order_relaxed)) {
        g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    }
    if (void* p = std::malloc(size == 0 ? 1U : size)) {
        return p;
    }
    throw std::bad_alloc{};
}

[[gnu::noinline]] void* operator new(std::size_t size, std::align_val_t align) {
    if (g_track_allocs.load(std::memory_order_relaxed)) {
        g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    }
    const std::size_t alignment = std::max<std::size_t>(static_cast<std::size_t>(align), sizeof(void*));
    const std::size_t raw_size = (size == 0) ? alignment : size;
    const std::size_t rounded = ((raw_size + alignment - 1U) / alignment) * alignment;
    if (void* p = std::aligned_alloc(alignment, rounded)) {
        return p;
    }
    throw std::bad_alloc{};
}

[[gnu::noinline]] void* operator new[](std::size_t size, std::align_val_t align) {
    return ::operator new(size, align);
}

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif
[[gnu::noinline]] void operator delete(void* p) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete[](void* p) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void* p, std::size_t) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
#endif

namespace {

using namespace astrax;

int g_failures = 0;

void check(bool cond, std::string_view expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] test_m2.cpp:" << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void test_occupancy_bitmap() {
    // Boundary test across full 3-level capacity: 64^3 = 262,144 levels.
    constexpr std::uint32_t kLevels = static_cast<std::uint32_t>(kMaxBitmapPriceLevels);
    OccupancyBitmap bm(kLevels);
    std::set<std::uint32_t> oracle;

    CHECK(bm.empty());
    CHECK(bm.find_min() == OccupancyBitmap::kInvalidIndex);
    CHECK(bm.find_max() == OccupancyBitmap::kInvalidIndex);
    CHECK(bm.find_next_above(0) == OccupancyBitmap::kInvalidIndex);
    CHECK(bm.find_prev_below(kLevels - 1) == OccupancyBitmap::kInvalidIndex);

    // Explicit boundary points across leaf, mid, and top summary boundaries
    const std::vector<std::uint32_t> boundary_pts = {
        0U, 1U, 62U, 63U, 64U, 65U,
        4094U, 4095U, 4096U, 4097U,
        8191U, 8192U, 131071U, 131072U,
        kLevels - 65U, kLevels - 64U, kLevels - 2U, kLevels - 1U,
    };

    for (std::uint32_t idx : boundary_pts) {
        bm.set(idx);
        oracle.insert(idx);
        CHECK(bm.test(idx));
        CHECK(bm.find_min() == *oracle.begin());
        CHECK(bm.find_max() == *oracle.rbegin());
    }
    CHECK(bm.check_invariants());

    // Verify full forward traversal matches oracle
    {
        std::vector<std::uint32_t> walked;
        for (std::uint32_t i = bm.find_min();
             i != OccupancyBitmap::kInvalidIndex;
             i = bm.find_next_above(i)) {
            walked.push_back(i);
        }
        CHECK(walked.size() == oracle.size());
        std::size_t k = 0;
        for (std::uint32_t expected : oracle) {
            CHECK(walked[k++] == expected);
        }
    }

    // Verify full backward traversal matches oracle
    {
        std::vector<std::uint32_t> walked;
        for (std::uint32_t i = bm.find_max();
             i != OccupancyBitmap::kInvalidIndex;
             i = bm.find_prev_below(i)) {
            walked.push_back(i);
        }
        CHECK(walked.size() == oracle.size());
        std::size_t k = 0;
        for (auto it = oracle.rbegin(); it != oracle.rend(); ++it) {
            CHECK(walked[k++] == *it);
        }
    }

    // Randomized 30,000-op stress against std::set oracle
    std::mt19937_64 rng(0xB17A9001ULL);
    for (int step = 0; step < 30000; ++step) {
        const std::uint32_t idx = static_cast<std::uint32_t>(rng() % kLevels);
        if ((rng() & 1U) == 0U) {
            bm.set(idx);
            oracle.insert(idx);
        } else {
            bm.clear(idx);
            oracle.erase(idx);
        }

        if (oracle.empty()) {
            CHECK(bm.empty());
            CHECK(bm.find_min() == OccupancyBitmap::kInvalidIndex);
            CHECK(bm.find_max() == OccupancyBitmap::kInvalidIndex);
        } else {
            CHECK(bm.find_min() == *oracle.begin());
            CHECK(bm.find_max() == *oracle.rbegin());
            const std::uint32_t probe = static_cast<std::uint32_t>(rng() % kLevels);
            const auto ub = oracle.upper_bound(probe);
            const std::uint32_t exp_next =
                (ub == oracle.end()) ? OccupancyBitmap::kInvalidIndex : *ub;
            CHECK(bm.find_next_above(probe) == exp_next);

            const auto lb = oracle.lower_bound(probe);
            const std::uint32_t exp_prev =
                (lb == oracle.begin()) ? OccupancyBitmap::kInvalidIndex : *std::prev(lb);
            CHECK(bm.find_prev_below(probe) == exp_prev);
        }
    }
    CHECK(bm.check_invariants());
}

void test_slab_pool_and_flat_map() {
    // Slab pool stress
    {
        OrderSlabPool pool(32);
        std::vector<std::uint32_t> live;
        std::mt19937_64 rng(0x51AB0001ULL);
        for (int i = 0; i < 10000; ++i) {
            if (live.empty() || (!pool.full() && (rng() % 2 == 0))) {
                const std::uint32_t idx = pool.allocate();
                CHECK(idx != kNullNode);
                pool[idx].order_id = OrderId{static_cast<std::uint64_t>(i + 1)};
                live.push_back(idx);
            } else {
                const std::size_t pos = static_cast<std::size_t>(rng() % live.size());
                pool.deallocate(live[pos]);
                live[pos] = live.back();
                live.pop_back();
            }
            CHECK(pool.live_count() == live.size());
        }
        CHECK(pool.check_invariants());
        while (!pool.full()) {
            CHECK(pool.allocate() != kNullNode);
        }
        CHECK(pool.allocate() == kNullNode);
        CHECK(pool.check_invariants());
    }

    // FlatUint64Map backward-shift deletion stress (small wrap-around & medium table)
    for (std::size_t max_entries : {std::size_t{4}, std::size_t{64}, std::size_t{512}}) {
        FlatUint64Map map(max_entries);
        std::unordered_map<std::uint64_t, std::uint32_t> oracle;
        std::vector<std::uint64_t> keys;
        std::mt19937_64 rng(0xF1A70000ULL + max_entries);
        std::uint64_t next_key = 1;

        for (int step = 0; step < 30000; ++step) {
            const bool do_insert =
                oracle.empty() || (oracle.size() < max_entries && (rng() % 2 == 0));
            if (do_insert) {
                const std::uint64_t k = next_key++;
                const std::uint32_t v = static_cast<std::uint32_t>(rng());
                map.insert(k, v);
                oracle.emplace(k, v);
                keys.push_back(k);
            } else {
                const std::size_t idx = static_cast<std::size_t>(rng() % keys.size());
                const std::uint64_t k = keys[idx];
                const bool erased_map = map.erase(k);
                const bool erased_ora = oracle.erase(k) > 0;
                CHECK(erased_map == erased_ora);
                keys[idx] = keys.back();
                keys.pop_back();
            }

            CHECK(map.size() == oracle.size());
            if (!keys.empty()) {
                const std::uint64_t probe = keys[rng() % keys.size()];
                CHECK(map.find(probe) == oracle[probe]);
            }
            CHECK(map.find(next_key + 77) == FlatUint64Map::kNotFound);
            if (step % 500 == 0) {
                CHECK(map.check_invariants());
            }
        }
        CHECK(map.check_invariants());
    }
}

template <class Engine>
void test_golden_fixtures_for(std::string_view engine_name, const std::filesystem::path& dir) {
    const auto loaded = golden::load_fixtures_from_directory(dir);
    CHECK(loaded.ok);
    if (!loaded.ok) {
        return;
    }

    std::size_t passed = 0;
    for (const auto& fixture : loaded.fixtures) {
        auto created = Engine::create(fixture.config);
        CHECK(created.ok());
        if (!created.ok()) {
            continue;
        }
        Engine& engine = *created.engine;
        const auto res = golden::verify_fixture_against_engine(fixture, engine);
        if (!res.passed) {
            std::cerr << "[" << engine_name << " GOLDEN FAIL] " << res.fixture_name << ": "
                      << res.failure_detail << "\n";
            ++g_failures;
            continue;
        }
        CHECK(engine.check_invariants());
        ++passed;
    }
    std::cout << "[M2 GOLDEN] " << engine_name << " passed " << passed << "/"
              << loaded.fixtures.size() << " fixtures.\n";
}

void test_replay_differential_v1_vs_v2() {
    EngineConfig cfg;
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{1}, "ABC", Price{90}, Price{110}, Quantity{1}, Quantity{1000}, 4});

    auto v1c = V1Engine::create(cfg);
    auto v2c = V2Engine::create(cfg);
    CHECK(v1c.ok() && v2c.ok());
    V1Engine& v1 = *v1c.engine;
    V2Engine& v2 = *v2c.engine;

    VectorSink s1_raw;
    VectorSink s2_raw;
    StreamValidatorSink<VectorSink> s1(s1_raw);
    StreamValidatorSink<VectorSink> s2(s2_raw);

    auto run_cmd = [&](const Command& cmd) {
        s1_raw.clear();
        s2_raw.clear();
        v1.apply(cmd, s1);
        v2.apply(cmd, s2);
        CHECK(s1.clean() && s2.clean());
        CHECK(s1_raw.events() == s2_raw.events());
        CHECK(v1.check_invariants() && v2.check_invariants());
    };

    auto run_ext = [&](const ExternalExecutionCommand& exec) {
        s1_raw.clear();
        s2_raw.clear();
        v1.apply_external_execution(exec, s1);
        v2.apply_external_execution(exec, s2);
        CHECK(s1.clean() && s2.clean());
        CHECK(s1_raw.events() == s2_raw.events());
        CHECK(v1.check_invariants() && v2.check_invariants());
    };

    run_cmd(NewOrderCommand{
        SequenceId{1}, InstrumentId{1}, ParticipantId{10}, ClientOrderId{1001},
        Side::Sell, OrderType::Limit, TimeInForce::GTC, Price{100}, Quantity{50}});
    run_cmd(NewOrderCommand{
        SequenceId{2}, InstrumentId{1}, ParticipantId{11}, ClientOrderId{1002},
        Side::Sell, OrderType::Limit, TimeInForce::GTC, Price{100}, Quantity{50}});
    run_cmd(NewOrderCommand{
        SequenceId{3}, InstrumentId{1}, ParticipantId{12}, ClientOrderId{1003},
        Side::Sell, OrderType::Limit, TimeInForce::GTC, Price{100}, Quantity{50}});

    // Execute middle FIFO order (Order 2) partially, then completely, plus reject cases.
    run_ext(ExternalExecutionCommand{SequenceId{4}, InstrumentId{1}, OrderId{2}, Quantity{20}, Price{100}});
    run_ext(ExternalExecutionCommand{SequenceId{5}, InstrumentId{1}, OrderId{2}, Quantity{31}, Price{100}});
    run_ext(ExternalExecutionCommand{SequenceId{6}, InstrumentId{1}, OrderId{2}, Quantity{30}, Price{100}});
    run_ext(ExternalExecutionCommand{SequenceId{7}, InstrumentId{1}, OrderId{2}, Quantity{10}, Price{100}});
    run_ext(ExternalExecutionCommand{SequenceId{8}, InstrumentId{1}, OrderId{3}, Quantity{50}, Price{100}});
    run_ext(ExternalExecutionCommand{SequenceId{9}, InstrumentId{1}, OrderId{1}, Quantity{50}, Price{100}});

    CHECK(v1.snapshot() == v2.snapshot());
    CHECK(v2.live_order_count(InstrumentId{1}) == 0);
}

std::vector<Command> generate_adversarial_commands(
    const EngineConfig& cfg,
    std::uint64_t seed,
    std::uint64_t participant_count,
    std::size_t command_count) {
    std::mt19937_64 rng(seed);
    std::vector<Command> cmds;
    cmds.reserve(command_count);

    // Track plausible OrderIds via approximate sequential ID window so cancels/modifies hit live orders often.
    std::uint64_t seq = 0;
    std::uint64_t est_oid_high = 1;

    for (std::size_t step = 0; step < command_count; ++step) {
        SequenceId cmd_seq{};
        const std::uint64_t seq_roll = rng() % 100;
        if (seq_roll == 0) {
            cmd_seq = SequenceId{0};
        } else if (seq_roll == 1 && seq > 0) {
            cmd_seq = SequenceId{seq};
        } else {
            ++seq;
            cmd_seq = SequenceId{seq};
        }

        const InstrumentConfig& ic = cfg.instruments[rng() % cfg.instruments.size()];
        const std::uint64_t owner = 1 + (rng() % participant_count);
        const std::uint64_t action = rng() % 100;
        const std::uint64_t span =
            static_cast<std::uint64_t>(ic.max_price.value - ic.min_price.value) + 1ULL;

        auto pick_price = [&]() -> std::int64_t {
            if (span <= 64) {
                return ic.min_price.value + static_cast<std::int64_t>(rng() % span);
            }
            // Cluster around midpoint + occasional full-range jumps so orders both cross and hit all bitmap levels.
            if (rng() % 4 == 0) {
                return ic.min_price.value + static_cast<std::int64_t>(rng() % span);
            }
            const std::uint64_t mid = span / 2ULL;
            const std::int64_t offset = static_cast<std::int64_t>(rng() % 31ULL) - 15;
            const std::int64_t candidate = ic.min_price.value + static_cast<std::int64_t>(mid) + offset;
            return std::clamp(candidate, ic.min_price.value, ic.max_price.value);
        };

        if (est_oid_high > 1 && action < 20) {
            const std::uint64_t window = std::min<std::uint64_t>(est_oid_high, 40);
            const std::uint64_t target_oid = (est_oid_high - window) + 1 + (rng() % window);
            cmds.emplace_back(CancelCommand{cmd_seq, ic.id, ParticipantId{owner}, OrderId{target_oid}});
        } else if (est_oid_high > 1 && action < 44) {
            const std::uint64_t window = std::min<std::uint64_t>(est_oid_high, 40);
            const std::uint64_t target_oid = (est_oid_high - window) + 1 + (rng() % window);
            const std::int64_t p = (rng() % 20 == 0) ? (ic.max_price.value + 1) : pick_price();
            const std::uint64_t q = 1 + (rng() % std::min<std::uint64_t>(ic.max_quantity.value, 30));
            cmds.emplace_back(
                ModifyCommand{cmd_seq, ic.id, ParticipantId{owner}, OrderId{target_oid}, Price{p}, Quantity{q}});
            ++est_oid_high;
        } else {
            const Side side = (rng() % 2 == 0) ? Side::Buy : Side::Sell;
            const OrderType type = (rng() % 10 < 2) ? OrderType::Market : OrderType::Limit;
            TimeInForce tif = TimeInForce::GTC;
            const std::uint64_t r = rng() % 10;
            if (r < 5) tif = TimeInForce::GTC;
            else if (r < 8) tif = TimeInForce::IOC;
            else tif = TimeInForce::FOK;

            const std::int64_t price =
                (type == OrderType::Market)
                    ? ((rng() % 12 == 0) ? ic.min_price.value : 0)
                    : ((rng() % 20 == 0) ? (ic.min_price.value - 1) : pick_price());
            const std::uint64_t qty =
                (rng() % 25 == 0)
                    ? 0
                    : (1 + (rng() % std::min<std::uint64_t>(ic.max_quantity.value, 30)));
            const std::uint64_t cid = (rng() % 4 == 0) ? 0 : (10000 + step);

            cmds.emplace_back(NewOrderCommand{
                cmd_seq, ic.id, ParticipantId{owner}, ClientOrderId{cid},
                side, type, tif, Price{price}, Quantity{qty}});
            ++est_oid_high;
        }
    }
    return cmds;
}

template <class V2Type>
void run_differential_regime(
    std::string_view label,
    const EngineConfig& cfg,
    std::uint64_t seed,
    std::uint64_t participant_count,
    std::size_t command_count,
    std::size_t invariant_stride) {
    const auto cmds = generate_adversarial_commands(cfg, seed, participant_count, command_count);

    auto v1c = V1Engine::create(cfg);
    auto v2c = V2Type::create(cfg);
    CHECK(v1c.ok() && v2c.ok());
    if (!v1c.ok() || !v2c.ok()) {
        return;
    }

    V1Engine& v1 = *v1c.engine;
    V2Type& v2 = *v2c.engine;

    VectorSink raw1;
    VectorSink raw2;
    StreamValidatorSink<VectorSink> sink1(raw1);
    StreamValidatorSink<VectorSink> sink2(raw2);

    std::uint64_t trades = 0;
    for (std::size_t i = 0; i < cmds.size(); ++i) {
        raw1.clear();
        raw2.clear();
        v1.apply(cmds[i], sink1);
        v2.apply(cmds[i], sink2);

        if (!sink1.clean() || !sink2.clean()) {
            std::cerr << "[DIFF FAIL] " << label << " step " << i << ": sink framing violation\n";
            ++g_failures;
            return;
        }
        if (raw1.events() != raw2.events()) {
            std::cerr << "[DIFF FAIL] " << label << " step " << i << " (seq="
                      << command_sequence(cmds[i]).value << "): event stream diverged!\n";
            std::cerr << "  V1 (" << raw1.events().size() << "):\n";
            for (const auto& e : raw1.events()) {
                std::cerr << "    " << format_event(e) << "\n";
            }
            std::cerr << "  V2 (" << raw2.events().size() << "):\n";
            for (const auto& e : raw2.events()) {
                std::cerr << "    " << format_event(e) << "\n";
            }
            ++g_failures;
            return;
        }
        for (const auto& e : raw2.events()) {
            if (std::holds_alternative<TradeEvent>(e)) {
                ++trades;
            }
        }
        if (invariant_stride > 0 && (i % invariant_stride == 0)) {
            if (!v2.check_invariants()) {
                std::cerr << "[DIFF FAIL] " << label << " step " << i
                          << ": V2 check_invariants() failed\n";
                ++g_failures;
                return;
            }
        }
    }

    CHECK(v1.check_invariants());
    CHECK(v2.check_invariants());
    CHECK(v1.snapshot() == v2.snapshot());
    std::cout << "[M2 DIFF] " << label << ": " << cmds.size() << " cmds, "
              << trades << " trades — 100% identical to V1Engine.\n";
}

void test_zero_allocation_hot_path() {
    EngineConfig cfg;
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{1}, "ZERO1", Price{1000}, Price{2000}, Quantity{1}, Quantity{500}, 256});
    cfg.instruments.push_back(InstrumentConfig{
        InstrumentId{2}, "ZERO2", Price{1}, Price{262144}, Quantity{1}, Quantity{500}, 256});

    const auto cmds = generate_adversarial_commands(cfg, 0x0A110C00ULL, 6, 50000);

    auto v2c = V2Engine::create(cfg);
    auto v1c = V1Engine::create(cfg);
    CHECK(v2c.ok() && v1c.ok());
    V2Engine& v2 = *v2c.engine;
    V1Engine& v1 = *v1c.engine;

    NullSink null_sink;

#if !ASTRAX_HAS_ASAN
    g_alloc_count.store(0, std::memory_order_relaxed);
    g_track_allocs.store(true, std::memory_order_release);
    for (const auto& cmd : cmds) {
        v2.apply(cmd, null_sink);
    }
    // Also exercise replay external execution under 0-alloc proof
    v2.apply_external_execution(
        ExternalExecutionCommand{SequenceId{9999999}, InstrumentId{1}, OrderId{1}, Quantity{1}, Price{1500}},
        null_sink);
    g_track_allocs.store(false, std::memory_order_release);
    const std::uint64_t v2_allocs = g_alloc_count.load(std::memory_order_relaxed);

    g_alloc_count.store(0, std::memory_order_relaxed);
    g_track_allocs.store(true, std::memory_order_release);
    for (const auto& cmd : cmds) {
        v1.apply(cmd, null_sink);
    }
    g_track_allocs.store(false, std::memory_order_release);
    const std::uint64_t v1_allocs = g_alloc_count.load(std::memory_order_relaxed);

    CHECK(v2_allocs == 0ULL);
    std::cout << "[M2 ZERO-ALLOC] 50,000 cmds hot-path allocations: V2Engine=" << v2_allocs
              << " (EXACT ZERO), V1Engine=" << v1_allocs << ".\n";
#else
    for (const auto& cmd : cmds) {
        v2.apply(cmd, null_sink);
        v1.apply(cmd, null_sink);
    }
    CHECK(v1.snapshot() == v2.snapshot());
    std::cout << "[M2 ZERO-ALLOC] Skipped operator-new override under ASan (verified 50k parity).\n";
#endif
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

    test_occupancy_bitmap();
    test_slab_pool_and_flat_map();
    test_golden_fixtures_for<V2Engine>("V2Engine(FlatMap)", fixtures_dir);
    test_golden_fixtures_for<V2EngineStdMap>("V2Engine(StdMap)", fixtures_dir);
    test_replay_differential_v1_vs_v2();

    // 100,000+ differential commands across 3 distinct regimes
    {
        EngineConfig cfg;
        cfg.instruments.push_back(InstrumentConfig{
            InstrumentId{1}, "TIGHT1", Price{100}, Price{104}, Quantity{1}, Quantity{100}, 3});
        cfg.instruments.push_back(InstrumentConfig{
            InstrumentId{2}, "TIGHT2", Price{200}, Price{204}, Quantity{1}, Quantity{100}, 3});
        run_differential_regime<V2Engine>("r1_tight_cap3_flat", cfg, 0xD1FF0001ULL, 3, 30000, 1);
        run_differential_regime<V2EngineStdMap>("r1_tight_cap3_stdmap", cfg, 0xD1FF0001ULL, 3, 15000, 10);
    }
    {
        EngineConfig cfg;
        cfg.instruments.push_back(InstrumentConfig{
            InstrumentId{10}, "M1", Price{1000}, Price{1500}, Quantity{1}, Quantity{500}, 64});
        cfg.instruments.push_back(InstrumentConfig{
            InstrumentId{20}, "M2", Price{5000}, Price{5500}, Quantity{1}, Quantity{500}, 64});
        cfg.instruments.push_back(InstrumentConfig{
            InstrumentId{30}, "M3", Price{9000}, Price{9500}, Quantity{1}, Quantity{500}, 64});
        cfg.instruments.push_back(InstrumentConfig{
            InstrumentId{40}, "M4", Price{12000}, Price{12500}, Quantity{1}, Quantity{500}, 64});
        run_differential_regime<V2Engine>("r2_multi_500ticks_flat", cfg, 0xD1FF0002ULL, 10, 50000, 500);
    }
    {
        // Full 3-level 64^3 = 262,144 tick band exercising top_, mid_, and leaf_ words!
        EngineConfig cfg;
        cfg.instruments.push_back(InstrumentConfig{
            InstrumentId{77}, "FULL262K", Price{1}, Price{262144}, Quantity{1}, Quantity{1000}, 512});
        run_differential_regime<V2Engine>("r3_full_262k_bitmap", cfg, 0xD1FF0003ULL, 12, 20000, 5000);
    }

    test_zero_allocation_hot_path();

    if (g_failures != 0) {
        std::cerr << "Milestone 2 tests FAILED with " << g_failures << " failure(s).\n";
        return 1;
    }

    std::cout << "Milestone 2 V2 zero-allocation engine suite PASSED.\n";
    return 0;
}
