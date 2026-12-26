# AstraX Golden Test Format Specification (`GOLDEN_TEST_FORMAT.md`)

> **Purpose:** Implementation-independent plain-text fixture format (`.golden`) for locking every rule in [`MATCHING_RULES.md`](../MATCHING_RULES.md). Fixtures are parsed and structurally verified in Milestone 0, and executed against every engine implementation starting in Milestone 1.

---

## 1. Lexical Rules
- UTF-8 plain text, LF line endings.
- Blank lines and lines whose first non-whitespace character is `#` are ignored.
- Leading/trailing whitespace on each line is ignored.
- Tokens are whitespace-separated. All structured fields use `key=value` syntax.
- Unknown directives, unknown keys, duplicate keys on a line, missing required keys, or malformed numbers/enums are **parse errors** with file name and 1-based line number.

---

## 2. File Structure

```text
TEST <unique_fixture_name>
DESC <human-readable description of the scenario>

INSTRUMENT id=<u32> symbol=<str> min_price=<i64> max_price=<i64> min_qty=<u64> max_qty=<u64> max_live_orders=<u32>
... (1 or more INSTRUMENT lines)

CMD seq=<u64> NEW inst=<u32> owner=<u64> client_id=<u64> side=<BUY|SELL> type=<LIMIT|MARKET> tif=<GTC|IOC|FOK> price=<i64> qty=<u64>
  EXPECT idx=0 ...
  EXPECT idx=1 ...
  EXPECT idx=N COMPLETE

CMD seq=<u64> CANCEL inst=<u32> owner=<u64> order_id=<u64>
  EXPECT idx=0 ...
  EXPECT idx=1 COMPLETE

CMD seq=<u64> MODIFY inst=<u32> owner=<u64> order_id=<u64> new_price=<i64> new_open_qty=<u64>
  EXPECT idx=0 ...
  EXPECT idx=N COMPLETE

SNAPSHOT inst=<u32>
  BID price=<i64> order_id=<u64> client_id=<u64> owner=<u64> orig_qty=<u64> open_qty=<u64>
  ASK price=<i64> order_id=<u64> client_id=<u64> owner=<u64> orig_qty=<u64> open_qty=<u64>
END_SNAPSHOT
```

---

## 3. Expected Event Directives (`EXPECT`)

Every `CMD` block MUST be followed by one or more `EXPECT` lines whose `idx` values strictly form `0, 1, ..., N`, with `idx=N` being `COMPLETE`. The expected `sequence` for each event equals the parent `CMD`'s `seq`.

| Event Kind | Required Fields |
| --- | --- |
| `ACCEPTED` | `idx`, `inst`, `order_id`, `client_id`, `owner`, `side`, `type`, `tif`, `price`, `qty` |
| `REJECTED` | `idx`, `inst`, `owner`, `client_id`, `order_id`, `reason` |
| `TRADE` | `idx`, `inst`, `maker_id`, `taker_id`, `maker_owner`, `taker_owner`, `price`, `qty`, `taker_side` |
| `RESTED` | `idx`, `inst`, `order_id`, `client_id`, `owner`, `side`, `price`, `qty` |
| `REDUCED` | `idx`, `inst`, `order_id`, `client_id`, `owner`, `price`, `old_open_qty`, `new_open_qty` |
| `REPLACED` | `idx`, `inst`, `old_order_id`, `new_order_id`, `client_id`, `owner`, `side`, `old_price`, `new_price`, `old_open_qty`, `new_open_qty` |
| `CANCELLED` | `idx`, `inst`, `order_id`, `client_id`, `owner`, `qty`, `reason` |
| `COMPLETE` | `idx` |

### Valid `RejectReason` Values
- `InvalidSequence`
- `UnknownInstrument`
- `InvalidOwner`
- `InvalidSide`
- `InvalidOrderType`
- `InvalidTimeInForce`
- `InvalidMarketPrice`
- `PriceOutOfRange`
- `QuantityOutOfRange`
- `FokInsufficientLiquidity`
- `InstrumentCapacityFull`
- `OrderNotFound`
- `UnauthorizedOwner`
- `ModifyNoChange`

### Valid `CancelReason` Values
- `UserRequested`
- `Unfilled`
- `SelfTradePrevention`

---

## 4. Structural Self-Checks Enforced By The Parser
1. `TEST` and `DESC` are required; `TEST` name must be non-empty.
2. All `INSTRUMENT` definitions must pass `validate_engine_config()`.
3. Every `CMD` must have `>= 1` `EXPECT` lines, contiguous `idx` starting at `0`, and terminate with `COMPLETE` (with no `COMPLETE` before the final event).
4. Every configured instrument must have exactly one `SNAPSHOT` block (empty book = no `BID`/`ASK` lines between `SNAPSHOT` and `END_SNAPSHOT`).
5. Within each `SNAPSHOT`:
   - `BID` rows must be ordered in non-increasing price order (descending).
   - `ASK` rows must be ordered in non-decreasing price order (ascending).
   - If both bids and asks exist, `best_bid < best_ask` (uncrossed book invariant).
   - Every resting order must satisfy `order_id >= 1`, `owner >= 1` (`client_id` may be any `uint64_t`, including `0`), `0 < open_qty <= orig_qty`, `min_price <= price <= max_price`, and `orig_qty <= max_quantity`.
   - Total resting orders in the snapshot must not exceed `max_live_orders`.
   - Resting `order_id`s within a snapshot must be distinct.
