# Building Twill Studio

Needs CMake 3.20+ and Ninja.

**macOS** (SDL2 from Homebrew: `brew install sdl2`):

    cmake --preset macos && cmake --build --preset macos
    ./build/macos/twill

Keys: arrows move, X = A, Z = B, S = X, A = Y, Q / W = L / R, 1 / 2 = L2 / R2, Return/Space = Start, Tab = Select,
Escape = Menu (Escape + Return quits).

**KNULLI handhelds** (TrimUI Brick Pro), cross-compiled with Zig (`brew install zig`):

    tools/make-knulli-sysroot.sh root@<device>   # once: the device's SDL2 plus matching headers
    cmake --preset knulli && cmake --build --preset knulli
    tools/deploy-knulli.sh root@<device>         # copies it to the device's Ports folder

Then update the game lists in EmulationStation and start Twill Studio from Ports. Menu + Start
quits. The project autosaves to `autosave.twill` next to the app; saved projects go to `projects/`,
WAV renders to `renders/`, and the factory drum kit (built into the app from `assets/factory/`) to
`samples/Factory/`.

For PortMaster, `tools/make-portmaster-zip.sh` packages that build as `build/portmaster/twill.zip`
(drop it in PortMaster's autoinstall folder).

For muOS, `tools/make-muos-app.sh` packages it as `build/muos/TwillStudio-muOS.muxapp`: copy it into
`ARCHIVE` on the SD card and choose it in Archive Manager, and Twill Studio appears under
Applications. Songs go in `TwillStudio/` at the top of the card.

For NextUI, `tools/make-nextui-pak.sh` packages the same build as a Tools pak,
`build/nextui/TwillStudio.pak.zip`: unzip it into `Tools/tg5040/Twill Studio.pak/` on the SD card,
or install it from the Pak Store, which reads `pak.json` at the top of this repository. The pak's
`launch.sh` (in `packaging/nextui/`) keeps songs in `TwillStudio/` at the top of the card, uses the
device's own SDL2 from `/usr/trimui/lib`, maps the built-in pad, and runs the CPU at full speed
while Twill is open.

For the TrimUI Brick's stock menu, `tools/make-trimui-app.sh` packages the same build and launcher
as `build/trimui/TwillStudio-TrimUI.zip`, holding `Apps/Twill/` (with the menu's `config.json` and
icon from `packaging/trimui/`): unzip it at the top of the SD card and Twill Studio appears under
Apps. Songs go in the same `TwillStudio/` folder as with NextUI.

**sndstation handhelds** (Debian with the sndstation launcher), cross-compiled with Zig. The build
uses the sndstation SDK for sound, buttons and MIDI, built from its source (a checkout, with its
submodules): `-DSNDSTATION_DIR=<folder>`, or `SNDSTATION_DIR` in the environment, else the first of
`~/github_sndstation/sndstation`, `~/src/sndstation`, `~/sndstation` and `~/SDKs/sndstation`.

    tools/make-sndstation-sysroot.sh sndy@<device>   # once: the device's SDL2 and alsa-lib, Debian's headers
    cmake --preset sndstation && cmake --build --preset sndstation --target twill
    tools/make-sndstation-deb.py                     # build/sndstation-deb/twill-studio_<version>_sndstation_<arch>.deb (arm64 on a handheld)

Install the package on the device with `sudo apt install ./twill-studio_<version>_sndstation_<arch>.deb`, then
press X in the launcher's list to read it again. Twill plays through the unit's Audio settings
(output, buffer size, volume) and its MIDI ports, so it has no Audio buffer setting of its own
there. Songs, samples and renders go in `~/TwillStudio`, with the log of the last run,
`log.txt`. The start script, `packaging/sndstation/twill-studio.sh`, also clears the `AUDIODEV`
the launcher passes on (sndstation 0.15), which would otherwise put the sound on SDL's own ALSA
stream. `cmake --preset macos-sndstation` builds the same platform on a Mac (`brew install sdl2
sdl2_ttf sdl2_image`), with the SDK's keyboard map for the pad.

**Web** (Emscripten: `brew install emscripten`):

    emcmake cmake -S . -B build/web -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build/web
    cd build/web && python3 -m http.server 8000   # then open http://localhost:8000/twill.html

Browsers load WebAssembly only from a server, not from a file. The page around the app is
`web/shell.html`; `web/pre.js` keeps the app's files in the browser's IndexedDB. If Emscripten
complains about its Python, set `EMSDK_PYTHON` to Python 3.10 or later; if it can't write its
cache, set `EM_CACHE` to a folder you own.

**PlayStation Vita** (CMake 3.21+ for presets, [VitaSDK](https://vitasdk.org/) 2026.08 with SDL2 2.32.8):

```sh
docker run --rm --user "$(id -u):$(id -g)" -v "$PWD:/workspace" -w /workspace \
  vitasdk/vitasdk@sha256:670d6569aac2e316195372568adde3a9ce2d84aae600167321dbfab4fa7993de \
  sh -ec 'cmake --preset vita && cmake --build --preset vita'
unzip -t build/vita/TwillStudio.vpk
```

The container includes `sdl2_vitagl` 2.32.8. The plain `sdl2` package conflicts with it, so use the bundled package.
For a native SDK install, set `VITASDK` to its root, verify `arm-vita-eabi-pkg-config --modversion sdl2`, then run the same CMake commands.
For a release VPK, generate [the cheat sheet](#the-cheat-sheet) before configuring Vita.
Local builds omit the PDF when it is absent at configure time. The CI package check requires it.
The [port checklist](Docs/PS-VITA-PORT.md) records the pinned container digest and runtime verification.

In Vita3K, install and launch `build/vita/TwillStudio.vpk` with the OpenGL backend:

```sh
Vita3K --frontend sdl -B OpenGL build/vita/TwillStudio.vpk
```

The title ID is `TWIL00001`.
The package metadata shows the major and minor version. Twill's About panel shows the full version.
On a homebrew-enabled Vita, install the package with VitaShell.
For deployment, backup and paired benchmarking on the physical Vita, see [physical Vita testing](Docs/PHYSICAL-VITA-TESTING.md).

Cross confirms, Circle cancels, Square opens, and Triangle duplicates or previews where the hints say so.
Use Select + Left/Right to switch views, Select + Square for screen settings, and Select + Start to quit.
Start plays or stops the song.

Projects, autosave, samples, WAV renders, and `log.txt` live in `ux0:/data/TwillStudio/`.
Keep relative sample paths under `samples/` when moving projects between platforms.
Input files and sample decoding must fit in the available Vita heap. See [the Vita capacity policy](Docs/adr/0005-use-vita-heap-and-standard-voice-pool.md).
The port supports audio output. MIDI, microphone capture, and touch are disabled.
Vita uses the standard SDL2 64-voice pool with no separate synth cap. Low requests 512 frames and Safe requests 1024 frames.
Twill requests a 444 MHz CPU clock at startup and after a resume.
Each request adds a `CPU clock:` line to `log.txt` with the result code and the clock read back.

### Optional Vita3K audio warmup

For cold playback stalls in Vita3K, configure with `cmake --preset vita -DTWILL_VITA_DEV=OFF -DTWILL_VITA3K_WARMUP=ON`, then run `cmake --build --preset vita`.
This replaces the local `build/vita/TwillStudio.vpk` and uses the same title ID and data directory. Test it in a separate emulator profile.

The first 1,024-frame Safe open runs three discarded blocks on a temporary engine before filling the usual three slots.
This adds startup time and temporarily uses more memory. It can reduce early misses under CPU contention. Low bypasses it.
The option defaults to off. CMake remembers the choice, so set `-DTWILL_VITA3K_WARMUP=OFF` when returning to hardware builds.

### Vita Dev diagnostics

Build `TwillDev.vpk` with `cmake --preset vita -DTWILL_VITA_DEV=ON` followed by `cmake --build --preset vita`.
This separate title (`TWLD00001`) uses `ux0:/data/TwillDev/`. Set `-DTWILL_VITA_DEV=OFF` when returning to the normal build.
Use Node.js 24 and a private LAN. Allow UDP port 42836 on the controller computer.
Run one controller command at a time.

1. For a first installation, replace the example address with the computer's LAN address.
   Run `node tools/vita-dev.ts ~/.twill-vita-pair pair 192.168.1.10`.
   Copy the resulting file to `ux0:/data/TwillDev/pair.bin` over a trusted connection.
   Keep the same pair on updates.
2. Install the Dev package in VitaShell and launch Dev. Run `node tools/vita-dev.ts ~/.twill-vita-pair watch 10` to check the connection.
3. Run `node tools/vita-dev.ts ~/.twill-vita-pair follow ~/.twill-reports` to collect diagnostics while playback is stopped.
   Leave the command running and reopen Dev after a crash. It reconnects automatically. Use `collect` for one download.

On startup Dev saves up to the last 256 KiB of the previous log and retains the latest log without a clean exit marker.
An interrupted session can also mean a forced exit.
Dev looks in `ux0:/data/` for the newest supported completed `.psp2dmp` with its title ID in the process record.
It skips temporary files, unrecognized formats and dumps over 32 MiB compressed or 64 MiB uncompressed.
If archiving fails, Dev keeps the old log in place and serves its tail as the previous log. Free space and relaunch to resume logging.
A dump can predate the latest session. The controller names files by content hash.
Diagnostic transfers are encrypted. Keep the pairing file and downloaded dumps private because process memory can include credentials and project data.

### Signed Dev updates in Vita3K

Vita3K can start a signed Dev executable from a second slot and retain it across restarts.
The physical Vita verified the transfer but could not open that slot for writing (`update=-8`).
Use normal app permissions. These steps target a disposable Vita3K profile.

1. Generate a separate signing key with `node tools/vita-release.ts ~/.twill-signing init`.
   Keep the private key outside the repository. Copy only `~/.twill-signing.pub` to `update.pub` in the source root.
2. Configure Dev with `-DTWILL_DEV_BUILD=0` and build the launcher VPK.
   Install it in the emulator and pair it as described above. Keep the default Demo stopped.
3. Reconfigure with `cmake --preset vita -DTWILL_VITA_DEV=ON -DTWILL_DEV_BUILD=1`.
   Run `cmake --build --preset vita`. Sign the executable with
   `node tools/vita-release.ts ~/.twill-signing build/vita/twill.self 1 ~/.twill-1.release`.
4. Run `node tools/vita-dev.ts ~/.twill-vita-pair update ~/.twill-1.release`.
   Wait for confirmation from the new executable. Use the same number for compilation and signing.
   Increment it by one for each update so the executable slots alternate.

Only sign trusted Dev builds. The signature authorizes executable code.
The controller transfers the executable without changing the launcher, assets or pairing.
If a Dev build fails to confirm startup, restart the emulator to return to the launcher or the last confirmed build.
Remove the local `update.pub` and reconfigure with generation zero when returning to ordinary Dev builds.

## Test hooks

- `TWILL_SCREENSHOT=frame.ppm` saves a frame after about a second and quits.
- `TWILL_VIEW=roll` starts in the piano roll.
- `TWILL_UI_SCALE=1.5` overrides the UI scale; `TWILL_FULLSCREEN=1` uses the handheld layout on desktop.
- `SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy` runs without a display or sound device.
- `TWILL_DATA_DIR=/some/folder` keeps songs, samples and settings there instead of the usual folder.
- `TWILL_POINTER_LOG=1` logs each mouse or touch event, its gesture, and how long the frame took.
- `TWILL_BATTERY=56` pretends the battery is at 56% (`56,charging` for charging, `none` for no battery),
  to try the Battery setting on a machine without one.
- `TWILL_CAPTURE=1` lets a handheld record samples. Every handheld launcher sets it: KNULLI,
  sndstation, TrimUI and NextUI were each tested with a USB synth; PortMaster and muOS weren't.
- A file named `screenshot.request` in the data folder makes the app save the screen to
  `screenshots/` and remove the file.

## Tests

    ./build/macos/twill_tests                 # or: ctest --test-dir build/macos
    ./build/macos/twill_tests --update-golden # after an intended change to the sound
    ctest --test-dir build/host --output-on-failure  # a Linux host build

On a device: copy `build/knulli/twill_tests` and `tests/golden/` over and run it with
`--golden-dir <dir>`.

## Reproducible performance checks

    ./tools/perf check 00
    ./tools/perf verify 00
    ./tools/perf selfcheck

These need Docker and Node.js 24.
The runner builds a digest-pinned Linux/amd64 environment and compares canonical results with frozen references.
Verdicts use counts and output digests, never elapsed time.
See [tests/perf/README.md](tests/perf/README.md) for the pinned versions, counter definitions, result schema, negative controls and how to add a case.

## Tools

- `-DTWILL_PERF=ON` builds `twill_perf` and enables the work counters.
  Shipping builds leave both out.
- `twill_bench`: canvas, full-frame, editor and song-engine benchmark, no display needed.
  `TWILL_ENGINES=1` adds the per-engine breakdown.
  Editor cases print workload, redraw and edit counts with host timings reported separately.
- `twill_macro_lab render <dir>`: renders each of the 24 macro-oscillator engines to a WAV.
- `twill_macro_lab bench [frames]`: cost per voice for each engine, as a share of one core.

Both run over SSH on a handheld: copy them from `build/knulli/` to the device's `/tmp`.

For a desktop host, configure and build the benchmark and tests with:

    cmake -S . -B build/host -G Ninja -DCMAKE_BUILD_TYPE=Release
    cmake --build build/host --target twill_bench twill_tests twill_touch_input_tests twill_vita_storage_tests

## Releases

GitHub Actions (`.github/workflows/build.yml`) builds the handheld version and runs the tests on
GitHub's AArch64 Linux machines for every push to `main`. A version tag publishes a release:

1. Set the version in `CMakeLists.txt` (`project(TwillStudio VERSION x.y.z)`) and in `pak.json`
   (`"version": "vx.y.z"`), and push it.
2. Tag that commit with the release notes as the tag's message, and push the tag:
   `git tag -a vx.y.z -m "notes"` then `git push origin vx.y.z`.
3. The workflow checks the tag matches both versions, builds, tests, and publishes "Twill Studio x.y.z"
   with `twill.zip` (the PortMaster package), `TwillStudio.pak.zip` (the NextUI pak) and
   `TwillStudio-TrimUI.zip` (for the TrimUI Brick's and Smart Pro's own menu) attached.
   The Pak Store picks the new version up from `pak.json` once the snapshot reaches GitHub's `main`.
4. The same workflow then pushes the web version, `twill.zip` and the pak to itch.io with butler
   (channels `web`, `portmaster`, `nextui-pak` and `trimui-stock`), when the repository has the secret
   `BUTLER_API_KEY`.

## The cheat sheet

`Docs/cheatsheet/cheatsheet.html` is a one-page summary of the whole app. `tools/make-cheatsheet.sh`
builds it in `build/cheatsheet`: the page, fresh screenshots of the demo song (`twill_screens`, a
desktop tool that needs zlib) and `Twill-Studio-Cheat-Sheet.pdf`, printed by a headless Chrome or
Chromium on one US Letter landscape page. Install the SDL2 and zlib development files and Python 3 on the host:

    cmake -S . -B build/host -G Ninja -DCMAKE_BUILD_TYPE=Release
    cmake --build build/host --target twill_screens
    tools/make-cheatsheet.sh build/host

Release packages require the PDF in CI. The release workflow attaches it, and
the website shows the page as `cheatsheet/`. Update its text when a change adds or alters a control or
a setting it lists; the screenshots update themselves.

## The website

`site/` holds the landing page; `tools/make-site.sh` puts it together with the fonts, the logo and
the web build (as `play/`) in `build/site`:

    tools/make-site.sh
    cd build/site && python3 -m http.server 8000   # then open http://localhost:8000/

`.github/workflows/pages.yml` does the same on GitHub for every push to `main`, runs the web build's
tests under Node, and publishes the result with GitHub Pages. The screenshots in
`site/images/screens/` are the app's own frames at 1024 x 768, in both themes.

For itch.io, `tools/make-itch.sh` packs the web build on its own, with its fonts, as
`build/twill-web-itch.zip`. Releases upload it themselves (above); on the itch.io page its upload is
marked to be played in the browser, with a 1024 x 768 viewport. The page's cover is `Docs/images/logo/twill-logo-dark-cover-630x500.png`.

## The logo

`tools/make-logo.py` (needs Pillow) draws the logo and writes the launch splash's pixels
(`src/app/gen/logo.cpp`), PortMaster's cover, the images in `Docs/images/logo/` and the website's
copy of its pixels (`site/logo.js`).
