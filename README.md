# AstraX

Deterministic, zero-allocation C++20 multi-instrument limit order matching engine built contract-first from golden fixtures, verified differentially across two independent implementations (`V1Engine` and `V2Engine`), and tested on real NASDAQ TotalView-ITCH 5.0 data.

## Architecture Overview

| Milestone | Component | Highlights |
| --- | --- | --- |
| **M0** | Contract & Build Foundation | Strong integer types (`types.hpp`), overflow-safe config validation (`config.hpp`), 0-based `EventIndex` + `CommandComplete` boundary (`events.hpp`), compile-time `noexcept` `EventSink` concept (`sink.hpp`), 23 `.golden` fixtures, CMake/Ninja presets, Linux & macOS CI. |
| **M1** | V1 Reference Engine | `std::map` + `std::list` oracle (`v1_engine.hpp`), passes 23/23 golden fixtures, replay `apply_external_execution`, and 25,000-command adversarial invariant & determinism fuzzing. |
| **M2** | V2 Zero-Allocation Engine | 3-level 64-ary occupancy bitmap (`262,144` price levels, `bitmap.hpp`), 64B cache-line intrusive slab pool (`slab_pool.hpp`), zero-tombstone Knuth backward-shift flat hash map (`flat_order_map.hpp`), `0` hot-path allocations proven over 50k commands, 115k-command differential parity with `V1Engine`. |
| **M3** | NASDAQ ITCH 5.0 Replay | Big-endian ITCH 5.0 binary parser/encoder (`itch50.hpp`), `ItchReplayAdapter` + `ItchReferenceBook` verifier (`itch_replay.hpp`), direct `.gz`-streaming `astrax_itch_replay` CLI with `--verify-book`, `--diff-v1`, ET time-window reporting, and execution queue-head priority auditing. |
| **M4** | Pipeline & Crash Recovery | Cache-line-separated lock-free `SpscRing` (`spsc_ring.hpp`), 3-stage `MatchingPipeline` with blocking outbound backpressure and atomic `CommandComplete` batch publication (`pipeline.hpp`), CRC32 binary command/event journal with explicit durability modes and torn-tail crash recovery (`journal.hpp`). |
| **M5** | Checkpoints & Benchmarks | Crash-safe atomic `.tmp`+`fsync`+`rename` CRC32 binary book checkpoints (`checkpoint.hpp`), incremental journal delta recovery on `V1Engine` & `V2Engine`, 100-command batched sub-tick latency benchmark, and journal durability/recovery benchmark (`bench_journal.cpp`). |

## Documentation
- [`MATCHING_RULES.md`](MATCHING_RULES.md) — Normative matching rules, validation precedence, capacity preflight, FOK/STP, and event ordering contract.
- [`docs/DESIGN_DECISIONS.md`](docs/DESIGN_DECISIONS.md) — Architecture Decision Records (ADR-001 through ADR-015).
- [`docs/GOLDEN_TEST_FORMAT.md`](docs/GOLDEN_TEST_FORMAT.md) — Implementation-independent `.golden` fixture DSL specification.
- [`docs/LINUX_BENCHMARK_SETUP.md`](docs/LINUX_BENCHMARK_SETUP.md) — Controlled bare-metal Linux host tuning (`isolcpus`, `perf stat`) and zero-cost local profiling guide.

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
# Comparative V1 vs V2 (StdMap vs FlatMap) closed-loop, batched sub-tick, & open-loop microbenchmark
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

## Local Measurements & Replay Verification

> Measurements below were captured on bare-metal Apple Silicon (macOS, Apple Clang 21, `-O3`, unpinned Darwin scheduler; batched 100-cmd windows used to overcome `41.67 ns` `steady_clock` tick quantization). They are comparative development measurements rather than isolated bare-metal Linux p99.9 claims; see [`docs/LINUX_BENCHMARK_SETUP.md`](docs/LINUX_BENCHMARK_SETUP.md).

### 1. Synthetic Core Microbenchmark (V1 vs V2, 500k mixed commands, 4 instruments)
| Engine | Tight Book (±12 ticks) | Deep Book (±2500 ticks) | Batched Service Time (p50 / p99 / p99.9) | Hot-Path Allocs (50k cmds) |
| --- | ---: | ---: | ---: | ---: |
| `V1Engine` (`map+list`) | `17.75 M cmds/s` (`56.4 ns`) | `19.69 M cmds/s` (`50.8 ns`) | `41.7 / 53.3 / 222.5 ns` | `19,561` |
| `V2EngineStdMap` (`bitmap+stdmap`) | `34.44 M cmds/s` (`29.0 ns`) | `38.53 M cmds/s` (`26.0 ns`) | `25.4 / 33.3 / 87.9 ns` | non-zero |
| **`V2Engine` (`bitmap+flatmap`)** | **`46.80 M cmds/s` (`21.4 ns`)** | **`44.59 M cmds/s` (`22.4 ns`)** | **`20.0 / 24.6 / 33.8 ns`** | **`0`** |

### 2. Concurrency Pipeline & Crash Recovery
- **3-stage SPSC `MatchingPipeline<V2Engine>`:** `6.74 M cmds/s` / `19.28 M events/s` (`0` framing violations; verified with 4-slot outbound ring backpressure and 0 dropped events).
- **Cold CRC-32 crash recovery (`V2Engine`):** `200,000` commands read, verified, and replayed in `0.018 s` (`11.10 M cmds/s`); atomic `.tmp`+`fsync`+`rename` checkpoints verified with incremental delta replay.

### 3. NASDAQ TotalView-ITCH 5.0 Book-State Replay (100 MiB Pre-Market Slice of `01302020.NASDAQ_ITCH50.gz`)
- **Time range covered:** `03:02:33.404 ET -> 08:35:01.193 ET` (pre-market only; System Events `'O'` Start of Messages and `'S'` 04:00 System Hours observed; does **not** reach the `'Q'` 09:30 regular market open).
- **20-stock basket** (`AAPL, MSFT, NVDA, TSLA, AMZN, SPY, QQQ, FB, GOOG, GOOGL, AMD, NFLX, INTC, BA, BABA, CSCO, PYPL, ROKU, SQ, TQQQ`):
  - **Total feed scanned:** `8,746,092` ITCH 5.0 messages (`8,916` Stock Directory symbols) in `0.474 s` (`18.46 M msgs/s` feed scan/decode incl. gzip).
  - **Engine ops applied:** `869,841` (`855,658` client commands + `14,183` external executions) → **`1.84 M ops/s`** end-to-end applied rate (incl. gzip decompression, decoding, symbol filtering, and adapter tracking).
  - **ITCH `'U'` replace handling:** `37,442` via single atomic `ModifyCommand`, plus `1` same-price quantity-decrease and `24` same-price unchanged-quantity replaces explicitly reset via `Cancel` + `NewOrder` so every ITCH `'U'` loses FIFO priority as specified by NASDAQ ITCH 5.0.
  - **Execution queue-position audit (`14,183` executions):** `14,182` (**`99.99%`**) executed strictly at best-price FIFO head, `1` executed at best price behind FIFO head, `0` executed worse than best price. *(Note: ITCH book-state replay applies executions by target `OrderId` and verifies resting-book maintenance; independent matching rules are verified by the 23 golden fixtures and 115k-command `V1Engine`/`V2Engine` differential tests.)*
  - **Verification:** `0` rejects, `23` out-of-band stub quotes filtered, `Engine invariants: PASS`, `V1 vs V2 diff parity: PASS (0 divergences)`, `ItchReferenceBook parity: PASS`.
