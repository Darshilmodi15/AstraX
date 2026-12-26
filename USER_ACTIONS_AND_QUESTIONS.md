# AstraX — User Actions & Questions Requiring Your Input

> **Legend:** All active items requiring action on your side or answers from you in the next prompt are highlighted in <span style="color: red;">**red**</span>. Resolved items are archived in the **Resolved Log** below and reflected in [`BLUEPRINT_V2_REVIEW.md`](BLUEPRINT_V2_REVIEW.md).

---

## 1. Actions Needed On Your Side

1. <span style="color: red;">**[ITCH 5.0 REAL-DATA REPLAY — ONCE `01302020.NASDAQ_ITCH50.gz` FINISHES DOWNLOADING] Run `astrax_itch_replay` directly on the `.gz` file (no need to decompress 13 GB to disk):** `./build/dev-release/astrax_itch_replay --input /path/to/01302020.NASDAQ_ITCH50.gz --symbols AAPL,MSFT,NVDA,TSLA,SPY --verify-book --diff-v1` (add `--max-messages 10000000` for a quick 10M-message smoke test first), and share the output or path if you'd like me to inspect/tune against it.</span>

2. <span style="color: red;">**[BENCHMARKING — ZERO-COST OPTIONS] No paid bare-metal server needed:** Use your MacBook Air (bare-metal Apple Silicon + `xcrun xctrace` + honest hardware disclosure), free GitHub Actions Linux CI (GCC/Clang/ASan/UBSan), optional local Linux `valgrind --tool=cachegrind`, or a free university Linux PC / academic CloudLab node if you ever want x86_64 `perf stat` + `isolcpus`. See [`docs/LINUX_BENCHMARK_SETUP.md`](docs/LINUX_BENCHMARK_SETUP.md) §6.</span>

---

## 2. Open Questions (For Next Prompt)

*(No blocking questions right now — all M0/M1 contract decisions are locked. New questions will be added here in red only if an ambiguity arises during M1/M2.)*

---

## 3. Resolved Log

| Date | Item | Resolution |
| --- | --- | --- |
| 2026-12-26 | Local Toolchain (`cmake` & `ninja`) | Installed locally (`cmake 4.5.2`, `ninja 1.13.2`). |
| 2026-12-26 | GitHub Remote | Confirmed remote `https://github.com/Darshilmodi15/AstarX.git`. |
| 2026-12-26 | Q1 — Replacement event | Keep single atomic `Replaced` event including `new_price` and `new_open_quantity` (emitted before any resulting `Trade` events). |
| 2026-12-26 | Q2 — `MARKET FOK` | Allow `MARKET FOK` (`price == 0`, reuses FOK preflight with static band edge as limit, STP applies normally). |
| 2026-12-26 | Q3 — Price protection band | Keep static `[min_price, max_price]` band for V1; no dynamic collar command. |
| 2026-12-26 | Q4 — `OrderId` scope | Keep engine-wide monotonic `OrderId` for single-threaded core; multi-thread deterministic replay caveat recorded in `docs/DESIGN_DECISIONS.md` (ADR-010). |
| 2026-12-26 | Q5 — `ClientOrderId` in core | Core only echoes `client_id`; dropped `client_id != 0` / `InvalidClientOrderId` check from core (gateway owns non-zero & uniqueness rules). |
| 2026-12-26 | Initial Git Commit & Push | Committed M0–M5 to `main` and pushed to `https://github.com/Darshilmodi15/AstarX.git` to trigger Linux/macOS CI. |
