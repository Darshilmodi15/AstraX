#pragma once

#include "astrax/commands.hpp"
#include "astrax/config.hpp"
#include "astrax/events.hpp"
#include "astrax/snapshot.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace astrax::golden {

struct GoldenCommandStep {
    std::size_t source_line{0};
    Command command{NewOrderCommand{}};
    std::vector<Event> expected_events{};
};

struct GoldenFixture {
    std::string source_path{};
    std::string name{};
    std::string description{};
    EngineConfig config{};
    std::vector<GoldenCommandStep> steps{};
    EngineSnapshot expected_snapshot{};
};

struct GoldenParseResult {
    bool ok{false};
    std::string error_message{};
    std::size_t error_line{0};
    GoldenFixture fixture{};
};

}  // namespace astrax::golden
