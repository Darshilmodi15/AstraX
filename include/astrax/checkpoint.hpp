#pragma once

#include "astrax/config.hpp"
#include "astrax/journal.hpp"
#include "astrax/snapshot.hpp"
#include "astrax/types.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>

namespace astrax {

// Complete deterministic engine checkpoint sufficient to restore book state,
// monotonic SequenceId boundary, and engine-wide OrderId counter exactly.
struct EngineCheckpoint {
    SequenceId last_seen_sequence{0};
    std::uint64_t next_order_id{1};
    EngineSnapshot snapshot{};

    friend bool operator==(const EngineCheckpoint&, const EngineCheckpoint&) = default;
};

struct CheckpointReadResult {
    JournalStatus status{JournalStatus::Ok};
    EngineCheckpoint checkpoint{};
    std::string detail{};

    [[nodiscard]] bool ok() const noexcept { return status == JournalStatus::Ok; }
};

// Crash-safe atomic binary checkpoint writer:
// Writes full CRC32-protected payload to `<path>.tmp`, fsyncs when sync_to_disk is true,
// and atomically renames over `<path>`.
[[nodiscard]] JournalStatus write_checkpoint(
    const std::filesystem::path& path,
    const EngineCheckpoint& checkpoint,
    bool sync_to_disk = true);

// Reads and verifies header magic, version, and full-file IEEE 802.3 CRC-32.
[[nodiscard]] CheckpointReadResult read_checkpoint(const std::filesystem::path& path);

// Validates checkpoint consistency against EngineConfig before loading into an engine.
[[nodiscard]] bool validate_checkpoint_for_config(
    const EngineConfig& config,
    const EngineCheckpoint& checkpoint,
    std::string* error_out = nullptr);

struct IncrementalRecoveryResult {
    JournalStatus status{JournalStatus::Ok};
    std::uint64_t checkpoint_sequence{0};
    std::uint64_t skipped_checkpointed_commands{0};
    std::uint64_t replayed_delta_commands{0};
    std::uint64_t truncated_tail_bytes{0};
    bool framing_clean{true};
    std::string detail{};

    [[nodiscard]] bool ok() const noexcept { return status == JournalStatus::Ok && framing_clean; }
};

// Restores an engine from a binary checkpoint, then replays ONLY commands with
// seq > checkpoint.last_seen_sequence from the binary command journal.
template <class Engine, EventSink DownstreamSink = NullSink>
[[nodiscard]] IncrementalRecoveryResult recover_engine_from_checkpoint_and_journal(
    const EngineConfig& config,
    const std::filesystem::path& checkpoint_path,
    const std::filesystem::path& command_journal_path,
    std::optional<Engine>& out_engine,
    DownstreamSink& downstream,
    JournalReadOptions journal_options = {}) {
    IncrementalRecoveryResult res{};

    const auto cp_res = read_checkpoint(checkpoint_path);
    if (!cp_res.ok()) {
        res.status = cp_res.status;
        res.detail = cp_res.detail;
        res.framing_clean = false;
        return res;
    }

    auto created = Engine::from_checkpoint(config, cp_res.checkpoint);
    if (!created.ok()) {
        res.status = JournalStatus::CorruptRecord;
        res.detail = "checkpoint failed validation against engine configuration";
        res.framing_clean = false;
        return res;
    }

    const auto jrn_res = read_command_journal(command_journal_path, journal_options);
    res.truncated_tail_bytes = jrn_res.truncated_tail_bytes;
    if (!jrn_res.ok()) {
        res.status = jrn_res.status;
        res.detail = jrn_res.detail;
        res.framing_clean = false;
        return res;
    }

    Engine& eng = *created.engine;
    res.checkpoint_sequence = cp_res.checkpoint.last_seen_sequence.value;

    StreamValidatorSink<DownstreamSink> validator(downstream);
    for (const auto& cmd : jrn_res.commands) {
        if (command_sequence(cmd).value <= res.checkpoint_sequence) {
            ++res.skipped_checkpointed_commands;
            continue;
        }
        eng.apply(cmd, validator);
        ++res.replayed_delta_commands;
    }

    res.framing_clean = validator.clean();
    if (!res.framing_clean) {
        res.detail = std::string(validator.last_violation());
        return res;
    }

    out_engine.emplace(std::move(eng));
    return res;
}

}  // namespace astrax
