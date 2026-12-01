// SPDX-License-Identifier: MIT
// Copyright (C) 2026 PinPoint Golf

#include <libbuffer/capture_window.h>
#include <libbuffer/event_buffer.h>
#include <libbuffer/source_config.h>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

using namespace libbuffer;
using namespace std::chrono_literals;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// A sensor-like source: 5 s of hz events in 32-byte slots.
static SourceConfig makeSensor(uint32_t hz = 200) {
    SourceConfig c;
    c.name       = "sensor";
    c.slot_count = 5 * hz;
    c.slot_bytes = 32;
    c.expected_interarrival_us = std::chrono::microseconds(1'000'000 / hz);
    return c;
}

static EventBufferConfig zeroReorder() {
    EventBufferConfig cfg;
    cfg.reorder_window_us = 0;
    return cfg;
}

static void writeEvents(EventBuffer& buf, SourceId id, int n, int64_t base_us, int64_t step_us,
                        const void* fill = nullptr, size_t fill_bytes = 0) {
    for (int i = 0; i < n; ++i) {
        auto slot = buf.acquireWriteSlot(id);
        if (!slot.valid) break;
        *slot.timestamp_us  = base_us + i * step_us;
        *slot.bytes_written = static_cast<uint32_t>(fill_bytes);
        if (fill && fill_bytes) std::memcpy(slot.data, fill, fill_bytes);
        buf.publish(id, slot.sequence);
    }
}

// A host's own backing: every (source, sequence) answers one byte, its sequence number.
class SequenceSource final : public PayloadSource {
public:
    SequenceSource() { for (size_t i = 0; i < bytes_.size(); ++i) bytes_[i] = std::byte(i); }
    SourceRing::ReadHandle payloadOf(SourceId, uint64_t sequence) const noexcept override {
        if (sequence >= bytes_.size()) return {};
        SourceRing::ReadHandle h;
        h.data  = &bytes_[sequence];
        h.bytes = 1;
        return h;
    }
    bool validate(SourceId, const SourceRing::ReadHandle&) const noexcept override { return true; }
private:
    std::array<std::byte, 256> bytes_{};
};

static IndexEntry entry(int64_t t, SourceId id, uint64_t seq) {
    IndexEntry e;
    e.timestamp_us = t; e.source_id = id; e.source_sequence = seq;
    return e;
}

// ---------------------------------------------------------------------------
// The ring-backed window
// ---------------------------------------------------------------------------

TEST(CaptureWindow, ConstructionAndEntries) {
    EventBuffer buf(zeroReorder());
    SourceId s = buf.registerSource(makeSensor());
    buf.start();

    int64_t base = EventBuffer::nowMicros();
    writeEvents(buf, s, 20, base, 5000LL);
    std::this_thread::sleep_for(50ms);
    buf.pause();

    int64_t w_start = base - 1;
    int64_t w_end   = base + 20 * 5000LL;
    auto window = buf.captureWindow(w_start, w_end);

    EXPECT_EQ(window.startTimestampUs(), w_start);
    EXPECT_EQ(window.endTimestampUs(),   w_end);
    EXPECT_EQ(window.duration(), std::chrono::microseconds(w_end - w_start));
    EXPECT_FALSE(window.entries().empty());
    EXPECT_LE(window.entries().front().timestamp_us, w_end);
    EXPECT_GE(window.entries().back().timestamp_us,  w_start);

    buf.stop();
}

TEST(CaptureWindow, PayloadAccess) {
    EventBuffer buf(zeroReorder());
    SourceId s = buf.registerSource(makeSensor());
    buf.start();

    uint8_t pattern[32];
    for (int i = 0; i < 32; ++i) pattern[i] = static_cast<uint8_t>(0xA0 + i);
    int64_t base = EventBuffer::nowMicros();
    writeEvents(buf, s, 5, base, 5000LL, pattern, 32);
    std::this_thread::sleep_for(50ms);
    buf.pause();

    auto window = buf.captureWindow(base - 1, base + 5 * 5000LL);
    ASSERT_FALSE(window.entries().empty());
    const auto& e = window.entries().front();
    auto h = window.payloadOf(e);
    ASSERT_NE(h.data, nullptr);
    EXPECT_EQ(h.bytes, 32u);
    uint8_t readback[32]{};
    h.copyBytesRacy(readback, 32);
    EXPECT_EQ(std::memcmp(readback, pattern, 32), 0);
    EXPECT_TRUE(window.validate(s, h));

    buf.stop();
}

TEST(CaptureWindow, EntriesForAndEntryCount) {
    EventBuffer buf(zeroReorder());
    SourceId a = buf.registerSource(makeSensor());
    SourceId b = buf.registerSource(makeSensor());
    buf.start();

    int64_t base = EventBuffer::nowMicros();
    writeEvents(buf, a, 10, base,        5000LL);
    writeEvents(buf, b, 10, base + 2500, 5000LL);
    std::this_thread::sleep_for(50ms);
    buf.pause();

    auto window = buf.captureWindow(base - 1, base + 10 * 5000LL + 5000LL);
    auto ea = window.entriesFor(a);
    auto eb = window.entriesFor(b);
    for (auto& e : ea) EXPECT_EQ(e.source_id, a);
    for (auto& e : eb) EXPECT_EQ(e.source_id, b);
    EXPECT_GT(ea.size(), 0u);
    EXPECT_GT(eb.size(), 0u);
    EXPECT_EQ(window.entryCount(a), ea.size());
    EXPECT_EQ(window.entryCount(b), eb.size());
    EXPECT_EQ(window.entryCount(SourceId(9)), 0u);
    EXPECT_TRUE(window.entriesFor(SourceId(9)).empty());

    buf.stop();
}

TEST(CaptureWindow, MoveSemantics) {
    EventBuffer buf(zeroReorder());
    buf.registerSource(makeSensor());
    buf.start();
    int64_t base = EventBuffer::nowMicros();
    writeEvents(buf, 0, 5, base, 5000LL);
    std::this_thread::sleep_for(50ms);
    buf.pause();

    auto w1 = buf.captureWindow(base - 1, base + 5 * 5000LL);
    size_t n1 = w1.entries().size();
    CaptureWindow w2 = std::move(w1);
    EXPECT_EQ(w2.entries().size(), n1);
    EXPECT_TRUE(w1.entries().empty());   // moved-from is valid but empty
    EXPECT_TRUE(buf.windowLive()) << "the guard moves with the window's source";

    buf.stop();
}

TEST(CaptureWindow, ResumeRefusedWhileLiveAndEntriesSurvive) {
    EventBuffer buf(zeroReorder());
    buf.registerSource(makeSensor());
    buf.start();
    int64_t base = EventBuffer::nowMicros();
    writeEvents(buf, 0, 5, base, 5000LL);
    std::this_thread::sleep_for(50ms);
    buf.pause();

    {
        auto window = buf.captureWindow(base - 1, base + 5 * 5000LL);
        size_t n = window.entries().size();
        buf.resume();   // refused: the window still reads the rings
        EXPECT_EQ(buf.state(), BufferState::Paused);
        EXPECT_EQ(window.entries().size(), n);
    }
    buf.resume();
    EXPECT_EQ(buf.state(), BufferState::Capturing);
    buf.stop();
}

// ⚠ THE HAZARD THIS PINS IS SILENT TOTAL DATA LOSS, NOT A WRONG NUMBER. window_live_ is raised by the ring source's
// CONSTRUCTOR, which in the ordinary captureWindow() path is the same instant as window construction. A caller that
// waits for something else between the pause and the window separates them, and with `resume_clear_rings` a resume
// in that gap CLEARS THE RINGS ABOUT TO BE SNAPSHOT. The guard must be up for the whole wait.
TEST(CaptureWindow, ResumeGuardIsHeldFromPauseThroughTheWait) {
    EventBuffer buf(zeroReorder());
    SourceId s = buf.registerSource(makeSensor());
    buf.start();
    int64_t base = EventBuffer::nowMicros();
    writeEvents(buf, s, 20, base, 5000LL);
    std::this_thread::sleep_for(50ms);
    buf.pause();

    EXPECT_FALSE(buf.windowLive()) << "nothing is holding the rings yet";
    auto ring = buf.makeRingSource();
    ASSERT_NE(ring, nullptr);
    EXPECT_TRUE(buf.windowLive()) << "the rings are frozen but unguarded: a resume here would clear them";
    {
        auto entries = buf.snapshot(base - 1, base + 20 * 5000LL);
        CaptureWindow w(std::move(ring), std::move(entries), base - 1, base + 20 * 5000LL);
        EXPECT_TRUE(buf.windowLive()) << "still held by the live window";
        EXPECT_FALSE(w.entries().empty());
    }
    EXPECT_FALSE(buf.windowLive());
    buf.stop();
}

// ---------------------------------------------------------------------------
// A host's own backing
// ---------------------------------------------------------------------------

TEST(CaptureWindow, LanesAreSortedStablyByTimestamp) {
    // Given out of order, with two entries sharing t = 20: the lane is ascending, and the tie keeps the order given.
    std::vector<IndexEntry> given = { entry(30, 1, 3), entry(20, 1, 7), entry(10, 1, 1), entry(20, 1, 2),
                                      entry(15, 2, 0) };
    CaptureWindow w(std::make_unique<SequenceSource>(), given, 0, 100);
    auto lane = w.entriesFor(1);
    ASSERT_EQ(lane.size(), 4u);
    EXPECT_EQ(lane[0].timestamp_us, 10);
    EXPECT_EQ(lane[1].timestamp_us, 20); EXPECT_EQ(lane[1].source_sequence, 7u);
    EXPECT_EQ(lane[2].timestamp_us, 20); EXPECT_EQ(lane[2].source_sequence, 2u);
    EXPECT_EQ(lane[3].timestamp_us, 30);
    EXPECT_EQ(w.entries().size(), 5u) << "entries() is the window's slice as given";
    EXPECT_EQ(w.entryCount(2), 1u);
}

TEST(CaptureWindow, NoSourceMeansNoPayloadAndNoValidation) {
    CaptureWindow w(nullptr, { entry(10, 1, 0) }, 0, 100);
    EXPECT_EQ(w.payloadOf(w.entries().front()).data, nullptr);
    EXPECT_FALSE(w.validate(1, SourceRing::ReadHandle{}));
}

// ---------------------------------------------------------------------------
// bracket()
// ---------------------------------------------------------------------------

TEST(CaptureWindowBracket, OrdinaryLane) {
    CaptureWindow w(std::make_unique<SequenceSource>(),
                    { entry(10, 1, 0), entry(20, 1, 1), entry(30, 1, 2) }, 0, 100);
    auto b = w.bracket(1, 25);
    ASSERT_TRUE(b);
    EXPECT_EQ(b->before->source_sequence, 1u);
    EXPECT_EQ(b->after->source_sequence, 2u);

    b = w.bracket(1, 20);   // on an entry: it is `before`, the next is `after`
    ASSERT_TRUE(b);
    EXPECT_EQ(b->before->source_sequence, 1u);
    EXPECT_EQ(b->after->source_sequence, 2u);

    b = w.bracket(1, 10);
    ASSERT_TRUE(b);
    EXPECT_EQ(b->before->source_sequence, 0u);
}

TEST(CaptureWindowBracket, NothingToBracket) {
    CaptureWindow w(std::make_unique<SequenceSource>(),
                    { entry(10, 1, 0), entry(20, 1, 1) }, 0, 100);
    EXPECT_FALSE(w.bracket(1, 9))  << "nothing at or before the target";
    EXPECT_FALSE(w.bracket(1, 20)) << "nothing strictly after the last entry";
    EXPECT_FALSE(w.bracket(1, 99));
    EXPECT_FALSE(w.bracket(2, 15)) << "a source with no lane";
    CaptureWindow single(std::make_unique<SequenceSource>(), { entry(10, 1, 0) }, 0, 100);
    EXPECT_FALSE(single.bracket(1, 10));
}

// ⚠ THE TIE-BREAK. `before` is the FIRST entry among those sharing the largest timestamp at or before the target, and
// `after` the first entry strictly later. `after - 1` would be the LAST of the group, which silently changes whatever
// a host computes from the pair. A pair (t = 20, sequences 1 and 2) and a triple (t = 40, sequences 4, 5 and 6).
TEST(CaptureWindowBracket, DuplicateTimestampsTakeTheFirstEntry) {
    CaptureWindow w(std::make_unique<SequenceSource>(),
                    { entry(10, 1, 0),
                      entry(20, 1, 1), entry(20, 1, 2),                     // the pair
                      entry(30, 1, 3),
                      entry(40, 1, 4), entry(40, 1, 5), entry(40, 1, 6),    // the triple
                      entry(50, 1, 7) },
                    0, 100);

    for (int64_t target : { int64_t(20), int64_t(21), int64_t(29) }) {
        auto b = w.bracket(1, target);
        ASSERT_TRUE(b) << target;
        EXPECT_EQ(b->before->source_sequence, 1u) << "the pair's FIRST entry, target " << target;
        EXPECT_EQ(b->after->source_sequence, 3u) << target;
    }
    for (int64_t target : { int64_t(40), int64_t(41), int64_t(49) }) {
        auto b = w.bracket(1, target);
        ASSERT_TRUE(b) << target;
        EXPECT_EQ(b->before->source_sequence, 4u) << "the triple's FIRST entry, target " << target;
        EXPECT_EQ(b->after->source_sequence, 7u) << target;
    }
    // Just before a group: `after` is the FIRST of the group.
    auto b = w.bracket(1, 39);
    ASSERT_TRUE(b);
    EXPECT_EQ(b->before->source_sequence, 3u);
    EXPECT_EQ(b->after->source_sequence, 4u);
    b = w.bracket(1, 19);
    ASSERT_TRUE(b);
    EXPECT_EQ(b->before->source_sequence, 0u);
    EXPECT_EQ(b->after->source_sequence, 1u);

    // The pointers are into the window's own lane: payloadOf on them reads the right entry.
    b = w.bracket(1, 45);
    ASSERT_TRUE(b);
    auto h = w.payloadOf(*b->before);
    ASSERT_NE(h.data, nullptr);
    EXPECT_EQ(*h.data, std::byte(4));
}

// The tie order is the order the window was GIVEN, kept by the stable sort: a group handed over in reverse sequence
// order brackets from the first one given.
TEST(CaptureWindowBracket, DuplicatesGivenOutOfOrderKeepTheGivenOrder) {
    CaptureWindow w(std::make_unique<SequenceSource>(),
                    { entry(30, 1, 9), entry(20, 1, 6), entry(10, 1, 0), entry(20, 1, 5) }, 0, 100);
    auto b = w.bracket(1, 25);
    ASSERT_TRUE(b);
    EXPECT_EQ(b->before->source_sequence, 6u);
    EXPECT_EQ(b->after->source_sequence, 9u);
}

// ---------------------------------------------------------------------------
// payloadOf's per-source fetch lock
// ---------------------------------------------------------------------------

// A source whose fetch counts how many callers are INSIDE it, per source id, and holds each caller there for a
// moment so overlaps cannot hide. Two threads on the same source must never be inside together; two threads on two
// sources must be allowed to overlap: the lock is per source, not global.
namespace {
class OverlapProbeSource final : public PayloadSource {
public:
    mutable std::atomic<int> inside[2]{ {0}, {0} };
    mutable std::atomic<int> maxInside[2]{ {0}, {0} };
    mutable std::atomic<int> maxBoth{ 0 };
    SourceRing::ReadHandle payloadOf(SourceId id, uint64_t) const noexcept override {
        const int k = int(id) - 1;
        const int now = ++inside[k];
        int m = maxInside[k].load();
        while (now > m && !maxInside[k].compare_exchange_weak(m, now)) {}
        const int both = inside[0].load() + inside[1].load();
        int mb = maxBoth.load();
        while (both > mb && !maxBoth.compare_exchange_weak(mb, both)) {}
        std::this_thread::sleep_for(std::chrono::microseconds(200));
        --inside[k];
        SourceRing::ReadHandle h;
        h.data  = &byte_;
        h.bytes = 1;
        return h;
    }
    bool validate(SourceId, const SourceRing::ReadHandle&) const noexcept override { return true; }
private:
    std::byte byte_{};
};
} // namespace

TEST(CaptureWindow, PayloadOfSerialisesFetchesPerSource) {
    auto src = std::make_unique<OverlapProbeSource>();
    OverlapProbeSource* probe = src.get();
    std::vector<IndexEntry> entries;
    for (uint64_t i = 0; i < 64; ++i) {
        entries.push_back(IndexEntry{ int64_t(i) * 1000, SourceId(1), i, 2 * i, 0 });
        entries.push_back(IndexEntry{ int64_t(i) * 1000, SourceId(2), i, 2 * i + 1, 0 });
    }
    CaptureWindow w(std::move(src), entries, 0, 64000);
    const auto e1 = w.entriesFor(SourceId(1));
    const auto e2 = w.entriesFor(SourceId(2));

    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t)
        ts.emplace_back([&] { for (const IndexEntry& e : e1) (void)w.payloadOf(e); });
    for (int t = 0; t < 2; ++t)
        ts.emplace_back([&] { for (const IndexEntry& e : e2) (void)w.payloadOf(e); });
    for (std::thread& t : ts) t.join();

    EXPECT_EQ(probe->maxInside[0].load(), 1) << "two threads were inside source 1's reader at once";
    EXPECT_EQ(probe->maxInside[1].load(), 1) << "two threads were inside source 2's reader at once";
    EXPECT_EQ(probe->maxBoth.load(), 2) << "the two sources never fetched concurrently: the lock is global";
}
