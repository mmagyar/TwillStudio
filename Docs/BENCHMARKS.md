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
Run the tests with `ctest --test-dir build/host --output-on-failure`.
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
- All but the last clips cannot move right into the unselected last clips. Every edit is rejected with `No room to move them`.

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

| Case                                                               | Run 1            | Run 2           | Run 3            |
| ------------------------------------------------------------------ | ---------------: | --------------: | ---------------: |
| piano roll redraw: small sparse, unfolded, empty selection         | 495.4 / 1053.9   | 300.0 / 414.7   | 391.2 / 456.5    |
| piano roll redraw: large sparse, unfolded, empty selection         | 894.4 / 2414.6   | 617.5 / 739.0   | 396.8 / 785.8    |
| piano roll redraw: large sparse, folded, empty selection           | 944.7 / 4490.6   | 887.0 / 987.8   | 472.7 / 1035.5   |
| piano roll redraw: large dense, unfolded, empty selection          | 1779.1 / 7214.5  | 1592.7 / 2924.7 | 1093.7 / 2579.8  |
| piano roll redraw: large dense, folded, empty selection            | 1737.1 / 3837.9  | 1376.7 / 1855.6 | 1221.1 / 1929.4  |
| piano roll redraw: large dense, unfolded, full selection           | 1694.1 / 4339.1  | 1246.0 / 1873.5 | 1618.6 / 2280.1  |
| piano roll redraw: large dense, folded, full selection             | 1774.7 / 5247.2  | 1411.6 / 1881.5 | 1579.4 / 3055.7  |
| piano roll edit: large dense, unfolded, full selection pitch move  | 8644.9 / 22830.8 | 6299.4 / 8166.1 | 6910.6 / 10078.0 |
| piano roll edit: large dense, folded, full selection pitch move    | 8648.2 / 16076.0 | 6434.8 / 8264.6 | 5434.0 / 8475.8  |
| arrangement redraw: small sparse, empty selection                  | 835.6 / 993.4    | 579.6 / 1116.6  | 850.5 / 1021.2   |
| arrangement redraw: large sparse, empty selection                  | 1822.7 / 3886.5  | 1570.5 / 2039.4 | 1343.6 / 2719.2  |
| arrangement redraw: large sparse, full selection                   | 552.7 / 1093.4   | 789.5 / 1035.1  | 789.1 / 1074.3   |
| arrangement edit: large, clip move accepted                        | 2872.9 / 3674.9  | 2408.3 / 3246.4 | 2621.5 / 4045.5  |
| arrangement edit: large, all clips move one bar                    | 2980.7 / 4640.1  | 2606.0 / 4281.6 | 2599.1 / 3040.4  |
| arrangement edit: large, all but the last clips blocked at the end | 1107.3 / 3936.3  | 800.2 / 1127.0  | 932.4 / 1112.5   |
