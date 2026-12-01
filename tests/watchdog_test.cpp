// SPDX-License-Identifier: MIT
// Copyright (C) 2026 PinPoint Golf

#include <libbuffer/event_buffer.h>
#include <libbuffer/source_config.h>

#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

using namespace libbuffer;
using namespace std::chrono_literals;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// Config tuned for fast watchdog tests:
//   expected_interarrival_us = 5000 (200 Hz)
//   stall threshold = 5 × 5ms = 25ms
//   watchdog_interval_ms = 10ms
static EventBufferConfig watchdogConfig() {
    EventBufferConfig cfg;
    cfg.reorder_window_us       = 0;
    cfg.watchdog_interval_ms    = 10;
    cfg.stall_threshold_mult    = 5;
    cfg.stall_threshold_min_us  = 0;    // disable the 1s floor for fast tests
    return cfg;
}

static SourceConfig makeImu200(const char* name = "test_imu") {
    SourceConfig d;
    d.name                     = name;
    d.slot_count               = 200;   // 1 s at 200 Hz
    d.slot_bytes               = 32;
    d.expected_interarrival_us = std::chrono::microseconds(5000); // 200 Hz
    return d;
}

// Write n events with timestamps near nowMicros(), spaced interval_us apart.
static void writeRecentEvents(EventBuffer& buf, SourceId id,
                               int n, int64_t interval_us = 5000) {
    int64_t base = EventBuffer::nowMicros();
    for (int i = 0; i < n; ++i) {
        auto slot = buf.acquireWriteSlot(id);
        if (!slot.valid) return;
        *slot.timestamp_us  = base + static_cast<int64_t>(i) * interval_us;
        *slot.bytes_written = 4;
        buf.publish(id, slot.sequence);
    }
}

// One event stamped now: a source that is writing at its expected rate.
static void writeOneNow(EventBuffer& buf, SourceId id) {
    auto slot = buf.acquireWriteSlot(id);
    if (!slot.valid) return;
    *slot.timestamp_us  = EventBuffer::nowMicros();
    *slot.bytes_written = 4;
    buf.publish(id, slot.sequence);
}

// ⚠ NO FIXED SLEEPS BETWEEN A WRITE AND A CHECK. The stall threshold here is 25 ms, so a runner that oversleeps a
// fixed wait by that much makes a live source look stalled (a macOS CI runner did exactly that). Where a test needs a
// source to stay live it keeps writing at the expected rate, and where it waits for a state it polls for it against a
// generous deadline: the deadline only bounds a failure, it never decides a pass.

// Scan timeline entries and count SourceStalled markers for a given source.
static int countStalledMarkers(const std::vector<IndexEntry>& entries, SourceId id) {
    int count = 0;
    for (const auto& e : entries)
        if (e.source_id == id && (e.flags & IndexEntryFlags::SourceStalled))
            ++count;
    return count;
}

// ---------------------------------------------------------------------------
// Test: stalled source emits SourceStalled marker
// ---------------------------------------------------------------------------

TEST(Watchdog, StalledSourceEmitsMarker) {
    EventBuffer buf(watchdogConfig());
    SourceId id = buf.registerSource(makeImu200());
    buf.start();

    auto sub = buf.subscribe();

    // Write 5 events at the correct rate.
    writeRecentEvents(buf, id, 5);

    // Stop writing — source goes silent.
    // Stall threshold = 5 × 5ms = 25ms.
    // Watchdog interval = 10ms.
    // Maximum detection time ≈ 25ms + 10ms + margin = ~45ms.
    // We wait up to 1 s for generous CI headroom.

    auto deadline = std::chrono::steady_clock::now() + 1000ms;
    bool found_stall = false;
    IndexEntry entry;
    while (std::chrono::steady_clock::now() < deadline) {
        if (sub.waitNext(entry, 5ms)) {
            if (entry.source_id == id &&
                (entry.flags & IndexEntryFlags::SourceStalled)) {
                found_stall = true;
                break;
            }
        }
    }

    EXPECT_TRUE(found_stall) << "SourceStalled marker was not emitted within 1 s";
    EXPECT_FALSE(buf.stalledSources().empty());
    EXPECT_EQ(buf.stalledSources()[0], id);

    buf.stop();
}

// ---------------------------------------------------------------------------
// Test: non-stalled source does not emit marker
// ---------------------------------------------------------------------------

TEST(Watchdog, NonStalledSourceNoMarker) {
    // A source written every 5 ms for 200 ms must never be marked stalled. If the runner itself holds this thread
    // past the 25 ms threshold, a marker is the watchdog's CORRECT answer, so such an attempt proves nothing: the
    // attempt records its longest gap between writes, and only an attempt whose longest gap stayed under 24 ms (the
    // threshold less a millisecond for the stamp taken inside the write) is judged. Up to five attempts; at least one
    // must be judged, and every judged one must show no marker.
    int judged = 0;
    for (int attempt = 0; attempt < 5 && judged == 0; ++attempt) {
        EventBuffer buf(watchdogConfig());
        SourceId id = buf.registerSource(makeImu200());
        buf.start();

        int64_t longestGapUs = 0;
        int64_t lastUs = EventBuffer::nowMicros();
        writeOneNow(buf, id);
        auto end = std::chrono::steady_clock::now() + 200ms;
        auto next = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() < end) {
            // Paced by the clock, not by sleep_for: on the macOS CI runner a 5 ms sleep lasts about 25 ms (its timer
            // granularity), which is the stall threshold itself. Yielding until the next 5 ms tick keeps the writes on
            // time unless the runner preempts this thread, which the gap check below then sees.
            next += std::chrono::microseconds(5000);
            while (std::chrono::steady_clock::now() < next) std::this_thread::yield();
            const int64_t nowUs = EventBuffer::nowMicros();
            longestGapUs = std::max(longestGapUs, nowUs - lastUs);
            lastUs = nowUs;
            writeOneNow(buf, id);
        }

        // Drain and collect all timeline entries.
        buf.pause();
        auto all = buf.snapshot(INT64_MIN, INT64_MAX);
        const bool flagged = !buf.stalledSources().empty();
        buf.stop();

        std::printf("[ watchdog ] attempt %d: longest gap between writes %lld us\n", attempt + 1,
                    static_cast<long long>(longestGapUs));
        if (longestGapUs >= 24'000) continue;   // the runner, not the watchdog: not judged
        ++judged;
        EXPECT_EQ(countStalledMarkers(all, id), 0)
            << "SourceStalled marker appeared for a non-stalled source (longest gap " << longestGapUs << " us)";
        EXPECT_FALSE(flagged);
    }
    EXPECT_GT(judged, 0) << "no attempt kept its writes under 24 ms apart: the runner is too loaded to judge";
}

// ---------------------------------------------------------------------------
// Test: multiple sources — only stalled one is marked
// ---------------------------------------------------------------------------

TEST(Watchdog, MultipleSourcesOnlyOneStalls) {
    EventBuffer buf(watchdogConfig());
    SourceId id0 = buf.registerSource(makeImu200("imu0"));
    SourceId id1 = buf.registerSource(makeImu200("imu1"));
    buf.start();

    // Write 10 events to both sources.
    writeRecentEvents(buf, id0, 10);
    writeRecentEvents(buf, id1, 10);

    // Source 0 keeps writing at its rate; source 1 stops. Poll, while id0 writes, until the watchdog has flagged
    // id1 and not id0 (id1's stall fires after its 25 ms threshold plus a 10 ms watchdog interval). id0 is checked
    // after a pause longer than one watchdog interval since its last write but well inside its threshold, so the
    // watchdog has seen it live; a runner that oversleeps once can flag it, but the next round clears it (the
    // watchdog clears a source on its first run after the source writes again).
    bool id1_stalled = false;
    bool id0_stalled = true;
    const auto deadline = std::chrono::steady_clock::now() + 1000ms;
    while (std::chrono::steady_clock::now() < deadline) {
        writeOneNow(buf, id0);
        std::this_thread::sleep_for(std::chrono::microseconds(5000));
        writeOneNow(buf, id0);
        std::this_thread::sleep_for(std::chrono::milliseconds(15));   // > one watchdog interval since id0's write
        writeOneNow(buf, id0);
        const auto stalled = buf.stalledSources();
        id1_stalled = false;
        id0_stalled = false;
        for (SourceId s : stalled) {
            if (s == id1) id1_stalled = true;
            if (s == id0) id0_stalled = true;
        }
        if (id1_stalled && !id0_stalled) break;
    }
    buf.stop();

    EXPECT_TRUE(id1_stalled)  << "Stalled source (id1) was not detected";
    EXPECT_FALSE(id0_stalled) << "Active source (id0) was incorrectly marked stalled";
}

// ---------------------------------------------------------------------------
// Test: stall clears after recovery
// ---------------------------------------------------------------------------

TEST(Watchdog, StallClearsAfterRecovery) {
    EventBuffer buf(watchdogConfig());
    SourceId id = buf.registerSource(makeImu200());
    buf.start();

    auto sub = buf.subscribe();

    // Write initial events, then let the source stall.
    writeRecentEvents(buf, id, 5);

    // Wait for stall detection (up to 1 s).
    auto deadline = std::chrono::steady_clock::now() + 1000ms;
    bool stall_detected = false;
    IndexEntry entry;
    while (std::chrono::steady_clock::now() < deadline) {
        if (sub.waitNext(entry, 5ms)) {
            if (entry.source_id == id &&
                (entry.flags & IndexEntryFlags::SourceStalled)) {
                stall_detected = true;
                break;
            }
        }
    }
    ASSERT_TRUE(stall_detected) << "Prerequisite: stall not detected, cannot test recovery";

    // Resume writing at the expected rate, and keep writing while polling for the stall flag to clear (one watchdog
    // interval, 10 ms, after the first fresh event). Writing throughout keeps the source live however the runner
    // schedules this thread, so the source cannot stall a second time before the pause.
    bool cleared = false;
    deadline = std::chrono::steady_clock::now() + 1000ms;
    while (std::chrono::steady_clock::now() < deadline) {
        writeOneNow(buf, id);
        if (buf.stalledSources().empty()) { cleared = true; break; }
        std::this_thread::sleep_for(std::chrono::microseconds(5000));
    }
    EXPECT_TRUE(cleared) << "Stall flag was not cleared after recovery";

    // Stop writing and pause at once, so nothing can stall again before the count. Exactly one SourceStalled marker:
    // the recovery emitted none.
    writeOneNow(buf, id);
    buf.pause();
    auto all = buf.snapshot(INT64_MIN, INT64_MAX);
    buf.stop();

    EXPECT_EQ(countStalledMarkers(all, id), 1)
        << "Expected exactly one SourceStalled marker, got more";
}

// ---------------------------------------------------------------------------
// Test: stall_threshold_min_us floor suppresses gaps shorter than the floor
// ---------------------------------------------------------------------------

TEST(Watchdog, MinThresholdFloorSuppressesShortGaps) {
    EventBufferConfig cfg = watchdogConfig();
    cfg.stall_threshold_min_us = 200000;    // 200ms floor (mult gives only 25ms)
    EventBuffer buf(cfg);
    SourceId id = buf.registerSource(makeImu200());
    buf.start();

    writeRecentEvents(buf, id, 5);

    // Wait well past the 25ms mult-based threshold but under the 200ms floor.
    std::this_thread::sleep_for(100ms);
    EXPECT_TRUE(buf.stalledSources().empty())
        << "Source flagged stalled before the min-threshold floor elapsed";

    // Wait past the floor — now the stall must be flagged.
    std::this_thread::sleep_for(200ms);
    EXPECT_FALSE(buf.stalledSources().empty())
        << "Source not flagged stalled after the min-threshold floor elapsed";

    buf.stop();
}

// ---------------------------------------------------------------------------
// Test: watchdog does not fire during Paused state
// ---------------------------------------------------------------------------

TEST(Watchdog, NoMarkerDuringPause) {
    EventBuffer buf(watchdogConfig());
    SourceId id = buf.registerSource(makeImu200());
    buf.start();

    auto sub = buf.subscribe();

    // Write events with recent timestamps so no stall is pending. They are stamped up to 45 ms ahead, so the source is
    // not silent for 70 ms after this.
    writeRecentEvents(buf, id, 10);

    // Pause as soon as the merger has emitted them (a fixed sleep here could outlast that 70 ms on a slow runner and
    // let a stall fire before the pause).
    int seen = 0;
    IndexEntry entry;
    const auto deadline = std::chrono::steady_clock::now() + 1000ms;
    while (seen < 10 && std::chrono::steady_clock::now() < deadline)
        if (sub.waitNext(entry, 1ms) && entry.source_id == id && !(entry.flags & IndexEntryFlags::SourceStalled))
            ++seen;
    ASSERT_EQ(seen, 10) << "the merger did not emit the ten events";
    buf.pause();

    // Note the timeline size at pause time.
    auto before_pause = buf.snapshot(INT64_MIN, INT64_MAX);
    int stall_count_before = countStalledMarkers(before_pause, id);

    // Wait well past the stall threshold while in Paused state.
    // Watchdog must not run while merger is blocked.
    std::this_thread::sleep_for(200ms);

    // Timeline must not have grown with stall markers.
    auto after_wait = buf.snapshot(INT64_MIN, INT64_MAX);
    int stall_count_after = countStalledMarkers(after_wait, id);

    buf.stop();

    EXPECT_EQ(stall_count_before, 0)
        << "Unexpected SourceStalled marker before pause";
    EXPECT_EQ(stall_count_after, 0)
        << "SourceStalled marker appeared during Paused state";
}
