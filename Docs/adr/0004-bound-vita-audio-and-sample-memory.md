# ADR 0004: Bound Vita audio buffering and sample memory

Status: Accepted for the emulator-tested port. Timing limits depend on the emulator host.

## Context

The existing Linux handheld adapter falls back to a 256 MiB sample budget if `/proc/meminfo` is unavailable.
The [pinned VitaSDK C runtime defaults to a 128 MiB heap](https://github.com/vitasdk/newlib/blob/vita/newlib/libc/sys/vita/sbrk.c).
A small FLAC can expand into a much larger set of buffers during decoding and resampling.
Vita3K also reported late audio blocks with the 512-frame buffer used by the Linux handheld default.

## Decision

Limit the Vita adapter to 16 MiB per file read and budget 24 MiB for loaded sample PCM.
Limit each sample decode to a conservative 32 MiB for the encoded file and working allocations.
Check the decoded size from the file's metadata before allocating large buffers.
The difference between these budgets and the runtime heap leaves headroom for the app, renderer, loader, and allocations outside the estimates.

Keep the 48 kHz engine and SDL's output conversion.
Start with the 2048-frame Safe buffer, offer 1024 frames as Low, and leave the engine helper threads off.
Keep microphone capture, MIDI, and touch disabled in the initial port.

## Evidence and consequences

The oversized stereo FLAC fixture was rejected in Vita3K while the selected small sample remained usable.
The host decoder regression separately covers retained PCM and working-memory limits.
A recorded emulator stream preserved the reference tone's 440 Hz left and 660 Hz right channels, and Vita3K exported a 48 kHz stereo WAV.
The Safe setting trades latency for scheduling headroom. It cannot guarantee that a given emulator host has enough CPU time for every project.
Record measured workloads and their late-block counts in the [port checklist](../PS-VITA-PORT.md).
