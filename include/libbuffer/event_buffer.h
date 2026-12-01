// SPDX-License-Identifier: MIT
// Copyright (C) 2026 PinPoint Golf

#pragma once

#include <libbuffer/types.h>
#include <libbuffer/capture_window.h>
#include <libbuffer/payload_source.h>
#include <libbuffer/source_config.h>
#include <libbuffer/source_ring.h>
#include <libbuffer/source_stats.h>
#include <libbuffer/timeline_index.h>
#include <libbuffer/wait_flag.h>
#include <libbuffer/event_buffer_config.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace libbuffer {

// MSVC warns (C4324) that a type was padded because of an alignment specifier: here the padding is the point (each
// atomic on its own cache line), so the warning is silenced for this header's types only, and a consumer building
// with /WX is unaffected.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif

// The ring-backed PayloadSource (defined in event_buffer.cpp). It pins the rings and owns the window_live_ resume
// guard, so it needs friend access to those private members.
class RingSource;

enum class LogSeverity { Info, Warn, Error };
using LogCallback = std::function<void(LogSeverity, const char *)>;

enum class BufferState {
    Idle,        // constructed, not started; no merger thread
    Capturing,   // merger running, producers active
    Paused,      // merger quiesced, rings frozen, safe for analysis
    Stopping,    // teardown in progress (transient)
};

class EventBuffer {
public:
    static constexpr size_t MAX_SOURCES = 16;

    explicit EventBuffer(EventBufferConfig cfg = {});
    ~EventBuffer();

    // Register a log callback before calling start(). If none is set, messages
    // go to stderr. The callback may be invoked from the merger thread.
    void setLogCallback(LogCallback cb);

    // Optional hook invoked once from the merger thread at loop entry, so a host
    // can register that thread with its own profiler WITHOUT coupling this
    // library to it (the library's tests never set it). Set before start(); the
    // argument is a stable label for the thread ("Buffer.Merger").
    void setThreadRegisterHook(std::function<void(const char *)> hook)
    {
        m_threadRegisterHook = std::move(hook);
    }

    EventBuffer(const EventBuffer&)            = delete;
    EventBuffer& operator=(const EventBuffer&) = delete;

    // --- Registration ---
    // Callable while Idle or Paused. NOT callable while Capturing or Stopping.
    // Fills the lowest free id. Returns kInvalidSourceId in the wrong state (with
    // asserts off); throws std::runtime_error past MAX_SOURCES. Warns through the
    // log callback when the registered rings hold more slots than the timeline index.
    SourceId registerSource(SourceConfig cfg);

    // Deregister a source and release the buffer's hold on its ring.
    // ONLY callable while Paused.
    // ⚠ A LIVE WINDOW KEEPS ITS DATA: the window's ring backing pinned every ring
    // registered when it was built, so the ring's memory is freed only when the last
    // window holding it is destroyed; with no window it is freed here, at once. A
    // source registered afterwards may reuse the id: the window still reads its own
    // pinned ring under it, never the new one.
    // After this call, 'id' is invalid. Any further calls with 'id' are no-ops.
    void deregisterSource(SourceId id);

    // Number of currently active (registered) sources.
    size_t activeSourceCount() const noexcept;

    // --- Producer API ---
    // acquireWriteSlot returns valid=false when state != Capturing.
    SourceRing::WriteSlot acquireWriteSlot(SourceId id) noexcept;
    SourceRing::WriteSlot getSlotByIndex(SourceId id, size_t slot_idx) noexcept;
    void                  publish(SourceId id, uint64_t sequence) noexcept;
    // publish() calls since construction or the last resume() (which zeroes it): the
    // merger's wake signal, read-only here for tests and diagnostics.
    uint64_t              publishCount() const noexcept;

    // DMA registration helpers
    std::vector<std::byte*> getSlotPointers(SourceId id) const;
    size_t                  getSlotCapacity(SourceId id)  const;
    size_t                  getSlotCount(SourceId id)     const;

    // --- Consumer API ---
    class Subscription {
    public:
        bool     waitNext(IndexEntry& out, std::chrono::microseconds timeout);
        bool     tryNext(IndexEntry& out);
        void     resetToLatest();
        uint64_t overrunsSinceLastRead() const noexcept { return overruns_; }

    private:
        friend class EventBuffer;
        Subscription(EventBuffer* buf, uint64_t start_seq, uint64_t gen);

        EventBuffer* buffer_;
        uint64_t     next_seq_;
        uint64_t     gen_;        // sub_gen_ snapshot; mismatch means timeline was reset
        uint64_t     overruns_ = 0;
    };

    Subscription subscribe();

    SourceRing::ReadHandle  acquireReadHandle(SourceId id, uint64_t source_seq) const noexcept;
    std::vector<IndexEntry> snapshot(int64_t t_start_us, int64_t t_end_us);

    // --- Lifecycle ---
    void        start();
    void        pause();
    void        resume();
    void        stop();
    BufferState state() const noexcept;
    bool        isCapturing() const noexcept;
    // True when the buffer is Paused solely because it has no registered
    // sources. Cleared when resume() succeeds. Use this to distinguish the
    // "waiting for first device" state from a deliberate pause.
    bool        isWaitingForSources() const noexcept { return no_source_paused_; }
    // True while a ring-backed window (or a source from makeRingSource()) is live.
    // resume() refuses while it is; a host can gate its own resume calls on it.
    bool        windowLive() const noexcept { return window_live_.load(std::memory_order_acquire); }

    // A CaptureWindow over [t_start_us, t_end_us] — only callable in Paused state
    // (asserts otherwise). Snapshots the index, then builds the ring backing.
    CaptureWindow captureWindow(int64_t t_start_us, int64_t t_end_us);
    CaptureWindow captureWindow(std::chrono::milliseconds trailing_duration);

    // Build the ring backing on its own, WITHOUT constructing a window. For a
    // capture that must wait for something else before the window can be built.
    //
    // ⚠ THE BACKING PINS WHAT IT READS. Built at the pause, it takes its own
    // reference to every ring then registered and from then on reads only those,
    // never the buffer's source table, so a source deregistered or re-registered
    // while the window is read cannot free, swap or race the memory being read.
    //
    // ⚠ THE RESUME GUARD GOES UP THE MOMENT THIS RETURNS, and that is the whole
    // reason it exists. window_live_ is set by the backing's CONSTRUCTOR, which in
    // the ordinary captureWindow() path is the same instant as window
    // construction. Splitting the freeze from the construction opens a gap where
    // the rings are frozen but the guard is not set — and with resume_clear_rings,
    // a resume landing in that gap does not merely restart capture, it CLEARS THE
    // RINGS ABOUT TO BE SNAPSHOT. So: call this at the pause, hold the returned
    // source across the wait, and hand it to the window when that is built. The
    // guard is lowered when the window (and so the source) is destroyed.
    std::unique_ptr<const PayloadSource> makeRingSource();

    // --- Observability ---
    const SourceStats&    statsFor(SourceId id) const;
    std::vector<SourceId> stalledSources() const;

    struct DiagnosticsSnapshot {
        struct SourceInfo {
            SourceId    id;
            std::string name;
            std::string identifier;
            uint64_t    events_written;
            uint64_t    events_overwritten;
            uint64_t    slot_count;
            uint64_t    bytes_written_total;
            int64_t     last_write_timestamp_us;
            int64_t     max_inter_arrival_us;
            uint64_t    bounds_violations;
            uint64_t    monotonicity_violations;
            bool        stalled;
            // Session-lifetime totals (folded history + current ring counters).
            // Unlike the *_total/written fields above, these survive ring resets
            // (pause→resume clears) and source deregistration, keyed by identifier.
            uint64_t    lifetime_bytes_written;
            uint64_t    lifetime_events_written;
            uint64_t    lifetime_events_overwritten;
        };
        // Session-lifetime totals for sources that have been folded down — i.e.
        // every source seen this session, including ones since deregistered.
        // Keyed by SourceConfig::identifier (stable per physical device).
        struct LifetimeInfo {
            std::string identifier;
            uint64_t    bytes_written;
            uint64_t    events_written;
            uint64_t    events_overwritten;
        };
        std::vector<SourceInfo>   sources;
        std::vector<LifetimeInfo> lifetime;
        uint64_t                timeline_entries;
        BufferState             state;
        int64_t                 snapshot_timestamp_us;
    };

    DiagnosticsSnapshot diagnostics() const;

    // --- Clock ---
    static int64_t nowMicros() noexcept;

private:
    friend class RingSource;

    struct SourceSlot {
        SourceId                id = kInvalidSourceId;
        SourceConfig            cfg;
        // SHARED, so a window can pin it: RingSource keeps its own reference to every
        // ring registered when it is built, and a deregistered ring's memory is freed
        // when the last window holding it is.
        std::shared_ptr<SourceRing> ring;
        uint64_t                next_seq = 0; // next ring sequence to drain
        std::atomic<bool>       stalled{false};
    };

    // Session-lifetime byte/event totals, keyed by SourceConfig::identifier.
    // Survives ring resets (resume clears the rings) and source deregistration,
    // so the resource monitor can show stats for a device's whole session rather
    // than only since the last resume. Mutated only on the control plane
    // (resume()/deregisterSource(), both serialized with the buffer Paused) and
    // read in diagnostics(); never touched on the lock-free producer hot path.
    struct LifetimeCounters {
        uint64_t bytes_written      = 0;
        uint64_t events_written     = 0;
        uint64_t events_overwritten = 0;
    };
    std::unordered_map<std::string, LifetimeCounters> lifetime_;

    // Fold a source's current ring counters into lifetime_ before the ring is
    // reset or destroyed. No-op for sources with an empty identifier.
    void foldLifetime(const SourceSlot &slot);

    EventBufferConfig config_;

    std::array<std::unique_ptr<SourceSlot>, MAX_SOURCES> sources_;
    size_t slot_hwm_       = 0;   // highest index ever assigned + 1; merger iterates 0..slot_hwm_
    size_t active_sources_ = 0;   // count of non-null slots
    // True while the buffer is Paused solely because there are no registered
    // sources. Set by start(), resume() (blocked), and deregisterSource() when
    // the last source is removed.
    // ⚠ registerSource() does NOT clear it or resume the buffer: a started
    // buffer stays Paused until the host calls resume().
    bool   no_source_paused_ = false;

    TimelineIndex index_;
    WaitFlag      index_wait_;
    alignas(64) WaitFlag source_published_; // signalled by every publish(); merger cold-path waits on this

    // Generation counter bumped by resume()/stop() to wake the merger out of its
    // paused block via an untimed wait() (no polling while paused). Deliberately
    // NOT index_wait_: that flag's value means "last appended index seq", and
    // overloading it would force a parked waiter onto a hot-path instance.
    WaitFlag      control_wait_;

    alignas(64) std::atomic<bool>        capturing_{false};
    std::atomic<BufferState>             state_{BufferState::Idle};
    std::atomic<bool>                    running_{false};
    std::atomic<bool>                    draining_{false};
    std::atomic<bool>                    drained_{false};
    std::atomic<uint64_t>                sub_gen_{0};

    std::thread merger_thread_;
    std::chrono::steady_clock::time_point last_watchdog_tick_;

    // True while a ring-backed window is live: RingSource's constructor sets it,
    // its destructor clears it. resume() refuses while it is set.
    std::atomic<bool> window_live_{false};

    LogCallback m_logCallback;
    std::function<void(const char *)> m_threadRegisterHook;

    void logMsg(LogSeverity sev, const char *msg) const;
    // Control plane only: returns once a Paused buffer's merger has finished its drain (see event_buffer.cpp).
    void awaitMergerParked() const noexcept;
    int findSlotIndex(SourceId id) const noexcept;
    void mergerLoop();
    void maybeRunWatchdog();
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

} // namespace libbuffer
