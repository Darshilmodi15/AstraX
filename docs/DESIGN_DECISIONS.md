# AstraX Design Decision Log

> Records key architectural decisions made during Milestone 0 and beyond, their rationale, trade-offs, and cross-references to [`BLUEPRINT_V2_REVIEW.md`](../BLUEPRINT_V2_REVIEW.md) and [`MATCHING_RULES.md`](../MATCHING_RULES.md).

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
