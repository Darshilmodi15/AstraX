#include "golden/golden_harness.hpp"
#include "golden/golden_parser.hpp"

#include <algorithm>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace astrax::golden {

FixtureLoadSummary load_fixtures_from_directory(const std::filesystem::path& dir) {
    FixtureLoadSummary summary;
    if (!std::filesystem::exists(dir) || !std::filesystem::is_directory(dir)) {
        summary.errors.push_back("fixtures directory does not exist: " + dir.string());
        return summary;
    }

    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".golden") {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());

    if (files.empty()) {
        summary.errors.push_back("no .golden fixture files found in " + dir.string());
        return summary;
    }

    std::unordered_set<std::string> seen_names;
    for (const auto& f : files) {
        auto parsed = parse_golden_file(f);
        if (!parsed.ok) {
            summary.errors.push_back(parsed.error_message);
            continue;
        }
        if (!seen_names.insert(parsed.fixture.name).second) {
            summary.errors.push_back("duplicate TEST name '" + parsed.fixture.name +
                                     "' in " + f.filename().string());
            continue;
        }
        summary.fixtures.push_back(std::move(parsed.fixture));
    }

    summary.ok = summary.errors.empty();
    return summary;
}

void print_contract_report(const std::vector<GoldenFixture>& fixtures, std::ostream& out) {
    std::size_t total_cmds = 0;
    std::size_t total_events = 0;
    std::size_t total_resting = 0;

    out << "=== AstraX Milestone 0 Golden Contract Report ===\n";
    for (const auto& fx : fixtures) {
        std::size_t fx_events = 0;
        for (const auto& step : fx.steps) {
            fx_events += step.expected_events.size();
        }
        std::size_t fx_resting = 0;
        for (const auto& snap : fx.expected_snapshot.instruments) {
            fx_resting += snap.bids.size() + snap.asks.size();
        }
        total_cmds += fx.steps.size();
        total_events += fx_events;
        total_resting += fx_resting;

        out << "[CONTRACT-READY] " << fx.name
            << " | instruments=" << fx.config.instruments.size()
            << " cmds=" << fx.steps.size()
            << " expected_events=" << fx_events
            << " final_resting=" << fx_resting
            << " | " << fx.description << "\n";
    }
    out << "Summary: " << fixtures.size() << " fixtures parsed & structurally verified, "
        << total_cmds << " commands, " << total_events << " expected events, "
        << total_resting << " expected resting orders.\n";
}

}  // namespace astrax::golden
