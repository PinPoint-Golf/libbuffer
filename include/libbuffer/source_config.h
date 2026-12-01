// SPDX-License-Identifier: MIT
// Copyright (C) 2026 PinPoint Golf

#pragma once

#include <chrono>
#include <cstddef>
#include <string>

namespace libbuffer {

// What EventBuffer::registerSource() needs to know about a source: a name, a stable identifier, and the ring's
// size. The buffer stores no format metadata; a host that needs it keeps its own table, keyed by SourceId.
struct SourceConfig {
    std::string name;
    // Stable per physical device; keys the session-lifetime counters (diagnostics().lifetime), so a device that is
    // deregistered and registered again keeps one running total. "" = not tracked.
    std::string identifier;
    size_t      slot_count = 0;   // the ring rounds this up to a power of two (0 is taken as 1)
    size_t      slot_bytes = 0;   // largest payload one slot holds
    // The source's normal gap between events. 0 = no stall watchdog for this source.
    std::chrono::microseconds expected_interarrival_us{0};
};

} // namespace libbuffer
