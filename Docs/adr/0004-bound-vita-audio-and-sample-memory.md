# ADR 0004: Bound Vita audio buffering and sample memory

Status: Superseded by [ADR 0005](0005-use-vita-heap-and-standard-voice-pool.md). This records the initial emulator-tuning decision.

## Context

The existing Linux handheld adapter falls back to a 256 MiB sample budget if `/proc/meminfo` is unavailable.
In the [pinned image](0001-use-vitasdk-and-sdl2.md), `arm-vita-eabi-objdump -d --disassemble=_init_vita_heap "$VITASDK/arm-vita-eabi/lib/libc.a"` shows a default of 134,217,728 bytes (128 MiB).
A small FLAC can expand into a much larger set of buffers during decoding and resampling.
Vita3K also reported late audio blocks with the 512-frame buffer used by the Linux handheld default.

## Decision

Limit the Vita adapter to 16 MiB per file read and budget 24 MiB for loaded sample PCM.
Limit each sample decode to a conservative 32 MiB for the encoded file and working allocations.
Charge the encoded buffer's actual capacity and decoder allocations against the working budget. Check the decoded size before allocating the large PCM and resampling buffers.
Reserve the budget for a background preset until its result is taken. Decline uncached foreground previews while that job owns the budget.
Reject the entire preset on a decode-capacity or file-size failure. Report the file limit separately from an unreadable file.
Retry snapshot sample resolution when the previous project's samples are reclaimed. The user can also retry a rejected import after freeing memory or replacing an oversized file.
The remaining heap leaves headroom for the app, renderer, loader, and allocations outside the estimates.

Keep the 48 kHz engine and SDL's output conversion.
Start with the 2048-frame Safe buffer, offer 1024 frames as Low, and leave the engine helper threads off.
Use live voice limits of 24 voices total and eight synth voices, including voices still fading. At the limit an older voice may be cut immediately to make room.
Pace the UI at about 30 frames per second to leave more CPU time for audio.

## Evidence and consequences

The Safe setting trades latency for scheduling headroom. The voice caps can cause voice stealing in dense projects.
Host load and emulator translation also affect deadlines, so the results do not set a physical-device performance limit.
Record measured workloads and their late-block counts in the [port checklist](../PS-VITA-PORT.md).
