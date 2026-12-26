#pragma once

#include "astrax/events.hpp"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace astrax {

// Compile-time EventSink contract:
// 1. on_event MUST be noexcept (required for apply(...) noexcept).
// 2. Implementations MUST NOT call back into the matching engine (non-reentrant).
// 3. Implementations MUST NOT silently drop events.
template <class S>
concept EventSink = requires(S& sink, const Event& ev) {
    { sink.on_event(ev) } noexcept -> std::same_as<void>;
};

struct NullSink {
    std::uint64_t count{0};

    void on_event(const Event&) noexcept { ++count; }
};
static_assert(EventSink<NullSink>);

// Collects events in memory for testing and golden comparison.
// Under the V1 fatal-allocation policy, std::bad_alloc during push_back inside
// noexcept terminates the process rather than silently dropping events.
class VectorSink {
public:
    void reserve(std::size_t n) { events_.reserve(n); }
    void clear() noexcept { events_.clear(); }

    void on_event(const Event& ev) noexcept { events_.push_back(ev); }

    [[nodiscard]] const std::vector<Event>& events() const noexcept { return events_; }

private:
    std::vector<Event> events_;
};
static_assert(EventSink<VectorSink>);

// Validates event-stream framing invariants on every emitted event:
// - event_index starts at 0 for each command and increments contiguously by 1
// - all events within one command share the same SequenceId
// - every command closes with CommandCompleteEvent
// - no dangling open command remains after apply() returns
template <EventSink InnerSink>
class StreamValidatorSink {
public:
    explicit StreamValidatorSink(InnerSink& inner) noexcept : inner_(inner) {}

    void on_event(const Event& ev) noexcept {
        const auto hdr = event_header(ev);
        if (!in_command_) {
            if (hdr.event_index.value != 0) {
                record_violation("command stream did not start at event_index 0");
            }
            in_command_ = true;
            current_sequence_ = hdr.sequence;
            expected_index_ = 0;
        } else {
            if (hdr.sequence != current_sequence_) {
                record_violation("sequence changed before CommandCompleteEvent");
            }
            if (hdr.event_index.value != expected_index_) {
                record_violation("non-contiguous event_index within command");
            }
        }

        ++expected_index_;
        if (is_command_complete(ev)) {
            in_command_ = false;
            expected_index_ = 0;
            ++commands_completed_;
        }

        inner_.on_event(ev);
    }

    [[nodiscard]] bool has_open_command() const noexcept { return in_command_; }
    [[nodiscard]] std::uint64_t commands_completed() const noexcept { return commands_completed_; }
    [[nodiscard]] std::uint64_t violation_count() const noexcept { return violations_; }
    [[nodiscard]] std::string_view last_violation() const noexcept { return last_violation_; }
    [[nodiscard]] bool clean() const noexcept { return violations_ == 0 && !in_command_; }

private:
    void record_violation(std::string_view msg) noexcept {
        ++violations_;
        last_violation_ = msg;
    }

    InnerSink& inner_;
    bool in_command_{false};
    SequenceId current_sequence_{};
    std::uint64_t expected_index_{0};
    std::uint64_t commands_completed_{0};
    std::uint64_t violations_{0};
    std::string_view last_violation_{};
};

static_assert(EventSink<StreamValidatorSink<NullSink>>);
static_assert(EventSink<StreamValidatorSink<VectorSink>>);

}  // namespace astrax
