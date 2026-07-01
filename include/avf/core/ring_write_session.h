// Ring-write cursor — the pure resume bookkeeping behind the audio loop's block
// writer. Writing a decoded block into the sink's byte ring can be interrupted
// mid-block (pause / seek / stop) when the ring is momentarily full; the next
// attempt must resume from the UNWRITTEN tail, never re-send the already-written
// prefix. Re-sending duplicated bytes in the ring — an audible repeated fragment
// AND a half-frame byte shift that desynced L/R for the rest of the stream, the
// intermittent "呲" pop right after resume.
//
// The cursor holds just that resume offset plus the shrink guard, so the loop
// stays a thin adapter (locks, sink writes, sleeps) around host-testable state.
// Bytes, not frames — it counts raw ring bytes.
#pragma once

#include <cstddef>

namespace avf {

class RingWriteCursor {
public:
    // Prepare to (re)write a block of `total` bytes. Applies the shrink guard: if
    // the persisted offset is past `total` (the block changed unexpectedly under
    // us) the cursor resets to 0. Returns the byte offset to resume writing from.
    std::size_t begin(std::size_t total) noexcept {
        if (written_ > total) written_ = 0;
        return written_;
    }

    // Record `n` bytes flushed to the ring.
    void advance(std::size_t n) noexcept { written_ += n; }

    // Bytes already written for the current block (the resume offset).
    [[nodiscard]] std::size_t written() const noexcept { return written_; }

    // True once the whole `total`-byte block has been flushed.
    [[nodiscard]] bool done(std::size_t total) const noexcept {
        return written_ >= total;
    }

    // Start the next block from the beginning — used both after a block fully
    // flushes and after a flush/seek discards the ring.
    void reset() noexcept { written_ = 0; }

private:
    std::size_t written_ = 0;
};

}  // namespace avf
