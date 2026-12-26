#pragma once

#include "astrax/engine_contract.hpp"
#include "astrax/sink.hpp"
#include "golden/golden_types.hpp"

#include <filesystem>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace astrax::golden {

struct FixtureLoadSummary {
    bool ok{false};
    std::vector<GoldenFixture> fixtures{};
    std::vector<std::string> errors{};
};

[[nodiscard]] FixtureLoadSummary load_fixtures_from_directory(const std::filesystem::path& dir);

void print_contract_report(const std::vector<GoldenFixture>& fixtures, std::ostream& out);

struct FixtureExecutionResult {
    bool passed{false};
    std::string fixture_name{};
    std::string failure_detail{};
};

// M1+ verification runner: executes a parsed golden fixture against any
// MatchingEngine implementation and checks event-stream framing, exact events,
// and final book snapshot.
template <MatchingEngine<StreamValidatorSink<VectorSink>> Engine>
[[nodiscard]] FixtureExecutionResult verify_fixture_against_engine(
    const GoldenFixture& fixture,
    Engine& engine) {
    FixtureExecutionResult res;
    res.fixture_name = fixture.name;

    VectorSink raw_sink;
    StreamValidatorSink<VectorSink> validator(raw_sink);

    for (std::size_t step_idx = 0; step_idx < fixture.steps.size(); ++step_idx) {
        const auto& step = fixture.steps[step_idx];
        raw_sink.clear();
        engine.apply(step.command, validator);

        if (!validator.clean()) {
            std::ostringstream oss;
            oss << "sink stream invariant violation at step " << step_idx << " (seq="
                << command_sequence(step.command).value << "): " << validator.last_violation();
            res.failure_detail = oss.str();
            return res;
        }

        const auto& actual = raw_sink.events();
        const auto& expected = step.expected_events;
        if (actual != expected) {
            std::ostringstream oss;
            oss << "event mismatch at step " << step_idx << " (seq="
                << command_sequence(step.command).value << ")\n  expected (" << expected.size()
                << "):\n";
            for (const auto& ev : expected) {
                oss << "    " << format_event(ev) << "\n";
            }
            oss << "  actual (" << actual.size() << "):\n";
            for (const auto& ev : actual) {
                oss << "    " << format_event(ev) << "\n";
            }
            res.failure_detail = oss.str();
            return res;
        }
    }

    const EngineSnapshot actual_snap = engine.snapshot();
    if (actual_snap != fixture.expected_snapshot) {
        std::ostringstream oss;
        oss << "final snapshot mismatch for fixture '" << fixture.name << "'\n";
        auto dump_snap = [&](std::string_view label, const EngineSnapshot& snap) {
            oss << "  " << label << ":\n";
            for (const auto& is : snap.instruments) {
                oss << "    inst=" << is.instrument.value << "\n";
                for (const auto& b : is.bids) {
                    oss << "      " << format_snapshot_order(Side::Buy, b) << "\n";
                }
                for (const auto& a : is.asks) {
                    oss << "      " << format_snapshot_order(Side::Sell, a) << "\n";
                }
            }
        };
        dump_snap("expected", fixture.expected_snapshot);
        dump_snap("actual", actual_snap);
        res.failure_detail = oss.str();
        return res;
    }

    res.passed = true;
    return res;
}

}  // namespace astrax::golden
