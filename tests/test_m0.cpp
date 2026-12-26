#include "astrax/commands.hpp"
#include "astrax/config.hpp"
#include "astrax/engine_contract.hpp"
#include "astrax/events.hpp"
#include "astrax/sink.hpp"
#include "astrax/snapshot.hpp"
#include "astrax/types.hpp"
#include "golden/golden_harness.hpp"
#include "golden/golden_parser.hpp"

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>

namespace {

using namespace astrax;

// Compile-time type-safety checks
static_assert(!std::is_convertible_v<Price, Quantity>);
static_assert(!std::is_convertible_v<OrderId, ClientOrderId>);
static_assert(!std::is_convertible_v<InstrumentId, ParticipantId>);
static_assert(!std::is_convertible_v<SequenceId, EventIndex>);
static_assert(!std::is_convertible_v<std::int64_t, Price>);
static_assert(!std::is_convertible_v<std::uint64_t, Quantity>);

// Compile-time EventSink noexcept enforcement
struct ThrowingSink {
    void on_event(const Event&) {}  // missing noexcept!
};
struct WrongReturnSink {
    int on_event(const Event&) noexcept { return 0; }
};
static_assert(!EventSink<ThrowingSink>);
static_assert(!EventSink<WrongReturnSink>);

// Compile-time MatchingEngine / ReplayMatchingEngine concept verification
struct ContractStubEngine {
    template <EventSink Sink>
    void apply(const Command&, Sink&) noexcept {}

    template <EventSink Sink>
    void apply_external_execution(const ExternalExecutionCommand&, Sink&) noexcept {}

    [[nodiscard]] EngineSnapshot snapshot() const { return {}; }
};
static_assert(MatchingEngine<ContractStubEngine, NullSink>);
static_assert(MatchingEngine<ContractStubEngine, VectorSink>);
static_assert(MatchingEngine<ContractStubEngine, StreamValidatorSink<VectorSink>>);
static_assert(ReplayMatchingEngine<ContractStubEngine, NullSink>);

int g_failures = 0;

void check(bool cond, std::string_view expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] test_m0.cpp:" << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void test_strong_types() {
    CHECK(!is_valid_id(InstrumentId{0}));
    CHECK(is_valid_id(InstrumentId{1}));
    CHECK(!is_valid_id(OrderId{0}));
    CHECK(is_valid_id(OrderId{42}));
    CHECK(Price{100} < Price{101});
    CHECK(Quantity{50} > Quantity{20});
    CHECK(to_string(Side::Buy) == "BUY");
    CHECK(to_string(OrderType::Market) == "MARKET");
    CHECK(to_string(TimeInForce::FOK) == "FOK");
    CHECK(to_string(RejectReason::ModifyNoChange) == "ModifyNoChange");
    CHECK(to_string(CancelReason::SelfTradePrevention) == "SelfTradePrevention");

    std::unordered_set<OrderId> ids;
    ids.insert(OrderId{1});
    ids.insert(OrderId{2});
    ids.insert(OrderId{1});
    CHECK(ids.size() == 2);
}

void test_stream_validator_sink() {
    // Valid command sequence with multiple events + CommandComplete
    {
        VectorSink inner;
        StreamValidatorSink<VectorSink> sink(inner);

        AcceptedEvent acc{};
        acc.header = {SequenceId{1}, EventIndex{0}};
        RestedEvent rest{};
        rest.header = {SequenceId{1}, EventIndex{1}};
        CommandCompleteEvent done{{SequenceId{1}, EventIndex{2}}};

        sink.on_event(acc);
        CHECK(sink.has_open_command());
        sink.on_event(rest);
        sink.on_event(done);

        CHECK(sink.clean());
        CHECK(sink.commands_completed() == 1);
        CHECK(inner.events().size() == 3);
    }

    // Missing CommandComplete leaves open command
    {
        NullSink inner;
        StreamValidatorSink<NullSink> sink(inner);
        RejectedEvent rej{};
        rej.header = {SequenceId{2}, EventIndex{0}};
        sink.on_event(rej);
        CHECK(sink.has_open_command());
        CHECK(!sink.clean());
    }

    // Non-zero start index violates framing
    {
        NullSink inner;
        StreamValidatorSink<NullSink> sink(inner);
        CommandCompleteEvent done{{SequenceId{3}, EventIndex{1}}};
        sink.on_event(done);
        CHECK(sink.violation_count() == 1);
    }

    // Skipped event index violates framing
    {
        NullSink inner;
        StreamValidatorSink<NullSink> sink(inner);
        AcceptedEvent acc{};
        acc.header = {SequenceId{4}, EventIndex{0}};
        CommandCompleteEvent done{{SequenceId{4}, EventIndex{2}}};
        sink.on_event(acc);
        sink.on_event(done);
        CHECK(sink.violation_count() == 1);
    }

    // Sequence change before CommandComplete violates framing
    {
        NullSink inner;
        StreamValidatorSink<NullSink> sink(inner);
        AcceptedEvent acc{};
        acc.header = {SequenceId{5}, EventIndex{0}};
        CommandCompleteEvent done{{SequenceId{6}, EventIndex{1}}};
        sink.on_event(acc);
        sink.on_event(done);
        CHECK(sink.violation_count() == 1);
    }
}

void test_config_validation() {
    auto base_inst = []() {
        InstrumentConfig cfg;
        cfg.id = InstrumentId{1};
        cfg.symbol = "ABC";
        cfg.min_price = Price{90};
        cfg.max_price = Price{110};
        cfg.min_quantity = Quantity{1};
        cfg.max_quantity = Quantity{1000};
        cfg.max_live_orders = 100;
        return cfg;
    };

    CHECK(validate_instrument_config(base_inst()).ok());
    CHECK(price_level_count(base_inst()) == 21U);
    CHECK(price_to_bitmap_index(base_inst(), Price{90}) == 0U);
    CHECK(price_to_bitmap_index(base_inst(), Price{110}) == 20U);

    // Invalid ID
    {
        auto c = base_inst();
        c.id = InstrumentId{0};
        CHECK(validate_instrument_config(c).error == ConfigError::InvalidInstrumentId);
    }

    // Invalid symbol: empty, whitespace, too long
    {
        auto c = base_inst();
        c.symbol = "";
        CHECK(validate_instrument_config(c).error == ConfigError::InvalidSymbol);
        c.symbol = "AB C";
        CHECK(validate_instrument_config(c).error == ConfigError::InvalidSymbol);
        c.symbol = std::string(kMaxSymbolLength + 1, 'A');
        CHECK(validate_instrument_config(c).error == ConfigError::InvalidSymbol);
    }

    // Invalid price bounds: non-positive, inverted, INT64_MIN
    {
        auto c = base_inst();
        c.min_price = Price{0};
        CHECK(validate_instrument_config(c).error == ConfigError::InvalidPriceBounds);
        c.min_price = Price{-10};
        CHECK(validate_instrument_config(c).error == ConfigError::InvalidPriceBounds);
        c.min_price = Price{std::numeric_limits<std::int64_t>::min()};
        c.max_price = Price{10};
        CHECK(validate_instrument_config(c).error == ConfigError::InvalidPriceBounds);
        c.min_price = Price{120};
        c.max_price = Price{110};
        CHECK(validate_instrument_config(c).error == ConfigError::InvalidPriceBounds);
    }

    // Single-tick price band (min_price == max_price) is valid (1 level)
    {
        auto c = base_inst();
        c.min_price = Price{100};
        c.max_price = Price{100};
        CHECK(validate_instrument_config(c).ok());
        CHECK(price_level_count(c) == 1U);
        CHECK(price_to_bitmap_index(c, Price{100}) == 0U);
    }

    // 3-level bitmap boundary: exact 262,144 levels OK; 262,145 levels rejected
    {
        auto c = base_inst();
        c.min_price = Price{1};
        c.max_price = Price{static_cast<std::int64_t>(kMaxBitmapPriceLevels)};
        CHECK(validate_instrument_config(c).ok());
        CHECK(price_level_count(c) == 262144U);
        CHECK(price_to_bitmap_index(c, c.max_price) == 262143U);

        c.max_price = Price{static_cast<std::int64_t>(kMaxBitmapPriceLevels + 1)};
        CHECK(validate_instrument_config(c).error == ConfigError::PriceRangeExceedsBitmapCapacity);
    }

    // Overflow-safe price span near INT64_MAX
    {
        constexpr std::int64_t kMaxI64 = std::numeric_limits<std::int64_t>::max();
        auto c = base_inst();
        c.min_price = Price{1};
        c.max_price = Price{kMaxI64};
        CHECK(validate_instrument_config(c).error == ConfigError::PriceRangeExceedsBitmapCapacity);

        c.min_price = Price{kMaxI64 - static_cast<std::int64_t>(kMaxBitmapPriceLevels - 1)};
        c.max_price = Price{kMaxI64};
        CHECK(validate_instrument_config(c).ok());
        CHECK(price_level_count(c) == 262144U);
        CHECK(price_to_bitmap_index(c, c.max_price) == 262143U);

        c.min_price = Price{kMaxI64 - static_cast<std::int64_t>(kMaxBitmapPriceLevels)};
        CHECK(validate_instrument_config(c).error == ConfigError::PriceRangeExceedsBitmapCapacity);
    }

    // Quantity & capacity & overflow-safe aggregate quantity check
    {
        auto c = base_inst();
        c.min_quantity = Quantity{0};
        CHECK(validate_instrument_config(c).error == ConfigError::InvalidQuantityBounds);
        c.min_quantity = Quantity{10};
        c.max_quantity = Quantity{5};
        CHECK(validate_instrument_config(c).error == ConfigError::InvalidQuantityBounds);
        c.max_quantity = Quantity{10};
        c.max_live_orders = 0;
        CHECK(validate_instrument_config(c).error == ConfigError::InvalidCapacity);

        c.max_live_orders = 1000;
        const std::uint64_t exact_bound = std::numeric_limits<std::uint64_t>::max() / 1000ULL;
        c.max_quantity = Quantity{exact_bound};
        CHECK(validate_instrument_config(c).ok());

        c.max_quantity = Quantity{exact_bound + 1ULL};
        CHECK(validate_instrument_config(c).error == ConfigError::AggregateQuantityOverflowRisk);
    }

    // EngineConfig multi-instrument checks
    {
        EngineConfig empty_cfg;
        CHECK(validate_engine_config(empty_cfg).error == ConfigError::EmptyInstrumentList);

        EngineConfig dup_id;
        auto a = base_inst();
        auto b = base_inst();
        b.symbol = "DEF";
        dup_id.instruments = {a, b};
        CHECK(validate_engine_config(dup_id).error == ConfigError::DuplicateInstrumentId);

        EngineConfig dup_sym;
        auto c = base_inst();
        c.id = InstrumentId{2};
        dup_sym.instruments = {a, c};
        CHECK(validate_engine_config(dup_sym).error == ConfigError::DuplicateInstrumentSymbol);

        EngineConfig valid;
        c.symbol = "DEF";
        valid.instruments = {a, c};
        CHECK(validate_engine_config(valid).ok());
    }
}

void test_golden_parser_rejects_malformed() {
    // Missing COMPLETE
    {
        const auto r = golden::parse_golden_string(R"(
TEST missing_complete
DESC Missing CommandComplete event
INSTRUMENT id=1 symbol=ABC min_price=90 max_price=110 min_qty=1 max_qty=100 max_live_orders=10
CMD seq=1 NEW inst=1 owner=10 client_id=1 side=BUY type=LIMIT tif=GTC price=100 qty=10
  EXPECT idx=0 ACCEPTED inst=1 order_id=1 client_id=1 owner=10 side=BUY type=LIMIT tif=GTC price=100 qty=10
SNAPSHOT inst=1
END_SNAPSHOT
)");
        CHECK(!r.ok);
    }

    // Non-contiguous event index
    {
        const auto r = golden::parse_golden_string(R"(
TEST bad_idx
DESC Skipped event index
INSTRUMENT id=1 symbol=ABC min_price=90 max_price=110 min_qty=1 max_qty=100 max_live_orders=10
CMD seq=1 NEW inst=1 owner=10 client_id=1 side=BUY type=LIMIT tif=GTC price=100 qty=10
  EXPECT idx=0 ACCEPTED inst=1 order_id=1 client_id=1 owner=10 side=BUY type=LIMIT tif=GTC price=100 qty=10
  EXPECT idx=2 COMPLETE
SNAPSHOT inst=1
END_SNAPSHOT
)");
        CHECK(!r.ok);
    }

    // Crossed snapshot book
    {
        const auto r = golden::parse_golden_string(R"(
TEST crossed_book
DESC Snapshot has bid >= ask
INSTRUMENT id=1 symbol=ABC min_price=90 max_price=110 min_qty=1 max_qty=100 max_live_orders=10
CMD seq=1 NEW inst=1 owner=10 client_id=1 side=BUY type=LIMIT tif=GTC price=100 qty=10
  EXPECT idx=0 COMPLETE
SNAPSHOT inst=1
  BID price=101 order_id=1 client_id=1 owner=10 orig_qty=10 open_qty=10
  ASK price=100 order_id=2 client_id=2 owner=11 orig_qty=10 open_qty=10
END_SNAPSHOT
)");
        CHECK(!r.ok);
    }

    // Snapshot open_qty > orig_qty
    {
        const auto r = golden::parse_golden_string(R"(
TEST bad_open_qty
DESC open_qty exceeds orig_qty
INSTRUMENT id=1 symbol=ABC min_price=90 max_price=110 min_qty=1 max_qty=100 max_live_orders=10
CMD seq=1 NEW inst=1 owner=10 client_id=1 side=BUY type=LIMIT tif=GTC price=100 qty=10
  EXPECT idx=0 COMPLETE
SNAPSHOT inst=1
  BID price=100 order_id=1 client_id=1 owner=10 orig_qty=10 open_qty=15
END_SNAPSHOT
)");
        CHECK(!r.ok);
    }

    // Unknown key in CMD
    {
        const auto r = golden::parse_golden_string(R"(
TEST unknown_key
DESC Extra unexpected key
INSTRUMENT id=1 symbol=ABC min_price=90 max_price=110 min_qty=1 max_qty=100 max_live_orders=10
CMD seq=1 NEW inst=1 owner=10 client_id=1 side=BUY type=LIMIT tif=GTC price=100 qty=10 bogus=1
  EXPECT idx=0 COMPLETE
SNAPSHOT inst=1
END_SNAPSHOT
)");
        CHECK(!r.ok);
    }

    // Missing snapshot for second instrument
    {
        const auto r = golden::parse_golden_string(R"(
TEST missing_snapshot
DESC Second instrument omitted from snapshot
INSTRUMENT id=1 symbol=AAA min_price=90 max_price=110 min_qty=1 max_qty=100 max_live_orders=10
INSTRUMENT id=2 symbol=BBB min_price=90 max_price=110 min_qty=1 max_qty=100 max_live_orders=10
CMD seq=1 NEW inst=1 owner=10 client_id=1 side=BUY type=LIMIT tif=GTC price=100 qty=10
  EXPECT idx=0 COMPLETE
SNAPSHOT inst=1
END_SNAPSHOT
)");
        CHECK(!r.ok);
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::filesystem::path fixtures_dir = "tests/golden/fixtures";
    bool print_report = false;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--fixtures-dir" && i + 1 < argc) {
            fixtures_dir = argv[++i];
        } else if (arg == "--report") {
            print_report = true;
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            return 2;
        }
    }

    test_strong_types();
    test_stream_validator_sink();
    test_config_validation();
    test_golden_parser_rejects_malformed();

    const auto loaded = astrax::golden::load_fixtures_from_directory(fixtures_dir);
    if (!loaded.ok) {
        for (const auto& err : loaded.errors) {
            std::cerr << "[GOLDEN PARSE FAIL] " << err << "\n";
        }
        ++g_failures;
    } else {
        CHECK(loaded.fixtures.size() >= 23);
        if (print_report) {
            astrax::golden::print_contract_report(loaded.fixtures, std::cout);
        }
    }

    if (g_failures != 0) {
        std::cerr << "Milestone 0 tests FAILED with " << g_failures << " failure(s).\n";
        return 1;
    }

    std::cout << "Milestone 0 contract & golden fixture suite PASSED ("
              << loaded.fixtures.size() << " fixtures verified).\n";
    return 0;
}
