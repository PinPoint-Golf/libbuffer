// SPDX-License-Identifier: MIT
// Copyright (C) 2026 PinPoint Golf

#include <libbuffer/event_buffer.h>
#include <libbuffer/source_config.h>

#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

#ifdef __linux__
  #include <fstream>
  #include <string>
#endif

using namespace libbuffer;
using namespace std::chrono_literals;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// A sensor-like source: hz events a second, a ring holding `win` of them, 32-byte slots.
static SourceConfig makeImu(uint32_t hz = 200,
                             std::chrono::milliseconds win = 1000ms) {
    SourceConfig c;
    c.name       = "test_imu";
    c.slot_count = static_cast<size_t>((uint64_t(hz) * uint64_t(win.count()) + 999) / 1000);
    c.slot_bytes = 32;
    c.expected_interarrival_us = std::chrono::microseconds(1'000'000 / hz);
    return c;
}

// Zero-reorder config so events emit immediately in most tests.
static EventBufferConfig zeroReorder() {
    EventBufferConfig cfg;
    cfg.reorder_window_us = 0;
    return cfg;
}

// Write n events to a source, spaced interval_us apart starting at base_us.
static void writeEvents(EventBuffer& buf, SourceId id,
                         int n, int64_t base_us, int64_t interval_us) {
    for (int i = 0; i < n; ++i) {
        auto slot = buf.acquireWriteSlot(id);
        if (!slot.valid) return;
        *slot.timestamp_us  = base_us + i * interval_us;
        *slot.bytes_written = 4;
        buf.publish(id, slot.sequence);
    }
}

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------

TEST(EventBuffer, RegisterSources) {
    EventBuffer buf;
    SourceId a = buf.registerSource(makeImu());
    SourceId b = buf.registerSource(makeImu());
    EXPECT_NE(a, b);
    EXPECT_NE(a, kInvalidSourceId);
    EXPECT_NE(b, kInvalidSourceId);
}

// ---------------------------------------------------------------------------
// Basic end-to-end with two IMU producers
// ---------------------------------------------------------------------------

TEST(EventBuffer, EndToEnd) {
    EventBufferConfig cfg = zeroReorder();
    EventBuffer buf(cfg);
    SourceId a = buf.registerSource(makeImu());
    SourceId b = buf.registerSource(makeImu());

    buf.start();
    EXPECT_TRUE(buf.isCapturing());

    [[maybe_unused]] auto sub = buf.subscribe();

    // Write events sequentially, interleaved, so timestamps are deterministic
    // and the merger can guarantee global ordering with reorder_window_us=0.
    constexpr int EVENTS = 200;
    int64_t base  = 1'000'000LL;
    int64_t step  = 10'000LL; // 10ms between interleaved events
    for (int i = 0; i < EVENTS; ++i) {
        auto sa = buf.acquireWriteSlot(a);
        if (sa.valid) {
            *sa.timestamp_us  = base + i * step;
            *sa.bytes_written = 4;
            buf.publish(a, sa.sequence);
        }
        auto sb = buf.acquireWriteSlot(b);
        if (sb.valid) {
            *sb.timestamp_us  = base + i * step + step / 2; // offset by half step
            *sb.bytes_written = 4;
            buf.publish(b, sb.sequence);
        }
    }

    // Let the merger finish emitting (all events should drain within 500ms).
    std::this_thread::sleep_for(500ms);

    // Drain remaining events via pause.
    buf.pause();

    // Read everything via snapshot (timeline is frozen, no ordering races).
    auto all = buf.snapshot(INT64_MIN, INT64_MAX);
    buf.stop();

    EXPECT_GE(all.size(), static_cast<size_t>(2 * EVENTS - 4));

    // Global ordering: merger must have emitted in timestamp order.
    for (size_t i = 1; i < all.size(); ++i)
        EXPECT_LE(all[i-1].timestamp_us, all[i].timestamp_us);

    // Both sources must appear.
    bool saw_a = false, saw_b = false;
    for (auto& e : all) {
        if (e.source_id == a) saw_a = true;
        if (e.source_id == b) saw_b = true;
    }
    EXPECT_TRUE(saw_a);
    EXPECT_TRUE(saw_b);
}

// ---------------------------------------------------------------------------
// Reorder window test
// ---------------------------------------------------------------------------

TEST(EventBuffer, ReorderWindow) {
    EventBufferConfig cfg;
    cfg.reorder_window_us = 5000; // 5ms
    EventBuffer buf(cfg);

    SourceId a = buf.registerSource(makeImu());
    SourceId b = buf.registerSource(makeImu());
    buf.start();

    auto sub = buf.subscribe();

    // Source A: t = 0, 10ms, 20ms, 30ms, ...
    // Source B: t = 5ms, 15ms, 25ms, ...
    // Expected interleaved order.
    constexpr int N = 20;
    int64_t base = EventBuffer::nowMicros();

    // Write all events synchronously.
    for (int i = 0; i < N; ++i) {
        auto sa = buf.acquireWriteSlot(a);
        if (sa.valid) {
            *sa.timestamp_us  = base + i * 10'000LL;
            *sa.bytes_written = 4;
            buf.publish(a, sa.sequence);
        }
        auto sb = buf.acquireWriteSlot(b);
        if (sb.valid) {
            *sb.timestamp_us  = base + 5000LL + i * 10'000LL;
            *sb.bytes_written = 4;
            buf.publish(b, sb.sequence);
        }
    }

    // Give the merger time to process (must respect 5ms reorder window).
    std::this_thread::sleep_for(100ms);

    std::vector<IndexEntry> received;
    IndexEntry entry;
    while (sub.tryNext(entry))
        received.push_back(entry);

    buf.stop();

    EXPECT_FALSE(received.empty());
    for (size_t i = 1; i < received.size(); ++i)
        EXPECT_LE(received[i-1].timestamp_us, received[i].timestamp_us);
}

// ---------------------------------------------------------------------------
// State machine transitions
// ---------------------------------------------------------------------------

TEST(EventBuffer, StateMachine) {
    EventBuffer buf(zeroReorder());
    buf.registerSource(makeImu());

    EXPECT_EQ(buf.state(), BufferState::Idle);
    EXPECT_FALSE(buf.isCapturing());

    buf.start();
    EXPECT_EQ(buf.state(), BufferState::Capturing);
    EXPECT_TRUE(buf.isCapturing());

    buf.pause();
    EXPECT_EQ(buf.state(), BufferState::Paused);
    EXPECT_FALSE(buf.isCapturing());

    // acquireWriteSlot in Paused state must return valid=false.
    SourceId id = 0;
    auto slot = buf.acquireWriteSlot(id);
    EXPECT_FALSE(slot.valid);

    buf.resume();
    EXPECT_EQ(buf.state(), BufferState::Capturing);
    EXPECT_TRUE(buf.isCapturing());

    buf.stop();
    EXPECT_EQ(buf.state(), BufferState::Idle);
    EXPECT_FALSE(buf.isCapturing());
}

// ---------------------------------------------------------------------------
// Multi-cycle: start/pause/resume repeated
// ---------------------------------------------------------------------------

TEST(EventBuffer, MultiCycle) {
    EventBufferConfig cfg = zeroReorder();
    EventBuffer buf(cfg);
    SourceId a = buf.registerSource(makeImu());
    SourceId b = buf.registerSource(makeImu());

    // start() only once; subsequent cycles use pause()/resume() not stop()/start().
    buf.start();

    for (int cycle = 0; cycle < 10; ++cycle) {
        int64_t base = static_cast<int64_t>(cycle) * 1'000'000LL + 500'000LL;
        writeEvents(buf, a, 20, base,          5000LL);
        writeEvents(buf, b, 20, base + 2500LL, 5000LL);

        std::this_thread::sleep_for(50ms); // let merger drain
        buf.pause();

        // Timeline has events from this cycle.
        EXPECT_GT(buf.snapshot(INT64_MIN, INT64_MAX).size(), 0u);

        buf.resume();
        // After resume, rings and timeline are reset — no events from old cycle.
        EXPECT_EQ(buf.snapshot(INT64_MIN, INT64_MAX).size(), 0u);
    }

    buf.stop();
}

// ---------------------------------------------------------------------------
// ResumeWakesParkedMerger — regression for the control_wait_ pause-gate wiring.
//
// Unlike MultiCycle (which resumes immediately and never proves the merger
// actually parked), this pauses then sleeps 200ms so the merger is genuinely
// blocked in control_wait_.wait() — not merely between poll iterations. resume()
// must wake it, and the trailing stop() doubles as a deadlock check: a parked
// merger that stop() failed to wake would hang join() and time out ctest.
// ---------------------------------------------------------------------------

TEST(EventBuffer, ResumeWakesParkedMerger) {
    EventBuffer buf(zeroReorder());
    SourceId id = buf.registerSource(makeImu());

    buf.start();
    buf.pause();

    // Long enough that the merger has drained and is parked on the pause gate,
    // not spinning between timed-poll iterations.
    std::this_thread::sleep_for(200ms);

    buf.resume();

    // Post-resume the rings and timeline are reset; new events must flow.
    writeEvents(buf, id, 50, 500'000LL, 5000LL);
    std::this_thread::sleep_for(100ms); // let the woken merger drain

    EXPECT_GT(buf.snapshot(INT64_MIN, INT64_MAX).size(), 0u);

    buf.stop(); // hangs join()/ctest if stop() failed to wake the parked merger
}

// ---------------------------------------------------------------------------
// acquireReadHandle cross-source
// ---------------------------------------------------------------------------

TEST(EventBuffer, AcquireReadHandle) {
    EventBuffer buf(zeroReorder());
    SourceId id = buf.registerSource(makeImu());
    buf.start();

    uint8_t payload[32];
    for (int i = 0; i < 32; ++i) payload[i] = static_cast<uint8_t>(i);

    auto slot = buf.acquireWriteSlot(id);
    ASSERT_TRUE(slot.valid);
    std::memcpy(slot.data, payload, 32);
    *slot.bytes_written = 32;
    *slot.timestamp_us  = 12345LL;
    uint64_t seq = slot.sequence;
    buf.publish(id, seq);

    buf.pause();

    auto h = buf.acquireReadHandle(id, seq);
    ASSERT_NE(h.data, nullptr);
    EXPECT_EQ(h.bytes, 32u);
    EXPECT_EQ(h.timestamp_us, 12345LL);

    // Buffer is paused (frozen) so the payload is stable — validate via data.
    uint8_t readback[32]{};
    h.copyBytesRacy(readback, 32);
    EXPECT_EQ(std::memcmp(readback, payload, 32), 0);

    buf.stop();
}

// ---------------------------------------------------------------------------
// Soak: 30-second stress with no RSS growth
// ---------------------------------------------------------------------------

#ifdef __linux__
static long readRssKb() {
    std::ifstream f("/proc/self/status");
    std::string line;
    while (std::getline(f, line)) {
        if (line.substr(0, 6) == "VmRSS:") {
            long kb = 0;
            sscanf(line.c_str(), "VmRSS: %ld kB", &kb);
            return kb;
        }
    }
    return 0;
}
#endif

TEST(EventBufferSoak, ThirtySecondStressNoBloat) {
    EventBufferConfig cfg;
    cfg.reorder_window_us = 0; // immediate emit so consumer can keep up
    EventBuffer buf(cfg);

    SourceId a = buf.registerSource(makeImu(200, 5000ms));
    SourceId b = buf.registerSource(makeImu(200, 5000ms));
    buf.start();

    auto sub = buf.subscribe();

#ifdef __linux__
    long rss_start = readRssKb();
#endif

    constexpr int DURATION_S = 30;
    auto deadline = std::chrono::steady_clock::now()
                  + std::chrono::seconds(DURATION_S);

    // Two producer threads at 200 Hz each.
    std::atomic<bool> running{true};
    std::atomic<uint64_t> produced_a{0}, produced_b{0};

    auto producer = [&](SourceId id, std::atomic<uint64_t>& count) {
        while (running.load(std::memory_order_relaxed)) {
            int64_t ts = EventBuffer::nowMicros();
            auto slot = buf.acquireWriteSlot(id);
            if (slot.valid) {
                *slot.timestamp_us  = ts;
                *slot.bytes_written = 32;
                buf.publish(id, slot.sequence);
                count.fetch_add(1, std::memory_order_relaxed);
            }
            std::this_thread::sleep_for(std::chrono::microseconds(5000)); // 200 Hz
        }
    };

    std::thread ta(producer, a, std::ref(produced_a));
    std::thread tb(producer, b, std::ref(produced_b));

    // Consumer thread.
    std::atomic<uint64_t> consumed{0};
    uint64_t sub_overruns = 0;
    std::thread tc([&] {
        IndexEntry entry;
        while (std::chrono::steady_clock::now() < deadline) {
            if (sub.waitNext(entry, 10ms))
                consumed.fetch_add(1, std::memory_order_relaxed);
        }
        sub_overruns = sub.overrunsSinceLastRead();
    });

    // Wait for the full duration.
    std::this_thread::sleep_for(std::chrono::seconds(DURATION_S));
    running.store(false, std::memory_order_relaxed);

    ta.join(); tb.join(); tc.join();
    buf.stop();

#ifdef __linux__
    long rss_end    = readRssKb();
    long growth_kb  = rss_end - rss_start;
    // TSAN shadow memory adds significant per-test overhead; relax limit there.
#if defined(__SANITIZE_THREAD__)
    long limit_kb = 50 * 1024; // 50MB under TSAN
#else
    long limit_kb = 5 * 1024;  // 5MB otherwise
#endif
    EXPECT_LT(growth_kb, limit_kb)
        << "RSS grew by " << growth_kb << " KB";
#endif

    // No subscription overruns — consumer kept up with the index.
    EXPECT_EQ(sub_overruns, 0u)
        << "Subscription overran " << sub_overruns << " entries";

    EXPECT_GT(consumed.load(), 0u);
}

// ---------------------------------------------------------------------------
// Phase 5: dynamic source registration / deregistration
// ---------------------------------------------------------------------------

static SourceConfig makeImuDescriptor(const std::string& name, uint32_t hz = 200) {
    SourceConfig d = makeImu(hz);
    d.name = name;
    return d;
}

TEST(EventBuffer, StartWithZeroSources) {
    libbuffer::EventBuffer buf;
    ASSERT_NO_THROW(buf.start());
    // With no sources the buffer auto-pauses and waits for the first source.
    EXPECT_EQ(buf.state(), libbuffer::BufferState::Paused);
    EXPECT_EQ(buf.activeSourceCount(), 0u);
    buf.stop();
    EXPECT_EQ(buf.state(), libbuffer::BufferState::Idle);
}

TEST(EventBuffer, RegisterWhilePaused) {
    libbuffer::EventBuffer buf;
    buf.start();  // auto-pauses: no sources
    EXPECT_EQ(buf.state(), libbuffer::BufferState::Paused);

    libbuffer::SourceId id = buf.registerSource(makeImuDescriptor("test_imu"));
    EXPECT_NE(id, libbuffer::kInvalidSourceId);
    EXPECT_EQ(buf.activeSourceCount(), 1u);
    // Caller controls resume.
    EXPECT_EQ(buf.state(), libbuffer::BufferState::Paused);
    buf.resume();
    EXPECT_EQ(buf.state(), libbuffer::BufferState::Capturing);

    buf.stop();
}

TEST(EventBuffer, DeregisterFreesSlotForReuse) {
    libbuffer::EventBuffer buf;
    buf.start();  // auto-pauses: no sources

    auto id0 = buf.registerSource(makeImuDescriptor("imu_0"));
    auto id1 = buf.registerSource(makeImuDescriptor("imu_1"));
    EXPECT_EQ(buf.activeSourceCount(), 2u);

    buf.deregisterSource(id0);
    EXPECT_EQ(buf.activeSourceCount(), 1u);

    // New registration must reuse slot 0.
    auto id2 = buf.registerSource(makeImuDescriptor("imu_new"));
    EXPECT_EQ(id2, id0);
    EXPECT_EQ(buf.activeSourceCount(), 2u);

    buf.resume();
    buf.stop();
    (void)id1;
}

TEST(EventBuffer, DeregisterWhileCapturingAsserts) {
    libbuffer::EventBuffer buf;
    buf.start();  // auto-pauses
    auto id = buf.registerSource(makeImuDescriptor("imu"));
    buf.resume();  // caller resumes

#ifndef NDEBUG
    EXPECT_DEATH(buf.deregisterSource(id), "Paused");
#endif
    buf.stop();
}

// A live window owns what it reads. A source deregistered under it (a device deselected or reconnected while the
// window is still being read) leaves the window's data in place, a source registered after it under the same id is
// not read through the window, and the buffer refuses to resume (which would clear the frozen rings) until the
// window goes.
TEST(EventBuffer, DeregisterUnderLiveWindowKeepsItsData) {
    libbuffer::EventBuffer buf(zeroReorder());
    buf.start();  // auto-pauses
    const auto a = buf.registerSource(makeImuDescriptor("imu-a", 200));
    const auto b = buf.registerSource(makeImuDescriptor("imu-b", 200));
    buf.resume();

    const int64_t base = EventBuffer::nowMicros() - 100'000;
    for (int i = 0; i < 10; ++i) {
        for (const auto id : { a, b }) {
            auto slot = buf.acquireWriteSlot(id);
            ASSERT_TRUE(slot.valid);
            const uint8_t mark = static_cast<uint8_t>(id == a ? 0xA0 + i : 0xB0 + i);
            std::memset(slot.data, mark, 32);
            *slot.bytes_written = 32;
            *slot.timestamp_us  = base + i * 1'000 + (id == a ? 0 : 500);
            buf.publish(id, slot.sequence);
        }
    }
    std::this_thread::sleep_for(20ms);
    buf.pause();

    {
        auto window = buf.captureWindow(std::chrono::milliseconds(1000));
        const auto laneA = window.entriesFor(a);
        ASSERT_EQ(laneA.size(), 10u);

        buf.deregisterSource(a);                                         // the device goes, mid-read
        const auto c = buf.registerSource(makeImuDescriptor("imu-c", 50));  // another takes its id
        EXPECT_EQ(c, a);

        for (size_t i = 0; i < laneA.size(); ++i) {
            const auto h = window.payloadOf(laneA[i]);
            ASSERT_NE(h.data, nullptr) << "entry " << i;
            uint8_t got[32]{};
            h.copyBytesRacy(got, 32);
            EXPECT_EQ(got[0], static_cast<uint8_t>(0xA0 + i)) << "entry " << i;
        }
        EXPECT_EQ(buf.getSlotCount(c), 64u);    // the newcomer's own ring (50 Hz x 1 s -> 64), not the pinned one

        EXPECT_TRUE(buf.windowLive());
        buf.resume();                            // refused: it would clear the rings the window reads
        EXPECT_EQ(buf.state(), libbuffer::BufferState::Paused);
        EXPECT_EQ(window.entriesFor(b).size(), 10u);
    }

    EXPECT_FALSE(buf.windowLive());
    buf.resume();                                // the window gone: capture resumes
    EXPECT_EQ(buf.state(), libbuffer::BufferState::Capturing);
    buf.stop();
}

// The shared timeline index never holds less than the sources' own rings. Six sources (591, 240, 240, 200, 200 and
// 200 events a second: 1,671 a second) each hold 5 s; with the default configuration the index must hold all of them
// too, or a window's start reads as missing for every lane while each ring still has it.
TEST(EventBuffer, TimelineIndexCoversSixSourcesFiveSeconds) {
    libbuffer::EventBuffer buf(zeroReorder());
    buf.start();  // auto-pauses
    const uint32_t rates[] = { 591, 240, 240, 200, 200, 200 };
    std::vector<SourceId> ids;
    for (const uint32_t hz : rates)
        ids.push_back(buf.registerSource(makeImu(hz, 5000ms)));
    buf.resume();

    // Five seconds of every source, in time order, as the devices deliver them.
    const int64_t spanUs = 5'000'000;
    const int64_t base   = EventBuffer::nowMicros() - spanUs - 200'000;
    std::vector<int> written(ids.size(), 0);
    std::vector<int64_t> next(ids.size(), base);
    for (;;) {
        size_t pick = ids.size();
        for (size_t i = 0; i < ids.size(); ++i)
            if (next[i] < base + spanUs && (pick == ids.size() || next[i] < next[pick])) pick = i;
        if (pick == ids.size()) break;
        auto slot = buf.acquireWriteSlot(ids[pick]);
        ASSERT_TRUE(slot.valid);
        *slot.timestamp_us  = next[pick];
        *slot.bytes_written = 4;
        buf.publish(ids[pick], slot.sequence);
        ++written[pick];
        next[pick] += 1'000'000 / rates[pick];
        if (written[pick] % 256 == 0) std::this_thread::sleep_for(1ms);   // let the merger keep up
    }
    std::this_thread::sleep_for(100ms);
    buf.pause();

    {
        auto window = buf.captureWindow(base, base + spanUs);
        for (size_t i = 0; i < ids.size(); ++i)
            EXPECT_EQ(static_cast<int>(window.entriesFor(ids[i]).size()), written[i])
                << "the " << rates[i] << " Hz source: the index lost the start of its five seconds";
    }
    buf.stop();
}

TEST(EventBuffer, SourceRegisterDeregisterRegisterCycle) {
    libbuffer::EventBuffer buf(zeroReorder());
    buf.start();  // auto-pauses: no sources
    EXPECT_EQ(buf.activeSourceCount(), 0u);
    EXPECT_EQ(buf.state(), libbuffer::BufferState::Paused);

    auto id = buf.registerSource(makeImuDescriptor("imu"));
    buf.resume();  // caller controls when to start capturing

    for (int i = 0; i < 100; ++i) {
        auto slot = buf.acquireWriteSlot(id);
        ASSERT_TRUE(slot.valid);
        *slot.timestamp_us  = EventBuffer::nowMicros();
        *slot.bytes_written = 4;
        buf.publish(id, slot.sequence);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::this_thread::sleep_for(20ms);

    EXPECT_GT(buf.statsFor(id).events_written.load(), 0u);

    buf.pause();
    buf.deregisterSource(id);
    EXPECT_EQ(buf.activeSourceCount(), 0u);

    // acquireWriteSlot with a dead id is a safe no-op.
    auto slot = buf.acquireWriteSlot(id);
    EXPECT_FALSE(slot.valid);

    // Re-register — slot 0 reused. Caller resumes when ready.
    auto id2 = buf.registerSource(makeImuDescriptor("imu_new"));
    EXPECT_EQ(id2, id);
    EXPECT_EQ(buf.state(), libbuffer::BufferState::Paused);
    buf.resume();
    EXPECT_EQ(buf.state(), libbuffer::BufferState::Capturing);
    buf.stop();
}

// ---------------------------------------------------------------------------
// publish() counts every call when producers publish at once: N sources, one
// producer thread each (the rings are SPSC), M publishes per thread, released
// together; the count ends at N×M. It used to be store(load() + 1), which could
// lose one and so miss a merger wake. Platform refactor A4.
// ---------------------------------------------------------------------------

TEST(EventBuffer, ConcurrentPublishCountsEveryCall) {
    constexpr int kProducers = 4;
    constexpr int kEach      = 20'000;
    EventBuffer buf(zeroReorder());
    std::vector<SourceId> ids;
    for (int p = 0; p < kProducers; ++p)
        ids.push_back(buf.registerSource(makeImu(1000)));
    buf.start();
    ASSERT_TRUE(buf.isCapturing());
    const uint64_t before = buf.publishCount();

    std::atomic<bool> go{false};
    std::atomic<int>  published{0};
    std::vector<std::thread> producers;
    for (int p = 0; p < kProducers; ++p)
        producers.emplace_back([&, id = ids[p], p] {
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            int mine = 0;
            for (int i = 0; i < kEach; ++i) {
                auto slot = buf.acquireWriteSlot(id);
                if (!slot.valid) continue;
                *slot.timestamp_us  = 1'000'000LL + int64_t(i) * 1000 + p;
                *slot.bytes_written = 4;
                buf.publish(id, slot.sequence);
                ++mine;
            }
            published.fetch_add(mine, std::memory_order_relaxed);
        });
    go.store(true, std::memory_order_release);
    for (auto &th : producers) th.join();

    // Read before any pause/resume/stop: resume() zeroes the count.
    const uint64_t count = buf.publishCount() - before;
    buf.stop();

    EXPECT_EQ(published.load(), kProducers * kEach);   // every slot was granted
    EXPECT_EQ(count, static_cast<uint64_t>(kProducers) * kEach);
}

// ---------------------------------------------------------------------------
// The control plane is ordered after the merger's drain
// ---------------------------------------------------------------------------

// ⚠ A RACE THIS PINS (found when the library's TSan preset first ran). The merger reads the source table while it
// drains (drainAll, on its own thread). Two paths used to let the control thread write that table while the drain
// was still running, with nothing ordering the two:
//   1. start() with no sources goes straight to Paused, and the merger's first drain overlaps the first
//      registerSource() a host makes;
//   2. pause() stops waiting for the drain after pause_drain_timeout_ms, and a registerSource(), deregisterSource()
//      or resume() made then writes the table (or clears the rings) under the drain.
// Under TSan both are reported as data races; without TSan they pass, so this test is only meaningful in the tsan
// preset. Each case is repeated, on a fresh buffer, so the drain and the registration overlap.
TEST(EventBuffer, RegistrationRightAfterStartIsOrderedAfterTheMergersDrain) {
    for (int round = 0; round < 50; ++round) {
        EventBuffer buf(zeroReorder());
        buf.start();                                   // no sources: Paused, the merger drains on its own thread
        const SourceId a = buf.registerSource(makeImu());
        const SourceId b = buf.registerSource(makeImu());
        ASSERT_NE(a, kInvalidSourceId);
        ASSERT_NE(b, kInvalidSourceId);
        buf.deregisterSource(b);
        buf.resume();
        EXPECT_EQ(buf.state(), BufferState::Capturing);
        buf.stop();
    }
}

TEST(EventBuffer, ControlAfterAPauseThatStoppedWaitingIsOrderedAfterTheDrain) {
    for (int round = 0; round < 50; ++round) {
        EventBufferConfig cfg = zeroReorder();
        cfg.pause_drain_timeout_ms = 0;                // pause() returns without waiting for the drain
        EventBuffer buf(cfg);
        const SourceId a = buf.registerSource(makeImu());
        buf.start();
        writeEvents(buf, a, 20, EventBuffer::nowMicros() - 50'000, 1'000);
        buf.pause();                                   // the merger may still be draining
        const SourceId b = buf.registerSource(makeImu());
        ASSERT_NE(b, kInvalidSourceId);
        buf.deregisterSource(b);
        buf.resume();                                  // clears the rings and the index
        EXPECT_EQ(buf.state(), BufferState::Capturing);
        buf.stop();
    }
}
