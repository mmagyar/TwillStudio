# Testing on a physical PS Vita

This guide describes how to deploy and benchmark Twill Studio on the homebrew-enabled physical Vita available on the private LAN.
Use it for timing requirements that must be measured on hardware.
The [port plan](PS-VITA-PORT.md) records hardware measurements and the [build instructions](../BUILDING.md) cover VitaSDK builds.

## Current device connection

The device is reachable at `192.168.100.30`.
Replace this address in the helper scripts if the device address changes.
The FTP server listens on port `1337` with `ux0:/` as its root.
The command bridge listens on TCP port `1338`.
Send one newline-terminated command per connection and read one response line.
The title ID for normal builds is `TWIL00001`.

Use `curl --noproxy '*'` for FTP access.
A proxy can intercept the private LAN address and break transfers.
Verify access before building or deploying:

```sh
curl --noproxy '*' -fsS --connect-timeout 5 --max-time 30 \
  ftp://192.168.100.30:1337/ux0:/data/TwillStudio/log.txt | head -5
```

The session helper functions live in `.tmp/vita37/physical/common.ts`.
They provide FTP get, put, recursive upload and download, SHA-256 verification, and the TCP command client.
`.tmp` is untracked and may be absent in a fresh checkout.
If it is absent, recreate the helper or use the protocol below directly.

The command bridge supports these commands:

| Command | Successful response | Meaning |
| --- | --- | --- |
| `quit TWIL00001` | `Quit.` | Ask the running title to exit. |
| `promote ux0:/data/vita20-deploy/<label>` | `Promoted.` | Replace the installed title files from a staged directory. |
| `launch TWIL00001` | `Launched.` | Launch the installed title. |

After `quit`, wait about 500 ms and retry up to 20 seconds.
A response beginning with `Error` means the title is not running.
Do not open concurrent commands to the bridge.

## Back up and restore the original app

Back up the installed app and its user data before the first scratch deployment:

```sh
bun .tmp/vita37/physical/backup.ts
```

The backup stores `ux0:/app/TWIL00001` under `.tmp/vita37/physical/backup/app` and stores `log.txt`, `settings.txt` and `autosave.twill` under `backup/data`.
The original installed `eboot.bin` has SHA-256:

```text
1122660c5b7caf610537b9de5769ce4d3712746e7dd813d66eefbaee99ab535b
```

The session also keeps an extracted copy of the original installed app in `.tmp/vita20/stage/original`.
Restore the original app after every scratch launch, including when a launch or benchmark fails.
To deploy a VPK or restore directory, follow these steps:

1. Unzip the VPK into a local staging directory.
2. Upload every file to `ux0:/data/vita20-deploy/<label>` over FTP.
3. Download the staged `eboot.bin` and verify that its SHA-256 equals the local staged `eboot.bin`.
4. Send `promote ux0:/data/vita20-deploy/<label>` and require the response `Promoted.`.
5. After the test, quit the title, deploy `.tmp/vita20/stage/original` through the same verified steps, and download `ux0:/app/TWIL00001/eboot.bin` to confirm the original hash.

For a scratch comparison harness that logs `bench done`, use `.tmp/vita20/run-cand-debug.ts` for a single launch:



```sh
bun .tmp/vita20/run-cand-debug.ts <label> <path/to/TwillStudio.vpk>
```

The helper clears `ux0:/data/TwillStudio/log.txt`, stages the VPK, verifies and promotes it, launches `TWIL00001`, waits for `bench done`, saves the full device log to `.tmp/vita20/runs/<label>.log`, quits the title, restores the original app, and verifies the restored `eboot.bin` hash.
It prints `label restored original` only after verification succeeds.
If the helper exits before restoring, restore explicitly with `.tmp/vita20/stage/original` or:

```sh
bun /tmp/opencode/restore-vita20-orig.ts
```

## Run the performance benchmark

Open **Main menu → Performance benchmark** on the Vita with playback stopped.
Choose **Normal** or **Stress** and **Low** or **Safe** with Left/Right.
The buffer selection applies only to the benchmark.
The benchmark runs at the **Engine rate** chosen in Settings and reports it as `engine_hz`. Both tests convert to 48 kHz output, so every rate covers the same 8.192 seconds.
It always uses the default voice limit, so results stay comparable.
On a [paired Dev build](../BUILDING.md#vita-dev-diagnostics), use the existing `watch` and `stop` commands to monitor or cancel a menu run.
Press **Circle** or **Start** to stop. The original editor, undo history and audio preference stay in place.

- **Offline render** processes 393,216 output frames (8.192 seconds at 48 kHz) without waiting for the device. Read `elapsed_us`, `realtime_x` and `late/renders`.
- **Live playback stress** plays the same passage through the device. The arrangement scrolls one bar and track one pans back and forth every 12,288 output frames. Read `late/renders` and `empty/callbacks` separately. Low renders directly. Safe renders ahead, so a late render can still reach a full output callback.
- **Run both** starts each test with a fresh engine and writes both rows to one report.

Live rows with `script=scroll-pan-v2` draw what the app draws during playback: the playhead at up to 30 frames a second, and the top bar when a readout changes.
`scroll-pan-v1` redrew the top bar and the hint bar on every frame, so its live rows cannot be paired with v2 rows.
Offline rows have `script=none` and keep the same drawing in both versions.
Saved stress levels stay readable. Recalibrate on a v2 baseline because less drawing can change which level is late.

### Freeze a baseline for another ticket

1. On the baseline build choose the buffer mode and run **Calibrate stress**. It starts at one track and adds a track after a clean passage. A late render triggers a repeat at that level. Two consecutive live passages with late renders save that level. Each part plays overlapping dyads through two detuned sample layers, a filter, drive and effects sends.
2. Require **Saved Stress N** before freezing the baseline. If calibration stops or fails, retry it. Keep `benchmarks/stress-v1-safe.txt` or `benchmarks/stress-v1-low.txt` with the reports. The single digit is the track count. If no level through eight qualifies, the previous file stays intact. A missing or invalid file selects level one. Record the displayed level.
3. Choose **Stress** and **Run both** at least twice. Install the candidate with the same data folder, or copy the saved level into its benchmarks folder before launch. Select the same mode, verify the level and repeat **Run both** without recalibrating.
4. Copy `ux0:/data/TwillStudio/benchmarks/run-*.txt` from the device. Dev builds use `ux0:/data/TwillDev/`. Each line contains space-separated `key=value` fields. Attach the raw reports and both revisions to the optimization ticket. Builds without Git metadata use the compile date and time as the build identifier.
5. Pair only complete, non-calibration rows from the same device with matching workload version, level, tracks, script and action count, duration, clock, worker count, rates, mode, block size and queue depth. A missed action window marks the pass incomplete. Repeat it with the same settings. Compare each test separately. Report both counts and denominators side by side. For equal render totals, late reduction is `100 × (baseline late − candidate late) / baseline late`. For different output totals, compare empty fractions. For example, 12/384 to 9/384 is a 25% reduction. **Zero baseline late blocks give insufficient evidence of a reduction.** Report absolute counts when the baseline is zero.

### Physical Vita repeatability check

The Release runner at `6d2e582` ran twice per setting on the same Vita at 333 MHz.
A scratch build selected menu actions automatically and used an isolated data folder.
The VPK SHA-256 was `209fd208b2cc38bda2521db3eaed15a7973a8f35d6c52d008bd2bad733ef4e6a`.
Each run processed 8.192 seconds at 48 kHz. Live runs applied 32 `scroll-pan-v1` actions.
Safe used 1,024-frame blocks and three queued blocks. Low used 512-frame blocks with direct output.

| Workload         | Metric                | Run 1     | Run 2     |
| ---------------- | --------------------- | --------- | --------- |
| Normal Safe      | Offline speed         | 2.858×    | 2.620×    |
| Normal Safe      | Offline late          | 1/384     | 1/384     |
| Normal Safe      | Live late             | 0/384     | 0/384     |
| Normal Safe      | Empty callbacks       | 0/384     | 0/384     |
| Stress 3 Safe    | Offline speed         | 1.187×    | 1.187×    |
| Stress 3 Safe    | Offline late          | 7/384     | 4/384     |
| Stress 3 Safe    | Live late             | 243/384   | 240/384   |
| Stress 3 Safe    | Empty callbacks       | 9/393     | 8/392     |
| Stress 2 Low     | Offline speed         | 0.940×    | 0.940×    |
| Stress 2 Low     | Offline late          | 651/768   | 651/768   |
| Stress 2 Low     | Live late             | 651/768   | 651/768   |
| Stress 2 Low     | Empty callbacks       | 0/768     | 0/768     |

Calibration saved Safe level 3 after 240 and 243 late renders and Low level 2 after 651 and 651.
The table shows same-build variation. Low has no queue to run empty, so zero empty callbacks there cannot establish uninterrupted sound.

### Register a compiled workload

Add an entry after Stress in `presets` in [Benchmark.cpp](../src/app/Benchmark.cpp).
Give it a stable version, a project builder and a versioned action function.
Follow [BenchmarkProjects.cpp](../src/app/BenchmarkProjects.cpp) to populate a fresh editor and submit the initial snapshot.
Declare the builder as a friend in [App.h](../src/app/App.h) to access the sample caches and `sync_engine()`.
The runner passes level zero to custom builders and calls the live action with a zero-based step.
Bump the workload version when the project changes.
Bump the script version when the actions or the drawing during a live run change.
Compile the same entry into both builds.
Use these measurements for [hardware comparisons](https://github.com/mmagyar/TwillStudio/issues/9).
Run [deterministic checks](https://github.com/mmagyar/TwillStudio/issues/31) and [sustained qualification](https://github.com/mmagyar/TwillStudio/issues/25) separately.

## Build scratch comparison VPKs

For instrumented engine comparisons, use a scratch copy of the source tree and add the temporary benchmark harness.
Do not commit `CompareBench.h` or the `main.cpp` benchmark hook to the production branch.

Copy the harness from the base tree used for this session:

```sh
cp .tmp/vita37/base/src/engine/CompareBench.h <scratch>/src/engine/CompareBench.h
cp .tmp/vita37/base/src/platform/sdl2/main.cpp <scratch>/src/platform/sdl2/main.cpp
```

The harness must keep these settings:

- Both scenario loops run exactly five passes with `for (int pass = 0; pass < 5; ++pass)`.
- Both `Engine` instances call `start_workers(2, nullptr, nullptr, true)`.
- Demo renders 900 callbacks of 1,024 frames at 48 kHz.
- Dense renders 76,800 frames in 768-frame blocks with 8 voices.
- Dry renders 76,800 frames in 768-frame blocks with 16 sampler voices.
- The expected audio hashes are:

| Scenario | Expected FNV-1a hash |
| --- | --- |
| Demo | `4d74ba52c0451291` |
| Dense | `678f084cb9fa75f8` |
| Dry | `a3b997f11b1cc81f` |

Build each scratch tree with the pinned VitaSDK container:

```sh
docker run --rm --user "$(id -u):$(id -g)" -v "$PWD:/workspace" -w /workspace \
  vitasdk/vitasdk@sha256:670d6569aac2e316195372568adde3a9ce2d84aae600167321dbfab4fa7993de \
  sh -ec 'cmake --preset vita && cmake --build --preset vita'
```

The VPK is written to `build/vita/TwillStudio.vpk`.
Check the archive and record its SHA-256:

```sh
unzip -t build/vita/TwillStudio.vpk
sha256sum build/vita/TwillStudio.vpk
```

Existing scratch artifacts from this session are `.tmp/vita37/base/build/vita/TwillStudio.vpk` for base `edfa3cb` and `.tmp/vita20/final/build/vita/TwillStudio.vpk` for the final candidate.
The base VPK SHA-256 was `d081fdc24e14b477db73ac09b3e0c8dfcaeeff42755503c8ea579ccd98e34e33`.
The final candidate VPK SHA-256 was `e536696027a87aee1e06f1f1a7d4b4f9c42e35643b3580cb87c5603f06d08244`.
Rebuild the candidate from the exact branch head before reporting new measurements.

Release Vita builds enable LTO.
If an inline-assembly build fails with `Neon double or quad precision register expected -- vtrn.16 d20,s12`, use the ARM `%P` operand modifier so the compiler emits D-register names for the transposed 64-bit lanes.

## Read and validate scratch comparison logs

Each pass of the temporary comparison harness writes a line to `ux0:/data/TwillStudio/log.txt`.
The session output format is:

```text
bench demo pass 0 total_us 6685821 wall_us 6907793 first_us 2595801 second_us 4090020 p50_us 7873 p95_us 9843 p99_us 10073 max_us 10681 late 0 hash 4d74ba52c0451291
bench dense pass 0 total_us 383538 p50_us 3818 p95_us 3969 p99_us 4365 late 0 hash 678f084cb9fa75f8
bench dry pass 0 total_us 212879 p50_us 2121 p95_us 2184 p99_us 2407 late 0 hash a3b997f11b1cc81f
bench done
```

A valid launch has five passes numbered `0` through `4` for each of `demo`, `dense` and `dry`, ends with `bench done`, and matches every expected hash.
Treat a missing pass, a timeout, an unexpected hash, or a log without `bench done` as a failed launch.
The helper waits up to 300 seconds per launch and fails if the log stops growing.
Clear `log.txt` before each launch so an old marker cannot hide a failed run.

## Run the paired physical comparison

Use the same harness code and build command for base and candidate.
Run five alternating pairs of fresh launches so launch order does not bias the comparison:

```text
pair 0: base, candidate
pair 1: candidate, base
pair 2: base, candidate
pair 3: candidate, base
pair 4: base, candidate
```

Save each launch log under a distinct label such as `.tmp/vita20/runs/final0-base.log` and `.tmp/vita20/runs/final0-cand.log`.
For each scenario, take the median of the five `total_us` values in each launch, then take the median of the five base launch medians and the five candidate launch medians.
The requirement is a candidate Demo median at least 20% lower than the base median, with all 150 passes matching the expected hashes.

In this session the final five-pair run produced:

| Scenario | Base median | Candidate median | Reduction |
| --- | ---: | ---: | ---: |
| Default Demo | 8,582.4 ms | 6,680.5 ms | 22.16% |
| Dense voices | 525.6 ms | 382.7 ms | 27.19% |
| Dry mix | 340.8 ms | 212.3 ms | 37.70% |

All 150 passes matched the expected hashes and reported zero late passes.
The scratch scripts `/tmp/opencode/vita20-run-final-pairs.sh` and `/tmp/opencode/analyze-final-pairs.py` show the exact loop and aggregation used for this run.

## All-Pluck full-song comparison

The declared target for this comparison is the physical PS Vita 1000 reported by `sceKernelGetModel()` as `0x10000`, connected at `192.168.100.30`.
Baseline revision `70d255954b1db7a42ff9cf39635d29a07e5e9865` and candidate revision `af96bd78e3d3c8e4b6e66fe22f3d403332e7a63d` were built as Release VPKs with the pinned VitaSDK image `vitasdk/vitasdk@sha256:670d6569aac2e316195372568adde3a9ce2d84aae600167321dbfab4fa7993de` (GCC 15.2.0, SDL2 2.32.8):

```sh
docker run --rm --user "$(id -u):$(id -g)" -v "$PWD:/workspace" -w /workspace \
  vitasdk/vitasdk@sha256:670d6569aac2e316195372568adde3a9ce2d84aae600167321dbfab4fa7993de \
  sh -ec 'cmake --preset vita && cmake --build --preset vita'
```

The `vita` preset sets `CMAKE_BUILD_TYPE=Release` and `TWILL_HANDHELD=ON`; the recorded compiler flags are `-O3 -DNDEBUG -std=c++17 -mcpu=cortex-a9 -fno-math-errno -flto=auto`.
Both scratch trees embedded the same temporary full-song harness (`PluckSongBench.h` plus the `PluckSongFixture.inc` generated from `tests/perf/fixtures/02/pluck-song.twill` and the `main.cpp` hook); the harness files stay outside committed source.
The measured package hashes are:

| Build | Revision | VPK SHA-256 |
| --- | --- | --- |
| Baseline | `70d255954b1db7a42ff9cf39635d29a07e5e9865` | `39b68bf83ee663cf05fd66d2243a8898e09da20590673c393190955916f8cd30` |
| Candidate | `af96bd78e3d3c8e4b6e66fe22f3d403332e7a63d` | `66b90e0f6179a7eb38925109703c23b7eecbddc1da6673f0ab927d01674caa3e` |

Each launch renders the frozen six-track all-Pluck arrangement once: the harness creates a fresh project, engine and snapshot, calls `locate(0)` and `play()`, and renders 921,600 frames in 900 blocks of 1,024 frames at 48 kHz stereo.
That fresh launch resets song state for every render.
The engine uses `start_workers(2, nullptr, nullptr, true)`; every launch logs `workers 2 block 1024`.
Every launch logged the same clock and power state: `model 0x10000 arm_mhz 333 bus_mhz 222 gpu_mhz 111 charging 0 battery 90`.
The runner fails on any changed clock, charging, worker or block setting, on any missing or duplicate result, on a hash other than `da608401c403347a`, or on a track count or nonzero track count other than 6.
It also restores the original app after every launch and verifies the original `eboot.bin` SHA-256 `1122660c5b7caf610537b9de5769ce4d3712746e7dd813d66eefbaee99ab535b`.

Run the complete two-session protocol with one command from the repository root:

```sh
bun tools/vita-pluck-song-pairs.ts \
  --base /tmp/opencode/vita36/base/build/vita/TwillStudio.vpk \
  --candidate /tmp/opencode/vita36/final-cand/build/vita/TwillStudio.vpk \
  --base-revision 70d255954b1db7a42ff9cf39635d29a07e5e9865 \
  --candidate-revision af96bd78e3d3c8e4b6e66fe22f3d403332e7a63d \
  --label pluck36 \
  --out .tmp/vita36/hardware-pluck36
```

The command warms up both builds once per session (those four renders are excluded from the medians), then runs five fresh-launch pairs per session.
Session one starts the pairs `base, candidate`; each pair reverses the starting order, so pair 0 is `base, candidate`, pair 1 is `candidate, base`, and so on.
Session two reverses the starting order again, starting with `candidate, base`.
The command writes `summary.json` and every device log under `--out`, prints all ten pairs, and exits nonzero when the median candidate/base ratio exceeds `0.70`.

The recorded run produced these ten pairs; every line had hash `da608401c403347a` for both builds:

| Session | Pair | First build | Baseline total (us) | Candidate total (us) | Candidate / baseline |
| --- | ---: | --- | ---: | ---: | ---: |
| 1 | 0 | base | 9,759,750 | 6,727,791 | 0.68934 |
| 1 | 1 | candidate | 9,748,878 | 6,730,924 | 0.69043 |
| 1 | 2 | base | 9,760,652 | 6,727,971 | 0.68930 |
| 1 | 3 | candidate | 9,735,197 | 6,729,437 | 0.69125 |
| 1 | 4 | base | 9,746,705 | 6,724,637 | 0.68994 |
| 2 | 0 | candidate | 9,735,840 | 6,726,058 | 0.69086 |
| 2 | 1 | base | 9,741,106 | 6,731,906 | 0.69108 |
| 2 | 2 | candidate | 9,759,330 | 6,730,216 | 0.68962 |
| 2 | 3 | base | 9,755,897 | 6,732,039 | 0.69005 |
| 2 | 4 | candidate | 9,755,940 | 6,728,256 | 0.68966 |

The per-session paired ratios clear the acceptance criterion independently:

| Session | Median paired ratio | Baseline median (us) | Candidate median (us) | Ratio of medians |
| --- | ---: | ---: | ---: | ---: |
| 1 | 0.68994 | 9,748,878 | 6,727,971 | 0.69013 |
| 2 | 0.69005 | 9,755,897 | 6,730,216 | 0.68986 |

Across all ten pairs the median paired ratio is `0.68999`; the ten-pair median is `9,752,387.5 us` for baseline and `6,728,846.5 us` for candidate, a ratio of medians of `0.68997` and a `31.0%` reduction.
Both sessions meet the `<= 0.70` requirement, and all ten pair hashes match the frozen full-song digest `da608401c403347a`.
Local evidence is the saved runner output and `summary.json` under `.tmp/vita36/hardware-pluck36`.

## Avoid common mistakes

- Vita3K runs are not hardware runs.
  The scripts invoked by `/tmp/opencode/run-vita37.sh` use the emulator and save logs under `.tmp/vita37/runs`.
  Use the physical device at `192.168.100.30` and `.tmp/vita20/runs` for the physical requirement.
- Keep the benchmark at two helpers.
  Do not change `start_workers(2)` to three workers for the requirement measurement.
- Restore the original app after every launch.
  Verify the downloaded `eboot.bin` hash instead of relying on the `promoted` response alone.
- Keep the temporary comparison harness out of committed source.
  Rebuild the final candidate VPK after any branch edit, and verify that the VPK contains the intended commit and harness.
- Run the host performance checks separately from the physical run.
  The branch requires `./tools/perf check 01`, `./tools/perf selfcheck` and `./tools/perf verify 01`; those checks do not exercise the Vita device.
