# ADR 0003: Select SDL2's native Vita renderer

Status: Accepted for the Vita build. Physical-device operation remains unverified.

## Context

The VitaSDK SDL2 package links several renderer backends.
SDL2 tries OpenGL and OpenGL ES before its Vita GXM renderer when Twill asks for an accelerated renderer without choosing one.
In Vita3K's OpenGL frontend, the first Twill package installed and started but encountered a null access during startup after trying to load a missing Vita shader compiler.

## Decision

Set SDL's render-driver hint to `VITA gxm` on Vita.
Keep the existing SDL2 canvas, texture format, and renderer selection on other targets.

## Evidence

After rebuilding with the hint, the same Vita3K version and OpenGL backend displayed Twill's 960 × 544 arrangement.
Sending Enter, Vita3K's mapping for Start, moved Twill's transport from 1.1 to 2.2 while the demo was playing.
The successful run used no installed firmware in the emulator profile.
The [port checklist](../PS-VITA-PORT.md) records the Vita3K graphics and audio results.
