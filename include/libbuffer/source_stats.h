// SPDX-License-Identifier: MIT
// Copyright (C) 2026 PinPoint Golf

#pragma once

#include <atomic>
#include <cstdint>

namespace libbuffer {

// MSVC warns (C4324) that a type was padded because of an alignment specifier: here the padding is the point (each
// atomic on its own cache line), so the warning is silenced for this header's types only, and a consumer building
// with /WX is unaffected.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

struct alignas(64) SourceStats {
    std::atomic<uint64_t> events_written{0};
    std::atomic<uint64_t> events_overwritten{0};
    std::atomic<uint64_t> bytes_written_total{0};
    std::atomic<int64_t>  last_write_timestamp_us{0};
    std::atomic<int64_t>  max_inter_arrival_us{0};
    std::atomic<uint64_t> bounds_violations{0};
    std::atomic<uint64_t> monotonicity_violations{0};

    void updateInterArrival(int64_t timestamp_us) noexcept {
        int64_t prev = last_write_timestamp_us.load(std::memory_order_relaxed);
        if (prev > 0) {
            int64_t delta = timestamp_us - prev;
            if (delta > 0) {
                int64_t cur_max = max_inter_arrival_us.load(std::memory_order_relaxed);
                if (delta > cur_max) {
                    max_inter_arrival_us.store(delta, std::memory_order_relaxed);
                }
            }
        }
        last_write_timestamp_us.store(timestamp_us, std::memory_order_relaxed);
    }
};

static_assert(sizeof(SourceStats) <= 128, "SourceStats must fit in two cache lines");

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

} // namespace libbuffer
