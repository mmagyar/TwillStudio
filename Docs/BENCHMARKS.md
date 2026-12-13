# Editor benchmark baseline

`twill_bench` measures real editor frames and edits in the arrangement and the piano roll.
Fixtures are deterministic small and large projects.
Fixture creation and app startup stay outside every timed operation.

## Run it

Build the Release host benchmark and tests as [BUILDING.md](../BUILDING.md#tools) describes, then run the benchmark from the repository root:

```sh
./build/host/twill_bench
```

Run the command three times on one host and compare the workload lines.
The editor exit status is 0 only when every editor case redrew and every edit matched its expected result.
A skipped view redraw, an unexpected edit result, or a failed fixture reports `FAIL` and exits 1.
Run the tests as [BUILDING.md's Tests section](../BUILDING.md#tests) describes.
The baseline host passed both `twill_tests` and `twill_vita_storage_tests`.

`./build/host/twill_bench <width> <height> <scale>` changes the view size.
The default is 1024 x 768 at scale 2.

## Fixtures

| Fixture      | Tracks | Clips | Bars | Notes | Use                                   |
| ------------ | ------ | ----- | ---- | ----- | ------------------------------------- |
| Small        | 2      | 4     | 8    | 48    | Small piano roll and arrangement      |
| Large sparse | 8      | 128   | 64   | 2048  | Long arrangement and sparse open clip |
| Large dense  | 8      | 128   | 64   | 2416  | Open clip with 384 notes              |
| Spaced       | 8      | 128   | 64   | 2048  | Clip move into an empty bar           |

The piano roll cases open the first clip on track 1.
The dense fixture has 126 visible notes unfolded and 21 folded at the default view size.
The sparse fixture has 4 visible notes unfolded and 1 folded.
The large arrangement shows 14 visible clips at its start.

## Checked outcomes

- Piano roll redraws cover small and large projects, folded and unfolded views, sparse and dense notes, and empty and full selections.
- Piano roll edits move all 384 selected notes one row down or up. Every edit is applied and the selection remains complete.
- Arrangement redraws cover the small and large projects with empty and full selections. The full selection is scrolled with the wheel.
- A clip moves right into an empty bar and left again. Every edit is applied.
- The full arrangement selection moves right one bar and back. Every edit is applied.
- The selection holds 120 of 128 clips, and all but the last clips cannot move right into the unselected last clips. Every edit is rejected with `No room to move them`.

Every case reports its workload, operation count, redraw count, and median and 95th percentile time per operation in microseconds.
The three baseline runs had identical workload and outcome counts: 100 operations per case, 100 redraws per case, and 100 applied or 100 rejected edits per edit case.

## Baseline host

| Item       | Value                                                  |
| ---------- | ------------------------------------------------------ |
| CPU        | Intel Core i7-4790K at 4.00 GHz, 4 cores and 8 threads |
| OS         | Linux 7.0.0-44-generic, x86_64                         |
| Compiler   | GCC 15.2.0                                             |
| CMake      | 4.2.3                                                  |
| Generator  | Ninja                                                  |
| Build type | Release (`-O3 -DNDEBUG`)                               |
| Command    | `./build/host/twill_bench`                             |

The host was not pinned to a core.
Median and 95th percentile spreads are shown below; p95 varies most with host scheduling.

## Timings

Each cell is the run's median / 95th percentile in microseconds per operation.

| Case                                                               | Run 1           | Run 2           | Run 3           |
| ------------------------------------------------------------------ | --------------: | --------------: | --------------: |
| piano roll redraw: small sparse, unfolded, empty selection         | 264.6 / 466.2   | 246.1 / 261.6   | 249.7 / 349.5   |
| piano roll redraw: large sparse, unfolded, empty selection         | 448.9 / 690.2   | 503.5 / 867.4   | 397.1 / 593.1   |
| piano roll redraw: large sparse, folded, empty selection           | 496.8 / 843.9   | 570.2 / 877.4   | 469.5 / 705.2   |
| piano roll redraw: large dense, unfolded, empty selection          | 994.9 / 1748.9  | 1048.0 / 1714.0 | 1169.3 / 1670.4 |
| piano roll redraw: large dense, folded, empty selection            | 1151.8 / 1749.0 | 1055.6 / 1679.4 | 1099.6 / 1599.2 |
| piano roll redraw: large dense, unfolded, full selection           | 997.6 / 1752.9  | 1020.4 / 1680.3 | 977.6 / 1426.8  |
| piano roll redraw: large dense, folded, full selection             | 1018.3 / 1732.1 | 1153.5 / 1705.1 | 1003.6 / 1492.9 |
| piano roll edit: large dense, unfolded, full selection pitch move  | 5092.2 / 8207.7 | 5335.6 / 7985.4 | 4885.1 / 7045.8 |
| piano roll edit: large dense, folded, full selection pitch move    | 5373.9 / 8149.3 | 5278.7 / 8150.9 | 5746.3 / 7585.6 |
| arrangement redraw: small sparse, empty selection                  | 560.9 / 604.8   | 840.6 / 1252.8  | 569.5 / 622.9   |
| arrangement redraw: large sparse, empty selection                  | 1092.3 / 2194.1 | 2050.1 / 4974.2 | 1088.9 / 1562.7 |
| arrangement redraw: large sparse, full selection                   | 523.9 / 787.9   | 723.9 / 924.3   | 559.6 / 814.3   |
| arrangement edit: large, clip move accepted                        | 1782.9 / 3253.8 | 2244.7 / 3071.5 | 1736.8 / 2584.8 |
| arrangement edit: large, all clips move one bar                    | 1700.8 / 3269.4 | 1656.5 / 3075.3 | 1660.0 / 2051.8 |
| arrangement edit: large, all but the last clips blocked at the end | 747.6 / 1100.8  | 780.1 / 1089.5  | 584.5 / 849.5   |
