#include "astrax/journal.hpp"

#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <span>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace astrax {

namespace {

constexpr std::array<std::uint8_t, 8> kMagic = {'A', 'S', 'T', 'X', 'J', 'R', 'N', '1'};
constexpr std::uint32_t kFormatVersion = 1U;
constexpr std::size_t kFileHeaderBytes = 16U;
constexpr std::uint32_t kMaxPayloadBytes = 256U;

enum RecordType : std::uint32_t {
    kRecNewOrder = 1U,
    kRecCancel = 2U,
    kRecModify = 3U,

    kRecEvAccepted = 10U,
    kRecEvRejected = 11U,
    kRecEvTrade = 12U,
    kRecEvRested = 13U,
    kRecEvReduced = 14U,
    kRecEvReplaced = 15U,
    kRecEvCancelled = 16U,
    kRecEvComplete = 17U,
};

const std::array<std::uint32_t, 256>& crc32_table() noexcept {
    static const auto table = []() {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256U; ++i) {
            std::uint32_t c = i;
            for (int bit = 0; bit < 8; ++bit) {
                c = ((c & 1U) != 0U) ? (0xEDB88320U ^ (c >> 1U)) : (c >> 1U);
            }
            t[i] = c;
        }
        return t;
    }();
    return table;
}

void push_u8(std::vector<std::uint8_t>& out, std::uint8_t v) { out.push_back(v); }

void push_le32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((v >> 16U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((v >> 24U) & 0xFFU));
}

void push_le64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (unsigned shift = 0; shift < 64U; shift += 8U) {
        out.push_back(static_cast<std::uint8_t>((v >> shift) & 0xFFU));
    }
}

void push_le_i64(std::vector<std::uint8_t>& out, std::int64_t v) {
    push_le64(out, static_cast<std::uint64_t>(v));
}

struct ByteReader {
    std::span<const std::uint8_t> buf;
    std::size_t pos{0};

    [[nodiscard]] bool read_u8(std::uint8_t& out) noexcept {
        if (pos + 1U > buf.size()) return false;
        out = buf[pos++];
        return true;
    }

    [[nodiscard]] bool read_le32(std::uint32_t& out) noexcept {
        if (pos + 4U > buf.size()) return false;
        out = static_cast<std::uint32_t>(buf[pos]) |
              (static_cast<std::uint32_t>(buf[pos + 1U]) << 8U) |
              (static_cast<std::uint32_t>(buf[pos + 2U]) << 16U) |
              (static_cast<std::uint32_t>(buf[pos + 3U]) << 24U);
        pos += 4U;
        return true;
    }

    [[nodiscard]] bool read_le64(std::uint64_t& out) noexcept {
        if (pos + 8U > buf.size()) return false;
        std::uint64_t v = 0;
        for (unsigned i = 0; i < 8U; ++i) {
            v |= static_cast<std::uint64_t>(buf[pos + i]) << (i * 8U);
        }
        out = v;
        pos += 8U;
        return true;
    }

    [[nodiscard]] bool read_le_i64(std::int64_t& out) noexcept {
        std::uint64_t u = 0;
        if (!read_le64(u)) return false;
        out = static_cast<std::int64_t>(u);
        return true;
    }

    [[nodiscard]] bool eof() const noexcept { return pos == buf.size(); }
};

bool write_all_fd(int fd, const std::uint8_t* data, std::size_t len) noexcept {
    std::size_t written = 0;
    while (written < len) {
        const ssize_t n = ::write(fd, data + written, len - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        written += static_cast<std::size_t>(n);
    }
    return true;
}

bool read_entire_file(const std::filesystem::path& path, std::vector<std::uint8_t>& out) {
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        return false;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        ::close(fd);
        return false;
    }
    const std::size_t total = static_cast<std::size_t>(st.st_size);
    out.resize(total);
    std::size_t offset = 0;
    while (offset < total) {
        const ssize_t n = ::read(fd, out.data() + offset, total - offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        if (n == 0) break;
        offset += static_cast<std::size_t>(n);
    }
    out.resize(offset);
    ::close(fd);
    return true;
}

JournalStatus verify_header(
    std::span<const std::uint8_t> data,
    JournalStreamKind expected_kind,
    std::string& detail) {
    if (data.size() < kFileHeaderBytes) {
        detail = "journal file shorter than 16-byte header";
        return JournalStatus::InvalidHeader;
    }
    if (std::memcmp(data.data(), kMagic.data(), kMagic.size()) != 0) {
        detail = "invalid journal magic bytes";
        return JournalStatus::InvalidHeader;
    }
    ByteReader r{data.subspan(8U, 8U)};
    std::uint32_t ver = 0;
    std::uint32_t kind = 0;
    if (!r.read_le32(ver) || !r.read_le32(kind) || ver != kFormatVersion) {
        detail = "unsupported journal format version";
        return JournalStatus::InvalidHeader;
    }
    if (kind != static_cast<std::uint32_t>(expected_kind)) {
        detail = "journal stream kind mismatch";
        return JournalStatus::StreamKindMismatch;
    }
    return JournalStatus::Ok;
}

std::uint32_t encode_command(const Command& cmd, std::vector<std::uint8_t>& payload) {
    payload.clear();
    return std::visit(
        [&](const auto& c) -> std::uint32_t {
            using T = std::decay_t<decltype(c)>;
            if constexpr (std::is_same_v<T, NewOrderCommand>) {
                push_le64(payload, c.sequence.value);
                push_le32(payload, c.instrument.value);
                push_le64(payload, c.owner.value);
                push_le64(payload, c.client_id.value);
                push_u8(payload, static_cast<std::uint8_t>(c.side));
                push_u8(payload, static_cast<std::uint8_t>(c.type));
                push_u8(payload, static_cast<std::uint8_t>(c.tif));
                push_le_i64(payload, c.price.value);
                push_le64(payload, c.quantity.value);
                return kRecNewOrder;
            } else if constexpr (std::is_same_v<T, CancelCommand>) {
                push_le64(payload, c.sequence.value);
                push_le32(payload, c.instrument.value);
                push_le64(payload, c.owner.value);
                push_le64(payload, c.order_id.value);
                return kRecCancel;
            } else {
                push_le64(payload, c.sequence.value);
                push_le32(payload, c.instrument.value);
                push_le64(payload, c.owner.value);
                push_le64(payload, c.order_id.value);
                push_le_i64(payload, c.new_price.value);
                push_le64(payload, c.new_open_quantity.value);
                return kRecModify;
            }
        },
        cmd);
}

bool decode_command(
    std::uint32_t rec_type,
    std::span<const std::uint8_t> payload,
    Command& out) noexcept {
    ByteReader r{payload};
    if (rec_type == kRecNewOrder) {
        NewOrderCommand c{};
        std::uint8_t side = 0;
        std::uint8_t type = 0;
        std::uint8_t tif = 0;
        if (!r.read_le64(c.sequence.value) || !r.read_le32(c.instrument.value) ||
            !r.read_le64(c.owner.value) || !r.read_le64(c.client_id.value) ||
            !r.read_u8(side) || !r.read_u8(type) || !r.read_u8(tif) ||
            !r.read_le_i64(c.price.value) || !r.read_le64(c.quantity.value) || !r.eof()) {
            return false;
        }
        c.side = static_cast<Side>(side);
        c.type = static_cast<OrderType>(type);
        c.tif = static_cast<TimeInForce>(tif);
        out = c;
        return true;
    }
    if (rec_type == kRecCancel) {
        CancelCommand c{};
        if (!r.read_le64(c.sequence.value) || !r.read_le32(c.instrument.value) ||
            !r.read_le64(c.owner.value) || !r.read_le64(c.order_id.value) || !r.eof()) {
            return false;
        }
        out = c;
        return true;
    }
    if (rec_type == kRecModify) {
        ModifyCommand c{};
        if (!r.read_le64(c.sequence.value) || !r.read_le32(c.instrument.value) ||
            !r.read_le64(c.owner.value) || !r.read_le64(c.order_id.value) ||
            !r.read_le_i64(c.new_price.value) || !r.read_le64(c.new_open_quantity.value) ||
            !r.eof()) {
            return false;
        }
        out = c;
        return true;
    }
    return false;
}

std::uint32_t encode_event(const Event& ev, std::vector<std::uint8_t>& payload) {
    payload.clear();
    const EventHeader hdr = event_header(ev);
    push_le64(payload, hdr.sequence.value);
    push_le64(payload, hdr.event_index.value);

    return std::visit(
        [&](const auto& e) -> std::uint32_t {
            using T = std::decay_t<decltype(e)>;
            if constexpr (std::is_same_v<T, AcceptedEvent>) {
                push_le32(payload, e.instrument.value);
                push_le64(payload, e.order_id.value);
                push_le64(payload, e.client_id.value);
                push_le64(payload, e.owner.value);
                push_u8(payload, static_cast<std::uint8_t>(e.side));
                push_u8(payload, static_cast<std::uint8_t>(e.type));
                push_u8(payload, static_cast<std::uint8_t>(e.tif));
                push_le_i64(payload, e.price.value);
                push_le64(payload, e.quantity.value);
                return kRecEvAccepted;
            } else if constexpr (std::is_same_v<T, RejectedEvent>) {
                push_le32(payload, e.instrument.value);
                push_le64(payload, e.owner.value);
                push_le64(payload, e.client_id.value);
                push_le64(payload, e.order_id.value);
                push_u8(payload, static_cast<std::uint8_t>(e.reason));
                return kRecEvRejected;
            } else if constexpr (std::is_same_v<T, TradeEvent>) {
                push_le32(payload, e.instrument.value);
                push_le64(payload, e.maker_id.value);
                push_le64(payload, e.taker_id.value);
                push_le64(payload, e.maker_owner.value);
                push_le64(payload, e.taker_owner.value);
                push_le_i64(payload, e.price.value);
                push_le64(payload, e.quantity.value);
                push_u8(payload, static_cast<std::uint8_t>(e.taker_side));
                return kRecEvTrade;
            } else if constexpr (std::is_same_v<T, RestedEvent>) {
                push_le32(payload, e.instrument.value);
                push_le64(payload, e.order_id.value);
                push_le64(payload, e.client_id.value);
                push_le64(payload, e.owner.value);
                push_u8(payload, static_cast<std::uint8_t>(e.side));
                push_le_i64(payload, e.price.value);
                push_le64(payload, e.quantity.value);
                return kRecEvRested;
            } else if constexpr (std::is_same_v<T, ReducedEvent>) {
                push_le32(payload, e.instrument.value);
                push_le64(payload, e.order_id.value);
                push_le64(payload, e.client_id.value);
                push_le64(payload, e.owner.value);
                push_le_i64(payload, e.price.value);
                push_le64(payload, e.old_open_quantity.value);
                push_le64(payload, e.new_open_quantity.value);
                return kRecEvReduced;
            } else if constexpr (std::is_same_v<T, ReplacedEvent>) {
                push_le32(payload, e.instrument.value);
                push_le64(payload, e.old_order_id.value);
                push_le64(payload, e.new_order_id.value);
                push_le64(payload, e.client_id.value);
                push_le64(payload, e.owner.value);
                push_u8(payload, static_cast<std::uint8_t>(e.side));
                push_le_i64(payload, e.old_price.value);
                push_le_i64(payload, e.new_price.value);
                push_le64(payload, e.old_open_quantity.value);
                push_le64(payload, e.new_open_quantity.value);
                return kRecEvReplaced;
            } else if constexpr (std::is_same_v<T, CancelledEvent>) {
                push_le32(payload, e.instrument.value);
                push_le64(payload, e.order_id.value);
                push_le64(payload, e.client_id.value);
                push_le64(payload, e.owner.value);
                push_le64(payload, e.cancelled_quantity.value);
                push_u8(payload, static_cast<std::uint8_t>(e.reason));
                return kRecEvCancelled;
            } else {
                return kRecEvComplete;
            }
        },
        ev);
}

bool decode_event(
    std::uint32_t rec_type,
    std::span<const std::uint8_t> payload,
    Event& out) noexcept {
    ByteReader r{payload};
    EventHeader hdr{};
    if (!r.read_le64(hdr.sequence.value) || !r.read_le64(hdr.event_index.value)) {
        return false;
    }

    switch (rec_type) {
        case kRecEvAccepted: {
            AcceptedEvent e{};
            e.header = hdr;
            std::uint8_t s = 0, t = 0, tif = 0;
            if (!r.read_le32(e.instrument.value) || !r.read_le64(e.order_id.value) ||
                !r.read_le64(e.client_id.value) || !r.read_le64(e.owner.value) ||
                !r.read_u8(s) || !r.read_u8(t) || !r.read_u8(tif) ||
                !r.read_le_i64(e.price.value) || !r.read_le64(e.quantity.value) || !r.eof()) {
                return false;
            }
            e.side = static_cast<Side>(s);
            e.type = static_cast<OrderType>(t);
            e.tif = static_cast<TimeInForce>(tif);
            out = e;
            return true;
        }
        case kRecEvRejected: {
            RejectedEvent e{};
            e.header = hdr;
            std::uint8_t reason = 0;
            if (!r.read_le32(e.instrument.value) || !r.read_le64(e.owner.value) ||
                !r.read_le64(e.client_id.value) || !r.read_le64(e.order_id.value) ||
                !r.read_u8(reason) || !r.eof()) {
                return false;
            }
            e.reason = static_cast<RejectReason>(reason);
            out = e;
            return true;
        }
        case kRecEvTrade: {
            TradeEvent e{};
            e.header = hdr;
            std::uint8_t ts = 0;
            if (!r.read_le32(e.instrument.value) || !r.read_le64(e.maker_id.value) ||
                !r.read_le64(e.taker_id.value) || !r.read_le64(e.maker_owner.value) ||
                !r.read_le64(e.taker_owner.value) || !r.read_le_i64(e.price.value) ||
                !r.read_le64(e.quantity.value) || !r.read_u8(ts) || !r.eof()) {
                return false;
            }
            e.taker_side = static_cast<Side>(ts);
            out = e;
            return true;
        }
        case kRecEvRested: {
            RestedEvent e{};
            e.header = hdr;
            std::uint8_t s = 0;
            if (!r.read_le32(e.instrument.value) || !r.read_le64(e.order_id.value) ||
                !r.read_le64(e.client_id.value) || !r.read_le64(e.owner.value) ||
                !r.read_u8(s) || !r.read_le_i64(e.price.value) ||
                !r.read_le64(e.quantity.value) || !r.eof()) {
                return false;
            }
            e.side = static_cast<Side>(s);
            out = e;
            return true;
        }
        case kRecEvReduced: {
            ReducedEvent e{};
            e.header = hdr;
            if (!r.read_le32(e.instrument.value) || !r.read_le64(e.order_id.value) ||
                !r.read_le64(e.client_id.value) || !r.read_le64(e.owner.value) ||
                !r.read_le_i64(e.price.value) || !r.read_le64(e.old_open_quantity.value) ||
                !r.read_le64(e.new_open_quantity.value) || !r.eof()) {
                return false;
            }
            out = e;
            return true;
        }
        case kRecEvReplaced: {
            ReplacedEvent e{};
            e.header = hdr;
            std::uint8_t s = 0;
            if (!r.read_le32(e.instrument.value) || !r.read_le64(e.old_order_id.value) ||
                !r.read_le64(e.new_order_id.value) || !r.read_le64(e.client_id.value) ||
                !r.read_le64(e.owner.value) || !r.read_u8(s) ||
                !r.read_le_i64(e.old_price.value) || !r.read_le_i64(e.new_price.value) ||
                !r.read_le64(e.old_open_quantity.value) ||
                !r.read_le64(e.new_open_quantity.value) || !r.eof()) {
                return false;
            }
            e.side = static_cast<Side>(s);
            out = e;
            return true;
        }
        case kRecEvCancelled: {
            CancelledEvent e{};
            e.header = hdr;
            std::uint8_t cr = 0;
            if (!r.read_le32(e.instrument.value) || !r.read_le64(e.order_id.value) ||
                !r.read_le64(e.client_id.value) || !r.read_le64(e.owner.value) ||
                !r.read_le64(e.cancelled_quantity.value) || !r.read_u8(cr) || !r.eof()) {
                return false;
            }
            e.reason = static_cast<CancelReason>(cr);
            out = e;
            return true;
        }
        case kRecEvComplete: {
            if (!r.eof()) return false;
            out = CommandCompleteEvent{hdr};
            return true;
        }
        default:
            return false;
    }
}

template <class OnRecord>
JournalStatus scan_journal_records(
    const std::filesystem::path& path,
    JournalStreamKind expected_kind,
    JournalReadOptions options,
    std::uint64_t& out_valid_end_offset,
    std::uint64_t& out_truncated_bytes,
    std::string& out_detail,
    OnRecord&& on_record) {
    std::vector<std::uint8_t> data;
    if (!read_entire_file(path, data)) {
        out_detail = "failed to open or read journal file";
        return JournalStatus::IoError;
    }

    const auto hdr_status = verify_header(data, expected_kind, out_detail);
    if (hdr_status != JournalStatus::Ok) {
        return hdr_status;
    }

    std::size_t offset = kFileHeaderBytes;
    const std::size_t total_size = data.size();

    while (offset < total_size) {
        if (total_size - offset < 8U) {
            if (options.allow_torn_tail) {
                break;
            }
            out_detail = "truncated record header at EOF";
            return JournalStatus::CorruptRecord;
        }

        ByteReader hdr_reader{std::span<const std::uint8_t>(data.data() + offset, 8U)};
        std::uint32_t payload_len = 0;
        std::uint32_t rec_type = 0;
        (void)hdr_reader.read_le32(payload_len);
        (void)hdr_reader.read_le32(rec_type);

        if (payload_len > kMaxPayloadBytes) {
            // Could be torn tail garbage at EOF or mid-file corruption
            if (options.allow_torn_tail && (total_size - offset) <= (8U + kMaxPayloadBytes + 4U)) {
                break;
            }
            out_detail = "record payload_len exceeds maximum allowed size";
            return JournalStatus::CorruptRecord;
        }

        const std::size_t frame_len = 8U + static_cast<std::size_t>(payload_len) + 4U;
        if (total_size - offset < frame_len) {
            if (options.allow_torn_tail) {
                break;
            }
            out_detail = "truncated record payload/CRC at EOF";
            return JournalStatus::CorruptRecord;
        }

        const std::span<const std::uint8_t> crc_input(data.data() + offset, 8U + payload_len);
        const std::uint32_t computed_crc = crc32_ieee(crc_input);

        ByteReader crc_reader{
            std::span<const std::uint8_t>(data.data() + offset + 8U + payload_len, 4U)};
        std::uint32_t stored_crc = 0;
        (void)crc_reader.read_le32(stored_crc);

        if (computed_crc != stored_crc) {
            const bool is_final_record = (offset + frame_len == total_size);
            if (options.allow_torn_tail && is_final_record) {
                break;
            }
            out_detail = "CRC32 mismatch on journal record (corrupt record)";
            return JournalStatus::CorruptRecord;
        }

        const std::span<const std::uint8_t> payload(data.data() + offset + 8U, payload_len);
        const std::size_t next_offset = offset + frame_len;
        if (!on_record(rec_type, payload, next_offset)) {
            out_detail = "malformed record payload despite valid CRC";
            return JournalStatus::CorruptRecord;
        }

        offset = next_offset;
    }

    out_valid_end_offset = offset;
    out_truncated_bytes = total_size - offset;

    if (out_truncated_bytes > 0U && options.repair_torn_tail_in_place) {
        if (::truncate(path.c_str(), static_cast<off_t>(out_valid_end_offset)) != 0) {
            out_detail = "failed to truncate torn tail in place";
            return JournalStatus::IoError;
        }
    }

    return JournalStatus::Ok;
}

}  // namespace

std::uint32_t crc32_ieee(std::span<const std::uint8_t> data) noexcept {
    const auto& table = crc32_table();
    std::uint32_t crc = 0xFFFFFFFFU;
    for (std::uint8_t b : data) {
        crc = table[(crc ^ b) & 0xFFU] ^ (crc >> 8U);
    }
    return crc ^ 0xFFFFFFFFU;
}

BinaryJournalWriter::~BinaryJournalWriter() { close(); }

BinaryJournalWriter::BinaryJournalWriter(BinaryJournalWriter&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)),
      kind_(other.kind_),
      durability_(other.durability_),
      records_written_(other.records_written_),
      bytes_written_(other.bytes_written_) {}

BinaryJournalWriter& BinaryJournalWriter::operator=(BinaryJournalWriter&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = std::exchange(other.fd_, -1);
        kind_ = other.kind_;
        durability_ = other.durability_;
        records_written_ = other.records_written_;
        bytes_written_ = other.bytes_written_;
    }
    return *this;
}

JournalStatus BinaryJournalWriter::open_or_create(
    const std::filesystem::path& path,
    JournalStreamKind kind,
    DurabilityMode durability) {
    close();
    kind_ = kind;
    durability_ = durability;
    records_written_ = 0;
    bytes_written_ = 0;

    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0644);
    if (fd < 0) {
        return JournalStatus::IoError;
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        ::close(fd);
        return JournalStatus::IoError;
    }

    if (st.st_size == 0) {
        std::vector<std::uint8_t> hdr;
        hdr.reserve(kFileHeaderBytes);
        hdr.insert(hdr.end(), kMagic.begin(), kMagic.end());
        push_le32(hdr, kFormatVersion);
        push_le32(hdr, static_cast<std::uint32_t>(kind));
        if (!write_all_fd(fd, hdr.data(), hdr.size())) {
            ::close(fd);
            return JournalStatus::IoError;
        }
        bytes_written_ += hdr.size();
        if (durability_ != DurabilityMode::Buffered && ::fsync(fd) != 0) {
            ::close(fd);
            return JournalStatus::IoError;
        }
    } else {
        std::array<std::uint8_t, kFileHeaderBytes> existing{};
        const ssize_t n = ::pread(fd, existing.data(), existing.size(), 0);
        if (n != static_cast<ssize_t>(kFileHeaderBytes)) {
            ::close(fd);
            return JournalStatus::InvalidHeader;
        }
        std::string unused_detail;
        const auto hs = verify_header(existing, kind, unused_detail);
        if (hs != JournalStatus::Ok) {
            ::close(fd);
            return hs;
        }
        if (::lseek(fd, 0, SEEK_END) < 0) {
            ::close(fd);
            return JournalStatus::IoError;
        }
    }

    fd_ = fd;
    return JournalStatus::Ok;
}

JournalStatus BinaryJournalWriter::write_framed_record(
    std::uint32_t record_type,
    std::span<const std::uint8_t> payload,
    bool allow_record_sync) {
    if (fd_ < 0) {
        return JournalStatus::IoError;
    }

    std::vector<std::uint8_t> frame;
    frame.reserve(8U + payload.size() + 4U);
    push_le32(frame, static_cast<std::uint32_t>(payload.size()));
    push_le32(frame, record_type);
    frame.insert(frame.end(), payload.begin(), payload.end());

    const std::uint32_t crc = crc32_ieee(frame);
    push_le32(frame, crc);

    if (!write_all_fd(fd_, frame.data(), frame.size())) {
        return JournalStatus::IoError;
    }
    ++records_written_;
    bytes_written_ += frame.size();

    if (allow_record_sync && durability_ == DurabilityMode::SyncPerRecord) {
        return sync();
    }
    return JournalStatus::Ok;
}

JournalStatus BinaryJournalWriter::append_command(const Command& cmd) {
    if (kind_ != JournalStreamKind::CommandStream) {
        return JournalStatus::StreamKindMismatch;
    }
    std::vector<std::uint8_t> payload;
    payload.reserve(64U);
    const std::uint32_t rec_type = encode_command(cmd, payload);
    return write_framed_record(rec_type, payload, true);
}

JournalStatus BinaryJournalWriter::append_event(const Event& ev) {
    if (kind_ != JournalStreamKind::EventStream) {
        return JournalStatus::StreamKindMismatch;
    }
    std::vector<std::uint8_t> payload;
    payload.reserve(96U);
    const std::uint32_t rec_type = encode_event(ev, payload);
    return write_framed_record(rec_type, payload, true);
}

JournalStatus BinaryJournalWriter::append_event_batch(std::span<const Event> batch) {
    if (kind_ != JournalStreamKind::EventStream) {
        return JournalStatus::StreamKindMismatch;
    }
    std::vector<std::uint8_t> payload;
    payload.reserve(96U);
    for (const auto& ev : batch) {
        const std::uint32_t rec_type = encode_event(ev, payload);
        const auto st = write_framed_record(rec_type, payload, true);
        if (st != JournalStatus::Ok) {
            return st;
        }
    }
    if (durability_ == DurabilityMode::SyncPerBatch) {
        return sync();
    }
    return JournalStatus::Ok;
}

JournalStatus BinaryJournalWriter::sync() {
    if (fd_ < 0) {
        return JournalStatus::IoError;
    }
    return (::fsync(fd_) == 0) ? JournalStatus::Ok : JournalStatus::IoError;
}

void BinaryJournalWriter::close() noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

CommandJournalReadResult read_command_journal(
    const std::filesystem::path& path,
    JournalReadOptions options) {
    CommandJournalReadResult res{};
    res.status = scan_journal_records(
        path,
        JournalStreamKind::CommandStream,
        options,
        res.valid_end_offset,
        res.truncated_tail_bytes,
        res.detail,
        [&](std::uint32_t rec_type, std::span<const std::uint8_t> payload, std::size_t) {
            Command cmd = NewOrderCommand{};
            if (!decode_command(rec_type, payload, cmd)) {
                return false;
            }
            res.commands.push_back(cmd);
            return true;
        });
    return res;
}

EventJournalReadResult read_event_journal(
    const std::filesystem::path& path,
    JournalReadOptions options) {
    EventJournalReadResult res{};
    std::size_t last_complete_count = 0;
    std::uint64_t last_complete_offset = kFileHeaderBytes;

    // Defer in-place truncation until after checking incomplete trailing command boundary.
    JournalReadOptions scan_opts = options;
    scan_opts.repair_torn_tail_in_place = false;

    res.status = scan_journal_records(
        path,
        JournalStreamKind::EventStream,
        scan_opts,
        res.valid_end_offset,
        res.truncated_tail_bytes,
        res.detail,
        [&](std::uint32_t rec_type, std::span<const std::uint8_t> payload, std::size_t next_off) {
            Event ev = CommandCompleteEvent{};
            if (!decode_event(rec_type, payload, ev)) {
                return false;
            }
            res.events.push_back(ev);
            if (is_command_complete(ev)) {
                last_complete_count = res.events.size();
                last_complete_offset = next_off;
            }
            return true;
        });

    if (!res.ok()) {
        return res;
    }

    if (options.discard_incomplete_trailing_command && res.events.size() > last_complete_count) {
        res.discarded_uncommitted_events = res.events.size() - last_complete_count;
        const std::uint64_t extra_bytes = res.valid_end_offset - last_complete_offset;
        res.valid_end_offset = last_complete_offset;
        res.truncated_tail_bytes += extra_bytes;
        res.events.resize(last_complete_count);
    }

    if (res.truncated_tail_bytes > 0U && options.repair_torn_tail_in_place) {
        if (::truncate(path.c_str(), static_cast<off_t>(res.valid_end_offset)) != 0) {
            res.status = JournalStatus::IoError;
            res.detail = "failed to truncate torn/uncommitted event journal tail";
        }
    }

    return res;
}

}  // namespace astrax
