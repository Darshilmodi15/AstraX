# AstraX — User Actions & Questions Requiring Your Input

> **Legend:** All active items requiring action on your side or answers from you are highlighted in <span style="color: red;">**red**</span>. Resolved items are archived in the **Resolved Log** below and reflected in [`BLUEPRINT_V2_REVIEW.md`](BLUEPRINT_V2_REVIEW.md).

---

## 1. Actions Needed On Your Side

1. <span style="color: red;">**[OPTIONAL — CLEANUP] Delete broken 362-byte browser file in `~/Downloads`:** `rm -f ~/Downloads/01302020.NASDAQ_ITCH50.gz` (it was only an HTTP 416 HTML page; the real 100 MiB NASDAQ feed is cleanly stored in ignored `data/01302020_100mb.NASDAQ_ITCH50.gz`).</span>

2. <span style="color: red;">**[OPTIONAL — FORMAL LINUX BENCHMARKS] If you ever want published x86_64 `perf stat` / `isolcpus` numbers:** Follow [`docs/LINUX_BENCHMARK_SETUP.md`](docs/LINUX_BENCHMARK_SETUP.md) on a free university Linux PC or academic CloudLab bare-metal node. Otherwise, your local Apple Silicon numbers (with honest hardware disclosure) + `open /tmp/astrax.trace` + GitHub Actions Linux/macOS CI are already complete.</span>

---

## 2. Open Questions (For Next Prompt)

*(None — all M0–M5 decisions, real NASDAQ ITCH 5.0 replay, and 5/5 Linux/macOS CI checks are complete and verified.)*

---

## 3. Resolved Log

| Date | Item | Resolution |
| --- | --- | --- |
| 2026-12-26 | Local Toolchain (`cmake` & `ninja`) | Installed locally (`cmake 4.5.2`, `ninja 1.13.2`). |
| 2026-12-26 | GitHub Remote & CI | Connected `https://github.com/Darshilmodi15/AstarX.git`; 5/5 Linux GCC/Clang + macOS AppleClang CI jobs passing with 0 warnings (`actions/checkout@v6`). |
| 2026-12-26 | Q1 — Replacement event | Keep single atomic `Replaced` event including `new_price` and `new_open_quantity` (emitted before any resulting `Trade` events). |
| 2026-12-26 | Q2 — `MARKET FOK` | Allow `MARKET FOK` (`price == 0`, reuses FOK preflight with static band edge as limit, STP applies normally). |
| 2026-12-26 | Q3 — Price protection band | Keep static `[min_price, max_price]` band for V1; no dynamic collar command. |
| 2026-12-26 | Q4 — `OrderId` scope | Keep engine-wide monotonic `OrderId` for single-threaded core; multi-thread deterministic replay caveat recorded in `docs/DESIGN_DECISIONS.md` (ADR-010). |
| 2026-12-26 | Q5 — `ClientOrderId` in core | Core only echoes `client_id`; dropped `client_id != 0` / `InvalidClientOrderId` check from core (gateway owns non-zero & uniqueness rules). |
| 2026-12-26 | Real NASDAQ ITCH 5.0 Replay | Verified on real 100 MiB `01302020.NASDAQ_ITCH50.gz` slice (`8,746,092` messages, 20 stocks, `869,816` engine ops, `18.36 M msgs/s`, `0` rejects, `0` V1/V2 divergences, `100%` exact `ItchReferenceBook` parity in both `unique` and `mpid` modes). |
