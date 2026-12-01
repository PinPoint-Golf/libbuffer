// SPDX-License-Identifier: MIT
// Copyright (C) 2026 PinPoint Golf

#pragma once
#include <cstddef>
#include <cstdint>

namespace libbuffer {

struct EventBufferConfig {
    uint32_t reorder_window_us        = 5000;   // 5ms reorder window
    uint32_t watchdog_interval_ms     = 10;
    uint32_t stall_threshold_mult     = 5;
    // Floor on the stall threshold: a source is only flagged stalled after at
    // least this long with no events, regardless of its expected rate. Brief
    // BLE/USB delivery hiccups well under a second are normal and self-heal.
    uint32_t stall_threshold_min_us   = 1000000; // 1 s
    // Must be a power of 2. ⚠ NEVER LESS THAN THE SOURCES' OWN RINGS: a capture window reads its entries
    // through this index, so an index that laps before the rings it indexes loses the start of every lane at
    // once while each ring still holds it. Size it to at least the sum of the registered rings' slots;
    // registerSource() warns when they outgrow it. 65,536 entries hold 5 s at 13,000 events a second.
    uint32_t timeline_index_capacity  = 65536;
    uint32_t merger_spin_iterations   = 64;
    // On macOS/iOS, this is the yield budget per merger iteration rather than
    // a blocking sleep duration. Lower values reduce idle CPU at the cost of
    // slightly higher minimum latency during truly idle periods.
    uint32_t merger_cold_timeout_us   = 500;
    uint32_t pause_drain_timeout_ms   = 20;
    bool     resume_clear_rings       = true;
    bool     cpu_affinity_enabled     = false;
};

} // namespace libbuffer
