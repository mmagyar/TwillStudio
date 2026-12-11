# ADR 0004: Bound Vita audio buffering and sample memory

Status: Accepted for the emulator-tested port. Timing limits depend on the emulator host.

## Context

The existing Linux handheld adapter falls back to a 256 MiB sample budget if `/proc/meminfo` is unavailable.
In the [pinned image](0001-use-vitasdk-and-sdl2.md), `arm-vita-eabi-objdump -d --disassemble=_init_vita_heap "$VITASDK/arm-vita-eabi/lib/libc.a"` shows a default of 134,217,728 bytes (128 MiB).
A small FLAC can expand into a much larger set of buffers during decoding and resampling.
Vita3K also reported late audio blocks with the 512-frame buffer used by the Linux handheld default.

## Decision

Limit the Vita adapter to 16 MiB per file read and budget 24 MiB for loaded sample PCM.
Limit each sample decode to a conservative 32 MiB for the encoded file and working allocations.
Check the decoded size from the file's metadata before allocating large buffers.
The difference between these budgets and the runtime heap leaves headroom for the app, renderer, loader, and allocations outside the estimates.

Keep the 48 kHz engine and SDL's output conversion.
Start with the 2048-frame Safe buffer, offer 1024 frames as Low, and leave the engine helper threads off.
Cap Vita at 24 simultaneous voices, including at most eight synth voices, and pace the UI at about 30 frames per second to leave more CPU time for audio.

## Evidence and consequences

The Safe setting trades latency for scheduling headroom. The voice caps can cause voice stealing in dense projects.
Host load and emulator translation also affect deadlines, so the results do not set a physical-device performance limit.
Record measured workloads and their late-block counts in the [port checklist](../PS-VITA-PORT.md).
