# ADR 0005: Use the Vita heap and the standard voice pool

Status: Accepted. Supersedes [ADR 0004](0004-bound-vita-audio-and-sample-memory.md).
[ADR 0006](0006-cap-vita-playback-drawing.md) supersedes the frame-rate decision.

## Context

The initial seven-track Vita3K runs had late audio blocks. We changed polyphony, frame pacing, and buffering together, and host load varied between runs. Those measurements did not establish a useful Vita-specific ceiling for any one setting.
The pinned SDK has a finite heap. Encoded samples can expand substantially during decoding, but that does not justify the original fixed 16 MiB file limit, 24 MiB loaded sample budget, and 32 MiB decode cap.

## Decision

Use the existing SDL2 64-voice pool on Vita. Remove the synth sublimit, the special hard-cut voice allocator, and the 30 fps cap. Use SDL2's shared handheld audio buffer policy.

Check file allocations and sample decoder working memory against the free heap reported by the pinned SDK at the time of the operation. Account for an input buffer already on the heap only once. Use the Vita's 64-bit file size before reserving a buffer. Release an oversized buffer before reading a smaller file and release serialized project data before starting sample resolution.
Enable C++ exception handling on Vita so file reads, sample decoding, and preset parsing can turn allocation failures into typed capacity errors. Keep retry after reclaim and whole-preset rejection so a memory shortage leaves the current preset intact.

## Consequences

Projects can use more simultaneous voices and larger samples. The emulator results from the initial port do not qualify playback at the higher load. Revisit settings after measuring the same representative project with one variable changed at a time.
The heap check estimates available memory. Allocator fragmentation and unrelated allocations can still affect what fits.
