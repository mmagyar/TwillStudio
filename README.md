<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="Docs/images/logo/twill-logo-dark-transparent-4x.png">
    <img src="Docs/images/logo/twill-logo-light-transparent-4x.png" alt="Twill Studio" height="208">
  </picture>
</p>

# Twill Studio for PlayStation Vita

This fork ports [LiminalKid’s Twill Studio](https://github.com/LiminalKid/TwillStudio) to the PS Vita.
Build songs with synthesizers and samples, edit notes in the piano roll and export your mix as a WAV file.

**Playback can drop out even on Safe.** Earlier builds played the demo on a [physical Vita](Docs/PS-VITA-PORT.md#physical-vita-default-song-playback),
but the busier second half could stutter.
Tests in the Vita3K emulator do not establish uninterrupted playback on hardware.

## Build the Vita package

With Docker and `unzip` installed, run these commands from the root of a fresh checkout in a Unix shell.
The pinned image includes VitaSDK and SDL2.

```sh
docker run --rm --user "$(id -u):$(id -g)" -v "$PWD:/workspace" -w /workspace \
  vitasdk/vitasdk@sha256:670d6569aac2e316195372568adde3a9ce2d84aae600167321dbfab4fa7993de \
  sh -ec 'cmake --preset vita && cmake --build --preset vita'
unzip -t build/vita/TwillStudio.vpk
```

For a native VitaSDK build or a release package with the controls PDF, see [BUILDING.md](BUILDING.md).

## Install and play

1. Copy `build/vita/TwillStudio.vpk` to a homebrew-enabled Vita and install it with VitaShell.
   Launch **Twill Studio** (`TWIL00001`).
   In Vita3K, install the same package and use the OpenGL renderer.
2. Press **Start** to play or stop the demo.
   Hold **Select** and press **Left** or **Right** to switch views.
3. Move with the D-pad. **Cross** confirms, **Circle** cancels and **Square** opens the selected item.
   Follow the on-screen hints for **Triangle** to duplicate or preview.
4. Press **Select + Square** for screen settings or **Select + Start** to quit.

Leave **Audio buffer** on **Safe** (the Vita default) for more protection against dropouts.
Safe queues three 1,024-frame blocks. **Low** requests 512 frames for shorter latency.
**Engine rate** sets how fast sound is computed: 48 kHz, or 32 or 24 kHz to spend less processor time.
Lower rates lose treble: 24 kHz fades out above about 9 kHz. WAV exports always render at 48 kHz.
Very high notes play flat on oscillator-based sounds: from MIDI note 115 at 24 kHz and 120 at 32 kHz, and from 103 and 108 on **Formant**.
**Voice limit** sets how many notes and note tails can sound at once, from 1 to 256. The Vita starts at 64.
Press **Left** or **Right** to change it by 1, or hold **R** to change it by 16.
A higher limit cuts fewer notes off and takes more processor time.
A dense song that plays cleanly at 64 on the Vita can drop out at 128. WAV exports use the same limit and never drop out.
Stop playback to apply a pending change.
The Vita supports audio output only. MIDI and microphone input are disabled.

### Touch

The front touchscreen works alongside the buttons and shares their selection. The rear touchpad does nothing.

- **Everywhere:** tap a view's name to show it, and the transport to play or stop.
- **Panels:** tap a row to select it and tap it again to use it. Drag across a row to change its value, or up and down to scroll.
  Tap outside the panel to close it.
- **Arrangement:** tap an empty bar for a new clip, double tap a clip to open it, and hold it for its menu.
  Drag a clip to move it or its right end to resize it. Drag elsewhere or use two fingers to scroll. Pinch to zoom.
- **Piano roll:** tap an empty cell to add a note and double tap a note to delete it. Drag a note to move it or its right end to resize it.
  Hold, then drag to select an area. Drag empty cells or use two fingers to scroll. Pinch to change the grid.
- **Mixer:** touch or drag a slider to set it, and double tap it to reset it. Tap **M** or **S** to mute or solo.
- **Sound:** touch or drag a setting's bar to set it, double tap it to reset it, and tap the picture to hear the sound.

## Projects and samples

Twill stores projects, autosaves, samples, WAV exports and `log.txt` in `ux0:/data/TwillStudio/`.
When moving a project, copy its samples too. Preserve their relative paths under `samples/`.
Large files and decoded samples must fit in [available memory](Docs/adr/0005-use-vita-heap-and-standard-voice-pool.md).
Back up the data folder before updating. Recovery after power loss remains unverified.

## Original Twill Studio

Try the [browser version](https://liminalkid.github.io/TwillStudio/play/), visit the [project site](https://liminalkid.github.io/TwillStudio/) or [itch.io](https://liminalkid.itch.io/twill-studio),
or watch [a song built from scratch](https://youtu.be/x4hyt8XKBQg).
See the [design notes](Docs/DESIGN.md) for the full editing workflow.

<p align="center">
  <img src="Docs/images/screenshot-arrangement.png" alt="The arrangement: six tracks of the demo song playing, drums, bass, chords, lead, pluck and pad" width="100%">
</p>
<p align="center">
  <img src="Docs/images/screenshot-roll.png" alt="The piano roll on the drum kit, one row per drum, with velocities below" width="32%">
  <img src="Docs/images/screenshot-kit.png" alt="The sound view: the sampler in kit mode, with its sixteen pads" width="32%">
  <img src="Docs/images/screenshot-mixer.png" alt="The mixer: a strip per track and the master" width="32%">
</p>
<p align="center"><sub>The demo song on a 1024 x 768 screen (TrimUI Brick Pro).</sub></p>

The logo, for dark and light backgrounds, is in [Docs/images/logo/](Docs/images/logo/).

## License

Twill Studio is free software: you can redistribute it and/or modify it under the terms of the GNU
General Public License, version 3 or (at your option) any later version, in [LICENSE](LICENSE). It comes with
no warranty.

The factory kit's samples (`assets/factory/`) are dedicated to the public domain under CC0 1.0: use
them in anything, with or without credit. Music you make with Twill Studio is yours.

## Third-party code

- Macro-oscillator DSP and Clouds' reverb from Emilie Gillet's eurorack code (MIT):
  `third_party/eurorack/`, see its README for the source commits and the naming rule for derivative
  works.
- `dr_wav` 0.14.6 and `dr_flac` 0.13.4 (public domain or MIT-0): `third_party/dr_libs/`.
- pugixml 1.14 (MIT): `third_party/pugixml/`, for sample library presets.
- Inter and Barlow Condensed fonts (SIL Open Font License 1.1): `third_party/fonts/inter/`,
  `third_party/fonts/barlow-condensed/`. `tools/mkfonts.py` turns them into `src/gfx/gen/fonts.cpp`.
