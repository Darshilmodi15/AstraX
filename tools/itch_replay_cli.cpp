#include "astrax/itch50.hpp"
#include "astrax/itch_replay.hpp"
#include "astrax/v1_engine.hpp"
#include "astrax/v2_engine.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(ASTRAX_HAS_ZLIB) && ASTRAX_HAS_ZLIB
#include <zlib.h>
#endif

namespace {

using namespace astrax;
using namespace astrax::itch;

// Dual-engine wrapper for --diff-v1: validates every single command and external
// execution produces identical events and final snapshots on V1Engine and V2Engine.
class DualDiffEngine {
public:
    DualDiffEngine(V1Engine v1, V2Engine v2) : v1_(std::move(v1)), v2_(std::move(v2)) {
        raw1_.reserve(16);
        raw2_.reserve(16);
    }

    template <EventSink Sink>
    void apply(const Command& cmd, Sink& sink) noexcept {
        raw1_.clear();
        raw2_.clear();
        StreamValidatorSink<VectorSink> s1(raw1_);
        StreamValidatorSink<VectorSink> s2(raw2_);
        v1_.apply(cmd, s1);
        v2_.apply(cmd, s2);
        check_parity(command_sequence(cmd), s1.clean() && s2.clean());
        for (const auto& ev : raw2_.events()) {
            sink.on_event(ev);
        }
    }

    template <EventSink Sink>
    void apply_external_execution(const ExternalExecutionCommand& exec, Sink& sink) noexcept {
        raw1_.clear();
        raw2_.clear();
        StreamValidatorSink<VectorSink> s1(raw1_);
        StreamValidatorSink<VectorSink> s2(raw2_);
        v1_.apply_external_execution(exec, s1);
        v2_.apply_external_execution(exec, s2);
        check_parity(exec.sequence, s1.clean() && s2.clean());
        for (const auto& ev : raw2_.events()) {
            sink.on_event(ev);
        }
    }

    [[nodiscard]] EngineSnapshot snapshot() const { return v2_.snapshot(); }
    [[nodiscard]] bool snapshots_match() const { return v1_.snapshot() == v2_.snapshot(); }
    [[nodiscard]] bool check_invariants() const noexcept {
        return v1_.check_invariants() && v2_.check_invariants();
    }
    [[nodiscard]] ExecutionPriorityStatus classify_order_priority(
        InstrumentId inst,
        OrderId oid) const noexcept {
        return v2_.classify_order_priority(inst, oid);
    }
    [[nodiscard]] std::uint64_t divergence_count() const noexcept { return divergences_; }

private:
    void check_parity(SequenceId seq, bool framing_ok) noexcept {
        if (!framing_ok || raw1_.events() != raw2_.events()) {
            if (divergences_ == 0) {
                first_divergence_seq_ = seq;
            }
            ++divergences_;
        }
    }

    V1Engine v1_;
    V2Engine v2_;
    VectorSink raw1_;
    VectorSink raw2_;
    std::uint64_t divergences_{0};
    SequenceId first_divergence_seq_{0};
};

static_assert(ReplayMatchingEngine<DualDiffEngine, NullSink>);

class ByteSource {
public:
    virtual ~ByteSource() = default;
    virtual std::size_t read(std::uint8_t* dst, std::size_t max_bytes) = 0;
    [[nodiscard]] virtual bool ok() const = 0;
};

class StdinSource final : public ByteSource {
public:
    std::size_t read(std::uint8_t* dst, std::size_t max_bytes) override {
        return std::fread(dst, 1U, max_bytes, stdin);
    }
    [[nodiscard]] bool ok() const override { return std::ferror(stdin) == 0; }
};

class RawFileSource final : public ByteSource {
public:
    explicit RawFileSource(const std::string& path) : ifs_(path, std::ios::binary) {}
    std::size_t read(std::uint8_t* dst, std::size_t max_bytes) override {
        ifs_.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(max_bytes));
        return static_cast<std::size_t>(ifs_.gcount());
    }
    [[nodiscard]] bool ok() const override { return ifs_.is_open() && !ifs_.bad(); }

private:
    std::ifstream ifs_;
};

#if defined(ASTRAX_HAS_ZLIB) && ASTRAX_HAS_ZLIB
class GzipFileSource final : public ByteSource {
public:
    explicit GzipFileSource(const std::string& path, bool allow_truncated_eof = false)
        : allow_truncated_eof_(allow_truncated_eof) {
        gz_ = gzopen(path.c_str(), "rb");
        if (gz_ != nullptr) {
            gzbuffer(gz_, 1U << 20U);  // 1 MB internal zlib buffer
        }
    }
    ~GzipFileSource() override {
        if (gz_ != nullptr) {
            gzclose(gz_);
        }
    }
    GzipFileSource(const GzipFileSource&) = delete;
    GzipFileSource& operator=(const GzipFileSource&) = delete;

    std::size_t read(std::uint8_t* dst, std::size_t max_bytes) override {
        if (gz_ == nullptr) {
            return 0U;
        }
        const int n = gzread(gz_, dst, static_cast<unsigned int>(max_bytes));
        if (n < 0) {
            if (allow_truncated_eof_ && total_read_ > 0U) {
                return 0U;
            }
            had_error_ = true;
            return 0U;
        }
        total_read_ += static_cast<std::size_t>(n);
        return static_cast<std::size_t>(n);
    }
    [[nodiscard]] bool ok() const override { return gz_ != nullptr && !had_error_; }

private:
    gzFile gz_{nullptr};
    bool allow_truncated_eof_{false};
    bool had_error_{false};
    std::size_t total_read_{0};
};
#endif

std::vector<std::string> split_csv(std::string_view s) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start < s.size()) {
        const std::size_t comma = s.find(',', start);
        const std::size_t end = (comma == std::string_view::npos) ? s.size() : comma;
        if (end > start) {
            out.emplace_back(s.substr(start, end - start));
        }
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1U;
    }
    return out;
}

bool ends_with(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

std::string format_et_timestamp(std::uint64_t ns_since_midnight) {
    const std::uint64_t total_sec = ns_since_midnight / 1000000000ULL;
    const std::uint64_t ns_rem = ns_since_midnight % 1000000000ULL;
    const std::uint64_t hh = total_sec / 3600ULL;
    const std::uint64_t mm = (total_sec % 3600ULL) / 60ULL;
    const std::uint64_t ss = total_sec % 60ULL;
    std::ostringstream oss;
    oss << std::setfill('0') << std::setw(2) << hh << ":"
        << std::setw(2) << mm << ":" << std::setw(2) << ss << "."
        << std::setw(9) << ns_rem << " ET";
    return oss.str();
}

std::string_view system_event_name(char code) noexcept {
    switch (code) {
        case 'O': return "StartOfMessages";
        case 'S': return "StartOfSystemHours(04:00)";
        case 'Q': return "StartOfMarketHours(09:30)";
        case 'M': return "EndOfMarketHours(16:00)";
        case 'E': return "EndOfSystemHours(20:00)";
        case 'C': return "EndOfMessages";
        default: return "Unknown";
    }
}

void print_usage(std::ostream& out) {
    out << "Usage: astrax_itch_replay --input <file.NASDAQ_ITCH50[.gz] | -> [options]\n"
        << "Options:\n"
        << "  --symbols AAPL,MSFT,SPY   Comma-separated stock symbols (default: AAPL,MSFT,SPY)\n"
        << "  --price-divisor <u32>     Divisor from ITCH Price(4) to ticks (default: 100 = $0.01)\n"
        << "  --min-price <i64>         Min tick price (default: 1)\n"
        << "  --max-price <i64>         Max tick price (default: 262144)\n"
        << "  --max-live-orders <u32>   Per-instrument pool capacity (default: 65536)\n"
        << "  --max-messages <u64>      Stop after N ITCH messages (0 = full file)\n"
        << "  --owner-mode unique|mpid  Owner policy (default: unique)\n"
        << "  --verify-book             Run independent ItchReferenceBook parity check\n"
        << "  --diff-v1                 Run V1Engine alongside V2Engine and verify 100% parity\n"
        << "  --allow-truncated-eof     Cleanly stop at last complete frame (for partial .gz slices)\n"
        << "  --progress-every <u64>    Print progress every N messages (default: 5000000, 0=off)\n";
}

template <class Engine>
int run_replay_stream(
    ByteSource& source,
    const EngineConfig& cfg,
    Engine& engine,
    const ItchReplayOptions& opts,
    std::uint64_t max_messages,
    std::uint64_t progress_every,
    bool verify_book,
    bool allow_truncated_eof,
    ReplayStats& out_stats,
    ItchReferenceBook::ParityResult& out_book_parity) {
    NullSink null_sink;
    std::unique_ptr<ItchReferenceBook> ref_book;
    if (verify_book) {
        ref_book = std::make_unique<ItchReferenceBook>(cfg);
    }

    ItchReplayAdapter<Engine, NullSink> adapter(cfg, engine, opts, null_sink, ref_book.get());

    constexpr std::size_t kChunkBytes = 4U * 1024U * 1024U;
    std::vector<std::uint8_t> buffer;
    buffer.reserve(kChunkBytes + 65536U);
    std::vector<std::uint8_t> chunk(kChunkBytes);

    const auto t0 = std::chrono::steady_clock::now();
    std::uint64_t processed = 0;
    bool hit_limit = false;

    while (!hit_limit) {
        const std::size_t n = source.read(chunk.data(), chunk.size());
        if (!source.ok()) {
            std::cerr << "Error reading ITCH input stream.\n";
            return 1;
        }
        const bool at_eof = (n == 0U);
        if (n > 0U) {
            buffer.insert(buffer.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(n));
        }

        const auto outcome = parse_framed_buffer(
            std::span<const std::uint8_t>(buffer.data(), buffer.size()),
            at_eof && !allow_truncated_eof,
            [&](const ItchMessage& msg) -> bool {
                adapter.on_message(msg);
                ++processed;
                if (progress_every > 0U && (processed % progress_every) == 0U) {
                    const auto now = std::chrono::steady_clock::now();
                    const double sec = std::chrono::duration<double>(now - t0).count();
                    std::cerr << "[progress] " << processed << " ITCH msgs ("
                              << std::fixed << std::setprecision(2)
                              << (static_cast<double>(processed) / sec / 1e6)
                              << " M msgs/s), engine cmds="
                              << (adapter.stats().engine_commands_applied +
                                  adapter.stats().engine_external_execs_applied)
                              << ", tracked=" << adapter.tracked_order_count() << "\n";
                }
                if (max_messages > 0U && processed >= max_messages) {
                    hit_limit = true;
                    return false;
                }
                return true;
            });

        if (outcome.format_error) {
            std::cerr << "ITCH parse error after " << processed << " messages: "
                      << outcome.error_detail << "\n";
            return 1;
        }

        if (outcome.bytes_consumed > 0U) {
            const std::size_t rem = buffer.size() - outcome.bytes_consumed;
            if (rem > 0U) {
                std::memmove(buffer.data(), buffer.data() + outcome.bytes_consumed, rem);
            }
            buffer.resize(rem);
        }
        if (at_eof) {
            break;
        }
    }

    const auto t1 = std::chrono::steady_clock::now();
    const double elapsed_s = std::chrono::duration<double>(t1 - t0).count();

    out_stats = adapter.stats();
    if (ref_book != nullptr) {
        out_book_parity = ref_book->verify_against_snapshot(engine.snapshot());
    }

    const auto total_engine_ops =
        out_stats.engine_commands_applied + out_stats.engine_external_execs_applied;
    const double feed_mops =
        (elapsed_s > 0.0) ? (static_cast<double>(out_stats.total_itch_messages) / elapsed_s / 1e6) : 0.0;
    const double engine_mops =
        (elapsed_s > 0.0) ? (static_cast<double>(total_engine_ops) / elapsed_s / 1e6) : 0.0;

    std::cout << "=== AstraX ITCH 5.0 Replay Summary ===\n"
              << "Elapsed wall time          : " << std::fixed << std::setprecision(3) << elapsed_s << " s\n";
    if (out_stats.has_timestamps) {
        std::cout << "ITCH time range (ET)       : " << format_et_timestamp(out_stats.first_timestamp_ns)
                  << " -> " << format_et_timestamp(out_stats.last_timestamp_ns) << "\n";
    }
    if (!out_stats.system_event_log.empty()) {
        std::cout << "System events observed     : ";
        for (std::size_t i = 0; i < out_stats.system_event_log.size(); ++i) {
            if (i > 0) std::cout << ", ";
            const auto [code, ts] = out_stats.system_event_log[i];
            std::cout << "'" << code << "'=" << system_event_name(code)
                      << "@" << format_et_timestamp(ts);
        }
        std::cout << "\n";
    }

    const std::uint64_t exec_total = out_stats.exec_at_best_price_fifo_head +
                                     out_stats.exec_at_best_price_behind_head +
                                     out_stats.exec_worse_than_best_price;
    const std::uint64_t exec_non_head =
        out_stats.exec_at_best_price_behind_head + out_stats.exec_worse_than_best_price;
    const double head_pct =
        (exec_total > 0U)
            ? (100.0 * static_cast<double>(out_stats.exec_at_best_price_fifo_head) /
               static_cast<double>(exec_total))
            : 0.0;

    std::cout << "Total ITCH messages        : " << out_stats.total_itch_messages
              << " (feed scan/decode incl. gzip: " << std::setprecision(2) << feed_mops << " M msgs/s)\n"
              << "Engine ops applied         : " << total_engine_ops
              << " (end-to-end applied rate incl. gzip/filter: " << engine_mops << " M ops/s)\n"
              << "  Breakdown                : client=" << out_stats.engine_commands_applied
              << ", external_exec=" << out_stats.engine_external_execs_applied
              << ", rejects=" << out_stats.engine_rejects << "\n"
              << "  Directory (R) / Sys (S)  : " << out_stats.stock_directories
              << " / " << out_stats.system_events << "\n"
              << "  Add (A) / Add+MPID (F)   : " << out_stats.add_msgs
              << " / " << out_stats.add_mpid_msgs << "\n"
              << "  Exec (E) / ExecPrice (C) : " << out_stats.exec_msgs
              << " / " << out_stats.exec_price_msgs << "\n"
              << "  PartCancel (X) / Del (D) : " << out_stats.partial_cancel_msgs
              << " / " << out_stats.delete_msgs << "\n"
              << "  Replace (U) / Other      : " << out_stats.replace_msgs
              << " / " << out_stats.other_msgs << "\n"
              << "Adapter skips              : unconfigured_sym=" << out_stats.skipped_unconfigured_symbol
              << ", subtick=" << out_stats.skipped_subtick_price
              << ", out_of_band=" << out_stats.skipped_out_of_band_price
              << ", invalid_qty=" << out_stats.skipped_invalid_lot_qty
              << ", untracked_ref=" << out_stats.skipped_untracked_ref << "\n"
              << "Replace ('U') handling     : atomic_modify=" << out_stats.replace_via_atomic_modify
              << ", same_px_decrease_reset(cancel+new)=" << out_stats.replace_same_price_decrease_reset
              << ", same_px_noop_reset(cancel+new)=" << out_stats.replace_same_price_noop_reset
              << ", oob_cancels=" << out_stats.replaced_to_out_of_band_cancels << "\n"
              << "Execution priority audit   : best_px_fifo_head=" << out_stats.exec_at_best_price_fifo_head
              << " (" << std::setprecision(2) << head_pct << "%), "
              << "best_px_behind_head=" << out_stats.exec_at_best_price_behind_head
              << ", worse_than_best_px=" << out_stats.exec_worse_than_best_price
              << " (non-head total=" << exec_non_head << ")\n"
              << "Other edge counts          : exec_px_fallback=" << out_stats.exec_price_fallback_to_order_price
              << ", cross_on_add=" << out_stats.unexpected_crosses_on_add
              << ", cross_on_replace=" << out_stats.unexpected_crosses_on_replace << "\n";

    const EngineSnapshot snap = engine.snapshot();
    std::cout << "Final Book Snapshots:\n";
    for (std::size_t i = 0; i < snap.instruments.size(); ++i) {
        const auto& is = snap.instruments[i];
        std::cout << "  " << cfg.instruments[i].symbol << " (id=" << is.instrument.value
                  << "): bids=" << is.bids.size() << " asks=" << is.asks.size();
        if (!is.bids.empty()) {
            std::cout << " best_bid=" << is.bids.front().price.value
                      << "x" << is.bids.front().open_qty.value;
        }
        if (!is.asks.empty()) {
            std::cout << " best_ask=" << is.asks.front().price.value
                      << "x" << is.asks.front().open_qty.value;
        }
        std::cout << "\n";
    }

    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::string input_path;
    std::string symbols_csv = "AAPL,MSFT,SPY";
    ItchReplayOptions opts{};
    std::int64_t min_price = 1;
    std::int64_t max_price = 262144;
    std::uint32_t max_live_orders = 65536;
    std::uint64_t max_messages = 0;
    std::uint64_t progress_every = 5000000;
    bool verify_book = false;
    bool diff_v1 = false;
    bool allow_truncated_eof = false;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        auto next_val = [&](std::string_view flag) -> std::string_view {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << flag << "\n";
                std::exit(2);
            }
            return argv[++i];
        };

        if (arg == "--help" || arg == "-h") {
            print_usage(std::cout);
            return 0;
        } else if (arg == "--input") {
            input_path = std::string(next_val(arg));
        } else if (arg == "--symbols") {
            symbols_csv = std::string(next_val(arg));
        } else if (arg == "--price-divisor") {
            opts.price_divisor = static_cast<std::uint32_t>(std::stoul(std::string(next_val(arg))));
        } else if (arg == "--min-price") {
            min_price = std::stoll(std::string(next_val(arg)));
        } else if (arg == "--max-price") {
            max_price = std::stoll(std::string(next_val(arg)));
        } else if (arg == "--max-live-orders") {
            max_live_orders = static_cast<std::uint32_t>(std::stoul(std::string(next_val(arg))));
        } else if (arg == "--max-messages") {
            max_messages = std::stoull(std::string(next_val(arg)));
        } else if (arg == "--progress-every") {
            progress_every = std::stoull(std::string(next_val(arg)));
        } else if (arg == "--owner-mode") {
            const auto mode = next_val(arg);
            if (mode == "unique") {
                opts.owner_mode = ReplayOwnerMode::UniquePerOrder;
            } else if (mode == "mpid") {
                opts.owner_mode = ReplayOwnerMode::PreserveMpidWhenPresent;
            } else {
                std::cerr << "Invalid --owner-mode: " << mode << " (expected unique|mpid)\n";
                return 2;
            }
        } else if (arg == "--verify-book") {
            verify_book = true;
        } else if (arg == "--diff-v1") {
            diff_v1 = true;
        } else if (arg == "--allow-truncated-eof") {
            allow_truncated_eof = true;
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            print_usage(std::cerr);
            return 2;
        }
    }

    if (input_path.empty()) {
        print_usage(std::cerr);
        return 2;
    }

    const auto symbols = split_csv(symbols_csv);
    if (symbols.empty()) {
        std::cerr << "No symbols specified.\n";
        return 2;
    }

    EngineConfig cfg;
    for (std::size_t i = 0; i < symbols.size(); ++i) {
        cfg.instruments.push_back(InstrumentConfig{
            InstrumentId{static_cast<std::uint32_t>(i + 1U)},
            symbols[i],
            Price{min_price},
            Price{max_price},
            Quantity{1},
            Quantity{100000000ULL},
            max_live_orders,
        });
    }

    const auto cfg_val = validate_engine_config(cfg);
    if (!cfg_val.ok()) {
        std::cerr << "Invalid engine configuration (" << to_string(cfg_val.error)
                  << "): " << cfg_val.detail << "\n";
        return 2;
    }

    std::unique_ptr<ByteSource> source;
    if (input_path == "-") {
        source = std::make_unique<StdinSource>();
    } else if (ends_with(input_path, ".gz")) {
#if defined(ASTRAX_HAS_ZLIB) && ASTRAX_HAS_ZLIB
        source = std::make_unique<GzipFileSource>(input_path, allow_truncated_eof);
#else
        std::cerr << "Built without zlib; pipe via `gzcat " << input_path
                  << " | astrax_itch_replay --input - ...`\n";
        return 2;
#endif
    } else {
        source = std::make_unique<RawFileSource>(input_path);
    }

    if (!source->ok()) {
        std::cerr << "Failed to open input: " << input_path << "\n";
        return 1;
    }

    ReplayStats stats{};
    ItchReferenceBook::ParityResult book_parity{};
    int rc = 0;

    if (diff_v1) {
        auto v1c = V1Engine::create(cfg);
        auto v2c = V2Engine::create(cfg);
        DualDiffEngine dual(std::move(*v1c.engine), std::move(*v2c.engine));
        rc = run_replay_stream(
            *source, cfg, dual, opts, max_messages, progress_every, verify_book,
            allow_truncated_eof, stats, book_parity);
        if (rc != 0) {
            return rc;
        }
        const bool inv_ok = dual.check_invariants();
        const bool snap_ok = dual.snapshots_match();
        const bool diff_ok = (dual.divergence_count() == 0U) && snap_ok;
        std::cout << "Engine invariants          : " << (inv_ok ? "PASS" : "FAIL") << "\n";
        std::cout << "V1 vs V2 diff parity       : " << (diff_ok ? "PASS (100% identical)" : "FAIL")
                  << " (divergences=" << dual.divergence_count() << ")\n";
        if (!inv_ok || !diff_ok) {
            return 1;
        }
    } else {
        auto v2c = V2Engine::create(cfg);
        V2Engine& v2 = *v2c.engine;
        rc = run_replay_stream(
            *source, cfg, v2, opts, max_messages, progress_every, verify_book,
            allow_truncated_eof, stats, book_parity);
        if (rc != 0) {
            return rc;
        }
        const bool inv_ok = v2.check_invariants();
        std::cout << "V2Engine invariants        : " << (inv_ok ? "PASS" : "FAIL") << "\n";
        if (!inv_ok) {
            return 1;
        }
    }

    if (verify_book) {
        std::cout << "ItchReferenceBook parity   : "
                  << (book_parity.ok ? "PASS (100% exact resting book match)"
                                     : ("DIFF: " + book_parity.diff))
                  << "\n";
        if (!book_parity.ok && stats.unexpected_crosses_on_add == 0 &&
            stats.unexpected_crosses_on_replace == 0) {
            return 1;
        }
    }

    return 0;
}
