// SPDX-License-Identifier: MIT
// Copyright (C) 2026 PinPoint Golf

#include <libbuffer/capture_window.h>

#include <algorithm>

namespace libbuffer {

// The resume guard of a ring-backed window is owned by its backing (EventBuffer's ring source), raised by its
// constructor and lowered by its destructor, so a moved window keeps the guard held until the source is finally
// destroyed, with no special case here. A host's own backing has no such guard.
CaptureWindow::CaptureWindow(std::unique_ptr<const PayloadSource> source,
                             std::vector<IndexEntry> entries,
                             int64_t start_us,
                             int64_t end_us)
    : source_(std::move(source))
    , entries_(std::move(entries))
    , start_us_(start_us)
    , end_us_(end_us)
{
    // Build the per-source lookup once. Linear in the number of lanes, which is the device count, so this is
    // cheaper than hashing and keeps each lane contiguous.
    for (const IndexEntry& e : entries_) {
        Lane* lane = nullptr;
        for (Lane& l : lanes_) {
            if (l.id == e.source_id) { lane = &l; break; }
        }
        if (!lane) {
            lanes_.push_back(Lane{ e.source_id, {} });
            lane = &lanes_.back();
        }
        lane->entries.push_back(e);
    }

    // ⚠ ASCENDING BY TIMESTAMP IS MADE TRUE HERE, NOT ASSUMED. The ring path hands us sorted entries
    // (TimelineIndex::snapshot sorts), so this is normally a no-op — but the constructor is public, and a binary
    // search over an unsorted lane fails silently and plausibly. stable_sort because the tie order is load-bearing:
    // bracket() resolves equal timestamps by first-encountered, which is only meaningful if the encounter order is
    // the window's own.
    for (Lane& l : lanes_) {
        std::stable_sort(l.entries.begin(), l.entries.end(),
                         [](const IndexEntry& a, const IndexEntry& b) {
                             return a.timestamp_us < b.timestamp_us;
                         });
    }
}

const std::vector<IndexEntry>* CaptureWindow::laneFor(SourceId id) const noexcept {
    for (const Lane& l : lanes_) {
        if (l.id == id) return &l.entries;
    }
    return nullptr;
}

CaptureWindow::~CaptureWindow() = default;

CaptureWindow::CaptureWindow(CaptureWindow&& o) noexcept = default;

CaptureWindow& CaptureWindow::operator=(CaptureWindow&& o) noexcept = default;

std::vector<IndexEntry> CaptureWindow::entriesFor(SourceId id) const {
    const std::vector<IndexEntry>* lane = laneFor(id);
    return lane ? *lane : std::vector<IndexEntry>{};
}

size_t CaptureWindow::entryCount(SourceId id) const noexcept {
    const std::vector<IndexEntry>* lane = laneFor(id);
    return lane ? lane->size() : 0;
}

SourceRing::ReadHandle CaptureWindow::payloadOf(const IndexEntry& e) const noexcept {
    if (!source_) return {};
    // Serialise the fetch per source (see the header). A source with no lane contributed nothing to this window
    // and is passed through as is.
    for (const Lane& l : lanes_) {
        if (l.id == e.source_id) {
            std::lock_guard<std::mutex> lk(*l.fetch);
            return source_->payloadOf(e.source_id, e.source_sequence);
        }
    }
    return source_->payloadOf(e.source_id, e.source_sequence);
}

bool CaptureWindow::validate(SourceId id, const SourceRing::ReadHandle& h) const noexcept {
    return source_ && source_->validate(id, h);
}

std::optional<CaptureWindow::Bracket> CaptureWindow::bracket(SourceId id, int64_t target_us) const noexcept {
    // Binary search over this source's lane, which the constructor made ascending.
    const std::vector<IndexEntry>* lane = laneFor(id);
    if (!lane || lane->empty()) return std::nullopt;

    // First entry strictly after the target. In a lane whose equal timestamps keep the window's own order this is
    // also the FIRST of that timestamp's group.
    const auto after = std::upper_bound(
        lane->begin(), lane->end(), target_us,
        [](int64_t t, const IndexEntry& e) { return t < e.timestamp_us; });

    // No entry after the target, or none at or before it: nothing to bracket.
    if (after == lane->end() || after == lane->begin()) return std::nullopt;

    // ⚠ NOT simply `after - 1`, which is the LAST of the group sharing the largest timestamp <= target: the first.
    const int64_t prev_ts = (after - 1)->timestamp_us;
    const auto    at      = std::lower_bound(
        lane->begin(), after, prev_ts,
        [](const IndexEntry& e, int64_t t) { return e.timestamp_us < t; });

    return Bracket{ &*at, &*after };
}

} // namespace libbuffer
