// SPDX-License-Identifier: MIT
// Copyright (C) 2026 PinPoint Golf

#pragma once

#include <libbuffer/payload_source.h>
#include <libbuffer/source_ring.h>
#include <libbuffer/types.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace libbuffer {

// A frozen, bounded view of a time range, served by a pluggable PayloadSource. Backed either by a paused
// EventBuffer's rings (EventBuffer::captureWindow(); see makeRingSource() for what that backing pins) or by
// whatever backing a host supplies. The window owns its source for its whole lifetime.
//
// ⚠ This file must never reference EventBuffer: a window can exist without a buffer (a host's own backing), and
// targets that build one from a file link no buffer at all.
class CaptureWindow {
public:
    // Construct from a payload source and the frozen index slice. The entries need not be sorted: each source's
    // lane is put in ascending timestamp order here (stably, so equal timestamps keep the order given).
    CaptureWindow(std::unique_ptr<const PayloadSource> source,
                  std::vector<IndexEntry> entries,
                  int64_t start_us,
                  int64_t end_us);

    CaptureWindow(const CaptureWindow&)            = delete;
    CaptureWindow& operator=(const CaptureWindow&) = delete;

    CaptureWindow(CaptureWindow&&) noexcept;
    CaptureWindow& operator=(CaptureWindow&&) noexcept;

    virtual ~CaptureWindow();

    int64_t startTimestampUs() const noexcept { return start_us_; }
    int64_t endTimestampUs()   const noexcept { return end_us_; }
    std::chrono::microseconds duration() const noexcept {
        return std::chrono::microseconds(end_us_ - start_us_);
    }

    std::span<const IndexEntry> entries() const noexcept {
        return {entries_.data(), entries_.size()};
    }

    // One source's entries, ascending by timestamp.
    std::vector<IndexEntry> entriesFor(SourceId id) const;
    size_t                  entryCount(SourceId id) const noexcept;

    // Zero-copy payload access. Returns a handle with data == nullptr if the entry is absent.
    //
    // ⚠ ONE FETCH AT A TIME PER SOURCE. A streaming backing may keep one sequential reader per source (one buffer, a
    // decoder that rewinds on a back-seek), so two threads fetching the same source at once would corrupt its state.
    // The fetch is serialised here, per source, so different sources still fetch concurrently. What the lock cannot
    // do is keep the bytes alive: they stay valid only until the next payloadOf on that source by ANYONE, so a
    // caller that fans out must copy first.
    SourceRing::ReadHandle payloadOf(const IndexEntry& e) const noexcept;

    // The backing's check that a handle was not overwritten mid-read. False when the window has no source.
    bool validate(SourceId id, const SourceRing::ReadHandle& h) const noexcept;

    // The entries either side of target_us in one source's lane.
    //   after:  the FIRST entry strictly later than target_us.
    //   before: the FIRST entry among those sharing the largest timestamp at or before target_us.
    // nullopt when the source has no lane here, or nothing lies on one side of the target.
    //
    // ⚠ `before` IS NOT simply `after - 1`. Among entries sharing a timestamp, `after - 1` is the LAST; this returns
    // the first, in the order the window was given. Equal timestamps within one source should not occur on the live
    // path (the merger enforces per-source monotonicity), but they are expressible in a host's own backing, where
    // picking the other entry silently changes whatever is computed from the pair.
    struct Bracket {
        const IndexEntry* before;
        const IndexEntry* after;
    };
    std::optional<Bracket> bracket(SourceId id, int64_t target_us) const noexcept;

private:
    // Per-source lookup, built once at construction, so entriesFor(), entryCount() and bracket() touch one
    // contiguous, sorted run rather than scanning the whole window on every call. Held by value rather than as
    // indices into entries_ so entriesFor() is one copy.
    struct Lane {
        SourceId                id;
        std::vector<IndexEntry> entries;
        // payloadOf's per-source fetch lock, heap-held so the lane (and the window) stay movable.
        std::unique_ptr<std::mutex> fetch = std::make_unique<std::mutex>();
    };

    // The lane for a source, or nullptr if it contributed nothing to this window.
    const std::vector<IndexEntry>* laneFor(SourceId id) const noexcept;

    std::unique_ptr<const PayloadSource> source_;
    std::vector<IndexEntry>              entries_;
    std::vector<Lane>                    lanes_;
    int64_t                              start_us_;
    int64_t                              end_us_;
};

} // namespace libbuffer
