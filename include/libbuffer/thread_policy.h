// SPDX-License-Identifier: MIT
// Copyright (C) 2026 PinPoint Golf

#pragma once
#include <libbuffer/platform.h>

namespace libbuffer {

enum class ThreadRole {
    Capture,    // highest priority — real-time capture callbacks
    Merger,     // above normal — timeline merger loop
    Consumer,   // normal — analysis, recording, UI
};

class ThreadPolicy {
public:
    // Apply the appropriate priority for this role on the calling thread.
    // Best-effort: never throws, never blocks.
    // Returns true if priority was successfully elevated above default.
    // Returns false if running at default (e.g. missing CAP_SYS_NICE on Linux).
    static bool apply(ThreadRole role) noexcept;

    // Pin the calling thread to a specific CPU core.
    // No-op on Apple and Android (returns false).
    // Returns true if pinning succeeded.
    static bool pinToCore(int core_id) noexcept;

    // Human-readable description of the result of the last apply() call,
    // suitable for a log line. Thread-safe (returns a string literal —
    // no allocation).
    static const char* lastApplyDescription() noexcept;
};

} // namespace libbuffer
