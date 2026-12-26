#pragma once

#include "astrax/commands.hpp"
#include "astrax/engine_contract.hpp"
#include "astrax/events.hpp"
#include "astrax/sink.hpp"
#include "astrax/snapshot.hpp"
#include "astrax/spsc_ring.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace astrax {

static_assert(std::is_trivially_copyable_v<Command>,
              "Command must be trivially copyable for lock-free SPSC transport");
static_assert(std::is_trivially_copyable_v<Event>,
              "Event must be trivially copyable for lock-free SPSC transport");

struct PipelineConfig {
    std::size_t inbound_ring_capacity{4096};
    std::size_t outbound_ring_capacity{16384};
};

struct PipelineStats {
    std::uint64_t commands_submitted{0};
    std::uint64_t commands_matched{0};
    std::uint64_t commands_published{0};
    std::uint64_t events_emitted{0};
    std::uint64_t events_published{0};
    std::uint64_t inbound_backpressure_stalls{0};
    std::uint64_t outbound_backpressure_stalls{0};
    std::uint64_t stream_framing_violations{0};
    bool clean_shutdown{false};
};

// SPSC-backed EventSink used by the Matching Worker thread.
// Ring-full policy: blocking backpressure — NEVER drops execution events and NEVER
// abandons an in-flight command stream before CommandCompleteEvent.
class RingEventSink {
public:
    explicit RingEventSink(SpscRing<Event>& ring) noexcept : ring_(ring) {}

    void on_event(const Event& ev) noexcept {
        const std::uint64_t stalls = ring_.push_blocking(ev);
        backpressure_stalls_ += stalls;
        ++events_emitted_;
    }

    [[nodiscard]] std::uint64_t events_emitted() const noexcept { return events_emitted_; }
    [[nodiscard]] std::uint64_t backpressure_stalls() const noexcept {
        return backpressure_stalls_;
    }

private:
    SpscRing<Event>& ring_;
    std::uint64_t events_emitted_{0};
    std::uint64_t backpressure_stalls_{0};
};

static_assert(EventSink<RingEventSink>);

// 3-Stage Single-Producer / Matching-Worker / Atomic-Batch-Publisher Pipeline:
//   Stage 1 (Caller/Gateway): try_submit() or submit_blocking() -> inbound SPSC ring
//   Stage 2 (Matcher thread): pops Command, runs Engine::apply(cmd, RingEventSink) noexcept
//   Stage 3 (Publisher thread): pops Event, validates 0-based framing + CommandCompleteEvent,
//                               and invokes on_batch(SequenceId, span<const Event>) atomically
//                               ONLY when CommandCompleteEvent closes the command.
template <MatchingEngine<RingEventSink> Engine>
class MatchingPipeline {
public:
    using BatchCallback = std::function<void(SequenceId, std::span<const Event>)>;

    MatchingPipeline(Engine engine, PipelineConfig config, BatchCallback on_batch)
        : engine_(std::move(engine)),
          inbound_(config.inbound_ring_capacity),
          outbound_(config.outbound_ring_capacity),
          on_batch_(std::move(on_batch)) {}

    ~MatchingPipeline() {
        if (running_) {
            stop_and_drain();
        }
    }

    MatchingPipeline(const MatchingPipeline&) = delete;
    MatchingPipeline& operator=(const MatchingPipeline&) = delete;

    void start() {
        if (running_) {
            return;
        }
        inbound_closed_.store(false, std::memory_order_relaxed);
        outbound_closed_.store(false, std::memory_order_relaxed);
        running_ = true;

        publisher_thread_ = std::thread([this]() { run_publisher(); });
        matcher_thread_ = std::thread([this]() { run_matcher(); });
    }

    // Non-blocking submission (gateway admission control). Returns false if inbound ring is full.
    [[nodiscard]] bool try_submit(const Command& cmd) noexcept {
        if (!inbound_.try_push(cmd)) {
            return false;
        }
        ++commands_submitted_;
        return true;
    }

    // Blocking submission with spin/yield backpressure. Never drops command.
    void submit_blocking(const Command& cmd) noexcept {
        const std::uint64_t stalls = inbound_.push_blocking(cmd);
        inbound_stalls_ += stalls;
        ++commands_submitted_;
    }

    // Graceful ordered drain:
    //   1. Close inbound -> Matcher drains every queued Command completely.
    //   2. Matcher closes outbound -> Publisher drains every queued Event and publishes
    //      every final CommandComplete batch before exiting.
    void stop_and_drain() {
        if (!running_) {
            return;
        }
        inbound_closed_.store(true, std::memory_order_release);
        if (matcher_thread_.joinable()) {
            matcher_thread_.join();
        }
        if (publisher_thread_.joinable()) {
            publisher_thread_.join();
        }
        running_ = false;
    }

    // Safe to call after stop_and_drain() (when matcher thread is joined).
    [[nodiscard]] EngineSnapshot snapshot() const { return engine_.snapshot(); }
    [[nodiscard]] const Engine& engine() const noexcept { return engine_; }

    [[nodiscard]] PipelineStats stats() const noexcept {
        PipelineStats s{};
        s.commands_submitted = commands_submitted_;
        s.commands_matched = commands_matched_.load(std::memory_order_acquire);
        s.commands_published = commands_published_.load(std::memory_order_acquire);
        s.events_emitted = events_emitted_.load(std::memory_order_acquire);
        s.events_published = events_published_.load(std::memory_order_acquire);
        s.inbound_backpressure_stalls = inbound_stalls_;
        s.outbound_backpressure_stalls = outbound_stalls_.load(std::memory_order_acquire);
        s.stream_framing_violations = framing_violations_.load(std::memory_order_acquire);
        s.clean_shutdown = !running_ && !dangling_open_command_.load(std::memory_order_acquire) &&
                           s.stream_framing_violations == 0U &&
                           s.commands_submitted == s.commands_matched &&
                           s.commands_matched == s.commands_published &&
                           s.events_emitted == s.events_published;
        return s;
    }

private:
    void run_matcher() noexcept {
        RingEventSink ring_sink(outbound_);
        Command cmd = NewOrderCommand{};
        std::uint64_t matched = 0;
        std::uint64_t empty_spins = 0;

        while (true) {
            if (inbound_.try_pop(cmd)) {
                empty_spins = 0;
                engine_.apply(cmd, ring_sink);
                ++matched;
                continue;
            }
            if (inbound_closed_.load(std::memory_order_acquire)) {
                // Final drain check after observing inbound_closed_ with acquire ordering.
                while (inbound_.try_pop(cmd)) {
                    engine_.apply(cmd, ring_sink);
                    ++matched;
                }
                break;
            }
            ++empty_spins;
            if ((empty_spins & 63ULL) == 0ULL) {
                std::this_thread::yield();
            } else {
                cpu_relax();
            }
        }

        commands_matched_.store(matched, std::memory_order_release);
        events_emitted_.store(ring_sink.events_emitted(), std::memory_order_release);
        outbound_stalls_.store(ring_sink.backpressure_stalls(), std::memory_order_release);
        outbound_closed_.store(true, std::memory_order_release);
    }

    void run_publisher() {
        VectorSink batch_sink;
        batch_sink.reserve(64);
        StreamValidatorSink<VectorSink> validator(batch_sink);

        Event ev = CommandCompleteEvent{};
        std::uint64_t published_cmds = 0;
        std::uint64_t published_evs = 0;
        std::uint64_t empty_spins = 0;

        auto process_event = [&](const Event& e) {
            validator.on_event(e);
            ++published_evs;
            if (is_command_complete(e)) {
                const SequenceId seq = event_header(e).sequence;
                if (on_batch_) {
                    on_batch_(seq, std::span<const Event>(batch_sink.events()));
                }
                batch_sink.clear();
                ++published_cmds;
            }
        };

        while (true) {
            if (outbound_.try_pop(ev)) {
                empty_spins = 0;
                process_event(ev);
                continue;
            }
            if (outbound_closed_.load(std::memory_order_acquire)) {
                while (outbound_.try_pop(ev)) {
                    process_event(ev);
                }
                break;
            }
            ++empty_spins;
            if ((empty_spins & 63ULL) == 0ULL) {
                std::this_thread::yield();
            } else {
                cpu_relax();
            }
        }

        commands_published_.store(published_cmds, std::memory_order_release);
        events_published_.store(published_evs, std::memory_order_release);
        framing_violations_.store(validator.violation_count(), std::memory_order_release);
        dangling_open_command_.store(validator.has_open_command(), std::memory_order_release);
    }

    Engine engine_;
    SpscRing<Command> inbound_;
    SpscRing<Event> outbound_;
    BatchCallback on_batch_;

    std::atomic<bool> inbound_closed_{false};
    std::atomic<bool> outbound_closed_{false};
    bool running_{false};

    std::uint64_t commands_submitted_{0};
    std::uint64_t inbound_stalls_{0};

    std::atomic<std::uint64_t> commands_matched_{0};
    std::atomic<std::uint64_t> commands_published_{0};
    std::atomic<std::uint64_t> events_emitted_{0};
    std::atomic<std::uint64_t> events_published_{0};
    std::atomic<std::uint64_t> outbound_stalls_{0};
    std::atomic<std::uint64_t> framing_violations_{0};
    std::atomic<bool> dangling_open_command_{false};

    std::thread matcher_thread_{};
    std::thread publisher_thread_{};
};

}  // namespace astrax
