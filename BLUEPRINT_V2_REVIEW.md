# AstraX — Blueprint v2 Review & Living Architecture Baseline

> **Document Purpose:** Living record of the Blueprint v2 adversarial review, accepted rules, required corrections, and Milestone 0 contract. Whenever an architecture rule, event contract, configuration constraint, or milestone requirement changes during implementation, it must be updated or recorded here.

---

I agree with the direction of Blueprint v2, especially the move to golden tests, real-data replay, explicit participant ownership, and milestone-based development.

But I would not approve it for implementation unchanged.

I tried to attack it from the perspective of an adversarial test engineer: construct command sequences that exercise two rules simultaneously, rather than checking each rule independently. That exposes several genuine contradictions.

**The most important finding is that the capacity rule is incorrect as written.** There are also unresolved questions around event atomicity, replacement behavior, market-order protection, and the proposed ITCH replay adapter.

---

# 1. Critical contradictions

## 1.1 Capacity rule: partial fills do not necessarily free a slot

Blueprint v2 says:

> If an order trades and still has a remainder to rest, it must have fully consumed at least one resting order, which freed a slot.

That is false as an unqualified statement unless preflight is formalized.

Consider an instrument with a maximum of two live orders.

Initial book:

| Order | Side | Price | Quantity |
| ----- | ---- | ----- | -------- |
| A     | Sell | 100   | 100      |
| B     | Sell | 101   | 100      |

Both slots are occupied.

Incoming command:

```plaintext
BUY 10 @ 100 GTC
```

Result of matching:

- A sells 10.
- A still has 90 remaining.
- Incoming buy has 0 remaining.

That particular command fully executes, so no capacity issue.

Now change the incoming quantity:

```plaintext
BUY 110 @ 100 GTC
```

Result:

- A sells 100 and is completely removed.
- Incoming buy has 10 remaining.
- One slot is now available.
- Incoming order can rest.

But consider this sequence:

Initial book:

| Order | Side | Price | Quantity |
| ----- | ---- | ----- | -------- |
| A     | Sell | 100   | 100      |
| B     | Sell | 101   | 100      |

Incoming:

```plaintext
BUY 50 @ 100 GTC
```

Result:

- A is partially filled.
- A remains live with 50.
- Incoming buy has 0 remaining.

Again, no new slot is needed.

The genuinely problematic case is:

```plaintext
BUY 150 @ 101 GTC
```

Result:

- A is completely consumed.
- B is partially consumed by 50.
- Incoming buy has 0 remaining.

Still no new slot.

To produce the actual capacity failure, we need an incoming order that trades without fully consuming an existing order and still has a remainder. For example:

Initial book:

| Order | Side | Price | Quantity |
| ----- | ---- | ----- | -------- |
| A     | Sell | 100   | 100      |
| B     | Sell | 101   | 100      |

Incoming:

```plaintext
BUY 150 @ 100 GTC
```

Only A is executable at the limit price. It is completely consumed, so one slot is freed and the remaining 50 can rest.

Now use a larger price range:

| Order | Side | Price | Quantity |
| ----- | ---- | ----- | -------- |
| A     | Sell | 100   | 100      |
| B     | Sell | 101   | 100      |

Incoming:

```plaintext
BUY 150 @ 101 GTC
```

A is fully consumed, and B is partially consumed. A slot is freed.

The correct counterexample requires the incoming order to partially consume a resting order without fully consuming any resting order, while still having a remainder. That is possible when the incoming quantity exceeds the first resting order's quantity only if the first order is not fully consumed—which is impossible by definition.

So there is a useful distinction:

- If the incoming order has a remainder after matching and at least one resting order was touched, it must have fully consumed at least one resting order.
- If it did not fully consume any resting order, it could only have partially filled the last touched order and therefore must have exhausted its own quantity.

The original capacity statement is actually correct under ordinary sequential price-time matching, provided every executed resting order is removed only when its remaining quantity reaches zero.

**However, there is still a missing case:** a command may be rejected before matching because the incoming GTC order cannot be guaranteed a resting slot. The engine must determine whether it will need one before changing the book.

The capacity rule should explicitly say:

1. If the incoming order fully executes, it needs no resting slot.
2. If it does not execute and would rest, it needs one slot.
3. If it partially executes and would rest, any fully consumed resting orders release slots.
4. If no slot is available after considering those removals, reject the entire command without changing the book.

This requires preflight or another mechanism to guarantee the command cannot fail halfway through.

> **Adversarial addendum (STP + full book):** Note also the interaction with self-trade prevention (STP): if the book is full, an incoming GTC order does not trade at all because the best opposite order is self-owned, STP cancels the incoming order rather than resting it — so no slot is needed (or if STP happens after partial fills, the remainder is cancelled by STP and never rests). Capacity preflight must evaluate STP consistently with matching so no partial mutation ever occurs before rejection.

**Verdict:** retain per-instrument capacity, but formalize capacity preflight and test it. The original explanation needs correction.

## 1.2 FOK and self-trade prevention

The blueprint says FOK preflight stops at the first resting order owned by the incoming participant.

That is a reasonable policy, but the exact behavior needs a test.

Initial asks:

| Order | Owner | Price | Quantity |
| ----- | ----- | ----- | -------- |
| A     | Alice | 100   | 50       |
| B     | Bob   | 100   | 50       |
| C     | Alice | 101   | 50       |

Incoming:

```plaintext
Alice: BUY 100 @ 101 FOK
```

The engine can execute against A only if self-trade prevention does not stop the order before that point. But A belongs to Alice.

Therefore:

- FOK preflight encounters A.
- It stops immediately.
- Available executable quantity is zero.
- FOK rejects.
- No book mutation occurs.

Now change the ownership:

| Order | Owner   | Price | Quantity |
| ----- | ------- | ----- | -------- |
| A     | Bob     | 100   | 50       |
| B     | Alice   | 100   | 50       |
| C     | Charlie | 101   | 50       |

Incoming:

```plaintext
Alice: BUY 50 @ 101 FOK
```

A is fillable before the self-owned order B.

The FOK can execute 50 against A and finish. B remains untouched.

That behavior is reasonable, but it must be explicit:

**FOK succeeds if sufficient quantity is available before the first self-owned resting order.**

It does not need to inspect liquidity behind that self-owned order.

## 1.3 Modify semantics: the new field is better, but replacement is incomplete

The change from `new_quantity` to `new_open_quantity` is excellent.

It eliminates an important ambiguity after partial execution.

But consider:

Initial order:

```plaintext
Order 10
BUY 100 @ 100
```

It trades 40.

Remaining open quantity:

```plaintext
60
```

Now modify:

```plaintext
new_open_quantity = 80
new_price = 100
```

This means increase remaining quantity from 60 to 80.

That should produce a new order ID and lose priority.

Now consider:

```plaintext
new_open_quantity = 60
new_price = 100
```

No change. Reject with `ModifyNoChange`.

Now:

```plaintext
new_open_quantity = 30
new_price = 100
```

Reduce open quantity to 30 while retaining priority.

All good.

But what happens if the new price changes while the requested open quantity decreases?

```plaintext
new_open_quantity = 30
new_price = 99
```

This is a price change, so it must lose priority and receive a new ID, even though the quantity decreases.

The rules imply this, but should say so directly:

**Only a same-price strict quantity reduction preserves priority. Every other valid change is a replacement.**

Also, the replacement's client ID is missing from `Modify`.

Blueprint v2's `Modify` has no replacement client ID. That is acceptable only if the client submission identity remains attached to the original order or if replacement submissions are not considered new client submissions.

Adopted recommendation:

- Preserve the original `ClientOrderId` for a modification.
- Give the replacement a fresh engine `OrderId`.
- Treat the modification as a change to the existing client submission, not a new client submission.

That keeps the command model simple.

## 1.4 Replacement atomicity

Consider:

- An existing order occupies one slot.
- The instrument is at maximum capacity.
- A modification changes price and increases quantity.
- The new price crosses the opposite book.

The old order must not disappear if the replacement fails validation.

The v2 statement that the old slot is freed first is not enough.

Define a transaction-like sequence:

1. Verify original order exists.
2. Verify owner.
3. Validate new price and quantity.
4. Determine replacement behavior.
5. Reserve all necessary resources.
6. Only then commit removal and replacement.
7. Emit events in a documented order.

For V1, standard containers may allocate during commit. If an allocation throws and the operation is declared `noexcept`, the process terminates. That is acceptable under the proposed fatal-allocation policy, but it is not the same as guaranteeing recoverable rollback.

Be precise about that distinction.

---

# 2. More command sequences that need explicit answers

These are the tests required before considering `MATCHING_RULES.md` complete.

## 2.1 Market-order protection

Instrument:

```plaintext
min_price = 90
max_price = 110
```

Book:

```plaintext
ASK 100 x 10
ASK 111 x 10
```

Incoming:

```plaintext
BUY MARKET 15 IOC
```

The stated price-band protection should mean the market buy cannot execute above 110.

Expected:

- Execute 10 at 100.
- Do not execute the ask at 111.
- Cancel the remaining 5.

Explicit rule added:

- Market buy effective limit = instrument `max_price`.
- Market sell effective limit = instrument `min_price`.

(Note: under normal operation, no resting order can be placed outside `[min_price, max_price]`, so if an order exists at 111 via widening/narrowing config or external replay, the effective limit still strictly prevents execution outside the band. We also test boundary execution right at `max_price` / `min_price`.)

## 2.2 Market GTC rejection

```plaintext
BUY MARKET 10 GTC
```

Rejected.

Validation order: type/TIF compatibility precedes price rules. Thus a market GTC order with a nonzero price rejects for invalid TIF (`InvalidTimeInForce`), not invalid market price (`InvalidPrice`).

Golden tests must lock this deterministic validation precedence.

## 2.3 Market order with no liquidity

```plaintext
BUY MARKET 10 IOC
```

Empty book.

Expected:

1. `Accepted` (with freshly assigned engine `OrderId`).
2. `Cancelled` with reason `Unfilled` (or `ImmediateOrCancelRemainder`).
3. `CommandComplete`.
4. No trade.
5. No resting order.

IDs are assigned only after all pre-acceptance checks pass. Event order is explicit.

## 2.4 IOC with a self-owned resting order

Book:

| Order | Owner | Side | Price | Quantity |
| ----- | ----- | ---- | ----- | -------- |
| A     | Bob   | Sell | 100   | 10       |
| B     | Alice | Sell | 101   | 10       |

Incoming:

```plaintext
Alice: BUY 15 @ 101 IOC
```

Expected:

- `Accepted`
- `Trade` 10 against Bob @ 100
- Encounter Alice's own order B
- `Cancelled` incoming remainder 5 due to `SelfTradePrevention`
- Leave B untouched
- `CommandComplete`

## 2.5 FOK with sufficient quantity but a self-owned order in the middle

Book:

| Order | Owner   | Price | Quantity |
| ----- | ------- | ----- | -------- |
| A     | Bob     | 100   | 10       |
| B     | Alice   | 100   | 10       |
| C     | Charlie | 100   | 10       |

Incoming:

```plaintext
Alice: BUY 10 @ 100 FOK
```

Expected:

- Fill A for 10.
- Stop; the required quantity is already satisfied.
- Leave B and C untouched.
- Accept.

The implementation must not reject simply because it encounters a self-owned order after already finding enough liquidity.

## 2.6 Modify after partial fill

Book:

```plaintext
Order 10: BUY 100 @ 100
```

After trading 40, remaining quantity is 60.

Command 1:

```plaintext
Modify Order 10:
new_open_quantity = 30
new_price = 100
```

Expected:

- `Reduced`.
- Remaining quantity 30.
- Same order ID.
- Same FIFO position.

Command 2:

```plaintext
Modify Order 10:
new_open_quantity = 70
new_price = 100
```

Expected:

- Original removed.
- Replacement gets fresh ID.
- New quantity 70.
- New priority.

The golden format must distinguish original quantity from current open quantity (and explicitly verify remaining open quantity in snapshots).

---

# 3. The event interface has an important hole

Blueprint v2 proposes:

```cpp
template <class Sink>
void apply(const Command& cmd, Sink& sink) noexcept;
```

The engine emits events as they happen. Each event carries:

- Command sequence (`SequenceId`).
- Index within command (`std::uint32_t` or `std::uint64_t`, 0-based).

Missing piece: an explicit end-of-command event.

## Required change

Add a `CommandComplete` event as an explicit batch boundary.

Conceptually:

```cpp
struct EventHeader {
    SequenceId sequence;
    std::uint64_t event_index; // 0-based per command
};

struct CommandComplete {
    EventHeader header;
};
```

Example event stream:

```plaintext
(sequence=100, index=0) Accepted
(sequence=100, index=1) Trade
(sequence=100, index=2) Trade
(sequence=100, index=3) Rested
(sequence=100, index=4) CommandComplete
```

Even rejected commands emit:

```plaintext
(sequence=101, index=0) Rejected
(sequence=101, index=1) CommandComplete
```

Now consumers can:

- Group events by command.
- Detect missing events.
- Know when a command's result is complete.
- Compare deterministic event streams.
- Publish downstream command-level updates safely.

Event index type is `std::uint64_t` and strictly starts at `0` for every command, incrementing by `1` for every emitted event including `CommandComplete`.

---

# 4. ITCH replay: excellent addition, but the proposed mapping is not sound enough

Original Blueprint v2 mapping:

| ITCH message   | Proposed operation      |
| -------------- | ----------------------- |
| Add            | New GTC                 |
| Partial cancel | Modify smaller quantity |
| Delete         | Cancel                  |
| Replace        | Cancel + new            |
| Execution      | Opposite-side IOC       |

## 4.1 ITCH replacement

Translate ITCH replace into one AstraX `Modify`:

- Assign one AstraX sequence.
- Preserve the participant/owner.
- Give the replacement a new engine order ID.
- Update the ITCH-reference-to-engine-ID mapping.

## 4.2 ITCH executions

Do NOT map ITCH executions to synthetic opposite-side IOCs, because an external execution identifies a specific resting order (e.g., B behind A at the same price level) which FIFO matching cannot guarantee consuming.

Better approach: implement a separate replay-only interface:

```plaintext
apply_external_execution(
    instrument,
    order_id,
    executed_quantity,
    execution_price
)
```

Distinguish two validation modes:

1. **Book-state replay:** Does AstraX maintain the same resting orders and quantities as the feed?
2. **Matching-policy verification:** Does AstraX independently generate the same execution decisions under its own matching rules?

## 4.3 Giving every ITCH order a unique owner

Acceptable as a deliberate compatibility workaround for initial book reconstruction, with documented limitations:

- Tests price-level and order-state replay.
- Does not test participant-level self-trade prevention.
- Does not reproduce original participant ownership semantics.
- Where ITCH messages provide attribution (e.g. MPID), preserve it when available.

---

# 5. The bitmap design is now much clearer

Three-level occupancy hierarchy:

- **Top-level summary:** 1 × 64-bit word
- **Middle-level summary:** 64 × 64-bit words
- **Leaf bitmap:** 4,096 × 64-bit words
- **Total representable price levels:** $64^3 = 262,144$

At a ₹0.05 tick:

- Two levels cover $4,096$ prices (approx. ₹205).
- Three levels cover $262,144$ prices; exact span between first and last tick is $(262,144 - 1) \times ₹0.05 = ₹13,107.15$.

**Overflow safety requirement:** Never compute `max_price - min_price + 1` in signed arithmetic without proving overflow cannot occur.

Configuration validation must safely establish:

- Positive bounds (`min_price > 0`, `max_price > 0`).
- Ordered bounds (`min_price <= max_price`).
- Supported number of price levels (`<= 262,144` or configured bitmap max, computed via unsigned difference).
- Valid conversion to bitmap index type.

---

# 6. Quantity and configuration: accept with one clarification

- `Quantity` represents integer lots.
- Exchange-facing adapter converts external units into lots and validates lot size before creating an engine command.
- Remove `lot_size` from the core `InstrumentConfig` (boundary concern only).
- Check $\text{max\_quantity} \times \text{max\_live\_orders} \leq \text{UINT64\_MAX}$ via division to avoid multiplication overflow:

```cpp
if (max_quantity >
    std::numeric_limits<Quantity>::max() / max_live_orders) {
    // Invalid configuration
}
```

This guarantees aggregate level quantities never overflow provided every live order's remaining quantity is `<= max_quantity` and `max_live_orders` is strictly enforced.

---

# 7. `noexcept` and the sink contract need tightening

API:

```cpp
template <class Sink>
void apply(const Command& cmd, Sink& sink) noexcept;
```

Requirements:

1. The sink's event-emission method (`on_event`) must itself be `noexcept` (enforced via C++20 concept / `static_assert`).
2. The sink must not call back into the matching engine (non-reentrant).
3. Sink failure must have a defined policy (backpressure blocking is allowed; silent event drop is forbidden; unrecoverable failure aborts).
4. Event ordering must be documented.
5. `CommandComplete` must always be emitted for every `apply()` call.
6. The engine must not silently continue after an incomplete event stream.
7. Benchmarks must not include arbitrary logging or console output.

---

# 8. Benchmarking: accept the Linux publication rule, qualify the Mac claim

- **Develop on Mac; publish serious performance claims from controlled bare-metal Linux hardware.**
- Mac remains useful for functional microbenchmarks, comparative V1/V2 measurements, allocation counts, relative operation costs, instrumentation, and profiling.
- Open-loop benchmark harness must schedule arrivals independently from operation completion, and report:
  - Scheduled arrival
  - Actual processing start
  - Completion
  - Queueing delay
  - Service time
  - End-to-end latency

---

# 9. Golden tests need an actual file format

Milestone 0 requires defining a concrete, implementation-independent golden test format containing:

- Instrument setup & initial configuration
- Ordered commands
- Expected event stream (including exact event indices and `CommandComplete`)
- Expected final book snapshot
- Expected rejection reasons where applicable

Golden fixtures must never compute expected outputs using the engine under test.

---

# 10. Revised acceptance status

| Component                     | Decision                  | Required adjustment                                   |
| ----------------------------- | ------------------------- | ----------------------------------------------------- |
| Multi-instrument architecture | Accept                    | None                                                  |
| Participant ownership         | Accept                    | Define trusted ownership boundary                     |
| Integer lots                  | Accept                    | Keep conversion at input boundary                     |
| Monotonic order IDs           | Accept                    | Define event behavior for accepted non-resting orders |
| Sequence IDs                  | Accept                    | Define monotonicity validation                        |
| Matching rules                | Accept with tests         | Lock exact event ordering                             |
| Self-trade prevention         | Accept                    | Add golden edge cases                                 |
| FOK preflight                 | Accept                    | Explicitly stop at first self-owned order             |
| Modify semantics              | Accept                    | Define all replacement combinations                   |
| Capacity policy               | Accept with clarification | Explicit preflight and full-book tests                |
| Sink API                      | Accept with adjustment    | Add command completion and sink contract              |
| V1 map/list                   | Accept                    | None                                                  |
| ITCH replay                   | Accept with redesign      | Do not use synthetic IOC for specific executions      |
| Three-level bitmap            | Accept                    | Safe price-band arithmetic                            |
| Per-instrument pool           | Accept                    | None                                                  |
| Flat hash table               | Experiment                | Benchmark before choosing                             |
| Linux benchmarking            | Accept                    | Retain useful Mac measurements                        |
| Open-loop workload            | Accept                    | Separate scheduling from completion                   |
| Concurrency pipeline          | Accept                    | Define ring-full and event publication semantics      |
| Journal and recovery          | Accept                    | Define exact durability guarantees                    |

---

# 11. Revised Milestone 0 — Contract and build foundation

**Deliverables:**

1. CMake and Ninja build.
2. Linux and macOS CI.
3. Core strong types.
4. `MATCHING_RULES.md`.
5. Golden test format.
6. Golden tests for all matching rules.
7. Event ordering and command completion contract.
8. Configuration validation.
9. Design decision log.

**Exit test:**

Both platforms build the test executable, all golden fixtures parse, and the test harness can report the expected outcome—even though the engine implementation is not yet present.

**Required explicit golden test cases (minimum set):**

- Basic limit rest, partial fill, full fill, multi-level fill
- FIFO price-time priority at same price level
- Cancel existing, cancel unknown, cancel wrong owner
- Modify same-price strict reduction (preserves ID & priority)
- Modify no-change rejection (`ModifyNoChange`)
- Modify after partial execution (reduce, then increase -> replacement)
- Replacement with lower quantity but changed price
- Replacement that crosses the opposite book
- Replacement at full capacity (atomic validation before mutation)
- FOK full fill, FOK reject (insufficient liquidity)
- FOK with a self-owned order first
- FOK with enough liquidity before a self-owned order
- IOC partial fill + cancel remainder
- IOC with a self-owned order after a partial fill
- Market order normal execution
- Market order with no liquidity
- Market order reaching its configured price boundary
- Market GTC rejection (including nonzero price precedence test)
- Capacity exhaustion without book mutation (and capacity freed by full consumption)
- Multi-instrument command isolation
- Multiple trades generated by one command
- Event indices and `CommandComplete` verification
- Sequence monotonicity validation & invalid command rejections

---

# 12. Living Change Log & Amendments

> Updates made during implementation are recorded below and reflected in the sections above.

| Date       | Milestone | Area | Change / Clarification | Reference |
| ---------- | --------- | ---- | ---------------------- | --------- |
| 2026-12-26 | M0        | Initial Baseline | Recorded Blueprint v2 adversarial review as the living baseline specification. | `BLUEPRINT_V2_REVIEW.md` |
| 2026-12-26 | M0        | Contract & Types | Authored `MATCHING_RULES.md`, `docs/DESIGN_DECISIONS.md`, C++20 strong types (`types.hpp`), commands (`commands.hpp`), events with `CommandComplete` & 0-based `EventIndex` (`events.hpp`), compile-time `noexcept` `EventSink` concept (`sink.hpp`), overflow-safe config validation (`config.hpp`/`config.cpp`), and replay-only `ExternalExecutionCommand`. | `MATCHING_RULES.md`, `include/astrax/` |
| 2026-12-26 | M0        | Capacity Preflight | Proved full-book capacity preflight is exact and $O(1)$ (inspecting at most best opposite resting order, handling STP, full-fill, and maker-consumption slot release). | `MATCHING_RULES.md` §5.6, `docs/DESIGN_DECISIONS.md` ADR-003 |
| 2026-12-26 | M0        | Golden Fixtures & CI | Defined zero-dependency `.golden` format (`docs/GOLDEN_TEST_FORMAT.md`), strict C++20 parser/harness, 22 adversarial fixtures (`tests/golden/fixtures/`), CMake+Ninja presets, and Linux/macOS CI workflow (`.github/workflows/ci.yml`). Open defaults awaiting user confirmation tracked in `USER_ACTIONS_AND_QUESTIONS.md`. | `tests/golden/`, `.github/workflows/ci.yml` |
| 2026-12-26 | M0 → M1   | Q1–Q5 Locked | Confirmed: (Q1) single atomic `Replaced` event carrying `new_price` & `new_open_quantity`; (Q2) `MARKET FOK` allowed (`price == 0`, band-edge effective limit, normal STP); (Q3) static `[min_price, max_price]` band for V1; (Q4) engine-wide `OrderId` with documented multi-thread deterministic replay caveat; (Q5) `client_id` is pure gateway-validated pass-through — dropped `client_id != 0` / `InvalidClientOrderId` from core. | `MATCHING_RULES.md`, `docs/DESIGN_DECISIONS.md`, `include/astrax/types.hpp` |
| 2026-12-26 | M1        | V1 Reference Engine | Implemented `V1Engine` (`std::map`/`std::list`) implementing both `MatchingEngine` and `ReplayMatchingEngine` (`apply_external_execution`), verified against all 23 golden fixtures (including `23_market_fok_and_stp.golden` and `client_id=0`), replay tests, and 25,000-command adversarial invariant & determinism fuzzing. | `include/astrax/v1_engine.hpp`, `src/v1_engine.cpp`, `tests/test_m1.cpp` |
| 2026-12-26 | M2        | V2 Zero-Alloc Engine & FlatMap A/B | Implemented 3-level 64-ary `OccupancyBitmap` (`bitmap.hpp`), 64B cache-line `OrderSlabPool` (`slab_pool.hpp`), zero-tombstone Knuth backward-shift `FlatUint64Map` (`flat_order_map.hpp`), and `V2EngineImpl<OrderMapPolicy>` (`v2_engine.hpp`). Verified 23/23 golden fixtures, 115,000 differential commands (100% parity with `V1Engine`, including full 262,144-level band), exact `0` hot-path allocations (`V2Engine=0` vs `V1Engine=19,561` over 50k cmds), and comparative dev benchmarks (`V2FlatMap` 2.2–2.7× faster than `V1`, 1.15–1.36× faster than `V2StdMap`, 500ns vs 1,792ns/2,959ns p99.9 service time). Adopted `FlatOrderMapPolicy` as V2 default. | `include/astrax/v2_engine.hpp`, `tests/test_m2.cpp`, `benchmarks/bench_v1_vs_v2.cpp` |
| 2026-12-26 | M3        | ITCH 5.0 Decoder, Replay Adapter & CLI | Implemented big-endian NASDAQ TotalView-ITCH 5.0 binary parser/encoder (`itch50.hpp`/`itch50.cpp`), book-state replay adapter + independent `ItchReferenceBook` oracle (`itch_replay.hpp`) mapping `'U'` to single atomic `Modify` and `'E'`/`'C'` to replay-only `apply_external_execution`, direct `.gz`-streaming `astrax_itch_replay` CLI with `--verify-book` and `--diff-v1` modes (`tools/itch_replay_cli.cpp`), and unit/differential replay tests (`tests/test_m3_itch.cpp`). | `include/astrax/itch50.hpp`, `include/astrax/itch_replay.hpp`, `tools/itch_replay_cli.cpp`, `tests/test_m3_itch.cpp` |
| 2026-12-26 | M4        | Concurrency Pipeline, Binary Journal & Linux Guide | Implemented cache-line-separated lock-free `SpscRing` (`spsc_ring.hpp`), 3-stage `MatchingPipeline` (`pipeline.hpp`) with explicit inbound/outbound ring-full backpressure and atomic `CommandComplete` batch publication (ADR-013), CRC32 binary command/event journal with explicit durability modes (`Buffered`/`SyncPerBatch`/`SyncPerRecord`), torn-tail repair, uncommitted-batch discard, and deterministic crash recovery (`journal.hpp`/`journal.cpp`, ADR-014), M4 test suite + pipeline benchmark, and bare-metal Linux + zero-cost Mac/CI benchmarking guide (`docs/LINUX_BENCHMARK_SETUP.md`). | `include/astrax/spsc_ring.hpp`, `include/astrax/pipeline.hpp`, `include/astrax/journal.hpp`, `docs/LINUX_BENCHMARK_SETUP.md` |
| 2026-12-26 | M5        | Atomic Checkpoints, Incremental Recovery & Batched Benchmarks | Implemented crash-safe atomic `.tmp`+`fsync`+`rename` CRC32 binary checkpointing (`checkpoint.hpp`/`checkpoint.cpp`), `export_checkpoint()`/`from_checkpoint()` on `V1Engine` & `V2Engine`, incremental delta journal recovery (`test_m5_checkpoint_recovery.cpp`, ADR-015), 100-cmd batched sub-tick latency mode in `astrax_bench_v1_vs_v2`, and journal durability/recovery benchmark (`bench_journal.cpp`). | `include/astrax/checkpoint.hpp`, `tests/test_m5_checkpoint_recovery.cpp`, `benchmarks/bench_journal.cpp` |
| 2026-12-26 | M3/Live   | Real NASDAQ ITCH 5.0 Replay Verified | Added `--allow-truncated-eof` to `astrax_itch_replay` and verified against a real 100 MiB prefix of NASDAQ `01302020.NASDAQ_ITCH50.gz` (`8,746,092` real messages across 20 liquid stocks: `AAPL`, `MSFT`, `NVDA`, `TSLA`, `AMZN`, `SPY`, `QQQ`, `FB`, `GOOG`, `GOOGL`, `AMD`, `NFLX`, `INTC`, `BA`, `BABA`, `CSCO`, `PYPL`, `ROKU`, `SQ`, `TQQQ`). Applied `869,816` engine ops (`855,633` client + `14,183` external executions) in `0.476 s` (`18.36 M msgs/s` pure V2) with `0` rejects, `0` V1/V2 divergences, `100%` exact `ItchReferenceBook` resting-book parity (both `unique` and `mpid` owner modes), `23` stub quotes filtered, and `24` real no-op `'U'` replaces remapped cleanly. | `tools/itch_replay_cli.cpp`, `README.md` |
