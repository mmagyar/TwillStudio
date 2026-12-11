# ADR 0002: Recover interrupted Vita save replacements

Status: Proposed. Verify the recovery states before shipping.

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
If the destination is missing and a backup exists, use the backup as the last complete save.
Never treat a leftover temporary file as complete.
Resolve an interrupted replacement before processing another write or a user-requested delete of the same file.

## Verification

Exercise complete writes and the interruption states with a test fixture on the host.
Inject failures around both rename operations and test recovery on Vita storage.
Check that project browsing does not show the internal files, and that deleting a project cannot resurrect its backup.
Recovery from an interrupted process and durability after abrupt power loss are separate claims.
Record the verified cases under FS-04 in the [port checklist](../PS-VITA-PORT.md).
