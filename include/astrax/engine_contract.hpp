#pragma once

#include "astrax/commands.hpp"
#include "astrax/sink.hpp"
#include "astrax/snapshot.hpp"

#include <concepts>

namespace astrax {

// Compile-time contract satisfied by V1 (std::map/std::list) and V2
// (3-level occupancy bitmap + fixed slab pool) matching engines.
template <class Engine, class Sink = NullSink>
concept MatchingEngine =
    EventSink<Sink> &&
    requires(Engine& engine, const Engine& const_engine, const Command& cmd, Sink& sink) {
        { engine.apply(cmd, sink) } noexcept -> std::same_as<void>;
        { const_engine.snapshot() } -> std::same_as<EngineSnapshot>;
    };

// Extended contract for engines exposing the replay-only external execution API.
template <class Engine, class Sink = NullSink>
concept ReplayMatchingEngine =
    MatchingEngine<Engine, Sink> &&
    requires(Engine& engine, const ExternalExecutionCommand& exec, Sink& sink) {
        { engine.apply_external_execution(exec, sink) } noexcept -> std::same_as<void>;
    };

}  // namespace astrax
