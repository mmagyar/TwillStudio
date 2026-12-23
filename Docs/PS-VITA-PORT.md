# Twill Studio PS Vita port plan

Build an installable `TwillStudio.vpk` for a homebrew-enabled PlayStation Vita.
Reuse Twill Studio's C++17 core and SDL2 platform so projects, instruments, and editing behavior stay compatible with other builds.

The initial capped build was qualified on a four-track version of Demo at 120 beats per minute. Keep Drums, Bass, and Chords. Add a six-voice multisampler with two overlapping zones, a 25% chorus send, and a 35% reverb send. Run with both the Arrangement and Mixer visible in turn and change a level during playback.

## Progress and evidence

The initial release VPK from `194f9ba` passed clean install and update smoke tests in Vita3K. Its four-track workload ran without new late blocks after startup.
[ADR 0005](adr/0005-use-vita-heap-and-standard-voice-pool.md) removes the Vita-only voice, frame-rate, audio-buffer, and memory quotas. The initial benchmark does not qualify playback with the new capacity.
See [ADR 0001](adr/0001-use-vitasdk-and-sdl2.md) for the toolchain choice and thread probe and [ADR 0003](adr/0003-use-native-vita-renderer.md) for the startup fix.
[ADR 0002](adr/0002-recover-vita-save-replacements.md) records the save recovery protocol.
Vita3K remains the acceptance environment for the initial port. Later [physical Vita measurements](#physical-vita-default-song-playback) cover the default song and Dev control connection. Power-loss durability remains unverified.

Check off an item only when its result has been observed.
Record the step ID, commit, command or device procedure, result, and log or artifact reference in the verification log below.
For emulator checks, include the Vita3K version, renderer, SDK and SDL2 versions, and VPK build ID.
Record blocked checks with the missing prerequisite.
A clean compile proves the target links.
A successful install proves the package installs.
Playback, storage recovery, controls, and process pause/resume each need their own emulator check.

## Verified starting point

- [`CMakeLists.txt`](../CMakeLists.txt) separates the portable `twill_core` from the SDL2 executable. It requires C++17 and `Threads::Threads`. The non-Apple, non-web branch selects Linux MIDI and output-compressor sources. The existing no-MIDI and no-compressor sources provide an alternative for Vita.
- [`CMakePresets.json`](../CMakePresets.json) and the [KNULLI toolchain](../cmake/toolchains/knulli-aarch64.cmake) show the existing KNULLI Linux cross-build. The [VitaSDK toolchain](https://raw.githubusercontent.com/vitasdk/vita-toolchain/master/cmake_toolchain/vita.toolchain.cmake) targets ARMv7 and sets CMake's system name to `Generic`.
- The [VitaSDK SDL2 package recipe](https://github.com/vitasdk/packages/blob/master/sdl2/VITABUILD) uses SDL2 2.32.8 at the time of this plan. That release's [Vita renderer](https://github.com/libsdl-org/SDL/blob/release-2.32.8/src/render/vitagxm/SDL_render_vita_gxm.c#L105-L118) advertises Twill's `ARGB8888` pixel format. Its [audio backend](https://github.com/libsdl-org/SDL/blob/release-2.32.8/src/audio/vita/SDL_vitaaudio.c#L67-L101) selects signed 16-bit output. These are source checks. They do not prove Twill runs on the Vita.
- [`Sdl2Platform.cpp`](../src/platform/sdl2/Sdl2Platform.cpp) uses `/proc/meminfo` and falls back to a 256 MiB handheld sample budget. Its file writes rename a temporary file over the destination. [VitaSDK's C runtime removes the destination first](https://github.com/vitasdk/newlib/blob/vita/newlib/libc/sys/vita/syscalls.c#L419-L429), so a direct reuse can lose the old file if the overwrite stops between those operations.

## 1. Prove the toolchain

- [x] **SDK-01** Pin the VitaSDK release and its SDL2 package version. Record the install method and verify `arm-vita-eabi-g++` and `vita-pack-vpk` resolve inside that SDK.
- [x] **SDK-02** Build the [VitaSDK Hello World sample](https://github.com/vitasdk/samples/tree/master/hello_world) and inspect its `.vpk` for `eboot.bin` and `sce_sys/param.sfo`.
- [x] **SDK-03** Install a VitaSDK test VPK in Vita3K and verify the guest executable runs. Use the thread probe from SDK-04 as the executable smoke test.
- [x] **SDK-04** Compile and link a C++17 probe with the pinned SDK. Exercise thread creation and join, mutex and condition-variable use, and both `std::atomic<uint64_t>` and `std::atomic<double>`. Record which libraries resolve the symbols and whether the atomics are lock-free. If a render-path atomic can lock, resolve that before qualifying playback.
- [x] **SDK-05** Build and run the existing host suite as a baseline. Use the applicable build in [`BUILDING.md`](../BUILDING.md) and run `ctest --test-dir <host-build-dir> --output-on-failure`. Keep the audio golden files unchanged.

## 2. Cross-compile Twill and package a test build

- [x] **BLD-01** Add `vita` configure and build presets using `$VITASDK/share/vita.toolchain.cmake` and a dedicated `build/vita` directory. From a clean directory, verify the cache selects the Vita compiler and no host SDL headers or libraries.
- [x] **BLD-02** Build `twill_core`, its generated factory data, and its vendored libraries for Vita. Resolve any thread or atomic link failures with the pinned target toolchain. Verify the app link succeeds with no unresolved symbols.
- [x] **BLD-03** Link the SDK's static SDL2 target and select `SystemMidiNone.cpp` and `OutputCompressorNone.cpp` for Vita. Verify the target link excludes Linux MIDI, the Linux compressor, and dynamic ALSA dependencies. Keep desktop utilities and the host test executable out of the default Vita build.
- [x] **BLD-04** Use `vita_create_self` and `vita_create_vpk` to build `build/vita/TwillStudio.vpk`. Choose a stable nine-character title ID. Verify the package contains the Vita executable, `param.sfo`, and the intended title metadata.
- [x] **EMU-01** Install and launch the test VPK in Vita3K. Verify Twill renders the demo arrangement at 960 × 544 and Start advances the playhead. Record emulator version, renderer, and artifact checksum separately from hardware checks.
- [x] **BLD-05** Install and launch the Twill test package in Vita3K. Record where startup reaches and confirm there is a readable startup log in the guest data folder. Retain the matching executable for crash diagnosis.

## 3. Display and controls

- [x] **UI-01** Present the existing canvas at the Vita's 960 × 544 resolution. Verify the splash and demo screen appear upright with correct colors. Check that dirty-region uploads update the affected pixels during editing.
- [x] **UI-02** Check Arrangement, Piano Roll, Instrument, and Mixer at the chosen UI scale. Verify each view's controls, values, and hints fit and can be read in the emulator.
- [x] **UI-03** Map the D-pad, face buttons, L/R, Start, and Select. Use Cross for confirm and Circle for cancel. Verify navigation, confirmation, cancellation, playback, and editing using Vita3K's mapped Vita controls.
- [x] **UI-04** Verify Select + Left/Right reaches all four views without L2/R2 and Select + Square opens screen settings. Confirm other Select shortcuts work.
- [x] **UI-05** Verify an in-app quit action reaches clean shutdown. Pressing Start to play must leave the app open.

## 4. Storage and recovery

- [x] **FS-01** Put writable data under `ux0:/data/TwillStudio/`. Verify first launch creates the directory, populates `samples/Factory/` from the embedded kit, and plays the demo with available factory sounds.
- [x] **FS-02** Recognize Vita mount-qualified paths as absolute in the platform and sample browser. Check parent navigation at a mount root and ensure it never constructs a path with a duplicate prefix.
- [x] **FS-03** Keep references to samples under the data directory relative. Move a test project and its sample folder between Vita and desktop. Verify the project opens and plays the same sample on both.
- [x] **FS-04** Implement a recoverable save replacement that preserves the last complete file until the new copy is ready. Test an overwrite and force failures before and during replacement. On relaunch, verify Twill finds a complete old or new copy at each recovery point.
- [x] **FS-05** Verify an edit autosaves, a named project can be overwritten and reopened, and a changed setting survives a full quit and relaunch.
- [x] **FS-06** Import, preview, and play a user sample from storage. Load a multisample preset with relative sample paths and verify the referenced samples play. Confirm a missing sample produces an error without corrupting the project.
- [x] **FS-07** Bound sample storage, encoded reads, and decode allocations independently. Verify an oversized import fails with a readable message and the open project remains usable.
- [x] **FS-08** Export a demo mix to WAV. Copy it to the host and verify it opens, has the expected duration and channel count for the selected export, and contains the audible demo.

## 5. Audio and lifecycle

- [x] **AUD-01** Keep the engine at 48 kHz. Verify the SDL callback still receives interleaved stereo float while SDL converts to the device format. Play a known tone and check pitch and channel order in Vita3K.
- [x] **AUD-02** Verify repeated Start/Stop and any exposed buffer settings. Record the granted sample rate and block size for each setting. If the device supports only one stable setting, expose that constraint in the UI.
- [x] **AUD-03** Use zero engine helper threads. Qualify warm playback with a repeatable project containing synths, layered samples, and effects while scrolling and editing. Record cold-start late blocks and heavier projects separately.
- [x] **AUD-04** Verify a preset load during playback completes without freezing the app. Stop, save, and reopen to confirm the edits persist. Check file reading on both the main thread and preset loader. The current reader sizes its allocation from the file length and available heap.
- [x] **AUD-05** Pause and resume Vita3K during playback and while stopped. Verify controls recover, audio follows the chosen resume behavior, and the last complete project remains readable after relaunch.
- [x] **AUD-06** Check the first build with MIDI, microphone capture, and touch unavailable. Base playback, editing, import, and export must remain usable. Track any of these capabilities added later with separate on-device checks.

## 6. Verify the release artifact

- [x] **REL-01** Run the full host suite after port changes, including the existing audio golden tests. Record results separately from the Vita build.
- [x] **REL-02** Build the VPK again from a clean checkout using only the pinned prerequisites. Check the app icon, LiveArea assets, metadata, notices, and cheat sheet in the distribution.
- [x] **REL-03** Install the exact release candidate in Vita3K. Check both a clean install and an update over a prior build with saves and samples. Verify data survives the update and the candidate passes playback, editing, saving, export, and Vita3K process pause/resume.
- [x] **REL-04** Verify the build and emulator commands in [`BUILDING.md`](../BUILDING.md) from a clean checkout.
- [x] **REL-05** Validate the build-only CI job and its required artifact path locally. Run its build and package checks. Hosted upload needs a remote workflow run, which is outside the local-only scope.

The Vita preset builds `build/vita/TwillStudio.vpk`.
Follow [the Vita build instructions](../BUILDING.md#building-twill-studio) to run it in the pinned environment.

## Default-song render timings

The `79763e4` engine rendered the eight-bar default song **2.95× faster** in both paired Vita3K passes. No physical Vita result is available for this build.

### Optimized engine and playback

The paired fixture compiled the original engine from `cdeb598` and the optimized engine into the same diagnostic VPK. It alternated which engine ran first on each 1,024-frame block and reversed that order on the second pass. Each pass started from a fresh engine and rendered all 13 factory sample files used by the song at 48 kHz. All 1,800 stereo blocks matched byte for byte. All 24 oscillator comparisons also matched with mixed full and partial calls. The table shows elapsed render times, including worker scheduling. These measurements do not measure energy use or total CPU across cores.

| Vita3K measurement           | Original pass 1 | Optimized pass 1 | Original pass 2 | Optimized pass 2 |
| ---------------------------- | --------------- | ---------------- | --------------- | ---------------- |
| Whole song, 19.2 s of audio  | 13.776 s        | 4.664 s          | 13.627 s        | 4.624 s          |
| Median block                 | 16.17 ms        | 5.03 ms          | 16.12 ms        | 5.02 ms          |
| 99th percentile              | 28.34 ms        | 11.30 ms         | 27.34 ms        | 10.74 ms         |
| Maximum                      | 45.09 ms        | 38.08 ms         | 33.31 ms        | 23.97 ms         |
| Over 21.33 ms per 900 blocks | 169             | 1                | 113             | 1                |

Safe queues three 1,024-frame blocks, up to 64 ms of extra latency. Two helpers can split independent voices across cores between note starts. Scheduling stops a batch at loop and callback boundaries. Automation and modulators are evaluated for every grid of a batch before it is shared out. A batch also stops where a retriggered LFO restarts its cycle or a track enters or leaves an automated clip. Wavetable and Pluck voices keep their timbre, morph and harmonics, and every voice its filter cutoff and resonance, until the automation or modulation has moved by the small steps listed in the design's modulator section, or for 32 grids at most, so the grouped paths keep running. Low uses the direct 512-frame callback and shares voices with the same two helpers. Changing from queued Safe to Low during playback takes effect on Stop. The emulator handled simultaneous Start and Right on the setting and subsequently reopened Low and Safe. Injected host failures allocating a batch or creating the first or second helper left zero, zero and one helper respectively. All three rendered the same first-block peak.

The release VPK SHA-256 is `23c9d815fa7e671145766726a6a9d0fcaa5ed93c35655e997d3eb7eb11ff379c`. Two separate 60-second default-song runs on Vita3K OpenGL had 3 and 13 late render blocks. The output queue reported zero empty blocks out of 2,973 and 2,974 device requests respectively. A dedicated PipeWire sink recorded only the matching Vita3K process. Neither recording contained an interior interval of at least 1 ms with both channels at or below 0.00001 in absolute amplitude. A separate stock Safe capture contained 402 such intervals totaling 4.064 s. Host contention varied between runs.

A second check aligned the left channel in 100 ms windows against a three-loop native reference. The first capture shifted by 256 frames (5.33 ms) near 16.8 s. The source of that discrepancy is unknown. The repeat had no shift across all 576 windows and minimum normalized correlation above 0.99999. A zero empty-block count alone cannot establish uninterrupted speaker output.

The 100× target remains unproven. In a separate instrumented pair the serial work after voice dispatch took 0.821 and 0.760 s against stock times of 26.465 and 27.524 s. At those measured costs, making voice work free while leaving this serial work unchanged would cap the improvement at roughly 32× and 36×. This conditional bound includes timer and scheduling overhead. It is not a hardware limit or proof against a redesigned mixer. The final master stage alone took 68–74 ms in five isolated passes, each producing exact output.

The local paired fixture is `.tmp/vita/paired/src/engine/Paired.h`. The timing logs are under `.tmp/vita3k/paired-79763e4.w0miAY` and `.tmp/vita3k/paired-serial.4W69QP`. The two live logs are under `.tmp/vita3k/live-audit-final-79763e4.RA2anB` and `.tmp/vita3k/live-audit-repeat-79763e4.DVrA8i`. Run `bun .tmp/vita/quiet.ts .tmp/vita3k/audit-{final,repeat}-79763e4.f32` and `bun .tmp/vita/align.ts .tmp/vita3k/audit-{final,repeat}-79763e4.f32` to inspect the saved captures.

### Where the optimized engine spends time

Voice rendering and dispatch took 83.2% of elapsed time in five instrumented Vita3K passes of `79763e4`. The render thread spent 11.2% of total elapsed time waiting for helpers within that interval. Other setup and scheduling took 6.4%, mixing 3.1%, effects 3.0% and master processing with metering 3.1%. The intervals covered 98.7% before rounding. Instrumentation increased total time from 24.552 to 25.729 seconds (4.8%) against the same engine without timers.

Each column below divides time spent inside voice jobs by the sum of those job durations across three threads. Jobs overlap and can include descheduling. These shares do not measure CPU cycles or elapsed song time.

| Track  | First quarter | Second | Third | Fourth | Whole song |
| ------ | ------------- | ------ | ----- | ------ | ---------- |
| Pluck  |          0.0% |  43.5% | 48.1% |  52.0% |      42.0% |
| Chords |         41.9% |  27.3% | 21.9% |  20.3% |      25.3% |
| Pad    |         38.8% |  20.4% | 16.6% |  15.7% |      20.1% |
| Bass   |         12.3% |   6.0% |  4.9% |   4.6% |       6.0% |
| Lead   |          0.0% |   0.0% |  5.9% |   5.3% |       3.5% |
| Drums  |          7.1% |   2.8% |  2.7% |   2.1% |       3.1% |

A separate run sampled every 37th voice call on each thread. Synthesis was the largest measured interval for Pluck, Chords and Pad. The extra probes raised total time by 14.7%, so use that run only to rank candidates. Both profiling runs matched every reference block.

Reusing settings and pan gains within a voice batch reduced elapsed time in ten paired passes against `79763e4`. The two groups of five took 42.399 → 40.004 s and 33.054 → 31.182 s, a combined 5.7% reduction. All 9,000 blocks matched byte for byte. Late blocks fell from 274 to 219 in aggregate, but two passes had more late blocks. These offline comparisons leave live output and hardware timing open.

Local logs are in `.tmp/vita3k/{profile797.1zCLYf,deep797.rZBI7X,span797.9klxRk,span-repeat.CU2VKa}/data/Vita3K/Vita3K/ux0/data/TwillStudio/log.txt`. The two engines shared oscillator code and used the same compiler optimizations and worker counts. Each block reversed the order of the engines. Each pass reversed their starting order.

### Pluck excitation filter

Reusing the filter output when one silent sample leaves both state values bitwise unchanged cut whole-song elapsed time in all ten paired Vita3K passes against `e4f0aec`. The first five passes took 97.948 → 91.563 seconds (6.5% less). The repeat took 22.800 → 21.039 seconds (7.7% less). Both engines used two helpers. Peak block time rose in four passes. Host load varied substantially, so compare engines within each run.

Against the original `cdeb598` engine, the same candidate rendered five passes in 63.465 seconds versus 154.333 seconds (2.43×). A second run took 18.100 seconds versus 63.257 seconds (3.49×). That repeat had 4 late blocks versus 355 out of 4,500. All four runs matched their controls byte for byte across 18,000 song blocks and all 24 oscillator checks per run. These are offline emulator measurements. No physical Vita speedup follows from them.

On Linux, five alternating single-threaded runs with tiny values flushed to zero reduced median CPU time from 439 to 407 ms for Pluck alone and from 1,584 to 1,522 ms for the song. Separate checks compared 4.8 million filter samples with ordinary filtering, including empty and partial calls, retriggers and both floating-point underflow modes. Model switches preserved output, random state and sampled shared memory.

Local logs are in `.tmp/vita3k/{pluck-steady.XJcnGD,pluck-repeat.RDpFFV,pluck-stock.3zMi7N,pluck-total.nYH35a}/data/Vita3K/Vita3K/ux0/data/TwillStudio/log.txt` and `.tmp/vita/pluck-e4/{cpu,check}.log`. A separate delay-line read experiment timed out after four complete passes with mixed results. It remains outside the production engine.

### Safe playback endurance and remaining gaps

The `66ade94` release VPK passed a one-minute Vita3K playback check but missed the ten-minute continuity target. Its SHA-256 is `a5442eef3361c0b27c85deae39ede10bdc188f32b3d12d5ac5d8e18a06a77488`. Both captures used the default song at 48 kHz with Safe selected. The one-minute run had one late render, zero empty outputs in 2,976 callbacks and no interior quiet intervals of at least 1 ms. The first 57.6 seconds of stereo output matched the `e4f0aec` recording byte for byte after aligning the first signal above the quiet threshold. The native reference aligned more closely with two stopped callbacks before Play than with immediate playback. The engine schedules notes on a 12-frame grid, and a 1,024-frame callback advances its starting offset by four frames.

The longer run captured 599.908 seconds between first and last signal. It had 1,258 late renders, 45 empty outputs in 28,220 callbacks and 75 quiet intervals totaling 1.152 seconds. The longest lasted 42.67 ms. The 45 empty blocks account for 960 ms of silence at the device callback. The capture also contained intervals shorter than a device block. The source of the remaining discrepancy is unresolved. The emulator ran on a shared host.

Run `bun .tmp/vita/quiet.ts .tmp/vita3k/audit-{pluck-before,66ade94,66ade94-long}.f32` on the saved recordings. The long-run device log is `.tmp/vita3k/live-audit-66ade94-long.OohJNH/data/Vita3K/Vita3K/ux0/data/TwillStudio/log.txt`.

The Chords and Pad trials remain outside `66ade94`. Reusing steady wavetable controls saved 3.0% and 1.5% elapsed time in two sets of five passes, but late counts rose from 8 to 9 and from 41 to 46. Two identical engines differed by 1.4% in aggregate. A precomputed wavetable used another 128 KiB for 3.5% lower elapsed time in one set. Skipping unchanged Pad oscillator updates increased elapsed time by 0.1%. Local comparisons are in `.tmp/vita/chord66/{plane-test,plane-repeat,null-test,lookup-test}.log` and `.tmp/vita/pad66/prefix-test.log`.

### Worker scheduling and batch storage

Dividing existing output storage among the active voices let the engine process up to 85 complete 12-frame grids in a Safe callback. Note starts, loop boundaries and partial grids still split batches. With every slot occupied, the same storage holds 48 grids per voice. Vita helpers now sleep after claiming the available work. The queue depth and device block size stay unchanged.

An instrumented sweep counted 1,862 parallel dispatches per song with the old layout and 978 with the packed layout. Both used 380,160 bytes for voice outputs. Simply reserving 85 grids for every slot would have taken 673,200 bytes. Shortening the render thread's wait before sleeping raised late blocks from 126 to 165 in a separate five-pass trial. That change was discarded.

Against `66ade94`, two sets of five uninstrumented Vita3K passes took 18.181 → 17.307 seconds and 21.406 → 19.844 seconds. All ten passes were faster. The 99th percentile improved in nine. Late blocks fell from 26 to 11 across 9,000 blocks, all byte-identical. One pass had a higher maximum block time. These comparisons measure elapsed rendering time. Native Linux CPU timings varied and did not establish CPU savings.

Native comparisons covered 64 simultaneous voices, odd callback lengths, automation, loop changes and transport edits. Output, position, voice counts and measured peaks matched the previous engine. Address and undefined behavior sanitizers passed for the renderer and sample decoder on those fixtures. Local logs are under `.tmp/vita3k/{sched-sweep.TsDeda,sched-packed.ovTW0v,sched-full.rCRKkY,sched-full2.3URkSM}/data/Vita3K/Vita3K/ux0/data/TwillStudio/log.txt` and `.tmp/vita/sched66/{full-pressure,full-edits,timings,failures}.log`.

### Separating Twill output from the host recording

The `8d7b718` VPK still missed the ten-minute continuity target. In 602.708 seconds of Safe playback, Twill logged 837 late renders and 17 empty blocks in 28,345 device requests. Those empty blocks represent 363 ms of silence. The recording contained 84 quiet runs totaling 827 ms, with a maximum of 32 ms. Host load differed from the earlier `66ade94` run, so the change from 45 empty blocks to 17 does not isolate a scheduler effect.

A separate diagnostic build saved every sixteenth stereo frame copied into the SDL output buffer, then wrote those samples to disk after device shutdown. In a 125-second run, Twill reported zero empty blocks in 5,992 requests. Every one of the 751,488 sampled channel values from playback onward matched a native reference with one stopped callback before Play. The host recording still contained seven silent 256-frame chunks and skipped eight other 256-frame chunks. All 23,470 non-silent chunks matched the sampled callback sequence after accounting for these shifts, within 0.000065 absolute amplitude. This locates those discontinuities downstream of Twill's callback. It does not identify which emulator, host audio or recording component introduced them.

Five paired default-song passes against `cdeb598` took 123.119 → 44.312 seconds (2.78×) on the shared Vita3K host. All 4,500 blocks matched. Late renders fell from 2,997 to 109. The release VPK SHA-256 is `5afa2fb7c488cf561d690078972cd9ce1c28043230967dfef7d55c842d4ad53f`. The diagnostic recorder is absent from that package.

Local logs are in `.tmp/vita3k/{sched-stock.rly1Te,live-audit-8d7b718-long.dTKl0X,live-audit-8d7b718-tap.z5Kd8c}/data/Vita3K/Vita3K/ux0/data/TwillStudio/log.txt`. Run `bun .tmp/vita/sched66/compare-tap.ts .tmp/vita/sched66/one.f32 .tmp/vita3k/live-audit-8d7b718-tap.z5Kd8c/data/Vita3K/Vita3K/ux0/data/TwillStudio/tap.f32 .tmp/vita3k/audit-8d7b718-tap.f32` for the callback comparison.

### Physical Vita default-song playback

The second half of Demo exceeded the Safe buffer deadline on the physical Vita. The user heard choppy playback with `8d7b718`. Its final Safe session logged 61 empty blocks in 2,537 requests. That log did not record song position.

The isolated `ce5a999` Dev build (`TWLD00001`, VPK SHA-256 `ea2b4dd2c8addc120b6541a4fd4ced1867c853a6721846dcff4923854661caac`) accepted paired commands over Wi-Fi. Two `four` requests each played 3,686,400 frames of the default Arrangement and stopped automatically. Both used two helpers, three queued blocks and 1,024-frame stereo output at 48 kHz. Every CPU clock reading was 333 MHz.

| Four-loop run | Late renders | Empty output blocks | Silence from empty blocks |
| --- | ---: | ---: | ---: |
| 1 | 1,802 | 226 | 4.82 s |
| 2 | 1,892 | 250 | 5.33 s |

The counters span the request through the first observed completion. A late render can still reach the device on time. An empty callback supplies 1,024 frames of silence. Adjacent empty callbacks can form one interruption.

Assigning each telemetry interval to the half containing its playback midpoint puts 432 of 476 empty blocks in bars 5–8. The first half averaged 18.55 ms per block and about 14 active voices. The second averaged 23.84 ms and about 18 voices. The deadline was 21.33 ms. The second half needs about 10.5% less elapsed rendering time just to meet the deadline on average. Individual blocks can take longer. These estimates include boundary intervals and release tails. The roughly half-second sampling interval cannot resolve individual block percentiles.

Local evidence is in `.tmp/vita/sched66/hardware-8d7b718.NcL223` and `.tmp/vita/hw8/physical-four{1,2}.log`. Recompute the estimates with `bun .tmp/vita/hw8/halves.ts .tmp/vita/hw8/physical-four{1,2}.log`. These measurements do not establish the overhead of Dev instrumentation or the speedup over the original engine on hardware.

#### Direct synthesis on the physical Vita

The direct path reduced empty Safe callbacks from 391 to 10 across five paired Demo runs. Each run rendered 921,600 frames. The Dev package (`dd5778b3851fbed99a25bde430142242e6319d31bd6dbf6cec279ac557d84ddf`) alternated the order of the two paths at 333 MHz. Both used the same two helpers and three queued blocks. The control was the previous batched path in the same binary.

| Measurement | Control | Direct |
| --- | ---: | ---: |
| Total render time for five runs | 95.932 s | 82.277 s |
| Median time per run | 19.179 s | 16.421 s |
| Mean block in bars 5–8 | 24.536 ms | 21.160 ms |
| Median of run P50 values | 21.721 ms | 18.909 ms |
| Median of run P95 values | 28.924 ms | 24.316 ms |
| Median of run P99 values | 30.201 ms | 25.483 ms |
| Slowest block | 32.025 ms | 27.708 ms |
| Late renders | 2,401 | 1,443 |
| Silence from empty callbacks | 8.341 s | 0.213 s |

The dense half had only 0.17 ms of mean headroom. All five direct runs still had empty callbacks. The percentiles cover 900 timed renders per run. Late and empty counters include the surrounding polling interval. The timers measure elapsed time. They do not measure CPU cycles.

In a separate instrumented control run, voice dispatch occupied 86.2% of rendering time. Waiting for the last helper accounted for 4.9% of the total. Chords took 33.8% of accumulated voice-job time, Pluck 27.3% and Pad 24.7%. Those jobs overlap. The Chords track uses wavetable synthesis. Each sample can require eight cubic waveform interpolations. Each active macro voice also processes 4,000 twelve-frame blocks per second.

The direct path prepares stable parameters once per span and passes random state directly to the string model. It skips unused output conversion while preserving the state needed for auxiliary output. Partial blocks and unsupported settings keep the general path. The native Demo, editing and 64-voice fixtures matched the original samples and state. These checks do not establish device CPU savings or an engine-wide speed limit.

A second five-pair experiment scheduled expensive voices first. Total elapsed time changed by less than 0.2% and empty callbacks rose from 12 to 23. The direct path keeps the original job order. Local evidence is in `.tmp/vita/up/physical-a.log` and `.tmp/vita/up/physical-order.log`.

#### Four-wave interpolation trial in Vita3K

The experimental Chords path evaluated four cubic interpolations together with ARM NEON vector instructions. A shared table of factory coefficients cost 784 KiB. It stays out of the default build because the second elapsed-time result was close to the roughly 2% variation previously seen between identical engines.

Vita3K reported 444 MHz. These are emulator timings under varying host load. Each offline group alternated the execution order within every block and across five passes. Each pass rendered 900 blocks per path. The table shows summed elapsed times, medians of each run's block percentiles, overall maxima and total late blocks. All 13,500 block comparisons and both sets of 24 oscillator checks matched byte for byte.

| Control → trial | Seconds | P50 ms | P95 ms | P99 ms | Maximum ms | Late |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Original → direct plus NEON | 183.346 → 49.140 | 35.16 → 9.58 | 87.13 → 21.25 | 120.06 → 31.83 | 215.29 → 129.78 | 3,508 → 242 |
| Direct → direct plus NEON | 59.415 → 57.588 | 11.81 → 11.58 | 26.93 → 25.81 | 38.07 → 37.78 | 73.61 → 75.73 | 489 → 437 |
| Direct → direct plus NEON, repeat | 52.042 → 50.965 | 10.43 → 10.01 | 24.18 → 23.62 | 34.67 → 34.72 | 151.35 → 108.45 | 354 → 332 |

The combined trial was 3.73× faster than the original in that comparison. NEON alone reduced elapsed time by 3.1% and 2.1%. The first diagnostic stalled after the seventh subsequent CPU run. The watchdog ended it before the master checks. A separate repeat completed all five master comparisons exactly. Its five alternating single-thread pairs consumed about 48.89 versus 47.73 seconds of host CPU time across the emulator threads present at both sample boundaries. The guest thread counters in Vita3K returned zeros.

Five live pairs produced 24 versus 8 empty callbacks. The first pair alone accounted for 23 versus 7. Both paths had one empty callback across the remaining four runs. This does not establish a sustained improvement. Local evidence is in `.tmp/vita/up/vector-pairs.log`, `.tmp/vita3k/vector-off1.1vhSDN` and `.tmp/vita3k/vector-off3.kdzIpW`.

### Vita NEON audio paths

`b1efc15` uses ARM NEON for groups of three or four compatible wavetable voices, including interpolation, envelopes, both low-pass gates, panning and peak measurement. The fourth lane of a three-voice group repeats the last calculation without writing or mixing a fourth voice. The mixer keeps the original addition order. Partial blocks, controls that prevent batching and unmatched voices retain the individual render path. The default song exercised 131,501 three-voice groups and 861 four-voice groups per pass in the instrumented prototype.

Other NEON paths cover the four oscillators in the string machine, virtual analog blending, string excitation, sampler interpolation, stereo filters, gain, sends, chorus, delay, reverb return, equalization and output conversion. Scalar code handles dependencies such as string feedback, individual oscillator transitions, exact division and block tails. The four-wave coefficient table above is absent. Both render paths reserve the full wavetable pointer map and bound the upper interpolation neighbors.

A separate Vita3K diagnostic compiled the original engine independently and compared every stereo block with the new engine. It alternated execution order each block and pass. The second fixture added a fourth chord note, three sends, track filters, master equalization and compression. All 9,000 block comparisons and all 24 oscillator checks were byte-identical. The table uses the same five-pass aggregation as the four-wave trial.

| Original → `b1efc15` | Seconds | P50 ms | P95 ms | P99 ms | Maximum ms | Late |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Default song | 173.103 → 45.908 | 25.42 → 6.31 | 70.06 → 17.27 | 106.98 → 27.95 | 255.38 → 95.37 | 3,182 → 321 |
| Four-note chords and effects | 175.872 → 49.967 | 31.39 → 9.26 | 69.92 → 24.64 | 97.03 → 38.67 | 373.90 → 177.99 | 3,221 → 477 |

The default-song ratio of 3.77× includes the earlier engine and worker changes. Host load varied during the comparison, including concurrent builds. Vita3K does not establish a NEON-only gain or predict performance on a 333 MHz Vita. The offline benchmark has no output queue, so late blocks do not count audible gaps.

Five further alternating pairs rendered the default song without helper threads. Host CPU time summed over emulator threads present at both boundaries was 96.64 seconds for the original engine and 48.08 seconds for the candidate. All ten renders and five master-output checks matched the reference. The normal `TWIL00001` package contains NEON instructions and no Dev controller. Its SHA-256 is `816e665fc16cc5625498df11d7feb673135c7a24a8ea56ac98df9fb218d69f01`.

A 60-second ordinary playback trial of that package in Vita3K opened Safe at 48 kHz with three primed 1,024-frame slots and three render threads. It logged 229 late renders and 14 empty callbacks out of 2,805 (299 ms of empty output). The isolated host capture had 18 interior quiet intervals of at least 1 ms, totaling 219 ms over the 59.15 seconds between the first and last audible samples. These are separate observations. This run failed the uninterrupted playback target.

### Reusing settled controls and mixing stereo blocks

The next comparison used `b1efc15` as the control. Both engines used NEON, Cortex-A9 optimization, link-time optimization and two helpers. The candidate reused unmodulated controls within a voice batch while advancing triggers and envelopes. It reused wavetable addresses and settled string-machine settings, processed stereo ensemble taps together and skipped unused string excitation output. It also kept stereo sums in registers and exchanged delayed samples directly while limiter history and gain were at unity and the input stayed below the ceiling.

Two Vita3K runs each alternated the engines over five passes of the default song. The table shows total elapsed seconds, median pass seconds, medians of the per-pass block percentiles in milliseconds, the worst block in milliseconds and total blocks over 21.33 ms.

| Run | Engine | Total | Median pass | P50 | P95 | P99 | Max | Late |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | Control | 59.262 | 12.755 | 12.48 | 27.82 | 35.49 | 227.07 | 610 |
| 1 | Candidate | 52.681 | 11.207 | 10.89 | 25.12 | 34.79 | 209.85 | 417 |
| 2 | Control | 35.136 | 6.535 | 6.05 | 15.06 | 25.61 | 72.89 | 144 |
| 2 | Candidate | 31.215 | 5.602 | 5.10 | 13.30 | 20.33 | 99.73 | 112 |

All ten passes took less time, saving 11.1% overall. Six had a higher maximum. Separate whole-song runs with two helpers used 76.15 versus 64.53 seconds of host process CPU time across ten pairs, measured from Linux process counters at benchmark markers. Concurrent builds and host load varied. These measurements do not predict physical Vita speed.

All 9,000 paired blocks, 24 oscillator models, 20 whole-song CPU renders and ten master comparisons matched byte for byte. A separate ARM comparison matched 1,640 callbacks with uneven block lengths, instrument edits, sends, filter and limiter changes, modulation and a 64-note pressure fixture.

Across five instrumented candidate passes, voice dispatch took 75.0% of elapsed time, including 11.4% waiting for helpers. Setup took 7.2%, mixing 6.7%, effects 4.1% and master processing 3.2%. Pluck, Pad and Chords accounted for 31.9%, 27.5% and 23.5% of summed, overlapping job times. Eliminating dispatch entirely would leave 4.49 of 17.95 seconds under those timings. That limits a dispatch-only change to about 4× relative to this instrumented candidate. It does not bound changes to the rest of the engine.

The normal `a928f8f` package has SHA-256 `760597509c7c0656e22190f620cdd814d6ab28599c304b218c4602aab1ff8cfb`. Two 60-second Safe runs logged 7 and 24 late renders and 3/2,952 and 4/2,938 empty callbacks. The counts cover the entire session, including startup. Between the first and last audible samples, comparison with phase-aligned references found one silent 256-frame chunk and five skipped chunks in the first capture, then no silent chunks and two skipped chunks in the repeat. Every other complete chunk matched within 0.000060. Neither capture demonstrated uninterrupted output.

A separate diagnostic recorded the indices of empty callbacks and slow renders, then logged them after closing audio. It found three empty callbacks out of 2,940. Callbacks 139 and 140 preceded the first detected sound at 141. Render 139 took 85.71 ms. Callback 2,634 was empty during playback, after renders 2,628–2,631 took 45.44, 26.42, 27.80 and 23.11 ms. Startup alone cannot explain the missed deadlines. The capture had 18 silent and 20 skipped 256-frame chunks. The diagnostic was absent from the normal package.

A further scheduler experiment probed a whole span for notes before scanning individual grids. Five native Linux pairs matched PCM and state. Combined elapsed time changed from 3.353 to 3.333 seconds and CPU time from 4.384 to 4.370 seconds. The change stayed experimental because the difference was below 1%.

### What voice optimization can save

A separate Vita3K comparison timed the original `cdeb598` engine against `a928f8f` with two helpers. Five alternating pairs took 91.108 versus 19.685 seconds (4.63×). The median pass took 14.455 versus 2.817 seconds. Median block P50/P95/P99 fell from 16.87/25.80/30.02 ms to 2.75/5.50/9.66 ms. The worst block rose from 118.91 to 213.51 ms. Late blocks fell from 1,518 to 22. Five additional pairs used 74.97 versus 26.59 seconds of host process CPU time. All 4,500 blocks, 24 oscillator comparisons, ten CPU renders and five master checks matched.

The candidate timed each call to `render_voices`, including worker waits. Subtracting these calls left 1.159, 0.758, 0.574, 0.542 and 0.565 seconds per pass. The corresponding 100× budgets were 309, 176, 145, 139 and 142 ms. Even eliminating the entire measured dispatch cost leaves 3.598 seconds against a combined target of 0.911 seconds. At fixed remaining costs that bounds a voice-only change to 25.3× over the original engine. The remaining work would itself need to run at least 3.95× faster. These elapsed times include timer and scheduling overhead. They do not prove a universal limit or a physical Vita speedup.

### Worker, synthesis and dry-mix comparisons

Each row compares a separate build of `a928f8f` with one candidate in the same Vita3K process. Both engines used NEON and two helpers. Five default-song passes alternated order by callback and pass. Five further pairs measured Linux process CPU time across the emulator process tree. CPU time includes the emulator's other threads. The timing columns give totals in seconds, median pass in seconds, median per-pass block percentiles in milliseconds and maximum block in milliseconds. Late counts use the 21.33 ms deadline. Wins count passes with lower elapsed time. Host load varied between experiments, so compare only within a row.

| Change | Elapsed | CPU | Pass | P50 | P95 | P99 | Max | Late | Wins |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Wake on work, count completions together | 46.338 → 45.438 | 35.51 → 34.45 | 9.948 → 9.643 | 9.75 → 9.81 | 20.43 → 20.10 | 31.33 → 32.01 | 306.28 → 263.56 | 236 → 242 | 4 |
| Pad and Pluck | 45.556 → 44.854 | 36.54 → 34.54 | 9.276 → 9.271 | 9.46 → 9.38 | 21.59 → 21.16 | 32.03 → 27.61 | 171.06 → 100.26 | 228 → 191 | 3 |
| Packed wave coefficients | 21.913 → 21.862 | 31.96 → 31.86 | 4.455 → 4.471 | 4.24 → 4.21 | 9.22 → 9.78 | 16.31 → 18.01 | 70.60 → 90.46 | 29 → 22 | 2 |
| 32-bit job claims | 20.301 → 20.023 | 32.71 → 34.26 | 2.981 → 3.003 | 2.88 → 2.86 | 7.01 → 6.88 | 12.82 → 13.24 | 169.06 → 150.35 | 32 → 26 | 4 |
| Dry buses and metering | 47.517 → 46.177 | 35.31 → 34.04 | 9.715 → 9.491 | 9.33 → 9.54 | 20.84 → 18.92 | 29.61 → 28.39 | 178.80 → 165.00 | 184 → 138 | 5 |
| Dry buses and metering repeat | 13.836 → 13.368 | 27.29 → 27.34 | 2.820 → 2.743 | 2.81 → 2.80 | 5.78 → 5.53 | 9.47 → 8.89 | 50.92 → 44.34 | 5 → 5 | 5 |
| Direct float output | 16.614 → 17.033 | 33.04 → 33.05 | 3.492 → 3.523 | 3.02 → 3.13 | 8.26 → 7.70 | 13.01 → 12.96 | 65.16 → 58.74 | 8 → 14 | 0 |
| Pad, Pluck and direct float | 12.065 → 12.205 | 28.76 → 30.28 | 2.343 → 2.346 | 2.45 → 2.47 | 3.92 → 3.92 | 7.54 → 7.07 | 45.49 → 44.38 | 1 → 1 | 1 |
| Dry buses, Pad and Pluck | 24.506 → 22.947 | 29.59 → 28.70 | 4.203 → 3.934 | 4.05 → 3.80 | 9.80 → 8.99 | 14.40 → 13.78 | 75.73 → 86.93 | 43 → 36 | 5 |
| Dry buses, Pad and Pluck repeat | 19.674 → 18.856 | 29.14 → 28.02 | 3.980 → 3.805 | 3.84 → 3.67 | 8.43 → 8.01 | 13.29 → 12.93 | 66.27 → 52.71 | 17 → 11 | 5 |

The final combination took less time on all ten passes. Total elapsed time fell 5.4% from 44.180 to 41.803 seconds, host CPU time fell 3.4% from 58.73 to 56.72 seconds and late blocks fell from 60 to 47. The first run's maximum rose. These offline tests have no output queue. Each row matched all 4,500 blocks, 24 oscillators, ten CPU renders and five master checks. The final combination also matched 1,640 callbacks with uneven lengths, edits, modulation, effects, model switches and a 64-note pressure fixture.

The mixer clears send buses only when needed and uses NEON to measure stereo peaks. A new delay advances through its empty ring without reading silence when its time has settled. Effects tails still run. Four native tests with delayed first input, tempo changes and varying block sizes produced 4.4 million stereo frames byte-identical to the control. Pad reuses oscillator offsets until the segment changes and mixes both channels during filtering. Pluck skips filtering zero excitation on strings that have never been excited.

Neither scheduling trial established a repeatable gain. The 192 KiB coefficient array saved less than 1% and the direct float conversion lost all five pairs. These changes stayed experimental. The paired harnesses and logs are under `.tmp/vita/span-neon/`. Runs 20 and 22 used the final combination, 21 checked edits and pressure, and 17 measured the original engine against `a928f8f`.

### Live verification of 4743c21

The normal `TWIL00001` release has SHA-256 `bcbe1fd537b3f19d91c4d60a940ac83a5b1abe9b9c18381a33f8f3808f74422f`. The archive and embedded revision passed verification. The executable contained NEON instructions. The build omitted the Dev controller and network libraries. Both host test targets passed, including 159 application tests. Native PCM and engine state matched for the default song, live edits and voice pressure.

Both Vita3K runs used Safe at 48 kHz, three primed 1,024-frame slots and three render threads. The 60-second run logged 12 late renders and 2 empty callbacks out of 2,956. Its isolated capture contained two silent and three skipped 256-frame chunks. The ten-minute run logged 77 late renders and 3 empty callbacks out of 28,209, equivalent to 64 ms of empty output. The host capture contained 17 interior quiet intervals totaling 144 ms. The longest lasted 42.67 ms near 575.13 seconds. Comparison against the phase-aligned reference found 112,289 matching chunks, 27 silent chunks, 49 skipped chunks and no unclassified chunks. The maximum absolute difference on matched samples was below 0.000060. Queue counts span the session, while capture counts exclude leading and trailing silence. The queue misses cannot explain all captured gaps.

No complete 12-frame or 1,024-frame block in the 32-loop reference matched the same position in the previous loop (0/2,380,800 and 0/27,900). Reusing the previous loop's final mix would change the audio. This comparison does not rule out sharing intermediate calculations.

The release failed the uninterrupted-playback target. The Vita3K results do not establish physical Vita playback quality. Logs and captures use the labels `audit-span-4743c21` and `audit-span-long-4743c21` under `.tmp/vita3k/`.

### First-block deadlines

An isolated build timestamped Safe callback requests, render starts and finishes, voice dispatch and helper waits. It retained the measurements in memory and logged them after closing audio. In a 60-second run, all five empty callbacks (zero-based indices 112–116) waited for the same first audible block. That render began 60 microseconds after the callback freed a slot. It took 156.164 ms, including 135.319 ms dispatching voices and 30.299 ms waiting inside that dispatch. It finished 86.869 ms after its first deadline. No further callback was empty. This trace isolates a cold first render in that run. It does not explain every mid-song miss.

Two experiments each alternated five fresh launches per variant in Vita3K. A separate 16-voice engine rendered two discarded blocks with synthetic silent sample data before live engine creation. Median first audible render time fell from 99.249 to 89.777 ms, but total empty callbacks rose from 11 to 16. The median startup cost was 267.803 ms. Moving the experiment to the render thread with a stopped block before playback took 289–377 ms. All five launches exceeded the 250 ms priming wait and opened with zero slots ready. Total empties rose from 19 to 25, including 22 before the first sound. Both experiments were rejected. The normal package retains the original queue, startup and playback behavior.

The diagnostic logs are `.tmp/vita/span-neon/live23.log`, `open24.log` and `open25.log` in the same directory. Detailed timing records are in the corresponding isolated Vita3K profiles.

### Priming and note-free spans

Two more startup trials kept the three-slot Safe queue and allowed up to one second for its first slot before opening output. All 20 fresh Vita3K launches primed all three slots. In five alternating pairs, warming a disposable engine on the render thread with two helpers reduced median first audible render time from 82.417 to 30.511 ms. Total empty callbacks fell from nine to two. In another five pairs, warming without helpers for two 256-frame blocks reduced the median from 80.158 to 16.440 ms. Total empties fell from seven to two. The smaller warmup cost 133–175 ms at launch. Both candidates missed callbacks in one of five launches.

The smaller diagnostic completed a ten-minute run with **zero empty callbacks out of 28,234**. The first audible block took 8.863 ms. There were 77 late renders and peak load was 179%. The 599.087-second audible capture still had 16 internal quiet intervals totaling 96 ms. With the two-block phase reference, 112,311 chunks matched, 18 were silent and 59 were skipped. No chunk was unclassified. The output was discontinuous despite a full supply of blocks at the application callback. This is one emulator run. The normal package excludes the disposable engine and extended startup wait because they add work without a demonstrated hardware benefit. See `.tmp/vita/span-neon/open26.log`, `open27.log` and `long27.log`.

The following Vita3K trials each alternated five offline pairs. The CPU column sums host emulator process time over five additional pairs. The pass and percentile columns show medians across passes. The maximum is the worst block. Wins count faster candidate passes.

| Run | Total s | CPU s | Pass s | P50 ms | P95 ms | P99 ms | Max ms | Late | Wins |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 28 | 94.715 → 19.266 | 91.85 → 29.24 | 18.605 → 3.767 | 20.84 → 3.52 | 37.50 → 8.59 | 49.79 → 13.67 | 70.57 → 70.24 | 2249 → 12 | 5 |
| 29 | 21.626 → 21.609 | 29.81 → 29.99 | 4.227 → 4.274 | 3.88 → 3.88 | 10.31 → 10.27 | 16.53 → 16.81 | 124.89 → 94.36 | 22 → 24 | 3 |
| 30 | 21.035 → 20.447 | 30.37 → 29.95 | 4.157 → 4.148 | 3.96 → 3.86 | 9.33 → 9.87 | 15.44 → 15.25 | 78.07 → 54.25 | 16 → 19 | 5 |
| 31 | 20.925 → 20.227 | 28.86 → 27.70 | 4.205 → 4.123 | 4.02 → 3.89 | 9.66 → 9.51 | 15.76 → 14.55 | 69.33 → 66.68 | 13 → 11 | 5 |
| 33 | 58.782 → 9.369 | 62.03 → 21.51 | 11.760 → 1.872 | 14.38 → 2.02 | 19.71 → 3.06 | 21.81 → 5.46 | 30.34 → 39.88 | 87 → 1 | 5 |

Run 28 compared the original `cdeb598` to `4743c21` with dispatch timers. The measured elapsed speedup was **4.92×**. Dispatch took 15.969 s and the remaining work took 3.297 s against a 0.947 s budget for 100×. Eliminating dispatch entirely would cap this configuration at 28.7× if all remaining work stayed fixed. That work would still need to run 3.48× faster. This is a conditional bound, not an engine-wide floor.

Run 29 skipped scans of known-silent buses, specialized full dry mix blocks and bypassed redundant clip remainders. Its CPU time and late count increased, so it was rejected.

Runs 30 and 31 compared `4743c21` with `d9bd8f4`. For straight tracks without timing offsets, the scheduler probes a padded interval once before checking every grid. Near loop wraps or possible notes it keeps the original per-grid checks. All ten passes were faster. Combined elapsed time fell 3.1% and CPU time fell 2.7%. Late renders increased from 29 to 30. A previous native trial saved less than 1%, so the emulator result should not be extrapolated to other platforms.

All 22,500 paired song blocks matched byte for byte. Each run also matched all 24 oscillator models, ten CPU renders and five master passes. Run 32 matched all 1,640 stress callbacks. Native song, edits and voice-pressure audio and state matched. The 160 host tests and storage integration passed, including a new comparison of note starts and samples at clip offsets, wraps, swing and timing shifts. Logs are under `.tmp/vita/span-neon/` in `run28.log` through `run33.log`, `tests32.log` and `native32.log`.

Run 33 compared the original `cdeb598` directly to `d9bd8f4` with dispatch timers. The five paired passes ran **6.27× faster** in total. Host emulator CPU time fell 65.3%. The slowest candidate block took 39.88 ms, above the original maximum of 30.34 ms. Host load was lower than in run 28, so the two cumulative ratios do not isolate the scheduler change. Dispatch occupied 85.6% of measured candidate time. Even with free voice dispatch, the remaining 1.352 s exceeds the 0.588 s target for 100×. That limits voice-only improvements to 43.5× against the original in this measurement. The remaining work would need to run at least 2.30× faster as well.

### Live verification of d9bd8f4

The normal `TWIL00001` package passed both Safe playback checks in Vita3K. Both used 48 kHz stereo, 1,024-frame blocks and three primed slots. Each run had one late render. Neither ran out of ready audio.

| Audible duration | Empty callbacks | Peak render load | Matched 256-frame chunks | Silent | Skipped | Unclassified |
| --- | --- | --- | --- | --- | --- | --- |
| 60.340 s | 0 / 2,976 | 194% | 11,314 | 0 | 0 | 0 |
| 600.884 s | 0 / 28,306 | 271% | 112,666 | 0 | 0 | 0 |

Neither capture had an internal quiet interval of at least 1 ms. The two-block and zero-block phase references respectively matched all complete chunks within 0.000060 amplitude. The ten-minute test ended with a host one-minute load average of 0.95. This verifies continuity for these runs only. It does not establish reliability on a loaded host or a physical Vita.

The local file `build/vita/TwillStudio-span-d9bd8f4.vpk` has SHA-256 `4267ccca0c9c681a9b1755edd812845d9115fa06aba5962bfc9aa8bc9d9cb16d`. The archive, embedded revision, NEON instructions and absence of Dev controller and network linkage were checked. See `.tmp/vita/span-neon/live32.log`, `long32.log`, `asm32.txt` and the captures `.tmp/vita3k/audit-span-d9bd8f4.f32` and `.tmp/vita3k/audit-span-long-d9bd8f4.f32`.

### Parallel Pluck strings

The `d9bd8f4` profile in run 39 covered 96.5% of elapsed render time. Five paired passes took 9.448 s without timers and 10.539 s with them (11.5% overhead). Setup took 3.1%, voice dispatch 78.9%, mixing 7.4%, effects 3.4% and master plus meters 3.7%. Waiting for helpers accounted for 12.5% of total elapsed time inside dispatch. Pluck accounted for 32.8% of overlapping job durations, Pad 25.7% and Chords 24.9%. With those job durations held fixed, even perfect balancing across three threads would need at least 19.910 / 3 = 6.637 s for voice work. Adding the measured 2.224 s outside dispatch gives 8.861 s, at most 1.19× faster than that instrumented run. Timed jobs include scheduling stalls, so this bound applies only to redistributing the same measured jobs.

`df04ea1` runs the three independent strings inside a Pluck voice in parallel on ARM NEON. It advances their noise generators from different positions in the same random sequence. Each string retains its own delay line, DC blocker and damping filter. The original path handles note attacks, active excitation, changing delay lengths, nonzero dispersion noise amounts, auxiliary output and incompatible settings. The main render thread and both helpers still share the normal 64-voice pool.

The following runs used five alternating pairs per row and the same timing columns as the note-free span tests. Runs 34–37, 40, 42 and 43 used `d9bd8f4` as control. Run 44 used that control with every synth track switched to Pluck. Run 45 compared the original `cdeb598` to `df04ea1` with dispatch timers on the default song. Runs 46 and 47 used `df04ea1` as control.

| Run | Total s | CPU s | Pass s | P50 ms | P95 ms | P99 ms | Max ms | Late | Wins |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 34 | 9.631 → 9.614 | 21.92 → 21.86 | 1.928 → 1.928 | 2.05 → 2.06 | 3.17 → 3.19 | 5.72 → 6.04 | 53.12 → 40.59 | 1 → 3 | 4 |
| 35 | 9.314 → 9.229 | 22.32 → 21.89 | 1.872 → 1.854 | 2.01 → 2.00 | 3.02 → 2.99 | 5.38 → 5.46 | 49.55 → 47.24 | 1 → 1 | 4 |
| 36 | 9.447 → 9.469 | 21.91 → 22.08 | 1.911 → 1.917 | 2.06 → 2.07 | 3.01 → 3.06 | 5.39 → 5.98 | 53.55 → 43.79 | 1 → 1 | 2 |
| 37 | 9.415 → 9.232 | 22.06 → 21.40 | 1.903 → 1.849 | 2.05 → 1.97 | 3.06 → 3.04 | 5.72 → 5.32 | 51.70 → 44.63 | 2 → 2 | 5 |
| 40 | 9.350 → 9.226 | 21.90 → 21.65 | 1.862 → 1.829 | 2.02 → 1.98 | 3.00 → 2.90 | 5.41 → 6.02 | 52.13 → 43.57 | 3 → 2 | 4 |
| 42 | 9.361 → 9.227 | 21.86 → 21.50 | 1.876 → 1.855 | 2.01 → 1.98 | 2.96 → 2.85 | 5.75 → 6.03 | 49.57 → 43.49 | 1 → 1 | 5 |
| 43 | 9.415 → 9.199 | 21.91 → 21.32 | 1.886 → 1.844 | 2.04 → 1.97 | 3.08 → 2.95 | 5.16 → 5.88 | 45.72 → 39.41 | 2 → 2 | 5 |
| 44 | 10.985 → 10.265 | 27.41 → 25.01 | 2.179 → 2.045 | 2.42 → 2.26 | 3.69 → 3.27 | 4.54 → 4.72 | 42.83 → 33.32 | 1 → 1 | 5 |
| 45 | 58.180 → 9.107 | 61.01 → 21.16 | 11.647 → 1.817 | 14.19 → 1.96 | 19.69 → 2.93 | 22.75 → 5.92 | 27.39 → 43.39 | 93 → 1 | 5 |
| 46 | 9.349 → 9.313 | 21.29 → 21.56 | 1.863 → 1.852 | 1.99 → 1.97 | 2.97 → 2.99 | 5.54 → 5.74 | 50.73 → 43.43 | 1 → 1 | 3 |
| 47 | 9.249 → 9.245 | 21.68 → 21.46 | 1.855 → 1.844 | 1.98 → 1.99 | 2.99 → 2.96 | 5.80 → 5.65 | 51.03 → 42.40 | 1 → 1 | 2 |

Runs 34 and 35 tested four-sample ensemble taps and cached Pad registration, pitch and filter settings. Run 36 moved send levels, peaks and retirement counts out of individual grid buffers. Run 37 tested the first three-string implementation. Run 42 additionally batched four delay reads at a time. Runs 46 and 47 tried a dedicated dry-span mixer and fused metering with the limiter delay exchange. None of those variants replaced the measured final string path.

Runs 40 and 43 tested the final path. Across the ten pairs, elapsed time fell 1.8% and host CPU time fell 1.9%. Nine passes were faster but P99 increased in both sets. The default-song difference is near the approximately 2% noise seen in earlier identical-engine comparisons. The Pluck-heavy fixture in run 44 showed a clearer effect: 6.6% less elapsed time and 8.8% less host CPU time. All five passes were faster and P99 increased from 4.54 to 4.72 ms.

Run 45 measured **6.39×** cumulative elapsed speedup and 65.3% less host CPU time. The maximum increased from 27.39 to 43.39 ms. Voice dispatch took 85.6% of elapsed time. With the measured 1.312 s of remaining work held constant, even free voice dispatch would limit this comparison to 44.3×. The 100× budget for the five passes was 0.582 s. The remaining work alone would need to run 2.26× faster. This does not establish an engine-wide lower bound.

The 11 rows matched all 49,500 paired song blocks, 24 oscillator models per run, CPU renders and master checks. In run 41 the dedicated ARM comparison matched 120,000 blocks across note, model and output changes. It used the vector path in 72,913 blocks. All 1,640 additional stress callbacks matched. Native song, edit and pressure audio and state matched. The host passed 161 tests and storage integration. The host uses the scalar path.

### Live verification of df04ea1

The normal package used the same three primed Safe slots, 48 kHz stereo and 1,024-frame blocks. In the 600.905-second Vita3K capture, one render was late, peak load reached 194% and **zero of 28,309 callbacks were empty**. All 112,670 complete chunks matched the two-block phase reference within 0.000060 amplitude. There were no silent, skipped or unclassified chunks.

The separate 60.340-second run recorded one late render, 304% peak load and one empty callback out of 2,969. All 11,314 complete chunks in the audible span matched the zero-block phase reference with no silence or skips. This comparison excludes leading and trailing silence and cannot locate the empty callback.

Five alternating pairs of fresh launches in run 48 compared the two normal packages over about six seconds of playback per launch. `d9bd8f4` recorded five late renders and no empty callbacks out of 2,175. `df04ea1` recorded six late renders and no empty callbacks out of 2,185. All ten audible captures matched their phase references with no silent or skipped chunks. These runs did not reproduce the shorter run's empty callback. They cannot establish that it never happens.

The verified local file `build/vita/TwillStudio-span-df04ea1.vpk` has SHA-256 `9463f73d7708e69a41df78701b1fc325592eec7a0cb07eb894dd2ae3f18978ca`. The archive contains the production title ID. The build used NEON without Dev controller or network linkage. These measurements are from Vita3K, not a physical Vita. Evidence is under `.tmp/vita/span-neon/` in `run34.log` through `run37.log`, `run39.log` through `run47.log`, `tests44.log`, `native44.log`, `asm44.txt`, `live44.log`, `long44.log` and `open48.log`. Captures are under `.tmp/vita3k/` with the labels `audit-span-df04ea1`, `audit-span-long-df04ea1` and `prodstart-*`.

### Batching dry output

The Vita mixer in `b5332ed` processes a batch of voices together when none have sends, the effects are idle and the EQ and compressor are off. It advances the chorus phase once per grid to preserve rounding. The mixer writes directly into the limiter delay while the gain history is at unity and the input is below the ceiling. Delay wrap or gain changes use the ordinary limiter. Preview, outgoing MIDI clock, pending note-offs, automation, modulation and active effect tails keep the ordinary processing path.

Timing runs 49, 50, 51 and 53 compared with `df04ea1`. Run 49 kept the ordinary limiter. Run 50 added the direct limiter write and dry NEON sum. Runs 51 and 53 measured the final implementation. Run 54 compared the original `cdeb598` with `b5332ed` and timed voice dispatch. Each row covers five alternating pairs of 900 blocks, with five separate pairs for host process CPU. The pass and percentile columns show medians. Maximum and late counts cover all five passes.

| Run | Elapsed s | Host CPU s | Pass s | P50 ms | P95 ms | P99 ms | Max ms | Late | Wins |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 49 | 9.213 → 9.056 | 21.34 → 21.49 | 1.832 → 1.804 | 1.96 → 1.94 | 3.02 → 2.89 | 5.77 → 6.10 | 48.61 → 40.89 | 2 → 2 | 5 |
| 50 | 9.239 → 8.865 | 21.61 → 21.06 | 1.850 → 1.791 | 1.97 → 1.89 | 2.98 → 2.87 | 5.89 → 6.03 | 49.32 → 38.77 | 2 → 2 | 5 |
| 51 | 9.181 → 8.796 | 21.62 → 21.20 | 1.830 → 1.734 | 1.98 → 1.86 | 2.98 → 2.90 | 5.68 → 5.70 | 39.69 → 38.48 | 1 → 1 | 5 |
| 53 | 9.159 → 8.760 | 21.29 → 20.86 | 1.834 → 1.748 | 1.98 → 1.87 | 2.88 → 2.73 | 5.32 → 5.63 | 50.19 → 39.53 | 1 → 1 | 5 |
| 54 | 58.803 → 8.732 | 61.65 → 20.63 | 11.751 → 1.730 | 14.21 → 1.87 | 20.50 → 2.84 | 24.40 → 5.99 | 39.96 → 41.24 | 143 → 1 | 5 |

The final two incremental trials saved 4.3% elapsed and 2.0% host CPU. Both had slightly higher P99 and unchanged late counts. All 22,500 block comparisons, 24 oscillator models per run, separate CPU renders and master comparisons matched. Offline timing has no output queue.

Run 54 measured **6.73×** cumulative speedup. Work outside voice dispatch took 0.828416 s of 8.731893 s. That remainder alone exceeded the 0.588031 s budget for 100×. With unchanged non-voice work, free voice rendering would reach 71.0×. This limit assumes the same schedule and remaining processing costs.

Runs 52 and 56 each matched audio, playhead, elapsed ticks, active voice count and track and master meters for 3,280 callbacks. They exercised irregular blocks, voice pressure, master gain, EQ, compressor, delay, chorus and reverb changes. Run 56 also switched automation, preview and outgoing MIDI clock during playback. All 25 clock messages matched at the same samples. The native `dry_span_wake` test compared the state after skipping silent grids by sending impulses through all three effects and checking the output against ordinary processing.

### Reuse of individual voices

Two native probes measured six loops before panning, on the aligned main-output synth path. Of 6,551,925 complete 12-sample voice blocks, 4,381,738 were distinct within their tracks. Storing those unique mono blocks as signed 16-bit samples alone would take 100.3 MiB. This count excludes split grids and sampler voices.

Indexing the previous loop by track, pitch, note start and song position matched 233,172 of 5,489,151 observed blocks (4.25%). Only 56,982 blocks belonged to matching runs of at least 85 grids. Pluck matched 1,762 of 1,710,306 blocks. These are output matches, not proof the oscillator, filter and random states also matched. The comparison already needed the synthesized samples. No playback cache was added.

A separate 960-frame fixture removed split grids. It matched 235,019 of 5,532,386 blocks from the preceding loop. The 960- and 1,024-frame captures differed at 7,656 channel samples, first at frame 102,460. Each matched its own `df04ea1` baseline across 44,236,800 bytes. Changing the callback size would change the reference. The native probes and outputs are in `.tmp/vita/span-neon/{oracle,sequence}/` and the counts in `oracle.log`, `sequence.log` and `aligned.log`.

### Playback snapshot lifetime

A native AddressSanitizer probe forced reclamation at the first opportunity after the renderer returned a snapshot to the UI. The renderer then read the old tempo from freed memory in `Engine::render_block`. Commit `317e18e` compares the tempos before releasing the snapshot. The same probe passed 128 updates. The forced interleaving is confined to `.tmp/vita/span-neon/reclaim/`. This test does not identify the cause of earlier physical crashes.

Run 58 repeated the 3,280 ARM stress callbacks against `df04ea1`, including 25 outgoing clock messages. All comparisons matched. The host build passed 162 tests and storage integration. Run 59 used the original renderer and the corrected candidate with dispatch timers. The units and aggregation match the dry-output table.

| Run | Elapsed s | Host CPU s | Pass s | P50 ms | P95 ms | P99 ms | Max ms | Late | Wins |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 59 | 58.631 → 8.699 | 61.93 → 20.40 | 11.743 → 1.747 | 14.31 → 1.86 | 19.65 → 2.77 | 22.52 → 6.37 | 31.36 → 39.85 | 101 → 1 | 5 |

All 4,500 blocks, 24 oscillator comparisons, ten CPU renders and five master comparisons matched. The five passes took 58.631427 s originally and 8.698819 s after optimization, **6.74× faster** with 67.1% less emulator process CPU time. The worst block rose from 31.36 to 39.85 ms. Voice dispatch took 7.883253 s (90.6%). Everything else took 0.815566 s against a total 100× budget of 0.586314 s. Even with free voice dispatch the remaining work would need another 1.39× speedup. Holding it fixed gives a 71.9× ceiling. Neither calculation rules out a different architecture.

### Safe playback after dry mixing

Both production builds used three primed Safe slots, 1,024 frames and 48 kHz stereo. The 60.340-second captures matched all 11,314 complete 256-frame chunks with no silence or skips. Each had one late render. `b5332ed` had no empty callbacks in 2,973 and `317e18e` had none in 2,971.

The 600.063-second `b5332ed` recording **failed continuity**. There were 36 late renders and no empty callbacks in 28,293. The capture had 17 silent chunks (90.67 ms), 67 skipped chunks and 112,495 matching chunks. The first skip occurred at 345.4 seconds. Local builds overlapped part of the recording. The measurements do not identify which component lost audio.

The final `317e18e` capture ran for **600.905 seconds** without an empty callback in 28,307. One render was late and peak load reached 205%. All 112,670 complete chunks matched the zero-block phase reference within 0.000060 amplitude, with no silent, skipped or unclassified chunks. The two long runs had different host loads. The clean recording does not establish that the snapshot change fixed the earlier gaps.

The verified local production file `build/vita/TwillStudio-span-317e18e.vpk` has SHA-256 `dba203bd2c15029997f5d13044b76b455d8c01f94c8ea3c2bdbd8ee1c5284950`. It uses title `TWIL00001` and NEON without Dev controller or network linkage. These are Vita3K measurements. A 333 MHz physical Vita has not been tested with this build. Evidence is under `.tmp/vita/span-neon/` in `run49.log` through `run54.log`, `run56.log`, `run58.log`, `run59.log`, `tests57.log`, `native54.log`, `asm57.txt`, `live51.log`, `long51.log`, `live57.log` and `long57.log`. Captures are under `.tmp/vita3k/` with the labels `audit-span-317e18e` and `audit-span-long-317e18e`.

### Chords coefficients and Pad delay reads

Commit `897fac9` computes the factory Chords interpolation coefficients in NEON registers. Doubling the coefficients keeps them integral. The largest absolute doubled cubic, quadratic and linear terms across all 24,576 positions were 3,733, 5,775 and 2,048. All fit signed 16-bit lanes. The `factory_wave_coefficients` test checks that constraint. Custom maps and PCM samples retain the floating-point calculation. The change needs no new coefficient table.

Each Pad ensemble tap interpolates between two stereo samples. While the modulation indices stay fixed, the previous frame's first sample becomes the next frame's second sample. The renderer keeps this sample and the fractional offset until the indices change. It retains the delay ring layout and resets the cache every block.

Each row covers five alternating pairs in Vita3K. Elapsed and host emulator CPU seconds are sums from separate trials. The pass and percentile columns show medians. Maximum and late counts cover all five passes. The control was `317e18e` except for run 71, which used `cdeb598`.

| Run | Elapsed s | Host CPU s | Pass s | P50 ms | P95 ms | P99 ms | Max ms | Late | Wins |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 60 | 8.833 → 8.767 | 20.95 → 20.64 | 1.765 → 1.746 | 1.87 → 1.85 | 2.98 → 2.96 | 5.70 → 6.26 | 49.48 → 39.93 | 1 → 1 | 4 |
| 61 | 8.747 → 9.132 | 20.96 → 22.17 | 1.749 → 1.830 | 1.87 → 1.97 | 2.79 → 2.85 | 5.64 → 5.76 | 48.33 → 43.07 | 2 → 1 | 0 |
| 62 | 8.867 → 8.729 | 20.87 → 20.69 | 1.753 → 1.732 | 1.89 → 1.83 | 2.77 → 2.70 | 5.89 → 5.38 | 47.15 → 38.13 | 1 → 1 | 5 |
| 63 | 8.771 → 8.768 | 21.14 → 21.14 | 1.768 → 1.767 | 1.86 → 1.87 | 2.87 → 2.87 | 5.85 → 5.92 | 46.94 → 42.89 | 1 → 1 | 2 |
| 64 | 8.763 → 8.464 | 21.21 → 20.19 | 1.734 → 1.666 | 1.88 → 1.81 | 2.73 → 2.63 | 5.25 → 5.70 | 55.82 → 44.30 | 2 → 2 | 5 |
| 65 | 8.958 → 8.792 | 21.18 → 20.62 | 1.746 → 1.719 | 1.86 → 1.85 | 2.77 → 2.84 | 5.29 → 5.77 | 51.09 → 40.13 | 1 → 1 | 5 |
| 66 | 10.305 → 9.592 | 26.43 → 24.89 | 2.060 → 1.926 | 2.31 → 2.15 | 3.19 → 2.98 | 3.78 → 3.50 | 42.07 → 33.55 | 2 → 1 | 5 |
| 67 | 8.721 → 8.636 | 21.01 → 20.63 | 1.751 → 1.724 | 1.85 → 1.84 | 2.78 → 2.81 | 5.91 → 5.74 | 50.09 → 44.82 | 4 → 1 | 4 |
| 68 | 8.993 → 8.668 | 21.22 → 20.31 | 1.761 → 1.708 | 1.90 → 1.81 | 2.84 → 2.81 | 5.40 → 6.37 | 50.16 → 38.87 | 1 → 1 | 5 |
| 70 | 8.771 → 8.514 | 20.72 → 20.14 | 1.749 → 1.706 | 1.85 → 1.82 | 2.80 → 2.79 | 5.82 → 6.03 | 50.44 → 36.86 | 1 → 1 | 5 |
| 71 | 58.332 → 8.509 | 61.48 → 19.21 | 11.652 → 1.703 | 14.14 → 1.79 | 19.62 → 2.80 | 21.98 → 6.18 | 32.27 → 40.66 | 77 → 1 | 5 |

Run 60 tried packed coefficients alone. The gain was below 1%. Run 61 bypassed the Pluck intermediate frame buffer and lost all five comparisons. Runs 62 and 67 tried Pad sample reuse alone. In run 66 all five synth tracks used the Pad settings. Sample reuse reduced elapsed time by 6.9% and CPU by 5.8% on that workload. Run 63 used adjacent stereo reads with transposition. It saved less than 0.1%. Run 65 added specialized ring writes to sample reuse, but P95 and P99 both increased. The ordinary ring writer remains.

Run 64 combined packed coefficients and sample reuse. Runs 68 and 70 measured the final code. All ten final passes were faster, with **3.3% less elapsed time and 3.6% less host CPU time**. Both P99 values increased, both maxima fell and the combined late count stayed at two. These offline comparisons do not measure queue misses.

Run 71 measured **6.86× cumulative speedup** (58.331894 to 8.508571 seconds) and 68.8% less host CPU time. The worst block rose from 32.27 to 40.66 ms. Voice dispatch took 7.676145 seconds, or 90.2% of elapsed time. The remaining 0.832426 seconds exceeded the 100× budget of 0.583319 seconds in aggregate and in each individual pass. At fixed remaining costs, eliminating dispatch would cap speedup at 70.1×. Reaching 100× requires another 14.6× overall improvement. This comparison does not establish a lower bound for a redesigned renderer.

All 49,500 paired blocks matched, including the Pad workload. Each timed run checked all 24 oscillators, ten CPU renders and five master comparisons. ARM stress run 69 matched 3,280 callbacks, including 25 MIDI clocks, preview, automation and effect changes. Native Demo, edit and voice-pressure audio and state matched. The host passed 163 tests and storage integration.

Separate Cortex-A9 QEMU checks compared 1,572,864 interpolations with the scalar reference and 180,000 Pad blocks with the previous NEON implementation. The Pad check varied block sizes, depth and amount, reset the effect and compared the full ring every 100 calls. Both returned zero. Evidence is under `.tmp/vita/span-neon/` in `hermitecheck.cc`, `tapcheck68.cc`, `run60.log` through `run71.log`, `tests68.log` and `native68.log`.

### Live verification of 897fac9

The production VPK retained three primed Safe slots, 48 kHz stereo and 1,024-frame blocks. The 60.340-second and 600.884-second captures each had one late render. Neither session had an empty callback (0 of 2,959 and **0 of 28,312**). All 11,314 and 112,666 complete 256-frame chunks matched the zero-block phase reference within 0.000060 amplitude. There were no silent, skipped or unclassified chunks.

Five alternating pairs of fresh launches in run 72 compared `317e18e` and `897fac9`. Each build had five late renders. The earlier build had no empty callbacks in 2,198 and the new build had none in 2,184. All ten audible captures matched their phase references with no silent or skipped chunks. These Vita3K runs do not establish continuity on a physical 333 MHz Vita or under all host loads.

The verified local file `build/vita/TwillStudio-span-897fac9.vpk` has SHA-256 `c996d32f9e9cb60422f2540aed4cfab92fc87b43cb16ef969b7ad466acd4851f`. The archive contains the production title ID. The build used NEON without Dev controller or network linkage. See `.tmp/vita/span-neon/` for `normal68.log`, `asm68.txt`, `live68.log`, `long68.log` and `open72.log`. Captures are under `.tmp/vita3k/` with the labels `audit-span-897fac9`, `audit-span-long-897fac9` and `recheck72-*`.

### Reusing settled Chords settings

Commit `a9d545f` reuses wavetable corner addresses, interpolation fractions, gain and cutoff within one render task. Every voice in the group must have frequency, timbre and morph modulation amounts of zero. The pitch and both stages of coordinate smoothing must stop changing at floating-point precision. Each new task starts with an empty cache. Phase, triggers, envelopes, filter history, audio and meters still advance. The main and auxiliary gates share coefficients and retain separate states.

Each row covers five alternating pairs in Vita3K. Elapsed and host emulator CPU seconds are sums from separate trials. The pass and percentile columns show medians. Maximum and late counts cover all five passes. Runs 78 and 84 applied the Chords macro settings to every synth track. Other rows used the default song. The control was `897fac9` except for run 86, which used `cdeb598`.

| Run | Elapsed s | Host CPU s | Pass s | P50 ms | P95 ms | P99 ms | Max ms | Late | Wins |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 73 | 8.439 → 8.356 | 20.12 → 20.01 | 1.679 → 1.675 | 1.80 → 1.77 | 2.69 → 2.68 | 5.48 → 5.57 | 49.89 → 52.91 | 2 → 1 | 5 |
| 74 | 8.470 → 8.458 | 20.21 → 19.89 | 1.700 → 1.691 | 1.79 → 1.82 | 2.77 → 2.75 | 5.85 → 5.51 | 48.28 → 45.14 | 2 → 1 | 3 |
| 75 | 8.451 → 8.269 | 20.43 → 19.66 | 1.677 → 1.654 | 1.81 → 1.79 | 2.64 → 2.74 | 5.92 → 5.30 | 43.11 → 39.25 | 2 → 1 | 5 |
| 76 | 8.413 → 8.446 | 19.81 → 20.46 | 1.663 → 1.674 | 1.80 → 1.80 | 2.65 → 2.68 | 5.55 → 5.79 | 48.97 → 39.19 | 1 → 3 | 2 |
| 77 | 8.411 → 8.475 | 20.08 → 19.94 | 1.686 → 1.712 | 1.78 → 1.81 | 2.66 → 2.69 | 5.38 → 6.00 | 55.41 → 47.70 | 3 → 2 | 1 |
| 78 | 5.509 → 5.078 | 12.58 → 10.78 | 1.105 → 1.021 | 1.10 → 1.02 | 1.72 → 1.55 | 3.25 → 3.13 | 43.71 → 35.00 | 1 → 1 | 5 |
| 80 | 8.557 → 8.360 | 20.07 → 19.46 | 1.719 → 1.662 | 1.80 → 1.78 | 2.70 → 2.65 | 5.42 → 5.88 | 53.35 → 41.80 | 3 → 1 | 4 |
| 82 | 8.594 → 8.385 | 20.11 → 19.82 | 1.732 → 1.694 | 1.82 → 1.77 | 2.86 → 2.68 | 5.59 → 5.29 | 48.25 → 46.03 | 1 → 1 | 5 |
| 84 | 5.606 → 5.012 | 12.23 → 10.52 | 1.102 → 0.988 | 1.18 → 0.99 | 1.75 → 1.62 | 2.80 → 3.28 | 40.61 → 40.12 | 1 → 1 | 5 |
| 85 | 8.564 → 8.393 | 19.94 → 19.41 | 1.724 → 1.687 | 1.82 → 1.79 | 2.79 → 2.77 | 5.70 → 5.60 | 48.13 → 42.20 | 2 → 1 | 5 |
| 86 | 58.774 → 8.278 | 61.47 → 19.18 | 11.786 → 1.674 | 14.27 → 1.77 | 19.97 → 2.77 | 23.13 → 6.15 | 31.15 → 44.71 | 112 → 1 | 5 |

Run 73 reused settled corner addresses and shared gate coefficients. Run 74 kept phase indices in integer lanes and separated factory and custom interpolation. Neither saved more than 1% elapsed time alone. Runs 75, 78 and 80 also reused settled gain and cutoff and skipped repeated parameter preparation. Runs 76 and 77 tried two changes outside synthesis. The first mixed adjacent dry grids together. The second checked once for voices retiring within the span. Both skipped the initial output clear when a snapshot was available. Both increased total elapsed time and P99, so the production mixer stayed unchanged.

The final implementation checks modulation once per group and skips gathering and writing back settled coordinates. Runs 82 and 85 won all ten passes against `897fac9`. They reduced default-song elapsed time by **2.2%** and host CPU by **2.0%**. P99 and maximum fell in both trials. The all-wavetable fixture in run 84 saved 10.6% elapsed and 14.0% host CPU, but P99 rose from 2.80 to 3.28 ms.

Run 86 measured **7.10× cumulative speedup** (58.773565 to 8.278269 seconds) and 68.8% less host CPU time. The worst block rose from 31.15 to 44.71 ms. Dispatch took 7.436168 seconds (89.8%). Other processing took 0.842101 seconds against a total 100× budget of 0.587736 seconds. The remainder exceeded the budget in all five pairs. With other work fixed, free dispatch would cap speedup at 69.8×. With dispatch fixed, eliminating all other work would cap it at 7.90×. The 100× target requires another 14.1× overall improvement. These conditional calculations do not prove a universal performance floor.

All 49,500 paired blocks matched. Each timed run checked all 24 oscillators, ten CPU renders and five master comparisons. ARM stress runs 79 and 81 checked the prototype. Run 83 matched all 5,680 callbacks with the final code, including 2,400 with changing harmonics, timbre, morph, modulation and auxiliary output across five wavetable tracks. Native Demo, edit and voice-pressure audio and state matched. The host passed 164 tests and storage integration, including `wavetable_batch_edits`. See `.tmp/vita/span-neon/` for `run73.log` through `run86.log`, `tests82.log` and `native82.log`.

### Live verification of a9d545f

The production VPK retained three primed Safe slots, 48 kHz stereo and 1,024-frame blocks. The 60.340-second and 600.884-second sessions each had one late render. Neither session had an empty callback (0 of 2,969 and **0 of 28,313**). All 11,314 and 112,666 complete 256-frame chunks matched the one-block phase reference within 0.000060 amplitude. There were no silent, skipped or unclassified chunks.

Run 87 compared five alternating pairs of fresh launches. Each build had six late renders and one empty callback across its five launches. The totals were 1 of 2,180 for `897fac9` and 1 of 2,171 for `a9d545f`. All ten audible captures matched their phase references with no silent or skipped chunks. These comparisons exclude leading and trailing silence. They cannot establish when those two callbacks went empty.

The verified local production file `build/vita/TwillStudio-span-a9d545f.vpk` has SHA-256 `e3e142de3d8a5c0a5d30182026d0aae0e25a653b00b93c7c1a3d0ee92dc4b7a8`. It uses title `TWIL00001` and NEON without Dev controller or network linkage. These are Vita3K measurements. They do not predict the result on a stock 333 MHz physical Vita. Evidence is under `.tmp/vita/span-neon/` in `normal82.log`, `asm82.txt`, `live82.log`, `long82.log` and `open87.log`. Captures are under `.tmp/vita3k/` with the labels `audit-span-a9d545f`, `audit-span-long-a9d545f` and `recheck87-*`.

### Pad oscillator storage and dispatch order

Commit `7e13564` keeps four Pad oscillators in NEON-shaped state between blocks. A high note can force scalar processing. That path loads one lane at a time and stores the updated phase, segment, pending sample, frequency and four gains back into the same state. The previous scalar array is absent on Vita. When the scheduler groups wavetable voices, it now assigns the remaining single voices from the end of the job list. Mixing still uses the original order.

Run 88 compared two copies of `a9d545f` with profiling in one. Instrumentation added 3.5% elapsed time (8.166 to 8.451 seconds). Voice dispatch occupied 88.7%, setup 1.9%, mixing including the dry limiter path 7.1%, separate effects 0.8% and separate master processing 0.3%. These stages accounted for 98.7% in total before rounding. Waiting for helpers inside dispatch took 22.2% of first-half elapsed time and 8.2% in the second half. Pad accounted for 33.7% of first-half voice-job durations. Pluck rose from 23.7% to 41.3% in the second half. Job durations overlap.

Each row covers five alternating pairs. Elapsed and host emulator CPU seconds are sums from separate trials. The pass and percentile columns show medians. Maximum and late counts cover all five passes. Runs 96 and 102 used Pad on all synth tracks. Other rows used the default song. The control was `a9d545f` except for run 105, which used `cdeb598`.

| Run | Elapsed s | Host CPU s | Pass s | P50 ms | P95 ms | P99 ms | Max ms | Late | Wins |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 89 | 8.195 → 8.401 | 19.15 → 19.91 | 1.646 → 1.679 | 1.75 → 1.80 | 2.68 → 2.72 | 5.56 → 5.49 | 44.01 → 42.80 | 2 → 2 | 0 |
| 90 | 8.272 → 8.391 | 19.51 → 19.54 | 1.678 → 1.704 | 1.78 → 1.78 | 2.66 → 2.82 | 5.45 → 5.71 | 49.47 → 42.69 | 1 → 1 | 0 |
| 91 | 8.187 → 8.027 | 19.43 → 19.31 | 1.629 → 1.603 | 1.76 → 1.70 | 2.71 → 2.59 | 5.67 → 5.50 | 45.36 → 42.67 | 2 → 1 | 4 |
| 92 | 8.261 → 8.336 | 19.14 → 19.39 | 1.657 → 1.671 | 1.75 → 1.78 | 2.69 → 2.67 | 5.07 → 5.34 | 45.41 → 41.16 | 1 → 1 | 1 |
| 93 | 8.150 → 8.154 | 19.25 → 19.34 | 1.634 → 1.626 | 1.77 → 1.72 | 2.60 → 2.65 | 5.34 → 4.96 | 49.39 → 44.31 | 3 → 1 | 3 |
| 94 | 8.194 → 8.183 | 19.27 → 19.33 | 1.636 → 1.642 | 1.76 → 1.75 | 2.71 → 2.68 | 5.38 → 5.41 | 49.06 → 42.41 | 1 → 1 | 2 |
| 95 | 8.272 → 8.063 | 19.28 → 18.80 | 1.630 → 1.601 | 1.76 → 1.70 | 2.64 → 2.65 | 5.70 → 5.57 | 52.53 → 41.78 | 2 → 1 | 5 |
| 96 | 9.582 → 8.789 | 24.48 → 22.07 | 1.918 → 1.745 | 2.12 → 1.93 | 2.95 → 2.75 | 3.70 → 3.59 | 47.29 → 43.84 | 3 → 1 | 5 |
| 97 | 8.231 → 8.085 | 19.73 → 19.51 | 1.630 → 1.608 | 1.74 → 1.70 | 2.65 → 2.63 | 5.24 → 5.45 | 55.06 → 39.92 | 1 → 1 | 5 |
| 99 | 8.170 → 7.955 | 19.39 → 18.94 | 1.635 → 1.594 | 1.75 → 1.72 | 2.63 → 2.56 | 5.72 → 5.55 | 48.97 → 36.20 | 2 → 1 | 5 |
| 100 | 8.109 → 7.824 | 19.40 → 18.73 | 1.618 → 1.562 | 1.74 → 1.67 | 2.57 → 2.48 | 5.40 → 5.17 | 49.80 → 36.59 | 1 → 2 | 5 |
| 101 | 8.272 → 7.879 | 19.28 → 18.88 | 1.635 → 1.578 | 1.76 → 1.66 | 2.74 → 2.67 | 5.68 → 5.89 | 54.88 → 35.55 | 2 → 1 | 5 |
| 102 | 9.567 → 8.655 | 24.51 → 21.97 | 1.911 → 1.727 | 2.13 → 1.88 | 3.00 → 2.72 | 3.58 → 3.41 | 43.33 → 37.20 | 1 → 1 | 5 |
| 104 | 8.170 → 7.862 | 19.67 → 18.82 | 1.644 → 1.582 | 1.74 → 1.66 | 2.64 → 2.54 | 5.59 → 5.88 | 48.51 → 39.38 | 1 → 1 | 5 |
| 105 | 58.497 → 7.723 | 61.29 → 18.01 | 11.711 → 1.556 | 14.29 → 1.65 | 19.64 → 2.52 | 22.04 → 5.10 | 29.66 → 34.51 | 84 → 1 | 5 |

Run 89 reused adjacent Pluck delay samples and vectorized interpolation and all-pass feedback. Run 90 traversed voices across eight dry grids at a time. Both lost all five pairs. Run 94 shifted the limiter output once per span under unity gain. The extra copying and checks yielded no clear improvement. None of these changes shipped.

Runs 91 and 97 reversed the remaining single jobs after wavetable grouping. Nine of ten passes improved, but P99 rose in the repeat. Suppressing grouping with fewer than six other jobs (92) and explicitly prioritizing Pad and Pluck (93) did not improve total time.

Runs 95 and 96 kept a second copy of the Pad state. Run 100 combined it with the dispatch change. Runs 99 and 102 used only the vector layout and converted on scalar fallback. On the Pad fixture this saved 9.5% elapsed and 10.4% host CPU. Runs 101 and 104 combined that layout with the dispatch change. All ten default-song passes were faster. **Elapsed fell 4.3% and CPU fell 3.2%.** Both maxima fell, but both P99 values rose.

Run 105 measured **7.57× cumulative speedup** (58.497036 to 7.723317 seconds) and 70.6% lower host CPU. Worst-case time rose from 29.66 to 34.51 ms. Dispatch took 6.908741 seconds. The remaining 0.814576 seconds exceeded the 100× budget of 0.584970 seconds in aggregate and in each pair. With unchanged non-voice work, eliminating dispatch would cap speedup at 71.8×. With unchanged dispatch, eliminating all other work would cap it at 8.47×. Neither establishes an engine-wide lower bound.

The 15 timed comparisons matched all 67,500 paired blocks, 24 oscillators per run, ten CPU renders and five master comparisons per run. Run 103 matched 8,080 callbacks including 2,400 with changing Pad settings and live pitches, 2,400 with changing wavetable controls and 25 MIDI clocks. Both Pad storage variants matched the previous oscillator in separate 240,000-block Cortex-A9 QEMU checks covering high-note fallback, changes in block length and registration resets. Native Demo, edit and pressure PCM and state matched. All 165 host tests including `pad_register_changes` and storage integration passed. Evidence is under `.tmp/vita/span-neon/` in `run88.log` through `run105.log`, `padcheck95.cc`, `padcheck99.cc`, `tests101.log` and `native101.log`.

### Scheduling limits for 7e13564

Run 107 timed 158,155 individual jobs in 10,905 dispatches. The five passes took 8.064 seconds with timers and 8.262 seconds for the uninstrumented control. The instrumented version ran 2.4% faster, so these measurements cannot resolve small differences. The timers accounted for 98.6% of elapsed time. Setup took 2.0%, dispatch 88.1%, mixing including dry output 7.5%, separate effects 0.8% and separate master processing 0.3%. Waiting within dispatch took 13.2% of total elapsed time. The 6,015 dispatches shorter than four grids took 0.480 seconds, or 5.9% of elapsed time.

A fixed-job scheduling model gives a tighter limit than treating all synthesis as free. For each dispatch, take the larger of its longest job and one third of its total job duration. Three workers need at least this much time if job costs stay fixed, jobs remain indivisible and dispatches cannot overlap. Summing that value gives **5.957 seconds**, compared with 7.106 measured dispatch seconds. Even unlimited workers need 2.809 seconds under the same assumptions. Both exceed the 0.585-second budget from run 105 before counting any other processing. These are limits on rescheduling this trace. Job durations include host stalls and instrumentation. Changing the DSP, splitting jobs or changing dependencies can change the limits.

### Live verification of 7e13564

The normal `TWIL00001` release kept 48 kHz stereo, three primed Safe slots and 1,024-frame blocks. The 600.905-second session had one late render and **0 empty callbacks out of 28,314**. All 112,670 complete 256-frame chunks matched the one-block phase reference within 0.000060 amplitude. There were no silent, skipped or unclassified chunks.

The separate 60.329-second session had one late render and 0 of 2,961 empty callbacks, but the host capture contained two silent 256-frame chunks totaling 10.67 ms. The other 11,310 chunks matched without skips. Run 106 compared five alternating fresh-launch pairs. Both builds had continuous audible captures and no empty callbacks. The previous build had six late renders in 2,185 callbacks. The new one had eight in 2,189.

A diagnostic build recorded every stereo sample after the Safe callback copied it. Run 108 overlapped a host build. It had 15 late renders and 8 empty callbacks in 2,953. Four silent blocks followed the first audible block at zero-based callback indices 133, 134, 135 and 361. The other four empty callbacks preceded audible output. The 2,884,608 nonempty stereo frames from the first audible block onward matched the two-block phase reference byte for byte. The host capture contained 17 silent chunks and skipped 13 chunks. The four in-playback empty blocks account for 16 silent chunks. The callback recording contained none of the skips. Run 109 repeated the diagnostic without the build. It had one late render, 0 of 2,963 empty callbacks and 2,897,920 byte-identical stereo frames after the silent prefix. All 11,314 complete host chunks matched without gaps. These runs show both real queue misses and downstream discontinuities. They cannot identify the cause of the earlier short production capture gap.

The verified local production file `build/vita/TwillStudio-span-7e13564.vpk` has SHA-256 `a01ff155ea5e383c685b6aedb2ed3b4dff4fb74f98c60cc93d63f13011d68aab`. It contains no recorder, Dev controller or network linkage. These Vita3K results do not establish physical 333 MHz performance. See `.tmp/vita/span-neon/` for `normal101.log`, `live101.log`, `long101.log`, `open106.log`, `run107.log`, `live108.log`, `live109.log` and `full108.ts`.

### Split grids, mix layout and host load

The 1,024-frame callback can end partway through a 12-frame synthesis grid. Two experiments tried to avoid a serial bottleneck there. One appended the partial grid to the previous worker dispatch after probing for notes, loop boundaries and spare workspace. The other issued a separate parallel dispatch when a grid began but would finish in the next callback. Both kept the callback size unchanged.

Runs 110 and 111 included the Pad and dispatch improvements against `a9d545f`. Runs 112 onward isolated the changes against `7e13564`. Each row shows five alternating pairs with separate elapsed and host CPU totals, median pass and percentile values, overall maximum, late counts and elapsed wins.

| Run | Elapsed s | Host CPU s | Pass s | P50 ms | P95 ms | P99 ms | Max ms | Late | Wins |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 110 | 8.276 → 7.753 | 18.92 → 19.26 | 1.645 → 1.530 | 1.76 → 1.61 | 2.55 → 2.41 | 5.27 → 5.16 | 49.74 → 37.35 | 2 → 3 | 5 |
| 111 | 8.338 → 7.947 | 19.19 → 19.28 | 1.689 → 1.598 | 1.77 → 1.68 | 2.68 → 2.59 | 5.55 → 5.28 | 50.03 → 48.12 | 2 → 1 | 5 |
| 112 | 7.920 → 7.837 | 18.49 → 19.28 | 1.594 → 1.569 | 1.68 → 1.64 | 2.60 → 2.55 | 5.95 → 5.43 | 49.36 → 41.20 | 1 → 1 | 4 |
| 113 | 7.945 → 7.790 | 18.57 → 19.25 | 1.614 → 1.566 | 1.70 → 1.64 | 2.68 → 2.67 | 5.43 → 5.16 | 49.00 → 45.56 | 2 → 1 | 5 |
| 115 | 7.929 → 7.748 | 18.78 → 19.04 | 1.572 → 1.544 | 1.67 → 1.64 | 2.59 → 2.58 | 5.24 → 4.89 | 46.13 → 36.84 | 1 → 1 | 5 |
| 116 | 7.953 → 7.896 | 19.24 → 19.33 | 1.580 → 1.572 | 1.65 → 1.65 | 2.61 → 2.58 | 5.53 → 5.39 | 43.00 → 38.37 | 1 → 1 | 3 |
| 119 | 8.017 → 8.011 | 18.65 → 18.94 | 1.625 → 1.585 | 1.68 → 1.68 | 2.59 → 2.59 | 5.80 → 5.42 | 48.58 → 38.41 | 1 → 1 | 3 |
| 121 | 7.950 → 7.903 | 18.78 → 19.26 | 1.566 → 1.572 | 1.65 → 1.66 | 2.50 → 2.50 | 5.48 → 5.47 | 48.22 → 38.82 | 2 → 1 | 4 |
| 122 | 7.907 → 7.934 | 18.85 → 19.06 | 1.560 → 1.581 | 1.66 → 1.67 | 2.54 → 2.51 | 5.86 → 5.62 | 47.55 → 35.47 | 1 → 1 | 1 |

Appending the partial grid (110, 113, 115) won ten isolated pairs and reduced elapsed time by 2.1%, but increased host CPU by 2.5%. The second dispatch (111, 112, 116) saved less than 1% in isolation and also raised CPU. The extra event probe and worker state were left out. Run 114 matched 8,080 stress callbacks and 25 MIDI clocks.

Run 119 aligned voice output to 16 bytes. Run 121 stored all voices for each grid together. Run 122 grouped them in tiles of four grids. The first grid-major prototype (117) still read the old layout on the ordinary effects path. The comparison caught 48 mismatches by block 225. That run was excluded and the queued tile variant (118) was replaced before execution. Both corrected layouts matched, but none of the three variants saved 1% elapsed time and all increased CPU. The nine valid timing runs matched 40,500 paired blocks. Logs are under `.tmp/vita/span-neon/`.

Run 120 used the unmodified production VPK while three benchmark builds ran on the host. It had 34 late renders and **5 empty callbacks of 2,882**. The 60.191-second capture had six quiet intervals totaling 96 ms, longest 64 ms. Against the two-block phase reference, 11,268 complete chunks matched, 18 were silent and nine were skipped. No chunks were unclassified. The ten-minute pass therefore does not establish uninterrupted playback under competing host load. See `live120.log` and `.tmp/vita3k/audit-span-busy-7e13564.f32`.

### Pluck state, wavetable reuse and worker trials

The control for these Vita3K trials was `7e13564`. Each row shows five alternating pairs with separate elapsed and host CPU totals, median pass and percentile values, overall maximum, late counts and elapsed wins. Run 131 used the string model on every synth track. Runs 144 and 147 used the Chords macro on every synth track. Other rows used the default song.

| Run | Elapsed s | Host CPU s | Pass s | P50 ms | P95 ms | P99 ms | Max ms | Late | Wins |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 129 | 8.109 → 8.198 | 19.01 → 19.10 | 1.588 → 1.611 | 1.64 → 1.66 | 2.64 → 2.88 | 5.58 → 5.84 | 39.35 → 40.08 | 3 → 3 | 1 |
| 130 | 7.961 → 8.023 | 18.71 → 18.65 | 1.604 → 1.603 | 1.66 → 1.65 | 2.63 → 2.66 | 5.33 → 5.30 | 54.02 → 44.20 | 1 → 1 | 1 |
| 131 | 9.688 → 9.643 | 25.01 → 24.99 | 1.931 → 1.927 | 2.13 → 2.12 | 3.17 → 3.11 | 3.98 → 4.15 | 42.50 → 38.86 | 2 → 2 | 3 |
| 132 | 7.928 → 8.015 | 18.52 → 18.95 | 1.568 → 1.584 | 1.66 → 1.67 | 2.67 → 2.69 | 5.27 → 5.78 | 45.61 → 39.88 | 1 → 1 | 0 |
| 133 | 7.927 → 8.921 | 18.64 → 21.45 | 1.579 → 1.783 | 1.64 → 1.91 | 2.80 → 3.20 | 5.58 → 6.01 | 46.35 → 36.31 | 1 → 1 | 0 |
| 136 | 7.842 → 8.053 | 19.25 → 19.54 | 1.566 → 1.616 | 1.68 → 1.70 | 2.53 → 2.66 | 5.12 → 5.61 | 44.71 → 35.52 | 1 → 1 | 0 |
| 137 | 7.817 → 7.943 | 18.71 → 19.18 | 1.561 → 1.590 | 1.66 → 1.69 | 2.49 → 2.51 | 5.53 → 5.96 | 49.39 → 42.78 | 1 → 1 | 0 |
| 138 | 7.972 → 7.967 | 19.23 → 18.92 | 1.575 → 1.568 | 1.68 → 1.69 | 2.54 → 2.67 | 5.51 → 5.72 | 47.65 → 33.04 | 2 → 2 | 2 |
| 139 | 7.917 → 8.002 | 19.02 → 18.94 | 1.590 → 1.611 | 1.68 → 1.68 | 2.69 → 2.70 | 4.91 → 6.03 | 40.33 → 36.49 | 1 → 1 | 0 |
| 140 | 7.993 → 8.032 | 19.18 → 18.74 | 1.598 → 1.611 | 1.68 → 1.69 | 2.61 → 2.64 | 5.19 → 5.72 | 43.38 → 42.37 | 1 → 1 | 2 |
| 141 | 7.950 → 7.916 | 19.06 → 19.03 | 1.605 → 1.584 | 1.67 → 1.67 | 2.60 → 2.61 | 5.87 → 5.44 | 47.66 → 35.12 | 2 → 1 | 4 |
| 142 | 7.942 → 8.123 | 19.04 → 19.97 | 1.568 → 1.611 | 1.67 → 1.71 | 2.56 → 2.61 | 5.30 → 5.67 | 42.43 → 41.69 | 1 → 2 | 0 |
| 143 | 7.869 → 8.010 | 19.01 → 19.33 | 1.589 → 1.587 | 1.66 → 1.71 | 2.69 → 2.68 | 5.51 → 5.72 | 46.08 → 40.49 | 1 → 1 | 1 |
| 144 | 4.941 → 5.260 | 10.69 → 11.18 | 0.985 → 1.062 | 0.99 → 1.06 | 1.58 → 1.65 | 3.08 → 3.73 | 40.81 → 42.33 | 1 → 1 | 0 |
| 145 | 7.962 → 8.049 | 19.06 → 18.69 | 1.582 → 1.630 | 1.69 → 1.69 | 2.50 → 2.59 | 5.85 → 5.23 | 41.25 → 34.72 | 1 → 3 | 1 |
| 146 | 7.929 → 8.039 | 19.03 → 19.18 | 1.535 → 1.565 | 1.60 → 1.68 | 2.50 → 2.51 | 5.51 → 5.76 | 42.19 → 39.10 | 1 → 1 | 0 |
| 147 | 4.969 → 5.115 | 10.60 → 10.88 | 0.977 → 1.023 | 0.97 → 1.05 | 1.59 → 1.57 | 3.00 → 3.33 | 45.96 → 34.11 | 2 → 1 | 0 |
| 148 | 7.914 → 7.904 | 18.69 → 19.23 | 1.588 → 1.599 | 1.66 → 1.66 | 2.52 → 2.52 | 5.29 → 5.55 | 42.55 → 37.65 | 2 → 2 | 3 |
| 149 | 7.999 → 7.931 | 18.79 → 18.83 | 1.586 → 1.590 | 1.68 → 1.67 | 2.71 → 2.75 | 5.73 → 5.79 | 39.04 → 44.89 | 1 → 1 | 3 |
| 150 | 7.881 → 8.932 | 18.89 → 22.44 | 1.568 → 1.779 | 1.67 → 1.94 | 2.55 → 2.86 | 5.21 → 5.28 | 45.99 → 32.26 | 1 → 1 | 0 |
| 151 | 7.871 → 8.349 | 18.75 → 20.35 | 1.570 → 1.672 | 1.68 → 1.76 | 2.61 → 2.76 | 5.57 → 5.46 | 39.68 → 38.16 | 1 → 1 | 0 |
| 152 | 7.878 → 7.868 | 18.90 → 18.88 | 1.578 → 1.580 | 1.68 → 1.69 | 2.58 → 2.50 | 5.34 → 5.12 | 41.72 → 39.94 | 1 → 1 | 3 |
| 153 | 7.929 → 8.137 | 18.85 → 18.89 | 1.573 → 1.615 | 1.67 → 1.73 | 2.57 → 2.66 | 5.26 → 5.41 | 45.28 → 38.40 | 1 → 1 | 0 |
| 154 | 7.895 → 7.924 | 19.06 → 19.17 | 1.579 → 1.587 | 1.67 → 1.68 | 2.59 → 2.60 | 5.39 → 5.45 | 42.34 → 43.27 | 1 → 1 | 1 |
| 155 | 7.848 → 8.047 | 19.02 → 19.80 | 1.565 → 1.612 | 1.65 → 1.70 | 2.52 → 2.58 | 5.38 → 5.52 | 43.37 → 37.77 | 2 → 1 | 0 |

Runs 129 and 130 kept Pluck filter, dispersion and output history in vector storage between calls. Run 130 also reused the delay geometry when controls were unchanged. Both lost four default-song pairs. Run 131 saved less than 0.5% elapsed on the string-heavy fixture. Retaining fixed excitation values (132) and processing the three excitation filters together (133) lost all five pairs each. Scratch builds 123–128 failed to compile before these comparisons and contributed no timings.

The counters in runs 134 and 135 explain why a faster three-string loop has limited coverage. In one eight-bar pass, 330,039 calls reached the steady-state checks after excluding unsupported trigger and control conditions. Only 148,017 ran all three strings together. In 150,783 calls only the first two strings passed the preliminary checks. The third string had zero frequency in 157,859 calls. These counts overlap. All five passes gave the same breakdown. No calls reached these checks in the first two bars. The three-string path handled 33/98,194 calls in bars 3–4, 50,944/113,774 in bars 5–6 and 97,040/118,071 in bars 7–8.

Runs 136 and 137 handled two strings together when the third frequency was zero, with runtime and compile-time selection respectively. The third string still used its ordinary path. Run 138 skipped that third string only if it had never been excited. Run 139 used narrower two-lane filters. Run 140 kept two random streams but only one feedback loop when two strings had never been excited. None reduced both total elapsed and P99. Run 141 cached pan coefficients, moved group sends out of the grid loop and restricted arpeggio timing to the chiptune model. Elapsed and CPU changes were below 0.5%.

Runs 142 and 143 built one 128-position coefficient table per settled group when all voices read the same four factory waves. The packed table used 4 KiB and the float table used 8 KiB. Run 144 repeated the packed version on the Chords fixture. Runs 145 and 146 kept the float and packed tables per thread across tasks. Run 147 repeated the float version on the Chords fixture. All six increased elapsed time.

Runs 148–151 applied `-marm`, `-funroll-loops`, `-O2` and `-fno-trapping-math` respectively to seven render and DSP translation units. The first two saved less than 1% elapsed and raised host CPU and P99. The last two lost every pair. The production compiler settings stayed unchanged.

Reserving the first task for the render thread (152) saved 0.13% elapsed and won three pairs. Reserving the last task (153) lost all five. Yielding up to 100 times before sleeping while waiting for helpers (154) increased elapsed time, CPU and P99. Run 155 compared Pad phase against a cached segment boundary before converting it to an integer. It lost all five pairs.

All 25 timed runs matched **112,500 paired audio blocks**. Each run also passed 24 oscillator comparisons, ten whole-song CPU comparisons and five master checks. None justified a production change. The raw timing logs are `.tmp/vita/span-neon/run129.log` through `run155.log`, excluding the counter runs. These offline tests measure late renders. They do not measure empty playback callbacks.

### Host CPU placement during Safe playback

Run 156 alternated five fresh launches per CPU layout using the unmodified `7e13564` package. Linux `taskset` restricted each launch and its capture processes. CPUs 0, 1 and 2 occupy three physical cores. CPUs 0, 1 and 4 share two because 0 and 4 are siblings. All launches primed three slots. The three-core runs had five late renders and 0/2,196 empty callbacks. The two-core runs had six late renders and 0/2,181 empty callbacks. The six-second audible spans matched 5,894 and 5,902 complete 256-frame chunks respectively without silence or skips.

Run 157 used two logical CPUs for each of two one-minute runs. With CPUs 0 and 1, two renders were late and 0/2,966 callbacks were empty. With CPUs 0 and 4, one render was late and 1/2,967 callbacks was empty. All 11,310 and 11,313 complete audible chunks matched their phase references within 0.000060, with no silent, skipped or unclassified chunks. The comparison excludes leading and trailing silence, so it cannot locate the empty callback.

Run 158 repeated the one-minute layouts in reverse order with the separate full-callback recorder. Both runs had one late render. CPUs 0 and 4 had one empty callback out of 2,969, before audible playback. CPUs 0 and 1 had none out of 2,968. After silent prefixes of 140 and 139 callbacks, both recordings matched **2,896,896 stereo frames byte for byte** at the callback boundary. The two host captures each matched 11,310 complete chunks without silence or skips.

These layouts limit where the host processes can run. They do not model a Vita clock speed or reproduce the competing builds in run 120. The one-minute results are individual observations. See `.tmp/vita/span-neon/placement156.log` through `placement158.log` and the matching `.tmp/vita3k/placement*.f32` captures.

### Rendering eight Pluck grids together

`20ab959` reduced default-song elapsed time by **2.1%** and host emulator CPU by **3.7%** against `7e13564` in Vita3K. It won all ten alternating pairs (174 and 175). P95 fell in both trials, but P99 rose in both. The late count stayed at three across the ten passes. Bars 1–2 took 1.0% longer. Bars 3–4, 5–6 and 7–8 took 2.4%, 2.4% and 3.5% less time respectively. With all five synth tracks set to Pluck (179 and 181), all ten pairs were faster. Elapsed time fell 14.0% and CPU fell 16.6%. Late renders increased from three to four.

The Vita path keeps string filter history in NEON lanes for eight consecutive 12-frame grids. It prepares the delay taps once, filters 96 excitation samples per string and processes the limiter across the run. Each grid still advances its random streams separately. An unexcited third string at zero frequency can stay dormant. The code preserves the last grid in the shared scratch memory that other models can reuse.

The run stays inside an existing voice job. The first seven grids use ordinary rendering so a delayed retrigger has passed. The run requires stable unmodulated controls, Main output and enough remaining grids to finish without crossing gate release or voice retirement. Sends, meters, voice retirement and mix order still update per grid. Safe still uses three 1,024-frame slots and two helpers.

The table reports five alternating pairs per row. Elapsed and host CPU are totals in seconds. Pass and block percentiles are medians, Max is the largest block, and Wins counts faster candidate passes. Runs 163, 169, 179 and 181 used the Pluck-heavy song. All other rows used the default song. Only 182 compared against the original `cdeb598`.

| Run | Elapsed s | Host CPU s | Pass s | P50 ms | P95 ms | P99 ms | Max ms | Late | Wins |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 159 | 7.898 → 8.047 | 19.44 → 19.19 | 1.568 → 1.591 | 1.65 → 1.64 | 2.51 → 2.54 | 5.69 → 7.11 | 42.01 → 34.61 | 2 → 2 | 0 |
| 160 | 7.787 → 7.836 | 19.09 → 19.12 | 1.525 → 1.542 | 1.62 → 1.64 | 2.47 → 2.59 | 5.22 → 5.56 | 41.95 → 39.60 | 1 → 1 | 0 |
| 161 | 8.904 → 8.843 | 21.64 → 20.99 | 1.731 → 1.736 | 1.84 → 1.83 | 2.96 → 3.08 | 5.93 → 6.20 | 43.16 → 34.70 | 2 → 1 | 4 |
| 162 | 9.032 → 8.999 | 21.49 → 20.87 | 1.785 → 1.768 | 1.92 → 1.86 | 2.89 → 3.07 | 6.09 → 6.30 | 52.99 → 46.41 | 2 → 1 | 3 |
| 163 | 10.196 → 9.622 | 26.30 → 24.36 | 2.053 → 1.923 | 2.25 → 2.09 | 3.34 → 3.06 | 4.04 → 3.97 | 40.45 → 35.25 | 1 → 1 | 5 |
| 164 | 8.452 → 8.251 | 20.21 → 19.50 | 1.676 → 1.644 | 1.79 → 1.71 | 2.77 → 2.73 | 5.81 → 5.86 | 50.86 → 40.41 | 1 → 1 | 5 |
| 165 | 8.287 → 8.191 | 20.18 → 19.94 | 1.648 → 1.634 | 1.73 → 1.72 | 2.70 → 2.65 | 5.25 → 6.28 | 48.28 → 35.15 | 1 → 1 | 4 |
| 168 | 8.242 → 8.175 | 19.76 → 19.89 | 1.653 → 1.626 | 1.75 → 1.71 | 2.69 → 2.69 | 5.48 → 5.77 | 41.77 → 36.58 | 1 → 2 | 4 |
| 169 | 10.196 → 9.603 | 27.07 → 24.23 | 2.046 → 1.915 | 2.21 → 2.10 | 3.26 → 3.03 | 4.00 → 3.65 | 44.80 → 33.16 | 2 → 1 | 5 |
| 172 | 8.459 → 8.314 | 19.82 → 19.82 | 1.693 → 1.649 | 1.80 → 1.73 | 2.74 → 2.65 | 5.81 → 5.75 | 41.76 → 45.03 | 2 → 1 | 5 |
| 173 | 8.300 → 8.303 | 19.85 → 20.17 | 1.667 → 1.650 | 1.77 → 1.73 | 2.66 → 2.65 | 5.49 → 6.06 | 46.07 → 32.86 | 2 → 1 | 3 |
| 174 | 8.392 → 8.187 | 19.75 → 19.31 | 1.690 → 1.616 | 1.79 → 1.69 | 2.69 → 2.60 | 5.75 → 6.21 | 48.04 → 35.33 | 1 → 1 | 5 |
| 175 | 8.629 → 8.482 | 20.17 → 19.15 | 1.663 → 1.633 | 1.76 → 1.70 | 2.70 → 2.60 | 5.86 → 6.30 | 41.84 → 41.88 | 2 → 2 | 5 |
| 179 | 10.304 → 8.822 | 26.46 → 21.86 | 2.042 → 1.737 | 2.24 → 1.90 | 3.24 → 2.88 | 4.10 → 3.70 | 45.34 → 34.74 | 1 → 1 | 5 |
| 181 | 10.178 → 8.796 | 26.26 → 22.11 | 2.012 → 1.722 | 2.22 → 1.89 | 3.31 → 2.89 | 3.96 → 3.85 | 82.49 → 70.44 | 2 → 3 | 5 |
| 182 | 58.339 → 8.019 | 62.12 → 19.08 | 11.635 → 1.612 | 14.27 → 1.66 | 19.31 → 2.59 | 21.89 → 6.19 | 29.91 → 38.44 | 75 → 1 | 5 |

Direct oscillator calls for five models (159) or only Pad and Pluck (160) lost every pair. The first three-string kernel used eight grids (161, 163, 168, 169) or sixteen (162). Run 165 specialized the eight-grid loop at compile time. Run 164 also handled a dormant third string. Separate eight-grid output loops with and without that option (172 and 173) gave smaller gains. The final implementation shares the existing output loop.

The 16 timed runs matched all 72,000 paired audio blocks. Each also passed 24 oscillator comparisons, ten whole-song CPU renders and five master tests. A source comparison caught a missing render call in the scratch timing wrapper for 180 before launch. The corrected wrapper ran as 182. Run 178 matched 10,480 ARM stress callbacks, including 2,400 with changing Pluck parameters, pitches, outputs and model switches. All 25 MIDI clocks matched. Both host test targets passed with 166 application tests. Zeroing the first sample in the eighth batched Pluck grid in a separate host build made `pluck_batch_releases` fail. Native default, edited and pressure audio and state matched the previous build.

Run 182 measured **7.27×** against the original (58.339471 → 8.019324 s), with 69.3% lower host CPU. The earlier 7.57× came from another session. The paired comparisons above isolate the new change. Voice dispatch took 7.201300 s (89.8%). The remaining 0.818024 s exceeded the 100× budget of 0.583395 s, both in aggregate and in each pair. With that remainder unchanged, free voice rendering would cap speedup at 71.3×. This constrains voice-only changes, not other engine designs.

### Competing host builds and CPU placement

Three simultaneous Vita builds ran during some or all of each capture below. Runs 166, 170, 171 and 176 used production `7e13564`. Run 177 used the separate callback recorder. Each launch primed three slots. The last three columns count 256-frame chunks in the audible host capture. No chunks were unclassified.

| Run | Build CPUs | Playback CPUs | Late | Empty callbacks | Matched | Silent | Skipped |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 166 | Default | Default | 36 | 3/2,927 | 11,247 | 11 | 19 |
| 170 | 0–2, 4–6 | Default | 44 | 8/2,912 | 11,270 | 24 | 8 |
| 171 | 0–2, 4–6 | 3, 7 | 48 | 9/2,892 | 11,259 | 34 | 3 |
| 176 | 0, 1, 4, 5 | 2, 3, 6, 7 | 9 | 2/2,966 | 11,312 | 8 | 2 |
| 177 | 0, 1, 4, 5 | 2, 3, 6, 7 | 13 | 15/2,945 | 11,254 | 25 | 0 |

The restricted builds used Linux nice value 16. CPU sets applied only to these test processes. Neither reducing build priority nor separating physical cores guaranteed continuity. Build phases varied, so these captures do not isolate a causal effect. In 177, nine empty callbacks preceded sound. Six more occurred at indices 125, 126 and 128–131, immediately after the first audible callback at 124. All 2,882,560 nonempty stereo frames matched the one-block reference byte for byte. Six missed callbacks account for 24 of the 25 silent host chunks. The logs are in `.tmp/vita/span-neon/` and captures in `.tmp/vita3k/audit-busy*.f32`.

### Live verification of 20ab959

The clean production build is `build/vita/TwillStudio-span-20ab959.vpk` (3,738,772 bytes, SHA-256 `bf2f381e2dd5e77620114ff96bc594ec70f99a2ab4ef0c34b57be1523a2c605f`). It has title ID `TWIL00001`, NEON enabled and no Dev controller, libsodium or SceNet linkage. All measurements here used Vita3K. This package has not been tested on hardware.

- Safe played for 60.340 seconds with two late renders and 0/2,976 empty callbacks. All 11,314 complete host chunks matched the two-block phase reference.
- Safe played for 600.884 seconds with one late render and 0/28,309 empty callbacks. All 112,666 complete host chunks matched the zero-block reference within 0.000060. Neither capture had silent, skipped or unclassified chunks.
- Five alternating fresh launches per build had 0/2,191 empty callbacks and six late renders for `7e13564`, versus 0/2,180 and eight late renders for `20ab959`. All 5,898 and 5,894 audible chunks respectively matched without skips or silence.

The outer qualification supervisor timed out after 150 seconds without a stage change. The independently bounded capture kept running. The replacement monitor tracked file growth through completion, verified the emulator exit and sink cleanup, then ran the launch pairs. See `.tmp/vita/span-neon/live174.log`, `long174.log` (partial), `continue183.log` and `.tmp/vita3k/live-audit-span-long-20ab959.Tblqeh/`.

Three concurrent builds restricted to CPUs 0 and 4 at nice 16 still exposed a playback failure. With playback on 1–3 and 5–7, run 187 had four late renders and 2/2,968 empty callbacks. Two 21.33 ms gaps began at 4.800 and 4.843 seconds. The host trace matched 11,306 chunks with eight silent and none skipped. With unrestricted playback, run 188 had one late render, 0/2,950 empty callbacks and 11,318 matched chunks without gaps. These two observations cover different build phases. They do not establish that unrestricted placement prevents gaps.

### Parallel dry mixing

Three experiments divided large dry spans into three contiguous time ranges after voice rendering. Each range preserved voice addition order. Run 184 buffered sums and merged meters before serial output. Run 185 overlapped output of the first range with summation of the others. Run 186 wrote interleaved samples directly and used the ordinary master stage. All used `20ab959` as the control.

| Run | Elapsed s | Host CPU s | Pass s | P50 ms | P95 ms | P99 ms | Max ms | Late | Wins |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 184 | 8.141 → 8.105 | 19.25 → 19.74 | 1.622 → 1.597 | 1.70 → 1.68 | 2.68 → 2.65 | 5.46 → 5.36 | 47.32 → 33.79 | 1 → 1 | 4 |
| 185 | 8.122 → 8.013 | 19.11 → 19.74 | 1.630 → 1.607 | 1.71 → 1.66 | 2.58 → 2.55 | 5.79 → 5.63 | 44.72 → 44.75 | 1 → 1 | 4 |
| 186 | 8.171 → 8.124 | 19.52 → 19.75 | 1.640 → 1.632 | 1.71 → 1.68 | 2.74 → 2.80 | 5.41 → 6.11 | 49.25 → 41.63 | 2 → 1 | 4 |

All 13,500 paired blocks matched, as did each run's 24 oscillator checks, ten CPU renders and five master tests. The largest elapsed saving was 1.3% in run 185, with 3.3% more host CPU. All three increased CPU time. Production retains serial dry mixing.

### Pad batching and ensemble timing

Five paired Vita3K trials retained the `20ab959` control. Run 189 grouped eight Pad grids when the oscillator registration and morph had settled. The filter and ensemble processed 96 samples at a time, retaining the per-grid envelope and gate. Run 190 put Pad on all five synth tracks. The other three trials kept the 12-frame path. Run 192 calculated the next sine-table transition for each stereo delay tap. Run 194 kept table keys and offsets across blocks. Run 196 kept the transition times and offsets. These trials increased total elapsed time, so production keeps the existing Pad path.

| Run | Elapsed s | Host CPU s | Pass s | P50 ms | P95 ms | P99 ms | Max ms | Late | Wins |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 189 | 8.533 → 8.544 | 20.10 → 20.03 | 1.702 → 1.691 | 1.78 → 1.77 | 2.72 → 2.76 | 6.31 → 6.36 | 55.19 → 40.65 | 2 → 1 | 3 |
| 190 | 9.508 → 9.730 | 24.07 → 24.44 | 1.901 → 1.959 | 2.11 → 2.17 | 3.01 → 3.11 | 3.87 → 3.87 | 43.59 → 38.96 | 3 → 1 | 0 |
| 192 | 8.086 → 8.241 | 19.36 → 19.45 | 1.615 → 1.631 | 1.70 → 1.72 | 2.57 → 2.61 | 5.55 → 5.82 | 41.37 → 37.86 | 2 → 1 | 0 |
| 194 | 8.070 → 8.222 | 19.47 → 19.27 | 1.613 → 1.651 | 1.68 → 1.73 | 2.71 → 2.82 | 5.76 → 5.73 | 49.95 → 40.65 | 1 → 1 | 0 |
| 196 | 8.150 → 8.287 | 19.37 → 19.26 | 1.595 → 1.641 | 1.67 → 1.70 | 2.56 → 2.64 | 5.39 → 5.87 | 54.02 → 42.73 | 1 → 2 | 0 |

All 22,500 paired blocks matched. Each trial also matched all 24 oscillator models, ten whole-song CPU renders and five master tests. A missing local array stopped build 193 before timing. The corrected version ran as 196. Each of the three delay variants also matched the original stereo output for 180,000 Cortex-A9 QEMU blocks with changing block sizes and depths, including periodic resets and full delay-memory comparisons every 100 calls.

A separate `20ab959` production capture (195) during concurrent builds recorded 20 late renders and 4/2,894 empty Safe callbacks. The 60.015-second host trace had 11,239 matched chunks, 14 silent and 15 skipped. Another capture (191) overlapped an offline emulator launch at shutdown. The input driver refused to choose between two windows. The test instance exited after identifying its window by process ID. Its callback totals cover more time than the recording, so this run is excluded.

### Cold playback under repeatable CPU contention

The diagnostic build `stamp197` timed each Safe render and callback on `20ab959`. It recorded the first nonzero buffer, the render needed by each missed callback and time spent waiting for helpers. It wrote the trace only after closing audio. A second host process repeatedly rendered the same 900-block song using the native engine, with its three render threads on logical CPUs 1, 2 and 3. Vita3K and the host capture shared those CPUs. Each trial alternated five fresh launch pairs. All launches primed three slots.

| Trial | Version | Seconds per launch | Median first render ms | Median voice dispatch ms | Median helper wait ms | Late | Empty callbacks | Silent / skipped host chunks |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 199 | Two helpers | 22 | 89.416 | 71.482 | 2.592 | 15 | 9/5,772 | 2 / 1 |
| 199 | One helper | 22 | 91.289 | 67.631 | 0.044 | 9 | 8/5,762 | 0 / 0 |
| 200 | Two helpers | 6 | 71.467 | 59.247 | 3.531 | 15 | 6/1,986 | 0 / 1 |
| 200 | Startup render | 6 | 78.599 | 62.907 | 2.256 | 14 | 6/1,957 | 12 / 0 |
| 201 | Two helpers | 6 | 82.942 | 68.985 | 4.945 | 19 | 9/2,005 | 12 / 0 |
| 201 | Serial first batch | 6 | 98.946 | 83.559 | 0 | 21 | 16/1,991 | 20 / 0 |

In 199, all 17 misses needed the first audible buffer. Rendering began within 0.416 ms of a slot opening on every launch. The first render took 80.247–108.584 ms against about 64 ms of queued audio. Fewer helpers reduced measured waiting but failed to bring any first render under budget. Leading silence falls outside the host trace. This explains how the application could miss a callback before the first sound while the audible capture remained continuous.

Trial 200 discarded a 128-frame Demo render on a temporary one-helper engine before opening audio. It added a median 165.772 ms to startup. Three misses moved to the second audible buffer, each leaving a 21.33 ms gap. Trial 201 ran the first eligible voice batch entirely on the producer. That delayed the first use of helpers and increased misses. The 30 recordings had no unclassified chunks when rechecked against their phase references. Production keeps two helpers and no disposable engine.

### Host scheduling during concurrent renders

Trials 202 and 203 kept the competing native renderer on CPUs 1–3. Each trial alternated five 22-second launch pairs of the same two-helper diagnostic. CPUs 5–7 are the other logical threads on the same three physical cores. CPUs 0 and 4 share the remaining core. Sampled Linux thread masks confirmed the intended placements.

| Trial | Vita3K and capture CPUs | Median first render ms | Median helper wait ms | Late | Empty callbacks | Matched / silent / skipped chunks |
| --- | --- | --- | --- | --- | --- | --- |
| 202 | 1–3 | 84.202 | 5.747 | 16 | 8/5,754 | 20,910 / 8 / 0 |
| 202 | 5–7 | 47.650 | 0.057 | 12 | 2/5,879 | 20,910 / 0 / 0 |
| 203 | 5–7 | 72.177 | 0.064 | 10 | 4/5,865 | 20,898 / 4 / 1 |
| 203 | 0, 4–7 | 67.928 | 2.648 | 7 | 6/5,907 | 20,889 / 0 / 0 |

All 20 host captures matched their phase references after accounting for the listed gaps. The two misses on CPUs 5–7 in 202 preceded sound. Repeating that placement in 203 produced a miss on the second audible buffer. One 131.836 ms first render accounted for four of the six misses on the wider mask. The queue needed the first or second audible buffer at every miss in these two trials. CPU placement changed the observed timing without eliminating stalls. It does not set the emulated Vita clock.

Trial 204 alternated the normal `20ab959` package and the diagnostic for five more 22-second pairs on CPUs 1–3. Production reported 9/5,743 empty callbacks and 20 late renders. Two production captures had silence immediately after the first 1,024 frames, lasting 21.33 and 42.67 ms respectively. The other three had no interior silence. In total 20,896 chunks matched, 12 were silent and two were skipped. The diagnostic reported 9/5,755 empty callbacks and 13 late renders. Eight misses needed the first audible buffer and one needed the second. Its host traces had 20,901 matched chunks, four silent and one skipped. Production logs alone cannot locate all nine misses.

### Separating Pluck noise from feedback

When dispersion noise has zero gain, the next string sample does not depend on the noise state.
Trial 208 updated the random streams and filter state in a second pass to reduce the live values inside the feedback loop.
Trial 209 also combined the feedback steps into one loop over 96 samples.
Trial 210 advanced all three random streams between grids with a precomputed linear recurrence.
Each compared five alternating passes against `20ab959`.

| Run | Elapsed s | Host CPU s | Pass s | P50 ms | P95 ms | P99 ms | Max ms | Late | Wins |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 208 | 8.495 → 8.511 | 19.55 → 20.16 | 1.677 → 1.681 | 1.77 → 1.73 | 2.90 → 2.88 | 5.61 → 5.79 | 48.74 → 36.97 | 1 → 1 | 2 |
| 209 | 8.416 → 8.361 | 22.04 → 20.71 | 1.677 → 1.663 | 1.75 → 1.74 | 2.81 → 2.86 | 5.85 → 6.26 | 51.28 → 41.05 | 1 → 1 | 3 |
| 210 | 10.012 → 9.914 | 20.96 → 21.67 | 1.820 → 1.807 | 1.83 → 1.87 | 3.16 → 3.27 | 6.84 → 6.55 | 48.06 → 43.47 | 6 → 4 | 4 |

All 13,500 paired blocks matched, along with 24 oscillator tests, ten CPU renders and five master comparisons per trial.
None saved 1% elapsed time.
Trial 209 reduced host CPU 6.0% but won only three pairs and increased P99.
The production loop remains unchanged.

### Preparing the first Safe render in Vita3K

`06bdd1f` adds [an opt-in Vita3K warmup](../BUILDING.md#optional-vita3k-audio-warmup).
The UI prepares a separate 12-voice engine with silent sample data.
The Safe producer renders three 1,024-frame Demo blocks into private scratch space and destroys that engine before producing real audio.
The player's 64 voices, project, random streams, song clock and queues are separate.
No discarded audio is replayed.
The direct callback and Low never run the warmup.
The normal hardware build leaves it off.

This isolates preparation from the producer's 250 ms priming wait.
The discarded renders still count against that wait.
Every run used the same three Safe slots.
The control and candidates shared logical CPUs 1–3 with a concurrent native Demo renderer as in trial 199.
Each row covers five launches, rotating the order within each trial.
The first-render time is the median render cost of the first buffer containing sound.
Empty counts include startup.
Silent and skipped chunks exclude leading and trailing silence.

| Trial | Version | Seconds each | First render ms | Three slots primed | Late | Empty callbacks | Matched / silent / skipped chunks |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 207 | Control | 6 | 60.088 | 5/5 | 20 | 7/1,984 | 5,893 / 16 / 1 |
| 207 | Solo warmup | 6 | 34.736 | 5/5 | 15 | 0/1,968 | 5,926 / 0 / 0 |
| 207 | Two warmup helpers | 6 | 35.273 | 5/5 | 18 | 0/1,897 | 5,926 / 0 / 0 |
| 211 | Control | 22 | 95.774 | 5/5 | 29 | 23/5,702 | 20,831 / 25 / 2 |
| 211 | Solo warmup | 22 | 38.906 | 5/5 | 36 | 0/5,676 | 20,920 / 6 / 3 |
| 213 | Normal 20ab959 | 6 | — | 5/5 | 37 | 38/1,827 | 5,784 / 61 / 2 |
| 213 | Opt-in candidate | 6 | — | 5/5 | 42 | 11/1,800 | 5,891 / 35 / 3 |
| 215 | Opt-in candidate | 6 | — | 5/5 | 42 | 7/1,751 | 5,886 / 17 / 5 |
| 215 | Start warmup at bar five | 6 | — | 2/5 | 40 | 10/1,783 | 5,905 / 19 / 5 |

The timing builds in 207 and 211 held the temporary engine until audio closed.
Solo preparation took 2.2–8.0 ms and its discarded renders took 131.6–196.4 ms.
Two additional helpers took 61.3–80.0 ms just to prepare with no further reduction in misses.
Trials 213 and 215 used the candidate with immediate cleanup and no per-buffer diagnostic timers.
In 213 the candidate missed fewer callbacks in four pairs but still missed at least one in every launch.
The alternative starting in the denser fifth bar exceeded the priming timeout in three launches.
It was rejected.
Host load varied between trials.
A clean application queue did not ensure a gap-free host capture.

### Checking both 06bdd1f packages

Clean builds with Dev disabled used title `TWIL00001`, NEON and no Dev controller, libsodium or SceNet linkage.
Both passed archive and revision checks.
The host suite passed 166 tests and the storage integration target.
The zero-helper batch test compared six seconds of audio with unbatched output at two callback sizes.

| Local file in build/vita | Bytes | SHA-256 |
| --- | --- | --- |
| TwillStudio-span-06bdd1f.vpk | 3,738,774 | `7d96cedc694fb05f405b5cba51e379f61b6cc359b3fad638b251c96944615dab` |
| TwillStudio-vita3k-06bdd1f.vpk | 3,739,868 | `53d7469b79670988805b81f0230b61c40b0e9bffe3c443ae03284d89a3ee11ab` |

Trial 218 alternated five 22-second launches per package under the same concurrent rendering workload.
All ten primed three slots.
Warmup reduced empty callbacks in every pair, from 27/5,613 to 2/5,600 overall.
Late renders fell from 66 to 61.
The normal host captures had 20,809 matched chunks, 46 silent and five skipped.
Warmup had 20,889 matched, 16 silent and six skipped.
No chunks were unclassified.

| Ordinary Safe playback | Seconds | Peak load | Late | Empty callbacks | Matched / silent / skipped chunks |
| --- | --- | --- | --- | --- | --- |
| Default | 60.244 | 323% | 5 | 1/2,944 | 11,296 / 0 / 2 |
| Warmup | 60.324 | 220% | 5 | 1/2,945 | 11,304 / 7 / 2 |
| Warmup | 600.847 | 137% | 3 | 0/28,297 | 112,658 / 1 / 0 |

All three sessions used 48 kHz stereo with 1,024-frame blocks and three primed slots.
The long host capture contained 5.33 ms of silence despite zero application underruns.
The warmup changes startup work only.
The preceding direct rendering speed comparison measured 7.27×.
Neither package was tested on a physical Vita.

Across the 55 instrumented launches in 199–204, 68 empty callbacks needed the first audible buffer, 14 needed the second and one needed the third. These counts apply to the controlled native-render workload. Concurrent builds also produced gaps later in playback. The diagnostic changes remain outside the normal package. Evidence is in `.tmp/vita/span-neon/duel199.log` through `duel204.log` and the corresponding `.tmp/vita3k/live-duel*/` guest logs.

### Profiling the batched Pluck renderer

Run 222 compared the same `06bdd1f` engine with and without timers in Vita3K.
It used two helpers, the normal 64 voices and 900 blocks per pass.
The playback warmup was off. The first launch (219) used the stress runner by mistake.
Its validation failed because the profiler emits no stress records. Run 222 used the profile runner.

Five alternating passes took 10.336171 s uninstrumented and 10.603530 s instrumented (2.59% overhead).
The stages covered 98.16% of measured time. Setup took 2.20%, dispatch 87.42%, mixing 7.41%,
separate effects 0.81% and master plus meters 0.32%. Waiting for helpers took 14.47% inside dispatch.
The dry span includes output processing in its mixing time.

The 158,155 overlapping jobs took 20.797076 s in total.
Pluck accounted for 32.75%, Pad 25.14%, Chords 22.79%, Bass 9.94%, Lead 5.62% and Drums 3.75%.
Pluck reached 40.53% in bars five through eight.
Of 1,650,435 full Pluck grids in the direct path, 1,252,200 ran in groups of eight (75.87%).
The share fell from 83.62% in the first half to 72.59% in the second.
The engine stopped trying after a failed batch in 2,155 of 21,380 direct Pluck tasks.
Other grids include startup, release and short remainders.

With the same job durations and 10,905 barriers, the sum of the longest job per dispatch was 4.030300 s.
Taking the larger of that job and one third of the work at each barrier gives 7.365242 s on three workers.
Adding 1.334147 s outside dispatch gives 8.699389 s, versus the observed 10.603530 s.
This limits the gain from rescheduling those unchanged jobs to 1.22×.
It includes host scheduling stalls and cannot bound a different algorithm or physical Vita.

### Fusing Pluck conversion and reusing Pad ramp centers

`5f8a6e2` keeps the Pluck limiter and its last grid of scratch data.
The eight-grid path writes limited samples straight to the batch buffer.
The NEON panner scales, truncates, adds one, saturates to signed 16-bit and converts back to float in registers.
This removes the intermediate interleaved frames while preserving the original quantization before panning.
The ordinary path still handles short runs, changing controls and auxiliary output.

Pad now computes three ramp centers when the phase segment changes.
Each old integer offset is zero or between half the phase and the phase itself.
Subtracting it was exact, and the offset plus the half-width is exactly representable.
Subtracting that center directly removes three vector subtractions per sample between crossings.

The final build won all ten pairs on each stress song against `06bdd1f`.
With all five synth tracks set to Pad, total elapsed fell 2.60% and host CPU fell 1.47% (244 and 248).
Both Pad P99s rose. With five Pluck tracks the reductions were 3.80% and 4.92% (245 and 247).
On the default song the change was small relative to timing variation.
It won 12 of 20 pairs (242, 243, 246 and 249).
Elapsed fell 40.553 → 40.284 s (0.66%), host CPU 87.80 → 86.75 s (1.20%) and late blocks 17 → 11.
One run regressed on both totals. The repeatable gains on the two stress songs justify keeping the changes.

The earlier trials used the same control and five alternating pairs per run:

- 220 and 223 quantized all 96 Pluck samples in a separate pass. Moving conversion into the panner did better in 221 and 224.
- 225 and 228 checked trigger history after one grid and retried rejected batches every four grids.
  Run 226 retried after the usual seven-grid startup. Runs 227 and 229 combined the early check with fused conversion.
  None justified extra trigger handling. The seven-grid guard and single failure cutoff remain.
- 230 and 232 changed just the Pad centers. Predicting four phases and skipping intermediate segment checks in 231 and 233 lost all ten pairs.
- 234 and 238 tested Pad centers on the Pad song. Runs 236 and 239 tested fused conversion on the Pluck song.
  Runs 235 and 237 combined them on Demo before adding the output-gain guard and scalar remainder handling.

All times are from Vita3K. Elapsed and host CPU are totals.
Pass and percentile columns show medians. Maximum is the worst block and late counts are totals.
Run 241 alone compares against the original `cdeb598`.

| Run | Elapsed s | Host CPU s | Pass s | P50 ms | P95 ms | P99 ms | Max ms | Late | Wins |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 220 | 9.813 → 9.915 | 22.37 → 22.64 | 1.995 → 1.998 | 2.00 → 1.99 | 4.05 → 4.06 | 6.78 → 8.07 | 48.96 → 38.11 | 2 → 1 | 1 |
| 221 | 8.678 → 8.603 | 22.43 → 22.29 | 1.706 → 1.691 | 1.77 → 1.77 | 2.80 → 2.70 | 6.69 → 6.23 | 53.01 → 39.14 | 2 → 2 | 4 |
| 223 | 10.186 → 10.264 | 22.24 → 22.42 | 2.035 → 2.032 | 2.06 → 2.06 | 3.98 → 3.95 | 6.93 → 8.32 | 49.58 → 35.43 | 2 → 2 | 1 |
| 224 | 10.347 → 10.291 | 22.19 → 22.12 | 2.041 → 2.051 | 2.06 → 2.05 | 4.03 → 4.51 | 8.72 → 7.89 | 60.42 → 92.45 | 4 → 1 | 3 |
| 225 | 10.329 → 10.507 | 22.49 → 22.25 | 2.048 → 2.076 | 2.03 → 2.07 | 4.19 → 4.16 | 7.78 → 9.09 | 58.26 → 67.72 | 3 → 2 | 0 |
| 226 | 10.265 → 10.288 | 22.17 → 22.55 | 2.022 → 2.005 | 2.05 → 2.04 | 4.08 → 3.95 | 7.65 → 7.91 | 62.40 → 40.77 | 5 → 2 | 2 |
| 227 | 10.298 → 10.300 | 22.14 → 22.05 | 2.028 → 2.055 | 2.07 → 2.03 | 4.02 → 4.43 | 7.99 → 7.89 | 53.13 → 46.09 | 2 → 4 | 2 |
| 228 | 10.094 → 10.125 | 22.12 → 22.25 | 2.025 → 2.050 | 2.04 → 2.03 | 4.15 → 3.95 | 7.37 → 7.22 | 52.82 → 43.04 | 3 → 3 | 3 |
| 229 | 10.114 → 10.039 | 21.89 → 21.90 | 2.016 → 2.025 | 1.98 → 1.97 | 3.97 → 3.85 | 7.16 → 7.57 | 52.76 → 46.49 | 6 → 4 | 3 |
| 230 | 10.004 → 9.981 | 22.52 → 22.09 | 2.024 → 1.996 | 2.03 → 2.02 | 3.79 → 3.68 | 8.43 → 7.61 | 51.13 → 43.16 | 3 → 3 | 4 |
| 231 | 10.233 → 10.510 | 22.42 → 23.13 | 2.015 → 2.075 | 2.04 → 2.08 | 4.32 → 4.48 | 7.93 → 7.06 | 60.17 → 53.00 | 4 → 4 | 0 |
| 232 | 10.043 → 9.935 | 22.17 → 21.95 | 2.015 → 1.990 | 2.04 → 2.02 | 4.30 → 3.96 | 7.67 → 6.88 | 52.16 → 45.62 | 3 → 2 | 4 |
| 233 | 8.668 → 8.926 | 22.04 → 22.46 | 1.715 → 1.767 | 1.79 → 1.84 | 2.90 → 3.07 | 6.67 → 6.62 | 43.02 → 42.17 | 1 → 1 | 0 |
| 234 | 10.739 → 10.578 | 23.79 → 22.95 | 2.034 → 1.986 | 2.21 → 2.16 | 3.83 → 3.56 | 6.03 → 6.22 | 60.52 → 35.31 | 1 → 4 | 4 |
| 235 | 8.959 → 8.905 | 20.20 → 19.54 | 1.802 → 1.819 | 1.91 → 1.89 | 3.08 → 3.11 | 6.23 → 6.96 | 47.81 → 42.58 | 3 → 1 | 4 |
| 236 | 12.275 → 12.103 | 27.44 → 26.28 | 2.548 → 2.540 | 2.58 → 2.50 | 5.29 → 5.58 | 8.42 → 8.32 | 41.47 → 32.83 | 7 → 5 | 5 |
| 237 | 13.959 → 13.804 | 21.00 → 21.27 | 2.776 → 2.803 | 2.62 → 2.58 | 6.04 → 6.15 | 10.65 → 10.62 | 96.11 → 48.01 | 9 → 9 | 4 |
| 238 | 9.470 → 9.178 | 25.18 → 24.27 | 1.846 → 1.781 | 2.03 → 1.97 | 2.94 → 2.96 | 3.82 → 3.81 | 39.64 → 37.96 | 2 → 1 | 5 |
| 239 | 11.466 → 11.135 | 25.20 → 23.53 | 2.340 → 2.256 | 2.38 → 2.31 | 4.32 → 4.37 | 7.24 → 6.99 | 56.36 → 44.96 | 4 → 4 | 5 |
| 241 | 69.291 → 10.243 | 73.18 → 21.03 | 13.822 → 2.062 | 16.24 → 2.00 | 24.37 → 4.20 | 28.02 → 8.57 | 63.11 → 47.46 | 675 → 2 | 5 |
| 242 | 10.792 → 10.668 | 23.01 → 22.72 | 2.091 → 2.119 | 2.10 → 2.09 | 4.27 → 4.45 | 7.71 → 8.46 | 43.92 → 36.71 | 5 → 3 | 4 |
| 243 | 10.916 → 10.939 | 22.30 → 22.64 | 2.176 → 2.179 | 2.15 → 2.15 | 4.57 → 4.46 | 8.34 → 8.28 | 52.37 → 41.58 | 6 → 3 | 1 |
| 244 | 11.097 → 10.892 | 26.26 → 26.25 | 2.254 → 2.212 | 2.39 → 2.32 | 4.06 → 4.00 | 5.39 → 5.70 | 49.59 → 51.08 | 5 → 3 | 5 |
| 245 | 11.336 → 10.906 | 26.29 → 25.00 | 2.260 → 2.150 | 2.34 → 2.26 | 4.16 → 4.18 | 6.37 → 6.03 | 55.15 → 48.50 | 5 → 3 | 5 |
| 246 | 10.661 → 10.607 | 22.90 → 22.37 | 2.192 → 2.183 | 2.10 → 2.10 | 4.23 → 4.22 | 7.73 → 7.48 | 92.49 → 49.25 | 4 → 3 | 2 |
| 247 | 11.511 → 11.073 | 24.09 → 22.90 | 2.289 → 2.221 | 2.40 → 2.27 | 4.25 → 4.27 | 6.91 → 7.04 | 54.46 → 42.86 | 4 → 3 | 5 |
| 248 | 9.383 → 9.057 | 23.44 → 22.72 | 1.839 → 1.783 | 2.01 → 1.95 | 2.83 → 2.77 | 3.42 → 3.51 | 47.89 → 33.32 | 4 → 2 | 5 |
| 249 | 8.183 → 8.071 | 19.59 → 19.02 | 1.642 → 1.631 | 1.71 → 1.66 | 2.61 → 2.59 | 6.04 → 5.84 | 42.61 → 43.96 | 2 → 2 | 5 |

All 126,000 paired blocks in the table matched byte for byte.
Each run passed 24 oscillator comparisons, ten CPU renders and five master checks.
The separate ARM stress run 240 matched 10,480 callbacks and all 25 MIDI clocks.
The Cortex-A9 QEMU checks compared 240,000 Pad blocks per variant and 1,769,472 panned samples against scalar quantization.
The native Demo, edits and pressure outputs and state matched the previous fixtures.
Both host targets passed, including 166 app tests with changing pan and master peak comparisons in `pluck_batch_releases`.

Run 241 measured 6.76× against the original with 71.26% lower host CPU.
The earlier 7.27× run was a different session. The paired comparisons above isolate the incremental change.
Dispatch occupied 9.070617 s of 10.243293 s. The remaining 1.172676 s alone exceeded the 0.692911 s budget for 100×.
Removing all dispatch time while keeping that remainder fixed would cap this comparison at 59.09×.
This is a limit on voice-only improvements under those conditions, not an engine-wide floor.

### Safe playback and contention on 5f8a6e2

A clean normal build took 126.27 s. The local `build/vita/TwillStudio-span-5f8a6e2.vpk` is 3,738,778 bytes.
SHA-256 is `79ad8880331143cd15777ba5c34d6d0c8593d13ac50f5274891c63bfaa63d63a`.
The copy matched the clean build. Archive, revision, title `TWIL00001` and NEON checks passed.
Warmup and Dev were off. No Dev controller, libsodium or SceNet linkage was present.

| Vita3K trial | Late renders | Empty callbacks | Matched / silent / skipped chunks |
| --- | --- | --- | --- |
| 60.340 s | 2 | 0/2,970 | 11,314 / 0 / 0 |
| Five fresh launches of 06bdd1f | 7 | 2/2,162 | 5,890 / 0 / 0 |
| Five fresh launches of 5f8a6e2 | 6 | 0/2,195 | 5,890 / 0 / 0 |
| Ten-minute test of 5f8a6e2 | 244 | 6/28,060 | 111,593 / 139 / 103 |
| Concurrent renders, 06bdd1f | 958 | 312/5,393 | 19,368 / 1,356 / 138 |
| Concurrent renders, 5f8a6e2 | 961 | 247/5,290 | 18,726 / 2,046 / 150 |

The ten-minute test failed continuity. The host recording spanned 595.903 s of sound with 84 quiet runs totaling 741.33 ms.
The longest lasted 42.67 ms. The six empty 1,024-frame blocks account for at most 128 ms of that silence.
All complete 256-frame chunks were classified against the one-block phase reference.
The host one-minute load average was 23.91 shortly after the test. The emulator tests did not control other host workloads.

The first concurrent trial (251) recorded 54/1,061 empty callbacks in the new build.
The entire control capture was silent, so it could not support a comparison.
Trial 253 held the emulated Start button for 500 ms and completed five alternating 22-second pairs.
All ten launches primed three slots. The new build had fewer empty callbacks in only two pairs.
One new-build capture contained 1,201 silent chunks despite only 47 empty callbacks.
Neither build sustained uninterrupted playback. These tests do not establish a reliability improvement.

A separate repeat of the original comparison under high host load (252) measured 5.26× elapsed and 73.95% less host CPU.
It matched another 4,500 blocks, 24 oscillators, ten CPU renders and five masters.

| Run | Elapsed s | Host CPU s | Pass s | P50 ms | P95 ms | P99 ms | Max ms | Late | Wins |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 252 | 152.681 → 29.012 | 104.58 → 27.24 | 29.613 → 5.633 | 30.61 → 5.14 | 68.41 → 13.90 | 89.56 → 25.44 | 255.07 → 126.40 | 3356 → 92 | 5 |

The measurements are in `.tmp/vita/span-neon/` under `run222.log`, `next49.log` through `next54.log`,
`live250.log`, `open250.log`, `long250.log`, `run252.log` and `duel253.log`.
The normal package remains local. No physical measurement was made.

### Earlier single-thread experiments

The initial limiter and settings-copy changes did not produce a repeatable whole-song speedup. The original engine was `d8b819a` for this comparison.

The Vita3K offline fixture rendered the eight-bar default song, including 13 resolved factory sample files, from the first frame. Each pass produced 921,600 stereo frames in 900 blocks of 1,024 at 48 kHz. Render timings exclude project setup, sample decoding, output comparison and disk writes. Each block has a 21.33 ms live deadline. This offline experiment measures rendering without the UI or SDL audio device.

Two series launched stock, candidate, candidate and stock VPKs in that order. Each launch rendered twice. The candidate kept the minimum limiter gain across frames and moved the 16 kit-slot settings out of the per-voice settings copy. The instrumented profiler ran separately. All four saved outputs in the first series had SHA-256 `ffc5ee399fa8596c76ebcd0316ddd6e7cc64be1bd2b829d9090b8bae7fc2053b`.

| Whole-song measurement                  | Stock         | Candidate     |
| --------------------------------------- | ------------- | ------------- |
| Median elapsed render time, 8 passes    | 19.87 s       | 21.35 s       |
| Elapsed range                           | 13.74–26.49 s | 17.79–31.65 s |
| Blocks over the live deadline           | 3,624 / 7,200 | 3,997 / 7,200 |
| Median emulator game-thread CPU, 4 runs | 17.64 s       | 17.58 s       |

Game-thread CPU comes from Linux `schedstat` at the start and end of each passage. It includes in-memory output handling. The elapsed ranges overlap. The CPU difference is smaller than the run-to-run variation.

The diagnostic sampled one in 31 engine grid positions. Its share of measured stage time was 47.8% pluck, 17.9% chords, 11.9% pad, 4.1% bass, 3.2% drums and 2.9% lead. Scheduling took 2.4%, MIDI and automation 0.9%, voice preparation 2.1%, mixing 1.4%, effect returns 1.3%, and master output and metering 4.1%. These are elapsed-time samples with timer overhead. They exclude callback setup and teardown. Even zero-cost pluck processing would yield only about 1.9× if the other measured work stayed unchanged. This bounds that optimization alone.

Moving the plucked string's random state lookup outside its sample loop preserved every tested sample. It gave overlapping render ranges (19.18–21.24 s original, 18.67–21.37 s changed). Adding one render worker took 28.55 s against 25.36 s with none in a single paired test. The guest floating-point register already had flush-to-zero enabled. None of these trials establishes a minimum possible render time.

The physical Vita's separate 2,048-frame live diagnostic missed 305 of 307 measured deadlines. No physical Vita result has been obtained for these offline candidates. Local raw evidence is under `.tmp/vita3k/perf-*`. The candidate source diff is `.tmp/vita/perf-final-candidate.patch`.

## Verification log

| Step ID | Commit or artifact | Command or device procedure | Result and evidence |
| ------- | ------------------ | --------------------------- | ------------------- |
| Baseline sources | `7a22c71` | Inspected the CMake files, SDL2 adapter, and upstream sources linked above. | The reuse path and platform differences are documented. |
| SDK-01 | VitaSDK 2026.08 image pinned in ADR 0001 | `arm-vita-eabi-g++ --version`, `command -v vita-pack-vpk`, `arm-vita-eabi-pkg-config --modversion sdl2` | GCC 15.2.0 and SDL2 2.32.8. The packer resolves inside the image. |
| SDK-02 | VitaSDK samples `fe8fbef570f3280586c0c20157146e3faefb2181` | Built `hello_world` with CMake and inspected `hello_world.vpk` with `unzip -l`. | Build passed. Archive has `eboot.bin`, `sce_sys/param.sfo`, and LiveArea assets. This establishes packaging. SDK-03 uses the thread probe for guest execution. |
| SDK-04 | VitaSDK 2026.08 | Cross-linked a C++17 thread, mutex, condition-variable, and atomic probe with `-pthread`. | Both lock-free assertions passed and the output was a static ARM ELF. The emulator result appears in the SDK-03/SDK-04 entry below. |
| SDK-05 | `cc10e7f` | Ran `stdbuf -oL -eL build/host-baseline/twill_tests` on Linux x86-64. | Exit 0. 154 tests, 0 failed checks. |
| BLD-01 | VitaSDK 2026.08 | `cmake --preset vita`; checked `build/vita/CMakeCache.txt`. | Configure passed. Compiler and SDL2 package both resolve inside VitaSDK. |
| BLD-02, BLD-03 | `build/vita/twill` | `cmake --build --preset vita --parallel 8`; inspected `build.ninja`, `file`, and `readelf -d`. | Core and app linked. Static ARM ELF with no dynamic section. Build graph uses the SDK's `libSDL2.a` and `-pthread`, with no host tools or Linux audio dependencies. |
| BLD-04 | `build/vita/TwillStudio.vpk` | `unzip -t`, metadata inspection, and `sha256sum`. | Archive test passed for `eboot.bin` and `sce_sys/param.sfo`. Title `Twill Studio`, ID `TWIL00001`, SHA-256 `90e47805fdd622c34ca295d1199ffb2b2444373c3847d65b7acf720e77e99686`. This was the first, unpackaged-art build. |
| EMU-01 | Vita3K v0.2.1 `4555-d9c2be18`, updated VPK SHA-256 `bcd936714472465b5184c94333f7994deb2ba94b1c3cd38491aa7e673bc492d0` | Installed the updated VPK and ran `--frontend sdl -B OpenGL -r TWIL00001`. Sent Enter (Start). | The 960 × 544 arrangement rendered, and the playhead advanced to 2.2. The first test build accessed `app0:/`; the later storage build moved those files to `ux0:/data/TwillStudio/`. |
| SDK-03, SDK-04 | VitaSDK 2026.08 probe VPK | Installed `TWIL90001` in Vita3K and read its guest result file. | Exit 0. The guest joined the worker, woke a condition variable, and checked both atomics. |
| BLD-05, FS-01, FS-04 | Storage build `5c69694` | Booted in Vita3K, then relaunched with a missing autosave and both interruption sidecars. Edited using Circle and quit with Select + Start. | Guest log recorded 23 factory sounds in `ux0:/data/TwillStudio/`. The loader opened the backup and a subsequent edit created a new autosave and removed both sidecars. Native tests covered interrupted writes, cleanup failures, and stale backup rejection. |
| UI-01, UI-02, UI-04, UI-05 | Vita3K OpenGL frontend | Used Select + Right to step through the four views, Select + Square for settings, and Select + Start to quit. | All four views rendered at 960 × 544 with readable labels, settings opened, and the guest exited cleanly. |
| FS-03, FS-06, FS-08, AUD-01 | Stereo test and layered SFZ fixtures | Loaded a host-built project using `samples/Reference.wav`, saved on Vita3K, and reopened the file with the host project parser. Recorded only the Vita3K output stream. Exported a WAV and inspected it with `ffprobe`. | Relative reference survived. Guest audio measured 440 Hz left and 660 Hz right. Export was 5 s, stereo signed 16-bit PCM at 48 kHz. A separate preset loaded a Vita-qualified SFZ include and displayed two zones. |
| AUD-04, AUD-06 | Layered stress fixture | Booted and loaded the preset in the background, changed the mixer while playing, stopped, and quit. | Fixture loaded and an edited autosave was written. MIDI, microphone capture, and touch are disabled on this build. Audio stress timing is tracked separately. |
| FS-02, FS-07 | Bounded sample build | Acquired the sample browser via Cross, selected a 180-second stereo FLAC, then went up to `ux0:/`. | The browser reported `Not enough sample memory`, kept `Reference.wav` selected in the project, and stopped parent navigation at the Vita mount. Host regression distinguished retained memory and working memory limits. |
| AUD-03, heavier workload | Seven-track `Vita stress` on Vita3K, OpenGL | Played synths, layered stereo samples and effects while paging and editing. | This fixture missed audio deadlines under shared host load. A tuned run still logged 42 late blocks. The fixture is outside the qualified workload. |
| AUD-03, qualified workload | Four-track fixture on Vita3K, OpenGL, Safe 2048 frames | Played, scrolled and edited the mixer. Compared the About counter before and after a warm window and captured 16 s of the app's stereo output. | Late count stayed at 1 after the startup transient. The end view showed 33% load and recent peaks of 66%. The longest captured stereo-zero span was 5.34 ms, below a 42.67 ms buffer. |
| UI-03, FS-05, AUD-02 | Vita3K tone fixture | Used the D-pad and face buttons to edit, save and browse. Played from the cursor with both shoulder chords. Set Low in the menu, quit, and relaunched. | Named save reopened on the host. A later guest launch granted the persisted Low setting of 1024 frames; Safe granted 2048. |
| AUD-05 | Vita3K process pause/resume | Sent `SIGSTOP` and `SIGCONT` to the emulator while playing and while stopped. Then quit using Select + Start. | Playhead advanced from 1.2 to 1.4 after resume, and controls and saved project remained usable. This is an emulator process test. |
| FS-06, FS-07 | `24f0d9e` | Tried an 18,048,078-byte WAV directly and as one zone of a preset in Vita3K. Reproduced the project-switch failure in a native regression. | Both file-limit selections reported the limit without replacing the current sound. After the old project's samples were reclaimed, the next project became audible without another edit or transport restart. |
| FS-06, FS-07 | `194f9ba` | Tried an SFZ whose valid include exceeded 16 MiB. Checked the preset, the error, and retry with a valid-size include in the native regression. | Vita3K rejected the whole preset and left the selected two-zone preset intact. The regression failed against the earlier loader and passed with the correction. |
| REL-01 | Final sample and voice budgets | `ctest --test-dir build/host-baseline --output-on-failure --verbose` | Exit 0. 157 app/core tests and the separate Vita storage integration test passed. Isolated mutations reproduced overlap, partial preset acceptance, capacity undercounting, extra voice rendering, and failure to retry after reclaim. |
| REL-02, REL-04 | Clean local checkout `194f9ba` | Ran the documented pinned Docker build and archive checks. Inspected VPK metadata and verified the host-generated one-page PDF was embedded. | Archive check passed. The VPK contains `eboot.bin`, icon and LiveArea assets, notices, and the cheat sheet. Title `TWIL00001`, package version `00.09`, SHA-256 `88405ba37f6e9e5e7c6dc369043cd8821af932e5c3eb12b000e2f863cb8e89b7`. |
| REL-03 | Exact VPK from `194f9ba` | Installed the archive into a fresh Vita3K profile, then over a prior installation in another profile. Compared the installed executable with the VPK. Played, edited, saved, paused and resumed, and exported WAV. | Fresh install provisioned 23 samples. The update preserved the prior project, sample, and settings byte-for-byte before app edits. Updated app reopened the named project and wrote a 5 s stereo 48 kHz WAV. |
| REL-05 | Local workflow check | Ran `actionlint .github/workflows/build.yml`, the pinned build command, and both archive checks. Removed the PDF from a scratch copy to test the guard. | Lint and package checks passed. The missing PDF returned exit 11. The configured artifact is `TwillStudio-vita`; no hosted upload was run. |

## Capacity follow-up

- Inspected the Vita object with `arm-vita-eabi-objdump`. The platform returns a 64-voice pool and zero for the separate synth cap. Zero disables that cap.
- Vita3K opened the shared Low and Safe audio options at 512 and 1024 frames. The earlier audio benchmark used different settings.
- Vita3K loaded a preset with four 17,280,092-byte WAVs. The Sound view reported 34 MiB of sample data loaded. A preset with a 3 GiB sparse zone was rejected before reading the zone and left the loaded preset intact.
- The full host suite still passed 157 app/core tests and the storage integration test. The preset regressions distinguish retryable capacity failures, including text-parsing workspace, from missing samples.
- A 750,000-region SFZ exhausted the Vita3K guest heap and stopped the build without allocation recovery. With recovery enabled, the same preset reported `Out of memory`, the original preset stayed selected, and Twill quit cleanly. The VitaSDK allocation probe also caught a failed 512 MiB allocation.
