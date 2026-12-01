// SPDX-License-Identifier: MIT
// Copyright (C) 2026 PinPoint Golf

#include <libbuffer/thread_policy.h>
#include <libbuffer/event_buffer.h>
#include <libbuffer/source_config.h>

#include <gtest/gtest.h>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

using namespace libbuffer;

// ---------------------------------------------------------------------------
// Test: apply() does not crash on any role
// ---------------------------------------------------------------------------

TEST(ThreadPolicy, ApplyDoesNotCrash) {
    EXPECT_NO_FATAL_FAILURE(ThreadPolicy::apply(ThreadRole::Capture));
    EXPECT_NO_FATAL_FAILURE(ThreadPolicy::apply(ThreadRole::Merger));
    EXPECT_NO_FATAL_FAILURE(ThreadPolicy::apply(ThreadRole::Consumer));
}

// ---------------------------------------------------------------------------
// Test: lastApplyDescription() returns non-null, non-empty string
// ---------------------------------------------------------------------------

TEST(ThreadPolicy, DescriptionNonEmpty) {
    ThreadPolicy::apply(ThreadRole::Merger);
    const char* desc = ThreadPolicy::lastApplyDescription();
    ASSERT_NE(desc, nullptr);
    ASSERT_GT(strlen(desc), 0u);
    std::cout << "[thread priority] " << desc << "\n";
}

// ---------------------------------------------------------------------------
// Test: apply() is per-thread (thread-local)
// ---------------------------------------------------------------------------

TEST(ThreadPolicy, PerThreadDescription) {
    std::string desc_a, desc_b;

    std::thread ta([&] {
        ThreadPolicy::apply(ThreadRole::Merger);
        desc_a = ThreadPolicy::lastApplyDescription();
    });
    std::thread tb([&] {
        ThreadPolicy::apply(ThreadRole::Capture);
        desc_b = ThreadPolicy::lastApplyDescription();
    });
    ta.join();
    tb.join();

    // On most platforms Merger and Capture produce different descriptions.
    // (On Linux without privileges both fall back to "default (no elevation)",
    // so descriptions may be equal. We just verify both are non-empty.)
    EXPECT_GT(desc_a.size(), 0u);
    EXPECT_GT(desc_b.size(), 0u);
    std::cout << "[Merger desc]  " << desc_a << "\n";
    std::cout << "[Capture desc] " << desc_b << "\n";
}

// ---------------------------------------------------------------------------
// Test: pinToCore() on Linux — verify no crash
// ---------------------------------------------------------------------------

#if defined(LIBBUFFER_PLATFORM_LINUX)
TEST(ThreadPolicy, PinToCoreNoCrash) {
    bool pinned = ThreadPolicy::pinToCore(0);
    (void)pinned;
    std::cout << "[core pin] " << (pinned ? "succeeded" : "not supported") << "\n";
}
#endif

// ---------------------------------------------------------------------------
// Test: merger thread applies priority when EventBuffer::start() is called
// ---------------------------------------------------------------------------

TEST(ThreadPolicy, MergerThreadApplyOnStart) {
    // Structural test: start and stop the buffer without crashing.
    // The merger thread calls ThreadPolicy::apply(ThreadRole::Merger) internally.
    // Its description is printed to stderr by the merger loop.
    EventBufferConfig cfg;
    cfg.reorder_window_us = 0;
    EventBuffer buf(cfg);

    SourceConfig d;
    d.name                     = "test";
    d.slot_count               = 200;   // 1 s at 200 Hz
    d.slot_bytes               = 32;
    d.expected_interarrival_us = std::chrono::microseconds(5000);
    buf.registerSource(d);

    EXPECT_NO_FATAL_FAILURE(buf.start());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_NO_FATAL_FAILURE(buf.stop());
}

// ---------------------------------------------------------------------------
// Test: diagnostics() returns a valid snapshot
// ---------------------------------------------------------------------------

TEST(ThreadPolicy, DiagnosticsSnapshot) {
    EventBufferConfig cfg;
    cfg.reorder_window_us = 0;
    EventBuffer buf(cfg);

    SourceConfig d;
    d.name                     = "diag_imu";
    d.slot_count               = 200;   // 1 s at 200 Hz
    d.slot_bytes               = 32;
    d.expected_interarrival_us = std::chrono::microseconds(5000);
    SourceId id = buf.registerSource(d);

    buf.start();

    auto slot = buf.acquireWriteSlot(id);
    ASSERT_TRUE(slot.valid);
    *slot.timestamp_us  = EventBuffer::nowMicros();
    *slot.bytes_written = 4;
    buf.publish(id, slot.sequence);

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    buf.pause();

    auto snap = buf.diagnostics();

    EXPECT_EQ(snap.state, BufferState::Paused);
    EXPECT_EQ(snap.sources.size(), 1u);
    EXPECT_EQ(snap.sources[0].id, id);
    EXPECT_EQ(snap.sources[0].name, "diag_imu");
    EXPECT_GE(snap.sources[0].events_written, 1u);
    EXPECT_GT(snap.snapshot_timestamp_us, 0);

    buf.stop();
}
