# AstraX Design Decision Log

> Records key architectural decisions made during Milestone 0 and beyond, their rationale, trade-offs, and cross-references to [`MATCHING_RULES.md`](../MATCHING_RULES.md).

---

## ADR-001: Zero-Overhead Strong Integer Types (`types.hpp`)
- **Status:** Accepted (M0)
- **Decision:** Wrap `InstrumentId`, `ParticipantId`, `ClientOrderId`, `OrderId`, `SequenceId`, `EventIndex`, `Price`, and `Quantity` in distinct trivially-copyable strong structs with `constexpr` operators and `<=>`. Reserve `0` as invalid sentinel for all ID types (`EventIndex` is `0`-based).
- **Rationale:** Prevents silent argument-order bugs (e.g., swapping `Price` and `Quantity`, or `OrderId` and `ClientOrderId`) at compile time with zero runtime overhead.

## ADR-002: Explicit `CommandComplete` Event Boundary & 0-Based `EventIndex`
- **Status:** Accepted (M0)
- **Decision:** Every event carries `EventHeader{SequenceId sequence, EventIndex event_index}` with `event_index` starting at `0` per command. Every `apply()` call terminates with `CommandCompleteEvent` (including rejected commands).
- **Rationale:** Downstream ring-buffer consumers, journals, and golden test diffs cannot safely infer command boundaries from timeouts or gaps. `CommandComplete` makes grouping, missing-event detection, and atomic downstream publication deterministic.

## ADR-003: `O(1)` Full-Book Capacity Preflight
- **Status:** Accepted (M0)
- **Decision:** Keep per-instrument `max_live_orders` capacity. Formalize capacity preflight for `Limit GTC` orders when `live_order_count == max_live_orders`: reject with `InstrumentCapacityFull` before mutation if no crossing opposite order exists; allow if the best opposite order either triggers STP (order won't rest), fully fills the incoming order (order won't rest), or is fully consumed (frees `>= 1` slot before any remainder rests).
- **Rationale:** Fixes the incomplete explanation in Blueprint v2 while guaranteeing zero partial book mutation prior to rejection and avoiding an unnecessary full-book scan.

## ADR-004: Atomic `Replaced` Event for Priority-Losing `Modify`
- **Status:** Accepted (Locked)
- **Decision:** `Modify` only preserves priority on strict same-price quantity reduction (`Reduced` event). All other valid modifications emit a single atomic `Replaced` event carrying `old_order_id`, `new_order_id`, `client_id`, `old_price`, `new_price`, `old_open_quantity`, and `new_open_quantity`, followed by any crossing `Trade` events, `Rested` or `Cancelled(SelfTradePrevention)`, and `CommandComplete`.
- **Rationale:** `Cancelled` + `Accepted` looks like two separate client actions and requires consumers to correlate them; a single `Replaced` event with the new price and open quantity lets downstream consumers see the replacement terms before any resulting trades and maps 1-to-1 with ITCH `Replace`.

## ADR-005: `Market` Effective Price Limits (`MARKET FOK` Allowed, Static Band) & Validation Precedence
- **Status:** Accepted (Locked)
- **Decision:** Type/TIF compatibility precedes price validation (`Market GTC` with nonzero price rejects with `InvalidTimeInForce`, not `InvalidMarketPrice`). Market orders enforce static band edges (`max_price` for buy, `min_price` for sell) with `price == 0`. Both `Market IOC` and `Market FOK` are allowed (`Market FOK` reuses FOK preflight with the band edge as its effective limit and applies STP normally); `Market GTC` is rejected. Keep the static `[min_price, max_price]` band for V1 without a separate dynamic collar command.
- **Rationale:** Deterministic validation order locks edge cases across implementations; `Market FOK` reuses FOK preflight at near-zero complexity; keeping static bands avoids extra state and replay commands in V1.

## ADR-006: Overflow-Safe Configuration Validation & Boundary-Only `lot_size`
- **Status:** Accepted (M0)
- **Decision:** Remove `lot_size` from `InstrumentConfig` (handled by input adapter). Validate price-band span using unsigned subtraction `uint64_t(max_price) - uint64_t(min_price) < 262,144` (3-level bitmap capacity $64^3$) and aggregate quantity bound via division `max_quantity <= UINT64_MAX / max_live_orders`.
- **Rationale:** Eliminates signed overflow UB and multiplication overflow bugs during config validation.

## ADR-007: Compile-Time `noexcept` `EventSink` Concept
- **Status:** Accepted (M0)
- **Decision:** Enforce `{ sink.on_event(ev) } noexcept -> std::same_as<void>` via a C++20 concept on `apply()`. Document fatal-allocation policy in V1 vs zero-allocation pre-allocated pools in V2, non-reentrancy, and no-drop backpressure semantics.
- **Rationale:** Ensures `apply() noexcept` cannot be accidentally violated by throwing sinks, and makes the V1 vs V2 allocation distinction explicit.

## ADR-008: Zero-Dependency Plain-Text `.golden` Fixture Format
- **Status:** Accepted (M0)
- **Decision:** Define a strict, human-readable, line-oriented `.golden` fixture DSL parsed by a standalone C++20 parser with zero third-party dependencies. Fixtures distinguish `orig_qty` and `open_qty` in snapshots and encode exact expected `EventHeader` indices including `CommandComplete`.
- **Rationale:** Keeps Milestone 0 completely offline-buildable, fast to compile on Linux and macOS, strictly independent of engine implementation, and easy to inspect in code review diffs.

## ADR-009: Replay-Only `ExternalExecutionCommand` for ITCH Executions
- **Status:** Accepted (M0)
- **Decision:** Separate ITCH execution replay into a dedicated replay-only `ExternalExecutionCommand` targeting a specific `OrderId` instead of synthesizing an opposite-side `IOC`.
- **Rationale:** An external execution report identifies a specific resting order, which FIFO matching cannot guarantee targeting when another order stands ahead in the queue. Separates book-state replay verification from matching-policy verification.

## ADR-010: Engine-Wide Monotonic `OrderId` & Gateway-Only `ClientOrderId` Validation
- **Status:** Accepted (Locked)
- **Decision:**
  1. Allocate `OrderId` strictly monotonically starting at `1` across the entire single-threaded engine instance.
  2. Treat `ClientOrderId` as an opaque `uint64_t` pass-through echoed by the core (including `0`); drop `client_id != 0` / `InvalidClientOrderId` from core validation. Uniqueness and non-zero `ClientOrderId` checks belong exclusively at the gateway boundary.
- **Rationale:** With one matching thread, an engine-wide `OrderId` counter is simple and keeps event logs unambiguous. Dropping `client_id != 0` eliminates an extra rejection reason, validation-order slot, and golden fixture for a gateway concern while keeping core memory strictly bounded.
- **Multi-Threading Scaling Caveat:** If instruments are later partitioned across multiple matching threads, engine-wide `OrderId` allocation **must be revisited** (e.g., per-instrument or per-shard `OrderId` space). Sharing a cross-thread counter would make `OrderId` assignment depend on thread scheduling/timing and break deterministic replay.

## ADR-011: V2 Zero-Allocation Book Architecture (3-Level Bitmap + 64B Slab Pool + Zero-Tombstone Flat Map)
- **Status:** Accepted (M2)
- **Decision:** Implement `V2EngineImpl<OrderMapPolicy>` with:
  1. Three-level 64-ary `OccupancyBitmap` (`1` top word, `64` middle words, up to `4,096` leaf words = `262,144` price levels) providing $O(1)$ `find_min`, `find_max`, `find_next_above`, and `find_prev_below` via `<bit>` (`std::countr_zero`/`std::countl_zero`).
  2. Direct-indexed 16-byte `PriceLevelHead` arrays per side with intrusive `uint32_t`-indexed doubly-linked FIFO queues.
  3. Per-instrument pre-allocated `OrderSlabPool` of `alignas(64)` 64-byte `OrderNode` slots (`sizeof(OrderNode) == 64`).
  4. Policy-selectable order lookup (`FlatOrderMapPolicy` using Knuth backward-shift zero-tombstone open addressing vs `StdOrderMapPolicy` using pre-reserved `std::unordered_map`) so both can be benchmarked apples-to-apples before finalizing the default.
- **Rationale:** Guarantees strictly zero dynamic heap allocations on `apply()` and `apply_external_execution()` under `FlatOrderMapPolicy`, keeps active order nodes single-cache-line sized, prevents tombstone degradation over billions of cancels, and maintains 100% behavioral parity verified differentially against `V1Engine`.
- **A/B Benchmark Evidence (Apple Silicon dev comparative run, 500k cmds, 4 instruments):** `V2Engine(FlatMap)` reached `21.3 ns/cmd` (`46.88 M cmds/s`, tight book) and `22.4 ns/cmd` (`44.72 M cmds/s`, deep book) with `0` hot-path allocations, beating `V2Engine(StdMap)` (`29.0` / `25.8 ns/cmd`) and `V1Engine` (`57.4` / `49.4 ns/cmd`), and achieving `500 ns` p99.9 open-loop service time vs `1,792 ns` (`StdMap`) and `2,959 ns` (`V1`). Serious publication numbers remain gated on controlled bare-metal Linux hardware. `FlatOrderMapPolicy` is locked as the `V2Engine` default.

## ADR-012: NASDAQ TotalView-ITCH 5.0 Book-State Replay Adapter & Boundary Filtering
- **Status:** Accepted (M3)
- **Decision:** Keep all ITCH 5.0 wire parsing, Price(4) → integer tick scaling (`price_divisor`, default `100` = `$0.01` ticks covering `$0.01`–`$2,621.44` in `262,144` levels), `lot_size` conversion, stub-quote filtering, Stock Directory `'R'` locate binding, and `order_ref -> OrderId` tracking strictly in the replay adapter (`itch50.hpp`, `itch_replay.hpp`, `itch_replay_cli.cpp`). Map price-changing or quantity-increasing `'U'` Replaces to a single atomic `ModifyCommand` (1 sequence, fresh `OrderId`, back of FIFO queue); map rare same-price `new_qty <= old_open_qty` `'U'` Replaces to `Cancel` + `NewOrder` so NASDAQ ITCH `'U'` unconditionally loses time priority (even on unchanged price/size). Route `'E'`/`'C'` Executions to replay-only `apply_external_execution` targeting the exact `OrderId`, auditing pre-execution queue priority (`AtBestPriceFifoHead` vs `AtBestPriceBehindHead` vs `WorseThanBestPrice`). Support both `UniquePerOrder` (book-state reconstruction default, documented STP limitation) and `PreserveMpidWhenPresent` (`'F'` attribution).
- **Rationale:** Preserves clean separation between book-state replay and matching-policy verification, honors NASDAQ ITCH 5.0's unconditional priority loss on `'U'` replaces without weakening AstraX's client `ModifyCommand` priority-preserving reduction semantics, exposes real-feed execution priority exceptions transparently, and streams directly from `.gz` feeds via `zlib`.

## ADR-013: Lock-Free SPSC Concurrency Pipeline, Ring-Full & Publication Semantics
- **Status:** Accepted (M4)
- **Decision:** Implement a 3-stage `MatchingPipeline<Engine>` (`Producer` → inbound `SpscRing<Command>` → `Matcher` thread owning `Engine` exclusively → outbound `SpscRing<Event>` via `RingEventSink` → `Publisher` thread) with explicit semantics:
  1. **Inbound ring full:** Caller chooses non-blocking `try_submit()` (gateway admission backpressure) or `submit_blocking()`.
  2. **Outbound ring full:** `RingEventSink::on_event() noexcept` applies blocking spin/yield backpressure (`push_blocking`) and **never** drops events or aborts an in-flight command.
  3. **Atomic downstream publication:** Publisher validates every event through `StreamValidatorSink` and publishes complete command batches atomically **only upon receiving `CommandCompleteEvent`**.
  4. **Graceful drain:** `stop_and_drain()` closes inbound, drains all queued commands through Matcher, closes outbound, drains all remaining events through Publisher, and verifies zero dangling open commands.
- **Rationale:** Preserves single-threaded deterministic matching core while decoupling I/O and journaling/publication across isolated CPU cores with zero lost execution events.

## ADR-014: CRC32 Binary Command/Event Journal & Exact Durability Guarantees
- **Status:** Accepted (M4)
- **Decision:** Implement append-only little-endian binary journals (`ASTXJRN1`, v1) with IEEE 802.3 CRC-32 per record and three explicit durability policies:
  1. `DurabilityMode::Buffered`: POSIX `write()` to OS page cache — survives process crash; does **not** survive kernel panic / power loss.
  2. `DurabilityMode::SyncPerBatch`: `fsync()` at each batch / `CommandComplete` boundary — survives process crash and sudden power loss for every acknowledged batch.
  3. `DurabilityMode::SyncPerRecord`: `fsync()` after every record write — strictest durability, highest latency.
  - **Recovery rules:** Torn partial writes at EOF are cleanly stripped (and optionally truncated in place before resuming appends). Any mid-file CRC32 mismatch fails recovery with `CorruptRecord`. For event journals, any trailing events after the last `CommandCompleteEvent` are discarded as an uncommitted partial command batch.
- **Rationale:** Eliminates raw-struct ABI/padding hazards, explicitly bounds crash vs power-loss guarantees, detects bit-level corruption deterministically, and guarantees recovered engine state is bit-for-bit identical to pre-crash state.

## ADR-015: Crash-Safe Atomic Binary Checkpoints & Incremental Delta Recovery
- **Status:** Accepted (M5)
- **Decision:** Serialize deterministic engine state (`last_seen_sequence`, `next_order_id`, and exact `EngineSnapshot` preserving FIFO order, `orig_qty`, and `open_qty`) to little-endian binary checkpoint files (`ASTXCHK1`, v1) protected by full-file IEEE 802.3 CRC-32. Write atomically via `<path>.tmp` + `fsync()` + `rename()` so a crash mid-checkpoint never corrupts the previous checkpoint. Support `from_checkpoint()` on both `V1Engine` and `V2Engine` and incremental recovery (`recover_engine_from_checkpoint_and_journal`) that skips journal entries `<= checkpoint.last_seen_sequence` and replays only the delta.
- **Rationale:** Keeps restart time bounded in long-running sessions (millions of commands) while preserving 100% bit-for-bit deterministic replay parity and tamper detection.

---

## Performance Experiments (V2Engine bitmap+flatmap)

- **Command:** `./build-release/astrax_bench_v1_vs_v2` (Release build, local macOS dev machine, 3-run medians)
- **Workloads:**
  - Closed-Loop 1: Tight Top-of-Book (500k cmds, 4 instruments, +/-12 ticks)
  - Closed-Loop 2: Deep Book (500k cmds, 4 instruments, +/-2500 ticks)
  - Batched Sub-Tick Service Time (500k cmds, 100-cmd windows)

| Experiment | Tight Top-of-Book | Deep Book | Batched p50 | Decision | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Baseline** | 21.6 ns/cmd | 22.7 ns/cmd | 20.0 ns | Reference | `FlatUint64Map` for `instrument_index_` and `live_orders` |
| **Exp 1:** Linear scan `find_book` | 24.0 ns/cmd (+11%) | 26.0 ns/cmd (+14.5%) | 23.8 ns (+19%) | **Reverted** | Clear loss; suspected cause: branch mispredictions on random instrument IDs |
| **Exp 2:** Single-probe `erase_at` on cancel | 21.6 ns/cmd (0%) | 23.1 ns/cmd (+1.7%) | 20.8 ns (+4%) | **Reverted** | No gain; second lookup likely hits L1-cached slot, so it was nearly free |
| **Exp 3:** Stay on current price level in `match_incoming` | 20.8 ns/cmd (-3.7%) | 23.1 ns/cmd (+1.8%) | 20.0 ns (0%) | **Reverted** | Neutral/noise: tight book spread was 1.5 ns (20.5–22.0 ns) vs 0.8 ns delta; deep book and p50 showed no gain |
