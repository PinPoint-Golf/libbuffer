// SPDX-License-Identifier: MIT
// Copyright (C) 2026 PinPoint Golf

#pragma once

#include <cstdint>
#include <climits>

namespace libbuffer {

// A source's id is its slot index in the EventBuffer (0 .. MAX_SOURCES-1); ids are reused after deregistration.
using SourceId = uint32_t;
static constexpr SourceId kInvalidSourceId = UINT32_MAX;

namespace IndexEntryFlags {
    static constexpr uint32_t None          = 0;
    static constexpr uint32_t SourceStalled = 1u << 0;
}

struct IndexEntry {
    int64_t  timestamp_us    = 0;
    SourceId source_id       = kInvalidSourceId;
    uint64_t source_sequence = 0;
    uint64_t global_sequence = 0;
    uint32_t flags           = 0;
};
static_assert(sizeof(IndexEntry) <= 40, "IndexEntry must not exceed 40 bytes");

} // namespace libbuffer
