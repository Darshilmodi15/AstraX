#pragma once

#include "astrax/commands.hpp"
#include "astrax/engine_contract.hpp"
#include "astrax/events.hpp"
#include "astrax/sink.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace astrax {

enum class JournalStreamKind : std::uint32_t {
    CommandStream = 1,
    EventStream = 2,
};

// Explicit durability policies (ADR-014):
// - Buffered:      POSIX write() to OS page cache. Survives process crash; does NOT survive power loss.
// - SyncPerBatch:  fsync() on explicit sync() / CommandComplete batch boundary. Survives process crash
//                  and sudden power loss for every acknowledged batch.
// - SyncPerRecord: fsync() after every single record write. Strictest durability, highest latency.
enum class DurabilityMode : std::uint8_t {
    Buffered = 0,
    SyncPerBatch = 1,
    SyncPerRecord = 2,
};

enum class JournalStatus : std::uint8_t {
    Ok = 0,
    IoError = 1,
    InvalidHeader = 2,
    CorruptRecord = 3,
    StreamKindMismatch = 4,
};

[[nodiscard]] std::uint32_t crc32_ieee(std::span<const std::uint8_t> data) noexcept;

// Append-only CRC32-checksummed binary journal writer.
// All fields are serialized explicitly in fixed little-endian layout (ABI/padding independent).
class BinaryJournalWriter {
public:
    BinaryJournalWriter() noexcept = default;
    ~BinaryJournalWriter();

    BinaryJournalWriter(const BinaryJournalWriter&) = delete;
    BinaryJournalWriter& operator=(const BinaryJournalWriter&) = delete;
    BinaryJournalWriter(BinaryJournalWriter&& other) noexcept;
    BinaryJournalWriter& operator=(BinaryJournalWriter&& other) noexcept;

    [[nodiscard]] JournalStatus open_or_create(
        const std::filesystem::path& path,
        JournalStreamKind kind,
        DurabilityMode durability);

    [[nodiscard]] JournalStatus append_command(const Command& cmd);
    [[nodiscard]] JournalStatus append_event(const Event& ev);
    [[nodiscard]] JournalStatus append_event_batch(std::span<const Event> batch);

    [[nodiscard]] JournalStatus sync();
    void close() noexcept;

    [[nodiscard]] bool is_open() const noexcept { return fd_ >= 0; }
    [[nodiscard]] std::uint64_t records_written() const noexcept { return records_written_; }
    [[nodiscard]] std::uint64_t bytes_written() const noexcept { return bytes_written_; }

private:
    [[nodiscard]] JournalStatus write_framed_record(
        std::uint32_t record_type,
        std::span<const std::uint8_t> payload,
        bool allow_record_sync);

    int fd_{-1};
    JournalStreamKind kind_{JournalStreamKind::CommandStream};
    DurabilityMode durability_{DurabilityMode::Buffered};
    std::uint64_t records_written_{0};
    std::uint64_t bytes_written_{0};
};

struct JournalReadOptions {
    // Allow recovery to stop cleanly before a torn partial write at EOF.
    bool allow_torn_tail{true};
    // When allow_torn_tail is true and torn bytes exist at EOF, truncate the file
    // back to the last committed offset so subsequent appends continue cleanly.
    bool repair_torn_tail_in_place{false};
    // For EventStream: discard any trailing events after the last CommandCompleteEvent
    // so recovery never observes a half-committed command batch.
    bool discard_incomplete_trailing_command{true};
};

struct CommandJournalReadResult {
    JournalStatus status{JournalStatus::Ok};
    std::vector<Command> commands{};
    std::uint64_t valid_end_offset{0};
    std::uint64_t truncated_tail_bytes{0};
    std::string detail{};

    [[nodiscard]] bool ok() const noexcept { return status == JournalStatus::Ok; }
};

struct EventJournalReadResult {
    JournalStatus status{JournalStatus::Ok};
    std::vector<Event> events{};
    std::uint64_t valid_end_offset{0};
    std::uint64_t truncated_tail_bytes{0};
    std::uint64_t discarded_uncommitted_events{0};
    std::string detail{};

    [[nodiscard]] bool ok() const noexcept { return status == JournalStatus::Ok; }
};

[[nodiscard]] CommandJournalReadResult read_command_journal(
    const std::filesystem::path& path,
    JournalReadOptions options = {});

[[nodiscard]] EventJournalReadResult read_event_journal(
    const std::filesystem::path& path,
    JournalReadOptions options = {});

struct EngineRecoveryResult {
    JournalStatus status{JournalStatus::Ok};
    std::uint64_t commands_replayed{0};
    std::uint64_t events_replayed{0};
    std::uint64_t truncated_tail_bytes{0};
    bool framing_clean{true};
    std::string detail{};

    [[nodiscard]] bool ok() const noexcept { return status == JournalStatus::Ok && framing_clean; }
};

// Replays every committed command from a binary command journal into an engine,
// verifying strict event-stream framing via StreamValidatorSink.
template <MatchingEngine<StreamValidatorSink<NullSink>> Engine, EventSink DownstreamSink = NullSink>
[[nodiscard]] EngineRecoveryResult recover_engine_from_command_journal(
    const std::filesystem::path& journal_path,
    Engine& engine,
    DownstreamSink& downstream,
    JournalReadOptions options = {}) {
    EngineRecoveryResult res{};
    const auto read_res = read_command_journal(journal_path, options);
    res.status = read_res.status;
    res.truncated_tail_bytes = read_res.truncated_tail_bytes;
    res.detail = read_res.detail;
    if (!read_res.ok()) {
        res.framing_clean = false;
        return res;
    }

    StreamValidatorSink<DownstreamSink> validator(downstream);
    for (const auto& cmd : read_res.commands) {
        engine.apply(cmd, validator);
        ++res.commands_replayed;
    }
    res.framing_clean = validator.clean();
    if (!res.framing_clean) {
        res.detail = std::string(validator.last_violation());
    }
    res.events_replayed = validator.commands_completed();
    return res;
}

}  // namespace astrax
