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
  --input data/01302020_100mb.NASDAQ_ITCH50.gz \
  --symbols AAPL,MSFT,NVDA,TSLA,AMZN,SPY \
  --allow-truncated-eof \
  --verify-book --diff-v1
```

## Verified Results (Apple Silicon Bare-Metal Dev Measurements)

> Measurements below were captured on bare-metal Apple Silicon (macOS, Apple Clang 21, `-O3`, unpinned Darwin scheduler; batched 100-cmd windows used to overcome `41.67 ns` `steady_clock` tick resolution). For controlled x86_64 Linux `isolcpus`/`perf stat` procedures, see [`docs/LINUX_BENCHMARK_SETUP.md`](docs/LINUX_BENCHMARK_SETUP.md).

### V1 vs V2 Comparative Microbenchmark (500k mixed commands, 4 instruments)
| Engine | Tight Book Throughput | Deep Book (±2500 ticks) | Batched Service Time (p50 / p99 / p99.9) | Hot-Path Allocs (50k cmds) |
| --- | ---: | ---: | ---: | ---: |
| `V1Engine` (`map+list`) | `17.75 M cmds/s` (`56.4 ns`) | `19.69 M cmds/s` (`50.8 ns`) | `41.7 / 53.3 / 222.5 ns` | `19,561` |
| `V2EngineStdMap` (`bitmap+stdmap`) | `34.44 M cmds/s` (`29.0 ns`) | `38.53 M cmds/s` (`26.0 ns`) | `25.4 / 33.3 / 87.9 ns` | non-zero |
| **`V2Engine` (`bitmap+flatmap`)** | **`46.80 M cmds/s` (`21.4 ns`)** | **`44.59 M cmds/s` (`22.4 ns`)** | **`20.0 / 24.6 / 33.8 ns`** | **`0`** |

### Concurrency Pipeline & Binary Journal Recovery
- **3-stage SPSC `MatchingPipeline<V2Engine>`:** `6.74 M cmds/s` / `19.28 M events/s` (`0` framing violations; verified with 4-slot tiny-ring outbound backpressure & 0 dropped events).
- **Cold CRC-32 crash recovery (`V2Engine`):** `200,000` commands read, verified, and replayed in `0.018 s` (**`11.10 M cmds/s`**); atomic `.tmp`+`fsync`+`rename` checkpoints verified with incremental delta replay.

### Real NASDAQ TotalView-ITCH 5.0 Replay (`01302020.NASDAQ_ITCH50.gz`, 100 MiB slice)
- **Feed volume:** `8,746,092` real NASDAQ ITCH 5.0 messages (`8,916` Stock Directory symbols) streamed directly from `.gz` in **`0.476 s` (`18.36 M msgs/s`, pure V2)**.
- **20-stock basket (`AAPL, MSFT, NVDA, TSLA, AMZN, SPY, QQQ, FB, GOOG, GOOGL, AMD, NFLX, INTC, BA, BABA, CSCO, PYPL, ROKU, SQ, TQQQ`):** `869,816` engine ops (`855,633` client + `14,183` external executions), `0` rejects, `23` stub quotes filtered, `24` real no-op `'U'` replaces remapped cleanly.
- **Verification:** `Engine invariants: PASS`, `V1 vs V2 diff parity: PASS (0 divergences)`, `ItchReferenceBook parity: PASS (100% exact resting book match)` in both `unique` and `mpid` owner modes.
