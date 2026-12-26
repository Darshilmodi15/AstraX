#include "astrax/checkpoint.hpp"

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <span>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

namespace astrax {

namespace {

constexpr std::array<std::uint8_t, 8> kChkMagic = {'A', 'S', 'T', 'X', 'C', 'H', 'K', '1'};
constexpr std::uint32_t kChkVersion = 1U;

void push_le32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((v >> 16U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((v >> 24U) & 0xFFU));
}

void push_le64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (unsigned s = 0; s < 64U; s += 8U) {
        out.push_back(static_cast<std::uint8_t>((v >> s) & 0xFFU));
    }
}

void push_order(std::vector<std::uint8_t>& out, const SnapshotOrder& o) {
    push_le64(out, static_cast<std::uint64_t>(o.price.value));
    push_le64(out, o.order_id.value);
    push_le64(out, o.client_id.value);
    push_le64(out, o.owner.value);
    push_le64(out, o.orig_qty.value);
    push_le64(out, o.open_qty.value);
}

struct Reader {
    std::span<const std::uint8_t> buf;
    std::size_t pos{0};

    bool read_le32(std::uint32_t& out) noexcept {
        if (pos + 4U > buf.size()) return false;
        out = static_cast<std::uint32_t>(buf[pos]) |
              (static_cast<std::uint32_t>(buf[pos + 1U]) << 8U) |
              (static_cast<std::uint32_t>(buf[pos + 2U]) << 16U) |
              (static_cast<std::uint32_t>(buf[pos + 3U]) << 24U);
        pos += 4U;
        return true;
    }

    bool read_le64(std::uint64_t& out) noexcept {
        if (pos + 8U > buf.size()) return false;
        std::uint64_t v = 0;
        for (unsigned i = 0; i < 8U; ++i) {
            v |= static_cast<std::uint64_t>(buf[pos + i]) << (i * 8U);
        }
        out = v;
        pos += 8U;
        return true;
    }

    bool read_order(SnapshotOrder& o) noexcept {
        std::uint64_t p_u = 0;
        if (!read_le64(p_u) || !read_le64(o.order_id.value) || !read_le64(o.client_id.value) ||
            !read_le64(o.owner.value) || !read_le64(o.orig_qty.value) || !read_le64(o.open_qty.value)) {
            return false;
        }
        o.price.value = static_cast<std::int64_t>(p_u);
        return true;
    }
};

bool write_all(int fd, const std::uint8_t* data, std::size_t len) noexcept {
    std::size_t off = 0;
    while (off < len) {
        const ssize_t n = ::write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    return true;
}

}  // namespace

JournalStatus write_checkpoint(
    const std::filesystem::path& path,
    const EngineCheckpoint& checkpoint,
    bool sync_to_disk) {
    std::vector<std::uint8_t> buf;
    buf.reserve(4096U);

    buf.insert(buf.end(), kChkMagic.begin(), kChkMagic.end());
    push_le32(buf, kChkVersion);
    push_le64(buf, checkpoint.last_seen_sequence.value);
    push_le64(buf, checkpoint.next_order_id);
    push_le32(buf, static_cast<std::uint32_t>(checkpoint.snapshot.instruments.size()));

    for (const auto& is : checkpoint.snapshot.instruments) {
        push_le32(buf, is.instrument.value);
        push_le32(buf, static_cast<std::uint32_t>(is.bids.size()));
        push_le32(buf, static_cast<std::uint32_t>(is.asks.size()));
        for (const auto& o : is.bids) push_order(buf, o);
        for (const auto& o : is.asks) push_order(buf, o);
    }

    const std::uint32_t crc = crc32_ieee(buf);
    push_le32(buf, crc);

    std::filesystem::path tmp_path = path;
    tmp_path += ".tmp";

    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return JournalStatus::IoError;
    }
    if (!write_all(fd, buf.data(), buf.size())) {
        ::close(fd);
        std::error_code ec;
        std::filesystem::remove(tmp_path, ec);
        return JournalStatus::IoError;
    }
    if (sync_to_disk && ::fsync(fd) != 0) {
        ::close(fd);
        std::error_code ec;
        std::filesystem::remove(tmp_path, ec);
        return JournalStatus::IoError;
    }
    ::close(fd);

    if (std::rename(tmp_path.c_str(), path.c_str()) != 0) {
        std::error_code ec;
        std::filesystem::remove(tmp_path, ec);
        return JournalStatus::IoError;
    }
    return JournalStatus::Ok;
}

CheckpointReadResult read_checkpoint(const std::filesystem::path& path) {
    CheckpointReadResult res{};

    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        res.status = JournalStatus::IoError;
        res.detail = "unable to open checkpoint file";
        return res;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        ::close(fd);
        res.status = JournalStatus::IoError;
        res.detail = "fstat failed on checkpoint file";
        return res;
    }

    std::vector<std::uint8_t> data(static_cast<std::size_t>(st.st_size));
    std::size_t off = 0;
    while (off < data.size()) {
        const ssize_t n = ::read(fd, data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            res.status = JournalStatus::IoError;
            res.detail = "read failed on checkpoint file";
            return res;
        }
        if (n == 0) break;
        off += static_cast<std::size_t>(n);
    }
    ::close(fd);
    data.resize(off);

    // Minimum size: 8 magic + 4 ver + 8 seq + 8 next_oid + 4 inst_cnt + 4 crc = 36 bytes
    if (data.size() < 36U) {
        res.status = JournalStatus::InvalidHeader;
        res.detail = "checkpoint file too short";
        return res;
    }
    if (std::memcmp(data.data(), kChkMagic.data(), kChkMagic.size()) != 0) {
        res.status = JournalStatus::InvalidHeader;
        res.detail = "invalid checkpoint magic";
        return res;
    }

    const std::span<const std::uint8_t> payload(data.data(), data.size() - 4U);
    Reader crc_r{std::span<const std::uint8_t>(data.data() + data.size() - 4U, 4U)};
    std::uint32_t stored_crc = 0;
    (void)crc_r.read_le32(stored_crc);
    if (crc32_ieee(payload) != stored_crc) {
        res.status = JournalStatus::CorruptRecord;
        res.detail = "checkpoint CRC32 mismatch";
        return res;
    }

    Reader r{payload, 8U};
    std::uint32_t ver = 0;
    std::uint32_t inst_count = 0;
    if (!r.read_le32(ver) || ver != kChkVersion ||
        !r.read_le64(res.checkpoint.last_seen_sequence.value) ||
        !r.read_le64(res.checkpoint.next_order_id) ||
        !r.read_le32(inst_count)) {
        res.status = JournalStatus::InvalidHeader;
        res.detail = "invalid checkpoint header";
        return res;
    }

    res.checkpoint.snapshot.instruments.reserve(inst_count);
    for (std::uint32_t i = 0; i < inst_count; ++i) {
        InstrumentSnapshot is{};
        std::uint32_t bid_cnt = 0;
        std::uint32_t ask_cnt = 0;
        if (!r.read_le32(is.instrument.value) || !r.read_le32(bid_cnt) || !r.read_le32(ask_cnt)) {
            res.status = JournalStatus::CorruptRecord;
            res.detail = "truncated instrument header in checkpoint";
            return res;
        }
        is.bids.resize(bid_cnt);
        is.asks.resize(ask_cnt);
        for (std::uint32_t b = 0; b < bid_cnt; ++b) {
            if (!r.read_order(is.bids[b])) {
                res.status = JournalStatus::CorruptRecord;
                res.detail = "truncated bid order in checkpoint";
                return res;
            }
        }
        for (std::uint32_t a = 0; a < ask_cnt; ++a) {
            if (!r.read_order(is.asks[a])) {
                res.status = JournalStatus::CorruptRecord;
                res.detail = "truncated ask order in checkpoint";
                return res;
            }
        }
        res.checkpoint.snapshot.instruments.push_back(std::move(is));
    }

    if (r.pos != payload.size()) {
        res.status = JournalStatus::CorruptRecord;
        res.detail = "trailing unexpected bytes in checkpoint";
        return res;
    }

    res.status = JournalStatus::Ok;
    return res;
}

bool validate_checkpoint_for_config(
    const EngineConfig& config,
    const EngineCheckpoint& checkpoint,
    std::string* error_out) {
    auto fail = [&](std::string msg) {
        if (error_out != nullptr) *error_out = std::move(msg);
        return false;
    };

    if (!validate_engine_config(config).ok()) {
        return fail("invalid EngineConfig");
    }
    if (checkpoint.next_order_id == 0U) {
        return fail("checkpoint next_order_id must be >= 1");
    }
    if (checkpoint.snapshot.instruments.size() != config.instruments.size()) {
        return fail("checkpoint instrument count does not match EngineConfig");
    }

    std::unordered_set<std::uint64_t> seen_order_ids;
    for (std::size_t i = 0; i < config.instruments.size(); ++i) {
        const InstrumentConfig& cfg = config.instruments[i];
        const InstrumentSnapshot& is = checkpoint.snapshot.instruments[i];
        if (is.instrument != cfg.id) {
            return fail("checkpoint instrument order/id mismatch");
        }
        if (is.bids.size() + is.asks.size() > cfg.max_live_orders) {
            return fail("checkpoint resting order count exceeds max_live_orders");
        }

        auto check_ord = [&](const SnapshotOrder& ord) -> bool {
            if (!is_valid_id(ord.order_id) || ord.order_id.value >= checkpoint.next_order_id) {
                return fail("checkpoint order_id invalid or >= next_order_id");
            }
            if (!seen_order_ids.insert(ord.order_id.value).second) {
                return fail("duplicate order_id in checkpoint");
            }
            if (!is_valid_id(ord.owner)) {
                return fail("checkpoint order has invalid owner=0");
            }
            if (ord.price < cfg.min_price || ord.price > cfg.max_price) {
                return fail("checkpoint order price out of range");
            }
            if (ord.open_qty.value == 0 || ord.open_qty > ord.orig_qty ||
                ord.orig_qty > cfg.max_quantity) {
                return fail("checkpoint order quantities invalid");
            }
            return true;
        };

        for (std::size_t b = 0; b < is.bids.size(); ++b) {
            if (!check_ord(is.bids[b])) return false;
            if (b > 0 && is.bids[b].price > is.bids[b - 1].price) {
                return fail("checkpoint bids not sorted descending");
            }
        }
        for (std::size_t a = 0; a < is.asks.size(); ++a) {
            if (!check_ord(is.asks[a])) return false;
            if (a > 0 && is.asks[a].price < is.asks[a - 1].price) {
                return fail("checkpoint asks not sorted ascending");
            }
        }
        if (!is.bids.empty() && !is.asks.empty() &&
            is.bids.front().price >= is.asks.front().price) {
            return fail("checkpoint book is crossed");
        }
    }

    return true;
}

}  // namespace astrax
