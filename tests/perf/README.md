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
./tools/perf check 01                    # voice dispatch and the demo cost tape
./tools/perf check 16                    # the render deadline trace
./tools/perf check 02                    # Pluck vector grouping and the demo master output
./tools/perf check 03                    # Pad oscillator instruction budgets and scalar equivalence
./tools/perf check 04                    # Chords synthesis instruction budgets, scalar equivalence and Demo master
./tools/perf check 05                    # worker wake and wait operations
./tools/perf check 06                    # steady voice parameter and filter coefficient reuse
./tools/perf check 07                    # sampler interpolation and stereo mixing instruction budgets
./tools/perf check 17                    # real-time callback audit in direct and Safe playback
./tools/perf check 18                    # scalar and NEON audio equivalence, helper lanes, Chords voices waking from silence, and NEON kernels within error bounds
./tools/perf check all                   # every registered rank, in rank order
./tools/perf verify 00                   # three normal plus three loaded runs
./tools/perf verify 01
./tools/perf verify 16
./tools/perf verify 02
./tools/perf verify 03
./tools/perf verify 04
./tools/perf verify 05
./tools/perf verify 06
./tools/perf verify 07
./tools/perf verify 17
./tools/perf verify 18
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

`helper-lanes`, `chord-wake` and `kernel-bounds` run in a second image, built from `tests/perf/Dockerfile.threads` on top of the first, which adds `qemu-user` at the locked QEMU version.
Its tag also covers that file, and `helper-lanes` pins the file's hash as an input.
Only rank 18, `all` and `selfcheck` build it.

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

## The rank 01 case

`dispatch` replays committed virtual-work tapes through the shared policy in `src/engine/Dispatch.h`.
The production `Engine` uses the same ordering, claim grouping and serial decision on real voices.
Each batch resets at a barrier, starts all lanes at tick zero, and lets idle lanes claim in lane-index order.
Each tape line is the deterministic cost estimate from a preceding unmeasured identical batch; the simulator advances lanes only from those estimates and reads no future completion event.

- `dispatch-tape.txt` holds four fixed workloads, each 100 batches:
  `imbalanced` has costs `[1,1,1,1,1,10]` on three lanes, `serial` has the same costs on one lane,
  `balanced` has six two-tick jobs on three lanes, and `single` has one seven-tick job on three lanes.
- The reference list schedule keeps submission order and claims one task at a time.
  It costs 1,100 ticks per imbalanced batch, 1,500 per serial batch, 4 per balanced batch and 7 per single batch.
- The candidate uses stable cost-aware descending order, adaptive claims and a serial path for at most one task,
  one lane or eight work ticks. Imbalanced batches finish in exactly 10 ticks, 1,000 ticks over 100 batches,
  with 600 completions and 600 distinct `(batch, job)` pairs. Balanced batches finish in 4 ticks,
  serial batches in 1,500 ticks and single jobs in 7 ticks.
- `demo-costs.txt` is the frozen cost tape for Demo bars 5–8: 460,800 stereo frames rendered in 1,024-frame
  callbacks at 64 voices with two helpers, after locating to bar 5. It holds 1,091 batches and 18,352 jobs.
  Reference cost is 1,404,285 ticks with maximum batch 3,910; candidate cost is 1,291,287 ticks with maximum
  batch 3,655. The tape must be at most the reference total.
- The cost estimate gives a sampler weight 1 and a macro voice weight 9, 7, 6, 3, 2 or 2 for engines
  19, 6, 13, 8, 11 or any other engine, multiplied by the grid batch size and floored at 1.
- The Demo render also runs without helpers and must produce the same sample buffer.
  The output records the FNV-1a audio digest, serial audio digest, fixed mix-order digest and the complete
  job ledger for every candidate batch. The production capture must reproduce the frozen demo costs and
  cost-aware order in every batch.
- `dispatch-expected.txt` is the independent expected output; the output digest and all integer counters
  gate the case. Elapsed time, host cycles and thread scheduling are not recorded.

The rank 01 `subdivision` case adds two frozen workloads and a subdivision scheduler shared by the replay
and production `Engine`.
The tapes were captured from real `Engine` renders in 768-frame callbacks: 100 batches of 64 grid blocks each
on dry tracks with 8 dense voices on 3 lanes (`dense3`), 8 dense voices on 6 lanes (`dense6`),
16 sampler tracks on 3 lanes (`dry3`) and 16 sampler tracks on 6 lanes (`dry6`).
Each run recaptures the production task costs and batch spans and requires them to match the frozen tape exactly.

- `subdivision-tape.txt` holds the dense and dry batches. A batch line is
  `batch <blocks> <voices> <job cost>...`: one voice job per line cost plus one dry mix job over all voices.
  Dense voice jobs use weights `9, 7, 6, 6, 3, 2, 1, 1` multiplied by the 64-block span; dry jobs use 16 sampler voices of weight 1.
- The frozen primitive costs are one tick per voice-block weight, two ticks per voice-block of dry mixing,
  one tick per executed atomic claim attempt, one tick per split subjob, one tick per merged job,
  and one tick per synchronization event (claim attempt, completion publication, barrier arrival or wake notification).
  The split, merge, claim, publication, barrier and wake work is charged to the lane that executes it.
- The merged reference keeps each voice job whole and uses the existing cost-aware adaptive claim order.
  Contended claim attempts that fail are counted and charged one tick, then retried on the next tick.
  The mixed reference reproduces the production render barrier and serial mix on the render lane.
  The serial fallback handles one lane, one voice job and totals at most eight voice ticks.
- The candidate statically assigns whole voice jobs with longest-processing-time lanes, then splits the dry
  mix job into `min(blocks, 2 × lanes)` contiguous block tiles, including uneven final tiles at spans not divisible
  by the tile count. The planner charges split, merge, per-subjob assignment, wake and barrier work;
  lanes execute only their assigned lists, with no atomic claim attempt or completion publication.
  Mix tiles run after the voice barrier on all lanes and preserve per-sample voice accumulation order.
- The full reference ledger is frozen in `subdivision-expected.txt` together with the critical-path and total-work lower bounds.
  Every candidate run validates that the ledger covers every block of every job exactly once, every subjob cost and
  mix primitive cost matches, lane intervals do not overlap, mix subjobs start after their voice dependencies and idle/sync totals are consistent.
  The production render renders dense and dry projects with 0, 1, 2 and 5 helpers, requires every sample buffer to match the serial buffer,
  and matches the fixed mix-order digest with serial rendering. No helpers is the serial fallback, one helper exercises a missing helper,
  and five helpers exercises six lanes. Helper lanes check the worker shutdown flag between assigned voice tasks and while
  waiting for the mix phase, so shutdown does not leave a helper spinning on outstanding plan work.
- The reference limits were frozen at revision `70d2559` with the same measurement adapter.
  Each combination reports ticks, idle lane-ticks and synchronization events independently:

| Combination | Reference ticks | Allowed ticks | Candidate ticks | Reference idle | Allowed idle | Candidate idle | Reference sync | Allowed sync | Candidate sync | Ticks lower bound |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `dense3` | 180,000 | 126,000 | 114,300 | 213,600 | 106,800 | 16,500 | 2,300 | 1,150 | 700 | 108,800 |
| `dense6` | 160,400 | 112,280 | 78,700 | 636,000 | 318,000 | 145,800 | 3,800 | 1,900 | 1,300 | 59,200 |
| `dry3` | 243,800 | 170,660 | 111,900 | 424,200 | 212,100 | 28,500 | 2,300 | 1,150 | 700 | 102,400 |
| `dry6` | 225,100 | 157,570 | 58,700 | 1,043,400 | 521,700 | 45,000 | 4,800 | 2,400 | 1,300 | 51,200 |

  The limits require `candidate ticks × 100 ≤ reference ticks × 70`, `candidate idle × 2 ≤ reference idle`
  and `candidate sync × 2 ≤ reference sync` for each combination without averaging.
  The checker accepts the largest passing integer and rejects one unit more for every metric.
- The reference baseline is `tests/perf/references/01/subdivision.json`.

## The rank 02 cases

The rank 02 fixture freezes Demo bars 5–8 with Pluck soloed and a continuation and edge comparison.
`tests/perf/fixtures/02/pluck-tape.bin` holds 2,683 spans and 210,518 grids of 12 samples, using the warmed song state before bar 5.

- The main section records the 2,668 production spans from bars 5–8, including 7-, 8- and 9-grid spans, note releases and retriggers.
- The continuation section renders one 7-, 8- or 9-grid span per job from the state at the 460,800-frame boundary.
- The edge section changes note, gate and pan, including 7-, 8- and 9-grid spans, retriggers and releases.

The host scalar path renders the tape directly and produces the main, continuation and edge sample digests.
The ARM guest embeds the same tape and renders it twice. The first pass uses the original string code, which runs when Aux is also requested, and reports its digests, so they must equal the host's.
The second pass uses the grouped path over the same grids. Every sample must stay within 0.00004 of the first pass, where the largest measured difference is 0.000015, and only this pass is counted: `pluck_begins` starts the count and `pluck_measured` stops it.
The second pass also decides when each voice has faded out. By the end of a span that decision may differ from the first pass in at most 4 spans; it differs in 2.
A voice that has faded out clears its strings before the next note, as `Engine` does. The replays also reseed its noise from the note start, which `Engine` does not do. Without that, the two passes would have used up different amounts of random numbers, and their noise bursts could not be compared.
The grouping decision, guard clamping, `PluckGridBatch::Input` construction (`PluckSpanBatch`) and `perf::kPluck*` updates live in `src/engine/PluckBatch.h`, shared by `Engine::render_span` and the guest.
The guest reports the production `perf::read` counters and checks a synthetic resumed span (`start > 0`) through the same `PluckSpanBatch` path, asserting its input fields, callback clocks, grouped and scalar counts, and nonzero output close to a scalar voice.
That span may differ by 0.0001; the largest measured difference is 0.000061.
It also requires a note held for more than 10 seconds to stay grouped with no ring fallback.
It also checks unsupported modulated patches, a low-harmonics patch, a string-noise trigger rejection and `record_scalar_unsupported()` counter deltas.
A second guest links the production `Engine`, `Dispatch`, `Snapshot` and project code and runs macro callbacks. It compares the model-19 grouped fast path with an independent scalar voice, splits callbacks and checks the scalar and unsupported counts, confirms split and whole-grid model-8 callbacks leave those counters and warmup unchanged, confirms one filtered model-19 callback records every grid, and calls the resumed `Engine::render_span` fast path and low-harmonics scalar path with `start` 3.
The case rejects any digest mismatch, any grid counted twice or missed, any fallback count that does not equal the scalar grid count, any failed or missing guest self-check, any missing expected output, any tape lacking 7-, 8- or 9-grid spans, retriggers, releases or pan changes, and any tape exceeding the output bound.
The reference limits were measured at revision `f61f891` with its fixed eight-grid grouping policy, replayed through the same tape and rank 02 guest harness.
The original reference instruction count is 793,345,384 and the candidate must use at most 95% of it.
The stricter post-merge check keeps that original limit and additionally requires `candidate × 100 ≤ 621689951 × 70`,
measured at `70d2559`, so the integer limit is 435,182,965; the candidate uses 252,817,332 instructions and 623 scalar grids.
`pluck_grouped_grids`, `pluck_group_attempts` and every `pluck_fallback_*` reason are reported counters.
The post-merge check also keeps scalar fallback at or below 640 grids on the frozen tape.
`pluck_grids` and the three frame counters must match the reference exactly.
`pluck-expected.txt` is the frozen expected digest file written by the host scalar path.
`references/02/pluck.json` keeps the original reference limits and adds the `post_merge` baseline, percentage and revision.
The checker accepts 435,182,965 and rejects 435,182,966; a changed sample or missing grid fails independently of the count.

`pluck-master` renders the full eight-bar Demo song at 48 kHz stereo through the production `Engine` without workers.
It compares the complete master digest with `pluck-master-expected.txt` and writes the master samples to the case output.
The master render has no instruction limit because the host path does not build the Vita NEON engine.

`pluck-song` loads `pluck-song.twill`, the frozen serialized eight-bar Demo arrangement with the Demo Pluck instrument
(model 19) on all six tracks, including the former drum kit. The fixture preserves note events, timing, velocities,
track voice counts, levels, pans, sends and master processing, and enables every track.
The case renders 921,600 frames in 900 blocks of 1,024 frames at 48 kHz stereo through the production `Engine`.
It requires six model-19 macro tracks with note events and nonzero audio on every track, zero non-Pluck engine events,
297 note-on events, and the full master digest `fnv1a64:2f7951f0db86b1ca` in `pluck-song-expected.txt`.
The output contains the header and all 921,600 stereo frames, like `pluck-master`; the reference output digest is
`sha256:caa73221b7755fa5dba5441fe2693c48bdbc4fe83156d016b33cda0cfc7e29bc`.
Elapsed time is excluded from this deterministic case and from its canonical result; hardware timing is reported separately.

## The rank 03 case

`pad-tape.bin` captures the oscillator inputs from `StringMachineEngine::Render` at `70d2559` for Demo Pad (engine 6, timbre 0.3, harmonics and morph 0.5).
Each little-endian record holds four float frequencies, seven float registration values and a 32-bit frame count.
The five streams are a held MIDI note 48, a linear sweep from 36 to 72, then the three simultaneous notes 48, 51 and 55 from the first Demo Pad chord.

Each stream starts with 4,000 blocks of 12 frames.
The ARM instruction counter covers oscillator initialization and the render calls, including ramp setup, phase wraps, waveform generation and stereo output.
`pad_measured` stops counting before the scalar comparison and the 1,024 continuation frames.
The continuation starts with blocks of 9, 10 and 11 frames, jumps to note 112 on the second block to force scalar fallback, then raises morph to 0.94 for 14 blocks.
The guest checks every output byte, all four phases at frame 48,000 and after each continuation block, and rejects a one-sample phase shift.

`held`, `sweep` and `chord` each allow 80% of the corresponding reference instruction count.
`total` allows 70% of their sum.
`./tools/perf selfcheck` checks the largest passing integer and the next instruction for each budget.
The canonical result includes one FNV-1a digest per workload over both oscillator channels in voice order.

## The rank 05 case

Run `./tools/perf check 05` to compare worker synchronization with [the engine after #11](https://github.com/mmagyar/TwillStudio/commit/e1b4d2aabdc5b0a36e6f09301b48c080cd9e797b).
Rank 05 builds a separate plugin-enabled engine in the pinned Linux image.
The scheduler switches between the real worker loops on one thread.
It replaces the kernel wait and broadcast with virtual park and wake events.

The tape gives the burst count, idle ticks per gap and microseconds per tick.
The next two lines give four simultaneous pitches and the helper order for their claims.
Each claim holds its job until the helper's next turn.
Both helpers finish in lane order.
The callback stays active for all 99 gaps.
Each runnable helper gets one poll per tick in lane order.
Parked helpers take no turns.

Count each broadcast call, wake mutex acquisition, park, idle poll and failed claim once.
The initial work check and the recheck after registering a sleeper form one parking decision.
Additional empty checks before the helper parks count as idle polls.
An empty queue check inside a claim counts as a failed claim.
The submitting thread's empty claim also counts.
Track each sleeping helper's transition separately from the operation sum.
The limit is half the frozen sum, rounded down.
The final shutdown and the publication, plugin and stop controls run outside the count.

The replay checks every burst against the ordered lane and job pairs in `worker-expected.txt`.
It compares every stereo sample with a serial engine and includes the samples in the frozen digest.
`./tools/perf verify 05` also checks the exact limit, one operation over and a zero reference.
The virtual turns measure dispatch order. Device wake latency needs hardware testing.

## The rank 06 case

`steady-voices` renders three 1,024-update workloads of 12-frame grid blocks on a sustained macro voice with an active ADSR envelope and a drive LFO.
The fixture `steady-voices.txt` fixes the constant workload, a changed workload with cutoff changes at updates 256, 512 and 768, and a continuously automated workload whose cutoff and timbre lanes change on every update.
The automated project has three mono tracks with distinct filter and macro settings; its notes retrigger the first voice and reuse the second voice slot from the third track.
`steady-expected.txt` freezes the full output digests, the first sample bits after every cutoff change, and the 19 started notes.

Each update counts one full base parameter setup, one full macro parameter setup and one full enabled filter coefficient evaluation when the cache misses.
Cache population counts as a miss.
The constant workload allows at most one of each, and the changed workload allows at most four of each, including initialization.
The automated workload's three counters equal the 1,156 active voice-updates in the frozen reference, which grew from 1,110 when driven and filtered releases began to ring until they are inaudible.
The case writes every rendered stereo sample for all three workloads, and `verify` requires all six canonical result files to match byte for byte.

The constant and changed counts were frozen at `91c47b6cce0c1e6465a9e5764adf8739c76938f8`.
The automated counts and output digests were recorded at `091ca83e9bd5be087783247e70fee1c976e181ef`; `tests/perf/references/06/steady-voices.json` has SHA-256 `9305836fdfd14d91ca865a03e8367be66f122e875ead30d63436b87c2bf6ca45`.

## The rank 07 case

`sampler-mix` renders 48,000 frames of four overlapping sampler layers, once from a mono and once from a stereo source.
`sampler-mix-tape.bin` holds the layer settings, one stereo gain pair per layer and 12-frame grid, and 6,144 frames of PCM per source.
PCM value `i` of each source is `((i * 7919 + 12345) mod 65536) - 32768`.

- Layer 1 loops frames 500 to 4,501 at rate 0.7492.
- Layer 2 loops frames 1,000 to 5,000 at rate 1.1225 with a 48-frame linear crossfade.
- Layer 3 loops frames 200 to 6,000 at rate 1.4983 with a 32-frame equal-power crossfade.
- Layer 4 plays once at rate 0.1283 and reaches the end of the sample.
- The pan of each layer sweeps between hard left and hard right, with a different period per layer.
- Grids split at every 1,024-frame callback boundary, which leaves vector tails.

`interpolation` counts the production `Engine::render_sampler` and everything it calls.
`mixing` counts `neon::pan` and `neon::Mixer` for all four layers, including the interleaved write.
The build rejects a region that calls code outside it.

The `edges` guest places vector runs of 3, 4 and 5 frames before loop points, crossfades and sample ends, for blocks of 3, 4, 5 and 12 frames.
It also renders 4,096 pseudo-random positions per source and mixes 1,536 blocks of 1 to 12 frames with sends.
The QEMU plugin counts reads that touch the 256 bytes on either side of each edge sample as `edge_guard_reads`, which must be zero.

`sampler-mix-expected.txt` holds the audio digests of a scalar guest built from `70d255954b1db7a42ff9cf39635d29a07e5e9865` without `TWILL_VITA_NEON`.
The NEON guest at that revision produces the same digests and supplies the instruction reference.
The digests cover each interpolated layer, the stereo mix, the peaks and the final voice positions.

`interpolation`, `mixing`, `mono` and `stereo` each allow 80% of the reference.
`total` allows 70%.
`verify 07` and `selfcheck` check the largest passing integer and the next instruction for each budget.

## The rank 17 case

`realtime-audio` replays `tests/perf/fixtures/17/realtime-tape.txt` in direct and Safe modes:
1,024 callbacks of 1,024 stereo frames, two helpers, a snapshot swap at block 512, a 12-voice burst at block 256
and its release at block 400. Both modes use the production `Engine` and the same fixed project snapshots.
Direct mode renders on the callback role. Safe mode uses `src/audio/SafeSlotQueue.h`, shared with the Vita
Sdl2 delivery path: a producer thread renders into a three-slot queue, signals ready and progress semaphores,
and the device callback consumes with nonblocking semaphore and queue polls. Safe and direct sample buffers
must match byte for byte and both must equal the baseline audio digest in `realtime-expected.txt`.
The expected output was captured from the baseline engine before the real-time fixes.

Initialization and worker startup happen before counters reset. Playback counters cover only the 1,024 callbacks,
with submission and live-note calls tagged as `producer`. Teardown runs under the `teardown` role and is excluded
from the audit matrix; snapshot deletes are read after teardown to check that each submitted snapshot and the
initial snapshot were deleted, and worker and producer joins complete cleanly. Real-time priority helpers are
capped at the available CPU count minus one so the callback and helpers cannot starve each other; the unit tests
exercise one- and two-CPU affinity.

Diagnostic builds enable `TWILL_PERF_COUNTERS` and the global allocation/free hooks in `src/perf/RealtimeAudit.cpp`.
On Linux, `twill_perf` also links wrappers around `pthread_mutex_lock`, condition waits, sleep calls, `sem_wait`,
`malloc`/`calloc`/`realloc`/`free` and POSIX/stdio I/O in `src/perf/AuditWrappers.cpp`, so real callback operations
are attributed to the active thread role. The negative controls invoke those actual operations. Events record the
thread role, operation and call site. The fixed workload uses matching Safe device block sizes, so
`safe_callback_size_mismatch_polls` is zero in the frozen result and its negative control injects one mismatch poll.
Forbidden callback operations must be zero in both direct and Safe modes. Every nonzero producer or helper event is
listed by call site:

| Scenario | Role | Operation | Call site | Classification |
| --- | --- | --- | --- | --- |
| direct | callback | `poll_fail` | `snapshot_incoming_poll` | Separate failed nonblocking queue poll, 1,024 events |
| direct | callback | `poll_fail` | `command_poll` | Separate failed nonblocking queue poll, 1,024 events |
| direct and Safe | helper | `blocking_wait` | `helper_idle_wait` | Allowed idle wait between callbacks or with no work available |
| Safe | safe_producer | `blocking_wait` | `safe_producer_space_wait` | Allowed producer backpressure wait for a free delivery slot |
| Safe | safe_producer | `poll_fail` | `snapshot_incoming_poll` | Separate failed nonblocking queue poll, 1,024 events |
| Safe | safe_producer | `poll_fail` | `command_poll` | Separate failed nonblocking queue poll, 1,024 events |

Helper idle-wait counts depend on thread scheduling, are reported on stderr with `AUDIT` lines for diagnosis
only, and are excluded from canonical counters. The `direct_producer_audit_allowed`, `direct_helper_audit_allowed`,
`safe_producer_audit_allowed` and `safe_helper_audit_allowed` counters require every nonzero producer or helper
event to be one of the classified call sites; any other event fails naming the role, operation, site and count.

## The rank 04 cases

`chords-tape.bin` holds four 64-byte-record streams for Demo Chords (engine 13, three Plaits voices using `WavetableEngine`).
Each record stores three notes, the five macro parameters, six stereo gains, three event bytes, a span flag and four padding bytes.
Each stream has 4,000 measured blocks of 12 frames and an 86-block, 1,032-frame continuation.

- `held` and `changing` keep harmonics, timbre, morph, decay and LPG colour at 0.5, pan at -0.2 and level at 0.35.
- `changing` releases all voices every 100 blocks and re-triggers the next triad from the four fixed Demo Chords voicings.
- `held_auto` and `changing_auto` sweep the macro parameters with block-index sine waves:
  harmonics `0.35 + 0.15 sin(2πb/300)`, timbre `0.5 + 0.2 sin(2πb/173)`,
  morph `0.35 + 0.25 sin(2πb/211)`, decay `0.45 + 0.15 sin(2πb/257)`, LPG colour `0.5 + 0.10 sin(2πb/191)`,
  pan `-0.2 + 0.25 sin(2πb/401)` and level `0.35 + 0.08 sin(2πb/223)`.
  Stereo gains use pan law `cos/sin((pan + 1) π/4) × level × 90/127`.
- The continuation starts with a re-trigger, then covers releases, staggered note-ons, chord changes and a final release and re-trigger across block boundaries.

The ARM guest runs the production `PlaitsVoice::render_group` with a `WaveGroup` over the tape.
`chords_measured` stops counting after the 48,000 main frames, before the continuation and the per-voice scalar `PlaitsVoice::render` comparison.
The guest requires every grouped output sample to stay within 0.000015 of the scalar path, where the largest measured difference is 0.0000061, including the continuation, and hashes all four workload outputs.
`chords-expected.txt` is the frozen expected digest file written by the guest.
The reference limits were measured at revision `70d255954b1db7a42ff9cf39635d29a07e5e9865` with the same adapter and environment.

| Workload | Reference instructions | Allowed instructions | Candidate instructions | Guest digest |
| --- | ---: | ---: | ---: | ---: |
| `held` | 36,131,736 | 28,905,388 | 18,114,266 | `0dc789bc9213c166` |
| `changing` | 36,375,653 | 29,100,522 | 18,820,368 | `b8cc75bff7f86b3c` |
| `held_auto` | 65,817,687 | 52,654,149 | 41,184,193 | `c598e55faeeca1e2` |
| `changing_auto` | 65,847,765 | 52,678,212 | 41,217,079 | `84121cc2b57e4511` |
| `total` | 204,172,841 | 142,920,988 | 119,335,906 | frozen file `sha256:2a56a0560ef737955b0064548cf661b95287c7b6c21ffb05e691e65b29f5b568` |

The counts cover grids rendered one at a time by `render_group`. `Engine` renders steady chords up to eight grids at a time with `run_group`, which no instruction limit covers.
`held`, `changing`, `held_auto` and `changing_auto` each allow 80% of the reference instruction count.
`total` allows 70% of their sum, computed with exact integer arithmetic.
`./tools/perf selfcheck` checks the largest passing integer and the next instruction for every Chords budget.

`chords-demo` renders the full eight-bar Demo loop (921,600 frames) and a following 1,024-frame block through the production host `Engine`.
It checks the frozen header and master digest `fnv1a64:c1a28c049dbff0f7` in `chords-demo-expected.txt` and writes all 922,624 stereo frames to the case output.
The case output file digest is `sha256:e95ed2d174cb2643b7472d2fa97f956431074dd3721513bb712d761862c3a6ac`.

## The rank 18 cases

`audio-equivalence` renders six fixtures for 4,096 stereo frames each plus 1,024 continuation frames:
Pluck, Pad, Chords, sampler loops, pan ramps and release tails.
The fixture tape `equiv-tape.bin` fixes every project parameter, note source, sampler loop, pan lane,
state transition and render span. Each fixture is rendered once by a scalar guest and once by a vector
guest, both compiled from the same production `Engine`, `PlaitsVoice`, `Effects`, `Snapshot` and DSP
sources with the locked Cortex-A15 NEON flags and `-ffp-contract=off`; only `TWILL_VITA_NEON` differs.
The continuation starts after a state transition at frame 4,096: a snapshot pan or macro change for
Pluck, Pad and Chords, or note release for sampler loops, pan ramps and release tails.

Main frames first render full-grid callbacks of 3, 4 and 5 grids (36, 48 and 60 frames), then the
remaining frames and the continuation render callback spans of 3, 4 and 5 frames. Those spans exercise
the vector width minus one, exact width and plus one for sampler interpolation, envelope scaling and
panning, and leave scalar tails after vector chunks. The guests emit every channel sample in order.
The host checks all 10,240 channel samples per fixture. Sampler loops and pan ramps must match bit for bit.
Pluck, Pad, Chords and release tails may differ by at most 0.0002; the largest measured difference is 0.0001. The host computes the scalar and vector
digests itself, and rejects any first mismatch with its fixture, frame, channel and scalar/vector bits.
The vector guest must report nonzero production execution for each eligible vector path and for scalar
tails: `pluck_grouped_grids`, `pad_vector_frames`, `wavetable_vector_voice_blocks`,
`sampler_vector_frames`, `pan_vector_frames`, `scale_vector_frames` and `scalar_tail_frames`.
Disabling the vector path uses the scalar guest for both renders and fails with missing coverage.

The case also builds both guests with the engine at 24 and 32 kHz and holds them to the same sample
and coverage checks. A failure there names its `rate`. The frozen output and counts cover 48 kHz.

`equiv-expected.txt` is the frozen canonical text and `references/18/audio-equivalence.json` pins its
digest, the fixture hashes, counter units and exact integer limits. The reference was frozen at
`cfb6c71` with 61,440 compared channel samples, none outside its bound, 6 fixtures, 24,576 main frames
and 6,144 continuation frames. Elapsed time, host cycles and thread scheduling never enter the result.

`helper-lanes` compares the production `Engine` with 0, 1 and 2 helper threads at 24, 32 and 48 kHz.
The guest is an ARM Linux program with real threads under `qemu-arm`, built with the locked guest flags.
Each of the nine runs is a separate process that renders three scenes of 42 callbacks from 1 to 2,048 frames:

- `steady` starts with reverb sends only and sends to all three effects from callback 13.
- `automated` moves reverb size, delay time, low EQ, compressor threshold and master level, so neighbouring grids use different settings.
- `rising-send` holds two notes while their reverb and delay sends rise from zero with the effects silent. Without helpers it renders one 12-frame grid at a time, so it also checks batched rendering, and it leaves out the voice count, which is averaged over a callback.

`steady` and `automated` change the mix every seven callbacks, drop every send at callback 34, loop, preview a sample, change tempo, stop and restart.
The guest digests the audio, meters, compressor reduction, voice count and position of every callback.
The host requires each digest with 1 and 2 helpers to equal the one without helpers, and names the first callback that differs.
`rising-send` differs without helpers, because one grid at a time and eight grids together round differently. There the digests with 1 and 2 helpers must be equal, and every sample must stay within 0.00006 of the run without helpers, where the largest measured difference is 0.000028.

A run fails when it lacks a callback, frame or its end line, is silent, or reports another rate or helper count.
`wet_mix_dispatches` and `effect_dispatches` must be above zero with helpers and zero without them.
The output holds no audio digest, so an intended sound change leaves the reference valid as long as it does not move note spans or effect tails.
Those decide how often work goes to the helpers, which the reference counts exactly.
The reference was frozen at `cfb6c71`.

`chord-wake` checks that a Chords voice does not click when it starts sounding again.
With Main output only, the NEON path skips a voice whose gain is zero and restores its state when the gain returns.
The guest renders two `ChordEngine` instances in 12-frame blocks at 48 kHz. One also renders Aux, which keeps every voice running, and the other renders Main only.
Timbre or morph jumps after 400, 407 or 431 blocks, at four pitches and for ten changes. Two of them also change pitch halfway through the silence.
Two others sound first and then hold timbre at zero for 2,000 more blocks. Smoothing never brings timbre back to exactly zero there, so those voices keep rendering.
`again-wave` and `again-saw` therefore drive the two oscillators directly through three rounds of sound and silence, with a pitch change in each silence. A skipped oscillator is compared with one that keeps rendering at zero gain.
These 12 changes give 144 wakes.
The Main outputs may differ by at most 3% of the peak, both while the first setting is held and for 24 blocks after the jump.
The stale state this guards against gave differences up to 66%, and restored state stays below 1.7%.

`kernel-bounds` compares scalar and NEON builds of the same program at 24, 32 and 48 kHz.
The scalar build runs the portable code. The host requires the RMS error, relative to the scalar RMS, and the largest error, relative to the scalar peak, to stay within these bounds:

| Scene | Content | Largest measured RMS / peak | RMS bound | Peak bound |
| --- | --- | ---: | ---: | ---: |
| `reverb-clean` | noise bursts and tails, two sizes and tones, calls of 7 to 240 frames | 1.9e-7 / 2.0e-7 | 6e-7 | 6e-7 |
| `reverb-lofi` | the same with the 12-bit tail | 3.6e-3 / 3.7e-3 | 8e-3 | 8e-3 |
| `compressor-audio` | silence and noise from 0.02 to 16 times full scale, two ratios | 6.9e-8 / 2.8e-7 | 2e-7 | 8e-7 |
| `compressor-reduction` | the reduction meter after each call | 3.3e-8 / 8.9e-8 | 1e-7 | 3e-7 |
| `additive` | four settings at three pitches, with note off | 5.5e-4 / 1.7e-3 | 1.2e-3 | 3.5e-3 |
| `modal` | the same | 4.2e-5 / 6.1e-5 | 1e-4 | 1.5e-4 |
| `shaped-wavetable` | four held notes through every filter type and four drive settings | 4.8e-4 / 4.6e-4 | 1e-3 | 1e-3 |
| `shaped-pluck` | the same | 2.3e-3 / 8.9e-4 | 4.5e-3 | 2e-3 |
| `shaped-analog` | the same | 1.1e-3 / 5.7e-3 | 2.5e-3 | 1.2e-2 |
| `shaped-strings` | the same with String machine | 6.4e-4 / 4.8e-4 | 1.5e-3 | 1e-3 |
| `moving-tone` | Wavetable, Pluck and mono sample chords with an LFO on the cutoff and a drive lane | 1.0e-4 / 3.1e-4 | 2e-4 | 5e-4 |
| `sleeping-group` | the peak of each of 12 legato notes on a loud Wavetable track that fades out while two quiet ones still sound | 0.12 / 0.25 | 0.25 | 0.45 |
| `mixed-tone` | clean Wavetable, filtered and driven Wavetable, and a driven stereo sample together at different pans | 3.5e-4 / 2.2e-4 | 8e-4 | 5e-4 |
| `mixed-filters` | five Wavetable tracks with different filter types, drive and banks, two of them with a Timbre lane that steps and holds, in calls of 1,020 frames | 5.5e-4 / 3.6e-4 | 1.2e-3 | 8e-4 |
| `metal-bach` | three seconds of the busiest part of `tests/MetalBachSong.h`, without its drums | 2.6e-3 / 4.7e-3 | 6e-3 | 1e-2 |
| `swarm` | `additive`'s settings, where the NEON build skips Aux | 1.4e-5 / 3.1e-5 | 3e-5 | 6.5e-5 |
| `virtual-analog` | the same | 1.2e-3 / 1.7e-2 | 2.5e-3 | 3.5e-2 |

Steady voices render eight grids together. They skip the 16-bit rounding of the scalar code, and they replace the smoothed steps inside a wave with straight ramps where no edge falls. The largest differences are single samples next to the edges of `virtual-analog`.
`sleeping-group` compares loudness, because a voice that falls asleep one grid earlier resumes at another point of its wave. A note that is lost differs by more than 0.7 of the peak.

A run also fails when a scene is missing or silent. Every scene must differ at least slightly, which proves that the two builds ran different kernels.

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
| `loop_frames` | frame | eight-bar Demo loop frames rendered by the Chords host case |
| `following_frames` | frame | frames rendered after the eight-bar Demo loop in the Chords host case |
| `pluck_grouped_grids` | grid | grids emitted from a grouped `run_strings` buffer |
| `pluck_scalar_grids` | grid | grids rendered one at a time |
| `pluck_grids` | grid | total grids across the main, continuation and edge sections, derived as grouped plus scalar grids |
| `pluck_group_attempts` | group attempt | calls made to grouped `run_strings` |
| `pluck_fallback_warmup` | grid | scalar grids rejected because the span warmup was incomplete |
| `pluck_fallback_gate` | grid | scalar grids rejected by the gate guard |
| `pluck_fallback_quiet` | grid | scalar grids rejected by the quiet guard |
| `pluck_fallback_ring` | grid | scalar grids rejected by the ring limit |
| `pluck_fallback_tail` | grid | scalar grids rejected by the fixed run remainder in the base policy; the variable span batch never emits it |
| `pluck_fallback_retry` | grid | scalar grids rejected after a prior failed grouping attempt in the base policy; the variable span batch never emits it |
| `pluck_fallback_unsupported` | grid | scalar grids whose patch cannot use grouped string rendering, including Engine macro-span scalar grids |
| `pluck_fallback_trigger` | grid | scalar grids rejected by trigger state or missing random state |
| `pluck_fallback_noise` | grid | scalar grids rejected while string noise excitation remains |
| `pluck_fallback_unprepared` | grid | scalar grids rejected because a string was unprepared |
| `pluck_fallback_params` | grid | scalar grids rejected because a string parameter or active note changed |
| `pluck_fallback_ratio` | grid | scalar grids rejected because a string ratio differed from one |
| `pluck_fallback_noise_amount` | grid | scalar grids rejected because noise amount was nonzero |
| `pluck_fallback_moving` | grid | scalar grids rejected because the delay was still moving |
| `pluck_fallback_short` | grid | scalar grids rejected because the delay was too short |
| `pluck_fallback_sum` | grid | sum of the fallback reason counters, derived from `perf::read` values |
| `pluck_main_frames` | frame | stereo frames rendered from the main tape section |
| `pluck_continuation_frames` | frame | stereo frames rendered from the continuation tape section |
| `pluck_edge_frames` | frame | stereo frames rendered from the edge tape section |
| `tracks` | track | tracks in the serialized all-Pluck song fixture |
| `nonzero_tracks` | track | tracks whose peak audio was above zero in the full-song render |
| `other_engine_events` | note | note-on events whose macro engine was not model 19 |
| `host_frames` | frame | frames the host sampler kernel returned |
| `guest_instructions` | guest ARM instruction | executed guest instructions in the marked kernel |
| `held`, `sweep`, `chord`, `changing`, `held_auto`, `changing_auto` | guest ARM instruction | per-workload guest instructions for Pad (`held`, `sweep`, `chord`) and Chords (`held`, `changing`, `held_auto`, `changing_auto`) |
| `total` | guest ARM instruction | sum of the workload instruction counters for Pad, Chords or the sampler mix |
| `mono_interpolation`, `stereo_interpolation`, `mono_mixing`, `stereo_mixing` | guest ARM instruction | sampler mix instructions per source and region (reported) |
| `interpolation`, `mixing`, `mono`, `stereo` | guest ARM instruction | sampler mix subtotals per region and per source |
| `edge_guard_reads` | guest memory read | reads that touch the guard bytes around the edge samples |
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
| `reference_<scenario>_ticks` | tick | reference submission-order schedule ticks for `imbalanced`, `serial`, `balanced`, `single` or `demo` |
| `reference_<scenario>_batch_max_ticks` | tick | longest reference batch in that scenario |
| `<scenario>_ticks` | tick | candidate ticks summed over all batches in that scenario |
| `<scenario>_batch_max_ticks` | tick | longest candidate batch in that scenario |
| `<scenario>_completions` | job | candidate job completions in that scenario |
| `<scenario>_distinct` | job | distinct `(batch, job)` completions in that scenario |
| `<scenario>_claims` | dispatch_claim | candidate lane claims in that scenario |
| `audio_frames` | frame | Demo stereo frames rendered with two helpers |
| `audio_identical` | boolean | two-helper and serial Demo sample buffers match |
| `mix_events` | voice | voices hashed in fixed mix order |
| `demo_batches` | batch | batches in the frozen Demo cost tape |
| `engine_dispatch_batches` | batch | nonempty batches captured from the production Engine |
| `engine_demo_costs_match` | boolean | captured production costs equal the frozen Demo tape |
| `engine_order_match` | boolean | captured production order equals the cost-aware policy |
| `ledger_entries` | job | candidate ledger rows written across every scenario |
| `reference_<combination>_ticks` | tick | merged fixed-job scheduler ticks for `dense3`, `dense6`, `dry3` or `dry6` |
| `reference_<combination>_idle` | lane_tick | merged schedule available lane-ticks minus useful primitive ticks |
| `reference_<combination>_sync` | sync_event | merged atomic claims, completion publications, barriers and wakes |
| `reference_<combination>_claims` | claim_attempt | merged atomic claim attempts including deterministic failures |
| `reference_<combination>_publications` | completion_publication | merged group completion publications |
| `reference_<combination>_barriers` | barrier_arrival | merged lane barrier arrivals |
| `reference_<combination>_wakes` | wake_notification | merged wake notifications |
| `bound_<combination>_ticks` | tick | sum of per-batch total-work and critical-path lower bounds |
| `<combination>_ticks` | tick | candidate completion ticks summed over 100 batches |
| `<combination>_idle` | lane_tick | candidate available lane-ticks minus useful primitive ticks |
| `<combination>_sync` | sync_event | candidate synchronization events summed over 100 batches |
| `<combination>_candidate_claims` | claim_attempt | candidate atomic claim attempts (reported) |
| `<combination>_candidate_publications` | completion_publication | candidate completion publications (reported) |
| `<combination>_candidate_barriers` | barrier_arrival | candidate barrier arrivals (reported) |
| `<combination>_candidate_wakes` | wake_notification | candidate wake notifications (reported) |
| `<combination>_ledger` | ledger_entry | candidate subjob ledger rows (reported) |
| `serial_fallback_ticks` | tick | dense workload on one lane with no helpers |
| `missing_helper_valid` | boolean | dry workload with two active lanes completes its full ledger |
| `uneven_tile_batches` | batch | batches whose mix tile block counts differ |
| `reference_ledger_entries` | ledger_entry | frozen merged ledger rows |
| `candidate_ledger_entries` | ledger_entry | candidate subjob ledger rows (reported) |
| `callbacks` | audio_callback_request | fixed callback requests per mode |
| `block_frames` | frame | stereo frames per callback |
| `audio_frames` | frame | rendered stereo frames across direct and Safe modes |
| `audio_identical` | boolean | Safe and direct sample buffers match |
| `direct_blocks` | audio_callback | direct Engine render blocks |
| `direct_notes_started` | note | notes started in direct playback |
| `direct_voice_requests` | voice_request | voice requests in direct playback |
| `direct_snapshot_submits` | snapshot | snapshots submitted during direct playback |
| `direct_snapshot_deletes` | snapshot | snapshots deleted after direct playback and teardown |
| `direct_clean_shutdown` | boolean | direct snapshot inventory and block count closed cleanly |
| `direct_callback_allocations` | allocation | callback-role heap allocations in direct playback |
| `direct_callback_frees` | free | callback-role heap frees in direct playback |
| `direct_callback_blocking_locks` | blocking_lock | callback-role blocking lock acquisitions in direct playback |
| `direct_callback_blocking_waits` | blocking_wait | callback-role blocking waits in direct playback |
| `direct_callback_io` | io_operation | callback-role I/O operations in direct playback |
| `direct_producer_audit_allowed` | boolean | direct producer events are only classified call sites |
| `direct_helper_audit_allowed` | boolean | direct helper events are only classified call sites |
| `direct_callback_poll_failures` | nonblocking_poll_failure | all failed nonblocking polls on the direct callback role |
| `direct_callback_incoming_poll_failures` | nonblocking_poll_failure | empty snapshot incoming polls on the direct callback role |
| `direct_callback_command_poll_failures` | nonblocking_poll_failure | empty command polls on the direct callback role |
| `safe_blocks` | audio_callback | Engine render blocks completed through the Safe producer |
| `safe_notes_started` | note | notes started in Safe playback |
| `safe_voice_requests` | voice_request | voice requests in Safe playback |
| `safe_snapshot_submits` | snapshot | snapshots submitted during Safe playback |
| `safe_snapshot_deletes` | snapshot | snapshots deleted after Safe playback and teardown |
| `safe_clean_shutdown` | boolean | Safe snapshot inventory, block count and producer join closed cleanly |
| `safe_deliveries` | delivery | nonempty Safe blocks delivered to the device callback |
| `safe_callback_allocations` | allocation | device callback-role heap allocations in Safe playback |
| `safe_callback_frees` | free | device callback-role heap frees in Safe playback |
| `safe_callback_blocking_locks` | blocking_lock | device callback-role blocking lock acquisitions in Safe playback |
| `safe_callback_blocking_waits` | blocking_wait | device callback-role blocking waits in Safe playback |
| `safe_callback_io` | io_operation | device callback-role I/O operations in Safe playback |
| `safe_producer_audit_allowed` | boolean | Safe producer events are only classified call sites |
| `safe_helper_audit_allowed` | boolean | Safe helper events are only classified call sites |
| `safe_callback_poll_failures` | nonblocking_poll_failure | failed nonblocking polls on the Safe device callback role |
| `safe_callback_empty_poll_failures` | nonblocking_poll_failure | empty ready queue polls on the Safe device callback role |
| `safe_callback_size_mismatch_polls` | nonblocking_poll_failure | device block-size mismatch polls on the Safe device callback role |
| `safe_producer_allocations` | allocation | Safe producer-role heap allocations |
| `safe_producer_frees` | free | Safe producer-role heap frees |
| `safe_producer_blocking_locks` | blocking_lock | Safe producer-role blocking lock acquisitions |
| `safe_producer_blocking_waits` | blocking_wait | all Safe producer-role blocking waits, classified as queue-space waits |
| `safe_producer_io` | io_operation | Safe producer-role I/O operations |
| `safe_producer_poll_failures` | nonblocking_poll_failure | all failed nonblocking polls on the Safe producer role |
| `safe_producer_space_waits` | blocking_wait | Safe producer waits for a free delivery slot |
| `safe_producer_space_poll_failures` | nonblocking_poll_failure | failed nonblocking Safe producer slot acquisitions |
| `safe_producer_incoming_poll_failures` | nonblocking_poll_failure | empty snapshot incoming polls on the Safe producer role |
| `safe_producer_command_poll_failures` | nonblocking_poll_failure | empty command polls on the Safe producer role |
| `fixtures` | fixture | fixed fixtures in the rank 18 audio corpus |
| `main_frames` | frame | main stereo frames summed over the fixed fixtures |
| `continuation_frames` | frame | continuation stereo frames summed over the fixed fixtures |
| `channel_samples_per_fixture` | channel_sample | stereo channel samples compared per fixture |
| `compared_channel_samples` | channel_sample | scalar/vector channel sample pairs compared across all fixtures |
| `samples_outside_bound` | channel_sample | scalar/vector channel sample pairs that differ by more than their fixture allows |
| `span_frames_3` / `span_frames_4` / `span_frames_5` | call | callback spans of 3, 4 and 5 frames across all fixtures |
| `span_grids_3` / `span_grids_4` / `span_grids_5` | call | full-grid callback spans of 3, 4 and 5 grids across all fixtures |
| `pad_vector_frames` | frame | frames produced by the vector Pad oscillator path |
| `wavetable_vector_voice_blocks` | voice_block | wavetable voices rendered together by the vector group path, summed over grid blocks |
| `sampler_vector_frames` | frame | frames processed by the vector sampler interpolation path |
| `pan_vector_frames` | frame | frames processed by the vector pan path |
| `scale_vector_frames` | frame | frames processed by the vector gain-ramp path |
| `scalar_tail_frames` | frame | frames processed by scalar tails after vector chunks |
| `compared_callbacks` | audio_callback | callbacks with helpers compared with the serial run |
| `rendered_frames` | frame | stereo frames summed over the nine `helper-lanes` runs |
| `chord_wakes` | wake | parameter jumps rendered by `chord-wake` |
| `compared_frames` | frame | frames `chord-wake` compared between its two renders |
| `compared_scenes` | scene | scenes `kernel-bounds` compared over three rates |
| `compared_samples` | sample | samples `kernel-bounds` compared between its scalar and NEON builds |
| `wet_mix_dispatches` | dispatch | voice mixes with effect sends shared out to the helpers |
| `effect_dispatches` | dispatch | callbacks whose chorus, delay and reverb were shared out to the helpers |
| `constant_parameter_evaluations` / `changed_parameter_evaluations` / `automated_parameter_evaluations` | evaluation | cache misses computing base track macro and tone settings with automation and locks |
| `constant_macro_param_evaluations` / `changed_macro_param_evaluations` / `automated_macro_param_evaluations` | evaluation | cache misses constructing base `MacroParams` values |
| `constant_filter_evaluations` / `changed_filter_evaluations` / `automated_filter_evaluations` | evaluation | cache misses computing enabled `ToneStage` filter coefficients |
| `constant_updates` / `changed_updates` / `automated_updates` | update | control updates rendered in each rank 06 workload |
| `automated_notes_started` | note | notes started in the automated rank 06 workload |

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
    "guest_instructions": 22697,
    "host_frames": 1026
  },
  "limits": {
    "guest_instructions": 22697,
    "host_frames": 1026
  },
  "output_digest": "sha256:a6f7e508bc05ea993e999920d5d9cf77c1e18d3e40760306133ca04944a46f6c",
  "reference": {
    "revision": "985046e0b73053b7f52020daa37a8fd0cdb15596",
    "sha256": "sha256:7bf65cd7e278bcb3bfde8023637f97970bd6b350d056a57404a432e83a0f8016"
  },
  "verdict": "pass"
}
```

`limits` holds the integer limits copied from the reference.
A counter listed in `reported` may change in either direction.
A counter listed in `improvement` must satisfy `candidate × 100 ≤ limit × percent`.
Every other counter must match exactly.
There is no tolerance, retry or slower-result acceptance.

A failed check prints one readable line and one machine-readable line per difference:

```
FAIL 00/editor: counters.canvas_fills expected 58555 actual 58556
DIFF {"case":"00/editor","field":"counters.canvas_fills","expected":58555,"actual":58556}
```

## Negative controls

`./tools/perf selfcheck` runs 71 mutations through the same comparison path and requires each to be rejected with concrete expected and actual values.
It also runs two passing controls, `subdivision-at-limit` and `pluck-post-merge-at-limit`, and requires the largest accepted values to pass:

| Control | Injection | Asserted difference |
| --- | --- | --- |
| One excess operation | Editor draws one extra 1 × 1 canvas fill | `counters.canvas_fills` 58,555 → 58,556, `counters.canvas_pixels` 29,899,606 → 29,899,607, and the output digest |
| One altered sample | One low bit flipped in host sampler output | `output_digest` differs from the reference |
| One lost queue event | The locate event is dropped from the tape | `counters.queue_events_applied` 6 → 5, note starts and note events 4 → 2, and the output digest |
| One lost trace event | The first parsed stage event is removed after parsing | `counters.trace_events` 78 → 77, `counters.stage_setup_ticks` 45 → 40, and the output digest |
| One lost formatted event | The first formatted stage line is removed after formatting | `counters.trace_events_lost` 0 → 1 and the output digest |
| Missing fixture | Queue tape path absent | `inputs.queue_tape` expected hash, actual `missing` |
| Missing trace expectation | Render expected path absent | `inputs.render_expected` expected hash, actual `missing` |
| Restored submission order | Rank 01 dispatch policy ignores cost-aware order | `counters.imbalanced_ticks` 1,000 → 1,100, `counters.imbalanced_batch_max_ticks` 10 → 11, `counters.imbalanced_claims` 500 → 400, `counters.demo_ticks` 1,291,287 → 1,399,521, `counters.demo_batch_max_ticks` 3,655 → 3,995, `counters.demo_claims` 12,606 → 8,901, and the output digest |
| Missing demo cost tape | Rank 01 demo cost path absent | `inputs.demo_costs` expected hash, actual `missing` |
| Altered pluck sample | One low bit flipped in the Pluck host output | `output_digest` differs from the reference |
| Altered master sample | One low bit flipped in the Demo master output | `output_digest` differs from the reference |
| Missing pluck tape | Rank 02 Pluck tape path absent | `inputs.pluck_tape` expected hash, actual `missing` |
| Pluck over instruction budget | Reported guest instruction count exceeds the 95% limit | `counters.guest_instructions` expected `753,678,114`, actual `753,678,115` |
| Pluck scalar grid regression | Reported scalar grids exceed the reference limit | `counters.pluck_scalar_grids` expected `34,004`, actual `34,005` |
| Pluck post-merge over limit | Reported guest instruction count is one above the post-merge limit | `counters.guest_instructions` expected `435,182,965`, actual `435,182,966` |
| Pluck strict scalar grid regression | Reported scalar grids exceed 640 | `counters.pluck_scalar_grids` expected `640`, actual `641` |
| Missing pluck grid | One host grid is removed without over-budget instructions | Case fails with `twill_perf: pluck: the guest rendered 210468 grids, the host rendered 210467` |
| Altered song sample | One low bit flipped in the all-Pluck song output | `output_digest` differs from the reference |
| Altered chords sample | The first digit of the `held` digest is changed | `output_digest` differs from the reference |
| Missing chords expected | Rank 04 Chords expected digest file absent | `inputs.chords_expected` expected hash, actual `missing` |
| Missing chords tape | Rank 04 Chords tape absent | `inputs.chords_tape` expected hash, actual `missing` |
| Altered chords demo sample | One low bit flipped in the Demo master audio output | `output_digest` differs from the reference |
| Missing chords demo expected | Rank 04 Demo master expected header absent | `inputs.chords_demo_expected` expected hash, actual `missing` |
| Missing pluck song fixture | Rank 02 serialized all-Pluck fixture absent | `inputs.pluck_song` expected hash, actual `missing` |
| Missing pluck song expected | Rank 02 all-Pluck expected digest file absent | `inputs.pluck_song_expected` expected hash, actual `missing` |
| Missing subdivision tape | Rank 01 subdivision tape path absent | `inputs.subdivision_tape` expected hash, actual `missing` |
| Missing subdivision expected | Rank 01 subdivision expected path absent | `inputs.subdivision_expected` expected hash, actual `missing` |
| Duplicate subdivision completion | The first candidate subjob is recorded twice | Case fails with `twill_perf: subdivision: duplicate completion in ledger` |
| Omitted subdivision job | All subjobs of the first job are removed | Case fails with `twill_perf: subdivision: omitted job completion in ledger` |
| Altered subdivision sample | The audio digest's low bit is flipped | `output_digest` differs from the reference |
| Subdivision ticks over limit | Every combination is set one tick above its 70% tick limit | `counters.<combination>_ticks` expected floor of 70% of the reference, actual one more for `dense3`, `dense6`, `dry3`, `dry6` |
| Subdivision idle over limit | Every combination is set one lane-tick above its 50% idle limit | `counters.<combination>_idle` expected floor of 50% of the reference, actual one more for all four combinations |
| Subdivision sync over limit | Every combination is set one event above its 50% sync limit | `counters.<combination>_sync` expected floor of 50% of the reference, actual one more for all four combinations |
| Callback allocation | Direct callback role allocates one 64-byte block | `counters.direct_callback_allocations` 0 → 1 |
| Callback free | Direct callback role frees one pre-allocated block | `counters.direct_callback_frees` 0 → 1 |
| Callback blocking lock | Direct callback role acquires and releases one mutex | `counters.direct_callback_blocking_locks` 0 → 1 |
| Callback blocking wait | Direct callback role sleeps once | `counters.direct_callback_blocking_waits` 0 → 1 |
| Callback I/O | Direct callback role reads one byte from the expected-output file | `counters.direct_callback_io` 0 → 1 |
| Callback C allocation | Direct callback role calls `malloc` | `counters.direct_callback_allocations` 0 → 1 |
| Callback C free | Direct callback role calls `free` | `counters.direct_callback_frees` 0 → 1 |
| Callback C zeroed allocation | Direct callback role calls `calloc` | `counters.direct_callback_allocations` 0 → 1 |
| Callback C reallocation | Direct callback role calls `realloc` on a live block | `counters.direct_callback_allocations` 0 → 1 and `counters.direct_callback_frees` 0 → 1 |
| Callback condition wait | Direct callback role waits on a `std::condition_variable` | `counters.direct_callback_blocking_locks` 0 → 1 and `counters.direct_callback_blocking_waits` 0 → 1 |
| Safe device size mismatch | Safe callback records one mismatched device block poll | `counters.safe_callback_size_mismatch_polls` 0 → 1, `counters.safe_callback_poll_failures` 0 → 1, and the output digest |
| Missing realtime tape | Rank 17 tape path absent | `inputs.realtime_tape` expected hash, actual `missing` |
| Missing realtime expected | Rank 17 expected-output path absent | `inputs.realtime_expected` expected hash, actual `missing` |
| Missing audio equivalence tape | Rank 18 fixture tape path absent | `inputs.audio_equiv_tape` expected hash, actual `missing` |
| Missing audio equivalence expected | Rank 18 expected output path absent | `inputs.audio_equiv_expected` expected hash, actual `missing` |
| Audio equivalence first sample flip | One low bit flipped in the sampler-loop fixture, frame 0, channel 0 | Case fails naming `fixture=sampler-loop frame=0 channel=0`, scalar bits `0x00000000`, vector bits `0x00000001` and `differences=1` |
| Audio equivalence boundary sample flip | One low bit flipped in the sampler-loop fixture, frame 4096, channel 1 | Case fails naming `fixture=sampler-loop frame=4096 channel=1`, scalar bits `0xbe96af0a`, vector bits `0xbe96af0b` and `differences=1` |
| Audio equivalence final sample flip | One low bit flipped in the sampler-loop fixture, frame 5119, channel 0 | Case fails naming `fixture=sampler-loop frame=5119 channel=0`, scalar bits `0x39fd766d`, vector bits `0x39fd766c` and `differences=1` |
| Audio equivalence altered Pluck | 0.001 added to the first Pluck sample | Case fails naming `fixture=pluck frame=0 channel=0`, scalar bits `0x00000000`, vector bits `0x3a83126f` and `differences=1` |
| Audio equivalence vector disabled | Rank 18 vector guest replaced by the scalar guest | Case fails with `missing coverage fixture=pluck path=pluck_grouped actual=0` |
| Altered helper callback | One low bit flipped in the last callback digest with two helpers at 48 kHz | Case fails with `mismatch rate=48000 helpers=2 scene=rising-send callback=41` |
| Altered helper value | 0.01 added to the last `rising-send` sample with two helpers at 48 kHz | Case fails with `difference 1.0e-02 rate=48000 helpers=2 scene=rising-send callback=41` |
| Missing helper callback | The last callback with two helpers at 48 kHz is dropped | Case fails with `short run rate=48000 helpers=2 scene=rising-send callbacks=41 of 42` |
| Empty helper run | The guest output with two helpers at 48 kHz is emptied | Case fails with `short run rate=48000 helpers=2 scene=steady callbacks=0 of 42` |
| Helpers left out of rendering | Two helpers start but the callbacks render without them | Case fails with `wrong effect path rate=48000 helpers=2 scene=steady effect_dispatches=0` |
| Missing steady fixture | Rank 06 interaction tape path absent | `inputs.steady_tape` expected hash, actual `missing` |
| Missing steady expected | Rank 06 expected output path absent | `inputs.steady_expected` expected hash, actual `missing` |
| Altered steady sample | One low bit flipped in the rank 06 constant output | `output_digest` differs from the reference |
| Steady excess evaluation | Rank 06 constant filter evaluation count incremented by one | `counters.constant_filter_evaluations` expected 1, actual 2 |
| Altered sampler mix sample | The first digit of the `mono` digest is changed | `output_digest` differs from the reference |
| Sampler mix over-read | The edge guest declares one frame more than the sample holds | `counters.edge_guard_reads` expected 0, actual above 0, and the output digest |
| Missing sampler mix tape | Rank 07 tape path absent | `inputs.sampler_mix_tape` expected hash, actual `missing` |
| Missing sampler mix expected | Rank 07 expected digest file absent | `inputs.sampler_mix_expected` expected hash, actual `missing` |

The command then reruns ranks 00, 01, 16, 02, 03, 04, 05, 06, 07, 17 and 18 without mutations and requires them to pass.
A rejection that names no expected or actual value is itself a failure.

The reference file of each case also pins its input hashes:

| Reference | SHA-256 |
| --- | --- |
| `references/00/editor.json` | `44462e28a9fbaa13ed750eafc3770acfa1677dc109ede1288011926e4d2fc385` |
| `references/00/audio-kernel.json` | `7bf65cd7e278bcb3bfde8023637f97970bd6b350d056a57404a432e83a0f8016` |
| `references/00/queue.json` | `5879611aaf3edf1015ab99dc97d944ee8366714637ac3fee9a0aa70f0b1647ec` |
| `references/16/render-trace.json` | `65e042b929a8413a283ca31666420f170649410e39cf863ca728a73f1ad9d218` |
| `references/01/dispatch.json` | `5ea356cc0ff64e74647f160ffa3727e58913b22dadd1ee4f49f30fe773c847ef` |
| `references/01/subdivision.json` | `5031cf5f26990b4b7785876bbca63e17777b5f7786e84992bd24f911c20093f9` |
| `references/02/pluck.json` | `e27734e4354c90be17ec7d70627ef029bf684466d8d95ca13e99088213aa708f` |
| `references/02/pluck-master.json` | `830d68dc66e5d2d434ea52919570ae439147c660128fa978a694ad602bb05f15` |
| `references/02/pluck-song.json` | `bd076e9153f4909daf251ae81920ce4fdf39e6ebbbea13f437f28088fd4b5610` |
| `references/03/pad.json` | `5ccf6fed8469305fb651972222c3f69c37009e0848d0907801c71a148d6c5893` |
| `references/04/chords.json` | `fc4d70dd354180faf48f35ebffd39d0185d2f469bdd1c5e4007f2562a6025a3d` |
| `references/04/chords-demo.json` | `168ad6fd483164c51b071fd8622f8fe1b895319be68a4588454951b8ff2eab9b` |
| `references/05/worker-waits.json` | `0e065b8edfdfa4a7a32960306d6a8303b26bd4fd543c33005eb6dee091b645e8` |
| `references/06/steady-voices.json` | `9305836fdfd14d91ca865a03e8367be66f122e875ead30d63436b87c2bf6ca45` |
| `references/07/sampler-mix.json` | `5cc54a7f55b4da7d416aa0f968fdc18302a45a296925c555b3589538532eee5a` |
| `references/17/realtime-audio.json` | `b4e2669c2697e3beb6cd66e123dca2a53fac4495c0550b753eabc9248799014d` |
| `references/18/audio-equivalence.json` | `82f77a992f6a66d2cdfcd0f5fa1549cfac5d14c6483a0b42af14560c7734ac1a` |
| `references/18/helper-lanes.json` | `12830b621c615967d04a453d55ce3cb639f8ac53447439f00f05201c4f1325d9` |
| `references/18/chord-wake.json` | `ffa5b63bc9fa46cf8b6cb52318a776aca01ba0f2afc36cef4a975601d5863b26` |
| `references/18/kernel-bounds.json` | `be2ee2537925e212c9d3c4c0505d55f11a0fbe8d863f4ff73c9f3374212f6baa` |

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
