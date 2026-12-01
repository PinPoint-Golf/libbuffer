// SPDX-License-Identifier: MIT
// Copyright (C) 2026 PinPoint Golf

#pragma once

#include <libbuffer/source_ring.h>
#include <libbuffer/types.h>

#include <cstdint>

namespace libbuffer {

// The pluggable backing of a CaptureWindow: payload bytes by (source, sequence), and a check that a read was not
// torn. EventBuffer::makeRingSource() gives the ring-backed one; a host may supply its own (bytes held in RAM, or
// streamed from a file) and build a CaptureWindow over it.
//
// The window owns its source for its whole lifetime. Access is read-only. The bytes payloadOf() returns for a source
// must stay valid until the next payloadOf() on that SAME source id; a backing that streams can therefore keep one
// reusable buffer per source.
class PayloadSource {
public:
    virtual ~PayloadSource() = default;

    // Payload bytes and length for (source, sequence). data == nullptr if absent.
    virtual SourceRing::ReadHandle payloadOf(SourceId id, uint64_t sequence) const noexcept = 0;

    // Confirm a handle payloadOf() returned was not overwritten mid-read. The ring backing checks the slot's seqlock
    // generation; a backing whose bytes are stable may always answer true.
    virtual bool validate(SourceId id, const SourceRing::ReadHandle& h) const noexcept = 0;
};

} // namespace libbuffer
