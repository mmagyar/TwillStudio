# ADR 0002: Recover interrupted Vita save replacements

Status: Accepted for the Vita port. The native tests and Vita3K cover interrupted-process recovery.

## Context

Twill's SDL2 adapter writes a temporary file and renames it over the previous save.
[VitaSDK's C runtime](https://github.com/vitasdk/newlib/blob/vita/newlib/libc/sys/vita/syscalls.c#L419-L429) removes the destination before renaming.
An interruption at that point can leave the destination missing.

## Decision

Keep project paths and file formats unchanged.
Place a temporary file and a backup beside the destination on the same Vita mount.
Finish and flush the temporary file before moving an existing destination to the backup.
Only rename to vacant paths during replacement.
Delete the backup after the new destination is in place.

When reading after an interruption, a present destination takes precedence over a stale backup.
If the destination is missing, recover the backup only when the staging file also exists. The promotion consumes the staging file, so a backup left after promotion cannot resurrect a project moved outside Twill.
Keep the staging path present while retrying an interrupted write. A partial staging file is a recovery marker, and only the complete backup can be opened in that state.
Delete the backup before deleting the live file or the staging marker.

## Verification

Exercise complete writes and the interruption states with a test fixture on the host.
Check failures before publishing and reconstruct both pre- and post-promotion states on the host. Seed the interrupted state in Vita3K, load it, edit it, and verify that the next save removes the sidecars.
Check that project browsing does not show the internal files, and that deleting a project cannot resurrect its backup.
Recovery from an interrupted process and durability after abrupt power loss are separate claims.
Record the verified cases under FS-04 in the [port checklist](../PS-VITA-PORT.md).
