# AstraX Matching Rules Specification (`MATCHING_RULES.md`)

> **Status:** Milestone 0 Contract Baseline (v0.1)  
> **Scope:** Normative, implementation-independent behavioral specification of the AstraX deterministic multi-instrument matching engine core. Every V1 (`std::map`/`std::list`) and V2 (3-level occupancy bitmap + slab pool) engine implementation MUST satisfy every invariant, precedence rule, event ordering rule, and golden fixture defined here.

---

## 1. Core Domain Model & Strong Types

All core values are strongly typed integers; no floating-point arithmetic exists anywhere in the matching core.

| Type | Underlying | Valid Domain | Semantics |
| --- | --- | --- | --- |
| `InstrumentId` | `uint32_t` | `>= 1` (`0` invalid) | Identifies an isolated order book and per-instrument capacity pool. |
| `ParticipantId` | `uint64_t` | `>= 1` (`0` invalid) | Trusted owner identity assigned by the gateway boundary; used for authorization and self-trade prevention. |
| `ClientOrderId` | `uint64_t` | any `uint64_t` (`0` allowed) | Opaque client submission correlation identifier echoed by core. Preserved on fills, reductions, and replacements; uniqueness and non-zero validation belong strictly at the gateway boundary. |
| `OrderId` | `uint64_t` | `>= 1` (`0` invalid) | Engine-assigned, globally strictly monotonic (`1, 2, 3, ...`) across the single-threaded engine instance. Allocated **only after** all pre-acceptance checks succeed. |
| `SequenceId` | `uint64_t` | `>= 1` (`0` invalid) | Strictly monotonically increasing command sequence number (`cmd.sequence > last_seen_sequence`). |
| `EventIndex` | `uint64_t` | `>= 0` | Strictly contiguous `0`-based index within each command's event stream (`0, 1, ..., N`). |
| `Price` | `int64_t` | Limit: `[min_price, max_price]` (`min_price >= 1`); Market: `0` | Integer price ticks. |
| `Quantity` | `uint64_t` | `[min_quantity, max_quantity]` (`min_quantity >= 1`) | Integer lots. Conversion from external physical units and lot-size validation occur strictly at the input adapter boundary. |

### 1.1 Trusted Ownership Boundary
The matching core trusts `ParticipantId` on incoming commands as authenticated by the upstream gateway/session layer. The core enforces ownership on `Cancel`, `Modify`, and self-trade prevention (`STP`), and never modifies `ParticipantId`.

### 1.2 Multi-Instrument Isolation
Each configured `InstrumentId` owns an independent order book, price-band configuration, quantity bounds, and live-order capacity limit (`max_live_orders`). Commands targeting instrument `X` can never read, match, cancel, modify, or consume capacity in instrument `Y != X`.

---

## 2. Configuration Validation Contract

Before the engine accepts any commands, `EngineConfig` and every `InstrumentConfig` MUST pass static validation:

1. **Non-empty instrument set:** `EngineConfig.instruments` must contain at least one instrument (`EmptyInstrumentList`).
2. **Valid `InstrumentId`:** `id.value >= 1` (`InvalidInstrumentId`); unique across `EngineConfig` (`DuplicateInstrumentId`).
3. **Valid `symbol`:** Non-empty, length `<= 32`, printable ASCII without whitespace (`InvalidSymbol`); unique across `EngineConfig` (`DuplicateInstrumentSymbol`).
4. **Positive, ordered price bounds:** `min_price.value > 0` (`InvalidPriceBounds`), `max_price.value >= min_price.value` (`InvalidPriceBounds`).
5. **Overflow-safe bitmap span check:**
   - Compute unsigned span: `span = uint64_t(max_price) - uint64_t(min_price)` (guaranteed safe since `0 < min_price <= max_price`).
   - Require `span < 262,144` (3-level 64-ary bitmap supports at most $64^3 = 262,144$ price levels, indices `0 .. 262,143`).
   - Never compute `max_price - min_price + 1` in signed arithmetic.
   - Failure returns `PriceRangeExceedsBitmapCapacity`.
6. **Positive, ordered quantity bounds:** `min_quantity.value >= 1` and `max_quantity.value >= min_quantity.value` (`InvalidQuantityBounds`).
7. **Positive live-order capacity:** `max_live_orders >= 1` (`InvalidCapacity`).
8. **Overflow-safe aggregate quantity check:**
   - Require `max_quantity <= UINT64_MAX / max_live_orders` (`AggregateQuantityOverflowRisk`).
   - Because every live order's open quantity is bounded by `max_quantity` and total live orders in the instrument never exceed `max_live_orders`, per-level and book-wide aggregate open quantities can never overflow `uint64_t`.
9. **No `lot_size` in core:** Lot size is an exchange-adapter concern and is deliberately excluded from `InstrumentConfig`.

---

## 3. Command Types & Sequence Monotonicity

Normal client commands are:
- `NewOrderCommand { sequence, instrument, owner, client_id, side, type, tif, price, quantity }`
- `CancelCommand { sequence, instrument, owner, order_id }`
- `ModifyCommand { sequence, instrument, owner, order_id, new_price, new_open_quantity }`

### 3.1 Sequence Monotonicity
- Engine maintains `last_seen_sequence`, initialized to `0`.
- For **every** incoming command, Check #1 is `cmd.sequence.value > 0 && cmd.sequence.value > last_seen_sequence`.
- If this fails: emit `Rejected(InvalidSequence)` then `CommandComplete`, do **not** modify `last_seen_sequence`, do **not** allocate an `OrderId`, and do **not** mutate book state.
- If this passes: advance `last_seen_sequence = cmd.sequence.value` even if a later business check rejects the command.

---

## 4. Deterministic Validation Precedence

Whenever a command violates multiple rules simultaneously, the engine MUST report the **first** failing check in the exact order below.

### 4.1 `NewOrderCommand` Validation Order
1. `sequence == 0 || sequence <= last_seen_sequence` → `InvalidSequence`
2. Unknown `instrument` (or `instrument == 0`) → `UnknownInstrument`
3. `owner == 0` → `InvalidOwner`
4. Invalid enum encoding for `side` → `InvalidSide`
5. Invalid enum encoding for `type` → `InvalidOrderType`
6. Invalid enum encoding for `tif` → `InvalidTimeInForce`
7. **Type / TIF compatibility (precedes price rules):**
   - `OrderType::Market` with `TimeInForce::GTC` → `InvalidTimeInForce` (even if `price != 0`!)
   - Valid combinations: `(Limit, GTC)`, `(Limit, IOC)`, `(Limit, FOK)`, `(Market, IOC)`, `(Market, FOK)`.
8. **Price rules:**
   - If `type == OrderType::Market`: `price != 0` → `InvalidMarketPrice`
   - If `type == OrderType::Limit`: `price < cfg.min_price || price > cfg.max_price` → `PriceOutOfRange`
9. **Quantity rules:**
   - `quantity < cfg.min_quantity || quantity > cfg.max_quantity` → `QuantityOutOfRange`
10. **FOK preflight (only if `tif == TimeInForce::FOK`):**
    - Insufficient fillable liquidity before hitting a self-owned order or exceeding effective limit → `FokInsufficientLiquidity`
11. **Capacity preflight (only if `tif == TimeInForce::GTC`):**
    - Instrument is at `max_live_orders` and the incoming order would need a resting slot without freeing one → `InstrumentCapacityFull`

If any check 1–11 fails:
- No `OrderId` is consumed.
- No book state is mutated.
- Emit `0: Rejected`, `1: CommandComplete`.

> Note: `client_id` is opaque in the core (any `uint64_t`, including `0`, is accepted and echoed). Uniqueness and non-zero client ID rules are enforced exclusively at the gateway boundary.

### 4.2 `CancelCommand` Validation Order
1. `sequence == 0 || sequence <= last_seen_sequence` → `InvalidSequence`
2. Unknown `instrument` → `UnknownInstrument`
3. `owner == 0` → `InvalidOwner`
4. `order_id == 0` or `order_id` is not live in `instrument` → `OrderNotFound`
5. `resting.owner != cmd.owner` → `UnauthorizedOwner`

### 4.3 `ModifyCommand` Validation Order
1. `sequence == 0 || sequence <= last_seen_sequence` → `InvalidSequence`
2. Unknown `instrument` → `UnknownInstrument`
3. `owner == 0` → `InvalidOwner`
4. `order_id == 0` or `order_id` is not live in `instrument` → `OrderNotFound`
5. `resting.owner != cmd.owner` → `UnauthorizedOwner`
6. `new_price < cfg.min_price || new_price > cfg.max_price` → `PriceOutOfRange`
7. `new_open_quantity < cfg.min_quantity || new_open_quantity > cfg.max_quantity` → `QuantityOutOfRange`
8. `new_price == resting.price && new_open_quantity == resting.open_quantity` → `ModifyNoChange`

All 8 checks MUST pass before removing or mutating the original order (atomic validation-before-commit).

---

## 5. Matching, Priority, STP, FOK, Market Protection & Capacity Rules

### 5.1 Price-Time Priority (FIFO)
- **Bids** are ordered by **descending** price; **Asks** are ordered by **ascending** price.
- Within the same price level, resting orders are ordered strictly FIFO (earliest rested / replaced first).
- Execution price for every `Trade` is **always the resting maker's price**.
- A resting order is removed from the book and frees its capacity slot at the exact moment its `open_quantity` reaches `0`.

### 5.2 Effective Price Limit & Market-Order Protection
- **Limit Buy:** crosses resting asks with `ask.price <= cmd.price`.
- **Limit Sell:** crosses resting bids with `bid.price >= cmd.price`.
- **Market Buy:** effective limit is `cfg.max_price` (crosses resting asks with `ask.price <= cfg.max_price`).
- **Market Sell:** effective limit is `cfg.min_price` (crosses resting bids with `bid.price >= cfg.min_price`).
- Under static `[min_price, max_price]`, normal limit orders cannot rest outside `[min_price, max_price]`; the effective limit still strictly guarantees market orders can never execute outside `[min_price, max_price]` even if dynamic collars or replay adjustments are introduced later.

### 5.3 Self-Trade Prevention (STP — Cancel Aggressor / Incoming)
- During matching, before trading against a crossing resting order `M`:
  - If `M.owner == incoming.owner`:
    - Matching stops immediately.
    - `M` (and all resting orders behind it) remain completely untouched.
    - The incoming order's remaining open quantity is cancelled with `CancelReason::SelfTradePrevention`.
    - The incoming order **never rests**, even if its TIF is `GTC` or it is a `Modify` replacement.

### 5.4 Fill-Or-Kill (`FOK`) Preflight
- Preflight walks crossing opposite-side resting orders in strict price-time priority up to the effective price limit (`cmd.price` for Limit; `cfg.max_price`/`cfg.min_price` for Market), accumulating `available`:
  1. **Check satisfaction first:** If `available >= cmd.quantity`, preflight **SUCCEEDS** immediately (do NOT inspect subsequent orders — a self-owned order after sufficient liquidity does NOT cause rejection).
  2. If no more crossing resting orders exist within the effective limit → preflight **FAILS** (`FokInsufficientLiquidity`).
  3. Let `M` be the next resting order in FIFO order. If `M.owner == cmd.owner` → stop immediately; preflight **FAILS** (`FokInsufficientLiquidity`). Do NOT look past `M`.
  4. Add `M.open_quantity` to `available` and repeat from step 1.
- FOK orders never rest and therefore never require a capacity slot.

### 5.5 Immediate-Or-Cancel (`IOC`)
- Matches crossing resting orders in price-time priority up to the effective limit.
- If `remaining == 0`: completes with no `Cancelled` event.
- If stopped by a self-owned order: emits `Cancelled { cancelled_quantity = remaining, reason = SelfTradePrevention }`.
- Otherwise (`remaining > 0` after exhausting crossing liquidity within effective limit, including empty book): emits `Cancelled { cancelled_quantity = remaining, reason = Unfilled }`.
- IOC orders never rest and never require a capacity slot.
- Even when an IOC or Market order finds zero liquidity on an empty book, it is **accepted** first (`Accepted` with a freshly assigned `OrderId`), then `Cancelled(Unfilled)`, then `CommandComplete`.

### 5.6 Per-Instrument Capacity Policy & Preflight
Each instrument enforces `live_order_count <= cfg.max_live_orders` at all times:

1. If an incoming order fully executes (or is `IOC`/`FOK`), it needs `0` resting slots.
2. If an incoming `GTC` order does not execute and would rest, it needs `1` slot.
3. If an incoming `GTC` order partially executes and would rest, any fully consumed resting order frees `1` slot.
4. If no slot is available after accounting for removals (and STP cancellation), reject the entire command with `InstrumentCapacityFull` **without mutating the book**.

**Preflight equivalence (when `live_order_count == cfg.max_live_orders` for `Limit GTC`):**
- If no crossing opposite-side order exists (`best_opp` absent or does not cross `cmd.price`): incoming order cannot trade and would rest with `0` freed slots → **REJECT (`InstrumentCapacityFull`)**.
- Otherwise, inspect the best crossing resting order `M`:
  - If `M.owner == cmd.owner`: STP cancels incoming immediately; it never rests → **ALLOW**.
  - If `M.open_quantity >= cmd.quantity`: incoming fully executes against `M`; it never rests → **ALLOW**.
  - If `M.open_quantity < cmd.quantity`: `M` is fully consumed and removed, freeing `>= 1` slot before any remainder could rest → **ALLOW**.

Thus full-book capacity preflight is exact, atomic, and $O(1)$ without mutating book state.

### 5.7 `ModifyCommand` Semantics & Replacement Atomicity
- **Only a same-price strict quantity reduction preserves priority:**
  - `new_price == resting.price && new_open_quantity < resting.open_quantity`:
    - Keeps `order_id`, `client_id`, `owner`, `side`, `price`, and exact FIFO queue position.
    - Updates `open_quantity = new_open_quantity` (original `orig_qty` of that `order_id` remains unchanged for audit/snapshot visibility).
    - Emits `Reduced` then `CommandComplete`.
- **Every other valid change is a replacement:**
  - Includes: same-price quantity increase, price change with lower quantity, price change with same quantity, or price change with higher quantity.
  - Validation steps 1–8 execute completely before any state change.
  - Because the original order already occupies 1 slot in the instrument, removing it guarantees at least 1 free slot for the replacement even at `live_order_count == max_live_orders`.
  - Commit steps:
    1. Remove original order (`old_order_id`).
    2. Allocate fresh `new_order_id` (next monotonic ID).
    3. Preserve `client_id`, `owner`, `side`; set `orig_qty = new_open_quantity`, `open_quantity = new_open_quantity`, `price = new_price`.
    4. Emit `Replaced`.
    5. Match the replacement against the opposite book as a `Limit GTC` order at `new_price` (with normal price-time matching and Cancel-Aggressor STP).
    6. If `remaining > 0` and not stopped by STP: rest at the **back** of the FIFO queue at `new_price` and emit `Rested`.
    7. If stopped by STP with `remaining > 0`: emit `Cancelled(SelfTradePrevention)`.
    8. Emit `CommandComplete`.
- **Allocation failure policy (V1 vs V2):** `apply()` is `noexcept`. In V1 (`std::map`/`std::list`), an unrecoverable heap allocation failure terminates the process (`std::terminate`) under the fatal-allocation policy — this is NOT recoverable rollback. In V2, all pools and bitmaps are pre-allocated at startup, eliminating dynamic allocation on the hot path entirely.

---

## 6. Event Stream & Sink Contract

### 6.1 `EventHeader` and `CommandComplete`
Every emitted event begins with:
```cpp
struct EventHeader {
    SequenceId sequence;
    EventIndex event_index; // uint64_t, 0-based per command
};
```
Every call to `apply(const Command& cmd, Sink& sink) noexcept` MUST emit:
- `0, 1, ..., N-1`: domain events for `cmd` in exact causal order
- `N`: `CommandCompleteEvent { EventHeader { cmd.sequence, N } }`

No command ever emits zero events, and no event for a command is ever emitted after `CommandCompleteEvent`.

### 6.2 Exact Event Sequences Per Outcome

| Scenario | Exact Event Sequence (`idx = 0, 1, ...`) |
| --- | --- |
| Any rejected command | `Rejected` → `CommandComplete` |
| `New` Limit GTC, non-crossing | `Accepted` → `Rested` → `CommandComplete` |
| `New` Limit GTC, full fill (`k >= 1` trades) | `Accepted` → `Trade` × `k` → `CommandComplete` |
| `New` Limit GTC, partial fill + rest (`k >= 1` trades) | `Accepted` → `Trade` × `k` → `Rested` → `CommandComplete` |
| `New` Limit GTC, hits STP (`k >= 0` trades) | `Accepted` → `Trade` × `k` → `Cancelled(SelfTradePrevention)` → `CommandComplete` |
| `New` IOC (Limit/Market), full fill (`k >= 1` trades) | `Accepted` → `Trade` × `k` → `CommandComplete` |
| `New` IOC (Limit/Market), unfilled/partial (`k >= 0` trades) | `Accepted` → `Trade` × `k` → `Cancelled(Unfilled)` → `CommandComplete` |
| `New` IOC (Limit/Market), hits STP (`k >= 0` trades) | `Accepted` → `Trade` × `k` → `Cancelled(SelfTradePrevention)` → `CommandComplete` |
| `New` FOK (Limit/Market), preflight passes (`k >= 1` trades) | `Accepted` → `Trade` × `k` → `CommandComplete` |
| `Cancel` accepted | `Cancelled(UserRequested)` → `CommandComplete` |
| `Modify` in-place reduction | `Reduced` → `CommandComplete` |
| `Modify` replacement, full fill (`k >= 1` trades) | `Replaced` → `Trade` × `k` → `CommandComplete` |
| `Modify` replacement, rests (`k >= 0` trades) | `Replaced` → `Trade` × `k` → `Rested` → `CommandComplete` |
| `Modify` replacement, hits STP (`k >= 0` trades) | `Replaced` → `Trade` × `k` → `Cancelled(SelfTradePrevention)` → `CommandComplete` |

### 6.3 Sink Contract (`EventSink`)
1. `sink.on_event(const Event&) noexcept` MUST be `noexcept` (enforced at compile time by the `EventSink` concept).
2. The sink MUST NOT re-enter `apply()` or mutate engine state during `on_event()`.
3. Backpressure blocking (e.g., waiting for space in an output SPSC ring) is permitted; silently dropping execution events is strictly forbidden.
4. Unrecoverable sink failure must abort rather than allowing the engine to continue after an incomplete event stream.
5. Benchmarks MUST use a zero-I/O sink (never logging or printing inside `on_event()`).

---

## 7. ITCH Replay Interface Boundary (Non-Client Replay Contract)

External feed replay (e.g., NASDAQ ITCH 5.0) distinguishes two separate validation modes:
1. **Book-State Replay:** Validates that AstraX maintains identical resting order quantities and price levels as the exchange feed.
2. **Matching-Policy Verification:** Validates AstraX's own independent matching rules (covered by golden tests and synthetic/order-entry tests).

ITCH message mapping:
- `Add` → `NewOrderCommand` (`Limit GTC`)
- `Partial Cancel` → `ModifyCommand` (same price, smaller `new_open_quantity`)
- `Delete` → `CancelCommand`
- `Replace` → single atomic `ModifyCommand` (preserving owner, updating ITCH-ref → engine `OrderId` map)
- `Execution` → replay-only `apply_external_execution(ExternalExecutionCommand, Sink&)` targeting the specific `order_id`, **NEVER** a synthetic opposite-side IOC.
  - Validation order: `InvalidSequence` → `UnknownInstrument` → `OrderNotFound` → `QuantityOutOfRange` (`executed_quantity == 0 || executed_quantity > resting.open_qty`) → `PriceOutOfRange` (`execution_price` outside `[min_price, max_price]`).
  - On success: decrements `resting.open_qty` by `executed_quantity` (removing the resting order and freeing its capacity slot if `open_qty == 0`), emits `TradeEvent` with `maker_id = exec.order_id`, `taker_id = 0`, `maker_owner = resting.owner`, `taker_owner = 0`, `price = exec.execution_price`, `quantity = exec.executed_quantity`, `taker_side = opposite(resting.side)`, followed by `CommandCompleteEvent`.

When an ITCH feed lacks participant attribution, assigning a unique synthetic `ParticipantId` per order is an accepted book-reconstruction workaround with documented limitation: it validates order/level state reconstruction but does not exercise participant-level STP. Where attribution (e.g. MPID) is available, preserve it.
