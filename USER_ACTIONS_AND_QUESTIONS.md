# AstraX — User Actions & Questions Requiring Your Input

> **Legend:** All active items requiring action on your side or answers from you in the next prompt are highlighted in <span style="color: red;">**red**</span>. Resolved items are archived in the **Resolved Log** below and reflected in [`BLUEPRINT_V2_REVIEW.md`](BLUEPRINT_V2_REVIEW.md).

---

## 1. Actions Needed On Your Side

1. <span style="color: red;">**[GIT COMMIT & PUSH — TO TRIGGER GITHUB CI] Commit and push `main` to `origin` (`https://github.com/Darshilmodi15/AstarX.git`):** Git is now initialized on `main` with `origin` connected. Run `git add . && git commit -m "Milestone 0 & 1: contract, golden suite, and V1 reference engine" && git push -u origin main` (or ask me to commit & push) to trigger Linux (GCC/Clang) and macOS (AppleClang) CI on GitHub.</span>

2. <span style="color: red;">**[FUTURE MILESTONES — NOT BLOCKING M1/M2 CORE] Prepare ITCH 5.0 sample feed & controlled Linux host:** Needed when we begin real-data book-state replay (ITCH adapter) and publication benchmarking.</span>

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
