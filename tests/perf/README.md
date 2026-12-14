# Reproducible performance checks

`./tools/perf` runs the numbered performance cases. A verdict comes from work counters, frozen output digests and guest instruction counts.
Elapsed time, CPU cycles, thread scheduling and device load never decide a result.

## Prerequisites

- Docker with a reachable daemon.
- Node.js 24 or newer.
- Network access once, to build the pinned image.
- About 2 GB for the image.

Routine runs use the cached image and mount the checkout read-write; the containers run with `--network none`.

## Commands

```sh
./tools/perf check 00                    # one registered rank
./tools/perf check all                   # every registered rank, in rank order
./tools/perf verify 00                   # three normal plus three loaded runs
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
- 1: a check failed; `FAIL` and `DIFF` lines name the case, expected value and actual value.
- 2: an infrastructure error: missing Docker or Node, a failed build, a QEMU failure or a timeout. A tool failure never yields a performance verdict.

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
| Host build | CMake 3.31.6 Release, Ninja 1.12.1 |
| Guest ISA | ARMv7-A Cortex-A15, NEON, VFPv4, hard float |
| Guest floating point | `-ffp-contract=off`, IEEE single and double |
| Guest runtime | One vCPU, no timers, no input devices, `-nodefaults` |
| Locale and timezone | `C.UTF-8`, `TZ=UTC` |
| Seed | `20260100` |
| Environment digest | `sha256:2cad5337555f3ca36e23163d5b6d46b480f5a62d9af866ac465364c3bb081b1e` |

The guest kernel, the QEMU plugin and the host cases are built on every run, so a stale object cannot be measured.
The image is built locally from the digest-pinned base image; the repository does not publish its own image digest.

## The rank 00 cases

`editor` drives the real app with a scripted input tape on a 1,024 × 768 canvas:

- Switch to the piano roll, then six cursor moves.
- Add a note, lengthen it with a held A and Right, move it two steps with B and Right, delete it with B, then undo four times.
- Counters cover frames, row rebuilds, row comparisons, notes scanned, notes drawn, canvas fills and canvas pixels.
- The output digest covers all 3,145,728 canvas pixels and the final project file.

`audio-kernel` runs the production sampler interpolation kernel, `twill::render_sample_run` in `src/engine/SamplerRun.h`:

- 1,026 stereo frames, position 96.0, increment 0.8125, four-point Hermite, 2 channels.
- `sampler-pcm.bin` holds 2,048 stereo frames; sample index `i` has value `((i * 7919 + 12345) mod 65536) - 32768`.
- The host scalar path writes its samples to the output.
- An ARM guest runs the same header with NEON and a two-frame scalar tail.
- A QEMU TCG plugin counts every executed guest instruction in the `.perf_kernel` range.
- The build rejects the guest if the marked range contains a call out of the range.
- Harness startup, fixture copying, digesting and reporting are outside the range.
- The guest's own digest is written into the output file.

`queue` drives the production `Engine` from `tests/perf/fixtures/00/queue-tape.txt`:

- Six events at callbacks 0, 0, 6, 9, 11 and 14: submit, play, locate to tick 1920, tempo 90, tempo 0, stop.
- 17 callbacks of 256 frames with no worker threads and no sleeps.
- `queue-project.txt` holds two macro tracks and seven notes.
- Counters cover blocks, note starts, voice requests, callbacks and stolen voices.
- Note-on order, samples and the whole audio buffer are hashed.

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
| `host_kernel_calls` | kernel call | host sampler kernel runs |
| `host_frames` | frame | host sampler frames rendered |
| `guest_instructions` | guest ARM instruction | executed guest instructions in the marked kernel |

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
    "host_frames": "frame",
    "host_kernel_calls": "kernel_call"
  },
  "inputs": {
    "pcm": "fnv1a64:11c11b4467b30523",
    "sampler_pcm": "sha256:761157710345aa0f66cbbbff4a031a4abc1f919fa79a5f5054032f42e73ad4f5"
  },
  "counters": {
    "guest_instructions": 35507,
    "host_frames": 1026,
    "host_kernel_calls": 1
  },
  "limits": {
    "guest_instructions": 35507,
    "host_frames": 1026,
    "host_kernel_calls": 1
  },
  "output_digest": "sha256:a6f7e508bc05ea993e999920d5d9cf77c1e18d3e40760306133ca04944a46f6c",
  "reference": {
    "revision": "eecaf6c0b9bbf03ad6941b24cb9f66b9de9430b1",
    "sha256": "sha256:3ad3739aeff46178c34f1d8f1ad4070d54eac17ddea4dc4523697488ba3b6a00"
  },
  "verdict": "pass"
}
```

`limits` holds the exact integer limits copied from the reference.
Comparison is exact; there is no tolerance, retry or slower-result acceptance.

A failed check prints one readable line and one machine-readable line per difference:

```
FAIL 00/editor: counters.roll_notes_drawn expected 37237 actual 37238
DIFF {"case":"00/editor","field":"counters.roll_notes_drawn","expected":37237,"actual":37238}
```

## Negative controls

`./tools/perf selfcheck` runs four mutations through the same comparison path and requires each to be rejected with expected and actual values:

| Control | Injection | First reported difference |
| --- | --- | --- |
| One excess operation | Editor reports one more drawn note | `counters.roll_notes_drawn` |
| One altered sample | One low bit flipped in host sampler output | `output_digest` |
| One lost queue event | The locate event is dropped from the tape | `counters.engine_notes_started`, `counters.queue_events_applied`, `output_digest` |
| Missing fixture | Queue tape path absent | `inputs.queue_tape` expected hash, actual `missing` |

The command then reruns rank 00 without mutations and requires it to pass.
A rejection that names no expected or actual value is itself a failure.

The reference file of each case also pins its input hashes:

| Reference | SHA-256 |
| --- | --- |
| `references/00/editor.json` | `d620f119306b37665a147d4332f761ded367d9039013065581b0f566fcf81273` |
| `references/00/audio-kernel.json` | `3ad3739aeff46178c34f1d8f1ad4070d54eac17ddea4dc4523697488ba3b6a00` |
| `references/00/queue.json` | `56d03a56bf96de3106e5ad8f7637ed1b4049264d612fb7919d191fa843c668d6` |

## Runner profiles

`verify` accepts a Docker CPU quota:

```sh
./tools/perf verify 00 --cpus 1
./tools/perf verify 00 --cpus 2
```

Both profiles print the same `RESULT <rank>/<case> sha256:<canonical result>` lines.
Those SHA-256 values are the canonical result files, so comparing the two outputs proves the files match across profiles.
The same check applies to a second machine with a different quota.

## Adding a case for a new issue

1. Add the production operation counters behind `TWILL_PERF_COUNTERS` (`src/perf/Counters.h`) and place them on the production path.
2. Add a subcommand to `tests/perf/cases.cpp`. It must print one measurement object and write its canonical output file.
3. Add fixtures under `tests/perf/fixtures/<rank>/` and register them with the case in `tests/perf/registry.json`.
4. Build a checkout of the base revision with this adapter applied. Run `./tools/perf freeze <rank> --revision <base-sha>` there. Commit the reference files.
5. Add a self-check control in `tests/perf/main.ts` that injects the case's known-bad variant and require it to be rejected.
6. Run `./tools/perf check <rank>`, `./tools/perf verify <rank>`, `./tools/perf selfcheck` and the existing `ctest` suite.

A registered rank with no cases, a duplicate rank, an unknown fixture and a missing reference all fail instead of passing silently.

## Refreshing the environment

When a package version changes, update `tests/perf/Dockerfile` and `tests/perf/environment.lock.json` together.
The image tag changes, every case is rebuilt, and the old references are rejected because their environment digest differs.
Regenerate the references with `freeze` on the recorded base revision, then rerun `check` and `verify`.
