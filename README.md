# AstraX

Deterministic, zero-allocation C++20 multi-instrument financial matching engine built contract-first from golden fixtures, verified differentially against a reference oracle, and equipped with NASDAQ TotalView-ITCH 5.0 replay, a lock-free SPSC pipeline, and CRC32 binary journaling.

## Architecture Overview

| Milestone | Component | Highlights |
| --- | --- | --- |
| **M0** | Contract & Build Foundation | Strong integer types (`types.hpp`), overflow-safe config validation (`config.hpp`), 0-based `EventIndex` + `CommandComplete` boundary (`events.hpp`), compile-time `noexcept` `EventSink` concept (`sink.hpp`), 23 `.golden` fixtures, CMake/Ninja presets, Linux & macOS CI. |
| **M1** | V1 Reference Engine | `std::map` + `std::list` oracle (`v1_engine.hpp`), passes 23/23 golden fixtures, replay `apply_external_execution`, and 25,000-command adversarial invariant & determinism fuzzing. |
| **M2** | V2 Zero-Allocation Engine | 3-level 64-ary occupancy bitmap (`262,144` price levels, `bitmap.hpp`), 64B cache-line intrusive slab pool (`slab_pool.hpp`), zero-tombstone Knuth backward-shift flat hash map (`flat_order_map.hpp`), `0` hot-path allocations proven over 50k commands, 115k-command differential parity with `V1Engine`. |
| **M3** | NASDAQ ITCH 5.0 Replay | Big-endian ITCH 5.0 binary parser/encoder (`itch50.hpp`), `ItchReplayAdapter` + independent `ItchReferenceBook` oracle (`itch_replay.hpp`), direct `.gz`-streaming `astrax_itch_replay` CLI with `--verify-book` and `--diff-v1`. |
| **M4** | Pipeline & Crash Recovery | Cache-line-separated lock-free `SpscRing` (`spsc_ring.hpp`), 3-stage `MatchingPipeline` with blocking outbound backpressure and atomic `CommandComplete` batch publication (`pipeline.hpp`), CRC32 binary command/event journal with explicit durability modes and torn-tail crash recovery (`journal.hpp`). |
| **M5** | Checkpoints & Benchmarks | Crash-safe atomic `.tmp`+`fsync`+`rename` CRC32 binary book checkpoints (`checkpoint.hpp`), incremental journal delta recovery on `V1Engine` & `V2Engine`, 100-command batched sub-tick latency benchmark, and journal durability/recovery benchmark (`bench_journal.cpp`). |

## Key Documentation
- [`MATCHING_RULES.md`](MATCHING_RULES.md) — Normative matching rules, validation precedence, capacity preflight, FOK/STP, and event ordering contract.
- [`docs/DESIGN_DECISIONS.md`](docs/DESIGN_DECISIONS.md) — Architecture Decision Records (ADR-001 through ADR-014).
- [`docs/GOLDEN_TEST_FORMAT.md`](docs/GOLDEN_TEST_FORMAT.md) — Implementation-independent `.golden` fixture DSL specification.
- [`docs/LINUX_BENCHMARK_SETUP.md`](docs/LINUX_BENCHMARK_SETUP.md) — Controlled bare-metal Linux host tuning, CPU isolation, `perf stat`, and publication benchmark checklist.
- [`BLUEPRINT_V2_REVIEW.md`](BLUEPRINT_V2_REVIEW.md) — Living architecture review baseline and milestone change log.

## Build & Test (CMake + Ninja)

```bash
# Debug
cmake --preset dev-debug && cmake --build --preset dev-debug && ctest --preset dev-debug --output-on-failure

# ASan + UBSan
cmake --preset ci-asan-ubsan && cmake --build --preset ci-asan-ubsan && ctest --preset ci-asan-ubsan --output-on-failure

# Release
cmake --preset dev-release && cmake --build --preset dev-release && ctest --preset dev-release --output-on-failure
```

## Benchmarks & ITCH 5.0 Replay

```bash
# Comparative V1 vs V2 (StdMap vs FlatMap) closed-loop & open-loop microbenchmark
./build/dev-release/astrax_bench_v1_vs_v2

# 3-stage SPSC concurrency pipeline benchmark
./build/dev-release/astrax_bench_pipeline

# Binary journal durability (Buffered vs fsync) & cold crash-recovery benchmark
./build/dev-release/astrax_bench_journal

# Stream NASDAQ TotalView-ITCH 5.0 directly from .gz with book & V1/V2 differential verification
./build/dev-release/astrax_itch_replay \
  --input /path/to/01302020.NASDAQ_ITCH50.gz \
  --symbols AAPL,MSFT,NVDA,TSLA,SPY \
  --verify-book --diff-v1
```
