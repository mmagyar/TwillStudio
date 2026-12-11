# ADR 0001: Use VitaSDK and the SDL2 platform

Status: Accepted for the initial port

## Context

Twill separates its engine, project model, and UI from the SDL2 host adapter.
The KNULLI AArch64 Linux toolchain cannot produce a Vita executable.
VitaSDK supplies an ARMv7 compiler, a Vita build of SDL2, and tools for packaging a homebrew app.

## Decision

Use the `vitasdk/vitasdk:2026.08` image at digest `sha256:670d6569aac2e316195372568adde3a9ce2d84aae600167321dbfab4fa7993de` as the reproducible build environment.
The image reports GCC 15.2.0 and supplies SDL2 2.32.8 through `sdl2_vitagl`.
The plain `sdl2` package conflicts with this bundled package. Keep the image's package installed.
Use the SDK's static SDL2 target and VPK packaging macros.
Keep the existing audio engine at 48 kHz and use the standard C++ thread interface with the SDK's pthread implementation.
Keep native Vita code at the platform boundary when SDL2 does not cover a capability.

## Evidence and consequences

The pinned image built the [VitaSDK Hello World sample](https://github.com/vitasdk/samples/tree/fe8fbef570f3280586c0c20157146e3faefb2181/hello_world) and produced a VPK containing `eboot.bin` and `sce_sys/param.sfo`.
A C++17 probe using threads, a mutex, and a condition variable failed to link without `-pthread`, then linked as a static ARM ELF with that flag.
The probe's compile-time lock-free assertions for `std::atomic<uint64_t>` and `std::atomic<double>` passed.
The Vita3K probe also joined the worker and passed both atomic checks. Physical-device operation remains unverified.

A separate native renderer and audio adapter would duplicate working SDL code before a Vita measurement justifies it.
Revisit that choice if SDL fails a display or audio check.
Track those checks in the [port checklist](../PS-VITA-PORT.md).
