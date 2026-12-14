# Reproducible performance checks

`./tools/perf` runs the numbered performance cases.
A verdict comes from work counters, frozen output digests and guest instruction counts.
Elapsed time, CPU cycles, thread scheduling and device load never decide a result.

## Prerequisites

- Docker with a reachable daemon.
- Node.js 24 or newer.
- Network access once, to build the pinned image.
- About 2 GB for the image.

Routine runs use the cached image and mount the checkout read-write.
The containers run with `--network none`.

## Commands

```sh
./tools/perf check 00                    # one registered rank
./tools/perf check 16                    # the render deadline trace
./tools/perf check all                   # every registered rank, in rank order
./tools/perf verify 00                   # three normal plus three loaded runs
./tools/perf verify 16
./tools/perf verify all
./tools/perf selfcheck                   # negative controls, then a clean rerun
./tools/perf list                        # registered and pending ranks
./tools/perf freeze 00 --revision <sha>  # maintainers only, outside a test
```

`check` builds `twill_perf`, the guest and the QEMU plugin, runs each case and compares its canonical result with the frozen reference.
`verify` does that six times and requires the six canonical result files to match byte for byte.
The last three runs start one busy Node process per host CPU, so the host is contended.
`--cpus N` adds a Docker CPU quota, for comparing runner profiles.

Exit codes:

- 0: every requested case passed.
- 1: a check failed, or a registered rank is still pending; `FAIL` and `DIFF` lines name the case, expected value and actual value.
- 2: an infrastructure error: an unregistered rank, missing Docker or Node, a failed build, a QEMU failure or a timeout.
  A tool failure never yields a performance verdict.

## Pinned environment

`tests/perf/environment.lock.json` and `tests/perf/Dockerfile` define the environment.
The image tag is the first 12 hex digits of their SHA-256, so changing either rebuilds the image.
Every run verifies the package versions and the compiler, QEMU, CMake, Ninja and GLib versions before measuring.

| Item | Pinned value |
| --- | --- |
| Base image | `debian:trixie-slim@sha256:8aa5a7bf5a1955bddbe7d74fcdd0b91ab30e74362a8b73af672b0481b35b44a0` |
| C++ compiler | `g++ (Debian 14.2.0-19) 14.2.0` |
| ARM cross compiler | `arm-linux-gnueabihf-g++ (Debian 14.2.0-19) 14.2.0` |
| Emulator | QEMU 10.0.13, plugin API 4 |
| Host build | CMake 3.31.6 Release, Ninja 1.12.1, GLib 2.84.4 |
| Guest ISA | ARMv7-A Cortex-A15, NEON, VFPv4, hard float |
| Guest floating point | `-ffp-contract=off`, IEEE single and double |
| Guest runtime | One vCPU, no clock reads, no input devices, `-nodefaults` |
| Locale and timezone | `C.UTF-8`, `TZ=UTC` |
| Seed | `20260100` |
| Environment digest | `sha256:6691731da2986ae9901d167085aa4013dfb559ba8b3d55b6894055c58974e151` |

The lock is the source for the host build type and the guest kernel flags.
The guest kernel, the QEMU plugin and the host cases are built on every run, so a stale object cannot be measured.
The image is built locally from the digest-pinned base image; the repository does not publish its own image digest.

## The rank 00 cases

`editor` drives the real app with a scripted input tape on a 1,024 × 768 canvas:

- Switch to the piano roll, then six cursor moves.
- Add a note, lengthen it with a held A and Right, move it two steps with B and Right, delete it with B, then undo four times.
- Counters cover frames, row rebuilds, row comparisons, notes scanned, notes drawn, canvas fills and canvas pixels.
- The output digest covers all 3,145,728 canvas bytes (786,432 pixels) and the final project file.

`audio-kernel` runs the production sampler interpolation kernel, `twill::render_sample_run` in `src/engine/SamplerRun.h`:

- 1,026 stereo frames, position 96.0, increment 0.8125, four-point Hermite, 2 channels.
- `sampler-pcm.bin` holds 2,048 stereo frames; sample index `i` has value `((i * 7919 + 12345) mod 65536) - 32768`.
- The host scalar path writes its samples to the output.
- An ARM guest runs the same header with NEON and a two-frame scalar tail.
- A QEMU TCG plugin counts every executed guest instruction in the `.perf_kernel` range.
- The build rejects the guest if the marked range contains a call.
- Harness startup, fixture copying, digesting and reporting are outside the range.
- The case compares the guest digest with a host digest of the same samples and fails when they differ.
- The guest's own digest is written into the output file.

`queue` drives the production `Engine` from `tests/perf/fixtures/00/queue-tape.txt`:

- Six events at callbacks 0, 0, 6, 9, 11 and 14: submit, play, locate to tick 1920, tempo 90, tempo 0, stop.
- 17 callbacks of 256 frames with no worker threads and no sleeps.
- `queue-project.txt` holds two macro tracks and seven notes.
- Counters cover blocks, note starts, voice requests, callbacks and stolen voices.
- Note-on order, samples and the whole audio buffer are hashed.

## The rank 16 case

`render-trace` parses `tests/perf/fixtures/16/render-tape.txt` and compares the complete formatted trace with `render-expected.txt`.
The tape advances only on virtual ticks, so host speed, thread scheduling and device load cannot change the result.
Tape lines are `budget N`, `scenario NAME workers N`, `block ID START END`, `stage ID STAGE START END`, and `worker INDEX busy|wait START END`.
`STAGE` is one of `setup`, `schedule`, `dispatch`, `mix`, `effects` or `master`; the parser also accepts `scenario NAME workers=N`.

- `deadline-serial` runs three blocks end to end with elapsed costs 80, 100 and 120 ticks against a 100-tick budget.
- `deadline-three-workers` starts the same three blocks at tick 0, one per worker.
- Both schedules treat each block as indivisible. The three-worker trace therefore has the same one miss and 20 excess ticks as the serial trace.
- `deadline-shifted` moves the second block's elapsed cost from 100 to 101 ticks, so it spans 80-181 instead of 80-180. The third block starts at 181, so the second block also misses its deadline.
- `overlap-two-workers` records worker A busy on `[0,60)` and worker B busy on `[20,100)`.
- Stage intervals cover every block tick. Worker busy and wait intervals cover every worker tick.
- The serial trace has one miss, 20 excess ticks, median 100, nearest-rank p95, p99 and maximum 120.
- The shifted trace has two misses and 21 excess ticks.
- The overlap trace has 140 busy worker-ticks, 60 idle worker-ticks and 100 elapsed ticks.
- The case rejects a gap in stages or worker intervals, an unknown worker, a stage for an unknown block, a duplicate block, block ids that do not start at 0, or a lost event.
- The formatted trace starts with the budget. The parser skips its summary and stage-tick lines, so the formatted trace round-trips.
- The audio check renders the fixed project built in `tests/perf/cases.cpp` twice: once without a trace recorder and once with it. The two sample buffers must match exactly, and the uninstrumented buffer must contain a sample above 0.001.

## Counter definitions

| Counter | Unit | What it counts |
| --- | --- | --- |
| `editor_frames` | frame | `App::frame` calls |
| `roll_row_builds` | row rebuild | `PianoRollView::rebuild_rows` calls |
| `roll_row_comparisons` | row comparison | pitch comparisons in `PianoRollView::row_of` |
| `roll_notes_scanned` | note | notes visited by the piano roll draw loop |
| `roll_notes_drawn` | note fill | notes whose rectangle was filled |
| `canvas_fills` | fill call | `Canvas::fill` calls that wrote inside the clip |
| `canvas_pixels` | pixel | pixels written by those fills |
| `engine_blocks` | audio callback | `Engine::render_block` calls |
| `engine_notes_started` | note | `Engine::start_note` calls |
| `engine_voice_requests` | voice request | `Engine::any_voice` calls |
| `engine_callbacks` | audio callback | `Engine::callbacks()` |
| `engine_voices_stolen` | voice | `Engine::voices_stolen()` |
| `queue_events_applied` | tape event | events applied from the tape |
| `note_events` | note | `Engine::Observer::note_on` calls |
| `audio_frames` | frame | rendered stereo frames |
| `host_frames` | frame | frames the host sampler kernel returned |
| `guest_instructions` | guest ARM instruction | executed guest instructions in the marked kernel |
| `deadline_misses` | block | serial trace blocks whose elapsed ticks exceed the budget |
| `excess_ticks` | tick | serial trace ticks above the budget, summed over misses |
| `block_median_ticks` | tick | nearest-rank 50th percentile of serial block durations |
| `block_p95_ticks` | tick | nearest-rank 95th percentile of serial block durations |
| `block_p99_ticks` | tick | nearest-rank 99th percentile of serial block durations |
| `block_max_ticks` | tick | longest serial block |
| `worker_busy_ticks` | tick | busy intervals in the overlap trace |
| `worker_idle_ticks` | tick | worker capacity outside busy intervals in the overlap trace |
| `elapsed_ticks` | tick | elapsed ticks in the overlap trace |
| `three_worker_misses` | block | deadline misses when the three blocks start together |
| `three_worker_excess_ticks` | tick | excess ticks for the three-worker schedule |
| `shifted_deadline_misses` | block | misses after the exactly-at-budget elapsed cost moves by one tick |
| `shifted_excess_ticks` | tick | excess ticks for the shifted trace |
| `trace_events` | event | block, stage and worker events in every tape scenario |
| `trace_events_lost` | event | tape events not represented in the formatted trace |
| `stage_setup_ticks` | tick | setup ticks across every tape scenario |
| `stage_schedule_ticks` | tick | schedule ticks across every tape scenario |
| `stage_dispatch_ticks` | tick | dispatch ticks across every tape scenario |
| `stage_mix_ticks` | tick | mix ticks across every tape scenario |
| `stage_effects_ticks` | tick | effects ticks across every tape scenario |
| `stage_master_ticks` | tick | master ticks across every tape scenario |
| `audio_identical` | boolean | instrumented and uninstrumented audio samples match |
| `audio_trace_events` | event | block events recorded on the instrumented audio render |
| `audio_trace_lost` | event | instrumented block events not recorded |

## Result files

Each case writes `build/perf/results/<rank>/<case>.json`, and the raw output under the same directory.
A result has no timestamp, host name, path, runtime or live clock value.

```json
{
  "schema": 1,
  "rank": "00",
  "case": "audio-kernel",
  "seed": 20260100,
  "units": {
    "guest_instructions": "guest_arm_instruction",
    "host_frames": "frame"
  },
  "inputs": {
    "pcm": "fnv1a64:11c11b4467b30523",
    "sampler_pcm": "sha256:761157710345aa0f66cbbbff4a031a4abc1f919fa79a5f5054032f42e73ad4f5"
  },
  "counters": {
    "guest_instructions": 35507,
    "host_frames": 1026
  },
  "limits": {
    "guest_instructions": 35507,
    "host_frames": 1026
  },
  "output_digest": "sha256:a6f7e508bc05ea993e999920d5d9cf77c1e18d3e40760306133ca04944a46f6c",
  "reference": {
    "revision": "735717c60249acb3f6c227d4528d50ee41814936",
    "sha256": "sha256:cfa3680191fec92d3d0c49bb866012aa95c39fc754695e86cf620b1942824075"
  },
  "verdict": "pass"
}
```

`limits` holds the exact integer limits copied from the reference.
Comparison is exact; there is no tolerance, retry or slower-result acceptance.

A failed check prints one readable line and one machine-readable line per difference:

```
FAIL 00/editor: counters.canvas_fills expected 67230 actual 67231
DIFF {"case":"00/editor","field":"counters.canvas_fills","expected":67230,"actual":67231}
```

## Negative controls

`./tools/perf selfcheck` runs seven mutations through the same comparison path and requires each to be rejected with concrete expected and actual values:

| Control | Injection | Asserted difference |
| --- | --- | --- |
| One excess operation | Editor draws one extra 1 × 1 canvas fill | `counters.canvas_fills` 67,230 → 67,231, `counters.canvas_pixels` 34,531,459 → 34,531,460, and the output digest |
| One altered sample | One low bit flipped in host sampler output | `output_digest` differs from the reference |
| One lost queue event | The locate event is dropped from the tape | `counters.queue_events_applied` 6 → 5, note starts and note events 4 → 2, and the output digest |
| One lost trace event | The first parsed stage event is removed after parsing | `counters.trace_events` 78 → 77, `counters.stage_setup_ticks` 45 → 40, and the output digest |
| One lost formatted event | The first formatted stage line is removed after formatting | `counters.trace_events_lost` 0 → 1 and the output digest |
| Missing fixture | Queue tape path absent | `inputs.queue_tape` expected hash, actual `missing` |
| Missing trace expectation | Render expected path absent | `inputs.render_expected` expected hash, actual `missing` |

The command then reruns ranks 00 and 16 without mutations and requires them to pass.
A rejection that names no expected or actual value is itself a failure.

The reference file of each case also pins its input hashes:

| Reference | SHA-256 |
| --- | --- |
| `references/00/editor.json` | `04a69cc97d1147c24c4f04349a02979ea84e3ac204135bef4d640d45b6aeaa88` |
| `references/00/audio-kernel.json` | `cfa3680191fec92d3d0c49bb866012aa95c39fc754695e86cf620b1942824075` |
| `references/00/queue.json` | `5879611aaf3edf1015ab99dc97d944ee8366714637ac3fee9a0aa70f0b1647ec` |
| `references/16/render-trace.json` | `65e042b929a8413a283ca31666420f170649410e39cf863ca728a73f1ad9d218` |

## Runner profiles

`verify` accepts a Docker CPU quota:

```sh
./tools/perf verify 00 --cpus 1
./tools/perf verify 00 --cpus 2
```

Both profiles print the same `RESULT <rank>/<case> sha256:<canonical result>` lines.
Those SHA-256 values are the canonical result files, so comparing the two outputs proves the files match across profiles.
The same check applies to a second machine with a different quota.
Within one run, normal and loaded results can be compared directly:

```sh
diff -r build/perf/verify/run-0 build/perf/verify/run-5
```

## Adding a case for a new issue

1. Add the production operation counters behind `TWILL_PERF_COUNTERS` (`src/perf/Counters.h`) and place them on the production path.
2. Add a subcommand to `tests/perf/cases.cpp`. It must print one measurement object and write its canonical output file.
3. Add fixtures under `tests/perf/fixtures/<rank>/` and register them with the case in `tests/perf/registry.json`.
4. Build a checkout of the base revision with the runner and measurement adapter from `tools/perf`, `tests/perf`, `src/perf`, `src/engine/Engine.h`, `src/engine/Engine.cpp` and `CMakeLists.txt` applied. Run `./tools/perf freeze <rank> --revision <base-sha>` there. Commit the reference files.
5. Add a self-check control in `tests/perf/main.ts` that injects the case's known-bad variant and require its concrete expected and actual values to be rejected.
6. Run `./tools/perf check <rank>`, `./tools/perf verify <rank>`, `./tools/perf selfcheck` and the existing `ctest` suite.

A registered rank with no cases, a duplicate rank, an unknown fixture and a missing reference all fail instead of passing silently.
A case that writes no output or no measurement is an infrastructure error, never a pass. A comparison with no reference or fixture is a check failure.

## Refreshing the environment

When a package version changes, update `tests/perf/Dockerfile` and `tests/perf/environment.lock.json` together.
The image tag changes, every case is rebuilt, and the old references are rejected because their environment digest differs.
Regenerate the references with `freeze` on the recorded base revision, then rerun `check` and `verify`.
