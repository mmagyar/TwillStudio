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

If the helper exists, use `.tmp/vita20/run-cand-debug.ts` for a single launch:



```sh
bun .tmp/vita20/run-cand-debug.ts <label> <path/to/TwillStudio.vpk>
```

The helper clears `ux0:/data/TwillStudio/log.txt`, stages the VPK, verifies and promotes it, launches `TWIL00001`, waits for `bench done`, saves the full device log to `.tmp/vita20/runs/<label>.log`, quits the title, restores the original app, and verifies the restored `eboot.bin` hash.
It prints `label restored original` only after verification succeeds.
If the helper exits before restoring, restore explicitly with `.tmp/vita20/stage/original` or:

```sh
bun /tmp/opencode/restore-vita20-orig.ts
```

## Build benchmark VPKs

A normal VPK contains no benchmark entry point.
For on-device timing, use a scratch copy of the source tree and add the temporary benchmark harness.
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

## Read and validate benchmark logs

Each pass writes a line to `ux0:/data/TwillStudio/log.txt`.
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

## Avoid common mistakes

- Vita3K runs are not hardware runs.
  The scripts invoked by `/tmp/opencode/run-vita37.sh` use the emulator and save logs under `.tmp/vita37/runs`.
  Use the physical device at `192.168.100.30` and `.tmp/vita20/runs` for the physical requirement.
- Keep the benchmark at two helpers.
  Do not change `start_workers(2)` to three workers for the requirement measurement.
- Restore the original app after every launch.
  Verify the downloaded `eboot.bin` hash instead of relying on the `promoted` response alone.
- Keep the benchmark harness out of committed source.
  Rebuild the final candidate VPK after any branch edit, and verify that the VPK contains the intended commit and harness.
- Run the host performance checks separately from the physical run.
  The branch requires `./tools/perf check 01`, `./tools/perf selfcheck` and `./tools/perf verify 01`; those checks do not exercise the Vita device.
