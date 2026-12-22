# ADR 0006: Cap playback drawing on Vita at 30 frames a second

Status: Accepted. Supersedes the frame-rate decision in [ADR 0005](0005-use-vita-heap-and-standard-voice-pool.md).

## Context

ADR 0005 removed a 30 fps cap on the whole app because its effect had not been measured separately.
A physical Vita 1000 at 333 MHz rendered the Stress 3 Safe passage at about 1.37× real time offline, yet about half of its blocks were late during live playback.
The app redrew the top bar on every frame while playing.

## Decision

Redraw the top bar only when a value in it changes.
On Vita, draw the playhead, meters and top bar readouts at most 30 times a second while playing.
Input, MIDI and engine updates keep the display rate. Presses and edits draw on the next frame.

## Consequences

Two live runs of each build on that Vita at 333 MHz gave these late blocks. Offline speed was the same in both builds.

| Workload      |           Before |            After |
| ------------- | ---------------: | ---------------: |
| Stress 3 Safe | 192/384, 184/384 |   16/384, 17/384 |
| Stress 2 Low  | 643/768, 647/768 | 469/768, 493/768 |

Both builds used the same benchmark status text, so the difference comes from drawing.
The measurement covers the top bar change and the cap together. The share due to the cap alone is unknown.
Playhead and meter motion is coarser during playback.
