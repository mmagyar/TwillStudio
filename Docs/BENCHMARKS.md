# Editor benchmark baseline

`twill_bench` measures real editor frames and edits in the arrangement and the piano roll.
Fixtures are deterministic small and large projects.
Fixture creation and app startup stay outside every timed operation.

## Run it

Build a Release host binary and run it from the repository root:

```sh
cmake -S . -B build/host -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/host --target twill_bench
./build/host/twill_bench
```

Run the command three times on one host and compare the workload lines.
The exit status is 0 only when every case redrew and every edit matched its expected result.
A skipped redraw, an unexpected edit result, or a failed fixture reports `FAIL` and exits 1.
Run the tests separately with `ctest --test-dir build/host --output-on-failure`.
The baseline host passed both tests.

`./build/host/twill_bench <width> <height> <scale>` changes the view size.
The default is 1024 x 768 at scale 2.

## Fixtures

| Fixture | Tracks | Clips | Bars | Notes | Use |
|---|---|---|---|---|---|
| Small | 2 | 4 | 8 | 48 | Small piano roll and arrangement |
| Large sparse | 8 | 128 | 64 | 2048 | Long arrangement and sparse open clip |
| Large dense | 8 | 128 | 64 | 2416 | Open clip with 384 notes |
| Blocked | 8 | 129 | 64 | 2040 | Clip move into its neighbour |
| Spaced | 8 | 128 | 64 | 2048 | Clip move into an empty bar |

The piano roll cases open the first clip on track 1.
The dense fixture has 126 visible notes unfolded and 21 folded at the default view size.
The sparse fixture has 4 visible notes unfolded and 1 folded.
The large arrangement shows 14 visible clips at its start.
The blocked fixture puts one-bar clips at bars 1 and 2, so moving right from bar 1 is rejected.

## Checked outcomes

- Piano roll redraws cover small and large projects, folded and unfolded views, sparse and dense notes, and empty and full selections.
- Piano roll edits move all 384 selected notes one row down or up. Every edit is applied and the selection remains complete.
- Arrangement redraws cover the small and large projects with empty and full selections. The full selection is scrolled with the wheel.
- A clip moves right into an empty bar and left again. Every edit is applied.
- A clip blocked by its neighbour stays at bar 1. Every edit is rejected.
- The full arrangement selection moves right one bar and back. Every edit is applied.
- The full arrangement selection cannot move left from the start. Every edit is rejected.

Every case reports its workload, operation count, redraw count, and median and 95th percentile time per operation in microseconds.
The three baseline runs had identical workload and outcome counts: 100 operations per case, 100 redraws per case, and 100 applied or 100 rejected edits per edit case.

## Baseline host

| Item | Value |
|---|---|
| CPU | Intel Core i7-4790K at 4.00 GHz, 4 cores and 8 threads |
| OS | Linux 7.0.0-44-generic, x86_64 |
| Compiler | GCC 15.2.0 |
| CMake | 4.2.3 |
| Generator | Ninja |
| Build type | Release (`-O3 -DNDEBUG`) |
| Command | `./build/host/twill_bench` |

The host was not pinned to a core.
Workload counts and outcomes were identical in every run.
Median and 95th percentile spreads are shown below; p95 varies most with host scheduling.

## Timings

Each cell is the run's median / 95th percentile in microseconds per operation.

| Case | Run 1 | Run 2 | Run 3 |
|---|---:|---:|---:|
| piano roll redraw: small sparse, unfolded, empty selection | 368.4 / 423.2 | 571.9 / 5032.8 | 394.5 / 630.8 |
| piano roll redraw: large sparse, unfolded, empty selection | 625.4 / 749.5 | 746.8 / 6728.1 | 712.4 / 1760.1 |
| piano roll redraw: large sparse, folded, empty selection | 761.6 / 896.7 | 910.9 / 8042.8 | 787.6 / 973.0 |
| piano roll redraw: large dense, unfolded, empty selection | 1631.9 / 3380.2 | 1807.8 / 8688.8 | 1713.2 / 2867.5 |
| piano roll redraw: large dense, folded, empty selection | 1782.7 / 4996.7 | 1942.3 / 15199.2 | 1681.4 / 5182.0 |
| piano roll redraw: large dense, unfolded, full selection | 1721.5 / 5335.6 | 1795.9 / 5871.0 | 1624.7 / 4556.5 |
| piano roll redraw: large dense, folded, full selection | 1863.0 / 4097.7 | 3318.9 / 9472.6 | 1746.5 / 3730.7 |
| piano roll edit: large dense, unfolded, full selection pitch move | 9120.9 / 16004.3 | 10466.7 / 30921.2 | 8194.7 / 13600.7 |
| piano roll edit: large dense, folded, full selection pitch move | 8367.3 / 17930.1 | 11012.0 / 25953.0 | 9564.6 / 21503.4 |
| arrangement redraw: small sparse, empty selection | 737.4 / 2294.0 | 1115.0 / 4400.8 | 931.9 / 1708.1 |
| arrangement redraw: large sparse, empty selection | 1899.3 / 2902.9 | 2765.1 / 10161.0 | 2341.4 / 5517.0 |
| arrangement redraw: large sparse, full selection | 789.7 / 977.4 | 861.4 / 1448.3 | 893.4 / 2913.4 |
| arrangement edit: large, clip move accepted | 2913.6 / 7093.3 | 3343.1 / 9828.4 | 3291.4 / 9194.4 |
| arrangement edit: large, clip move rejected by its neighbour | 867.6 / 1981.5 | 1054.8 / 7103.4 | 902.4 / 1968.5 |
| arrangement edit: large, all clips move one bar | 2723.4 / 6404.2 | 3488.7 / 15474.9 | 3254.4 / 8014.8 |
| arrangement edit: large, all clips blocked at the start | 837.9 / 1858.2 | 1031.4 / 6123.9 | 870.8 / 3658.2 |

`BUILDING.md` keeps the build commands and the other tools.
