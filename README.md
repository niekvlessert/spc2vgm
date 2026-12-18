# spc2vgm

`spc2vgm` converts SNES SPC music directly into Furnace `.fur` modules targeting
the native SNES S-DSP chip by default, or into YMF278B/OPL4 `.vgm` files with
`--format vgm`. The Fur path preserves raw BRR samples, SNES DSP effects, and
song structure; the VGM path extracts and decodes BRR samples, loads them into
OPL4 RAM, and translates traced DSP events into OPL4 register writes.

VGM conversion is approximate because OPL4 cannot reproduce every SNES DSP
feature exactly, but the generated files use the original instrument samples
and preserve song timing and detected loop points. Furnace `.fur` output
targets the native SNES S-DSP chip instead.

Each VGM conversion collects original-SPC audio statistics during tracing and
renders a provisional VGM, then sets a per-track VGM gain so their full-track
stereo RMS levels match. VGM header gain has approximately 0.188 dB
resolution, so the result is the closest representable unclipped match.
`--playback-gain-db DB` overrides automatic volume matching.

## Build

```sh
git submodule update --init --recursive
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

The build creates `spc2vgm`, `spc_trace`, `spc_render`, bundled `vgm_cmp`, and
the RSN archive extractor `unarr_extract` in `build/`.

### Windows

The native build requires zlib, which is provided through vcpkg's
`x64-windows-static` triplet (the same setup the CI uses). A standalone vcpkg
checkout is required; the copy of vcpkg bundled with Visual Studio runs in
manifest mode only and cannot install packages this way.

The simplest option is `scripts\build_windows.cmd`, which locates vcpkg
(`VCPKG_ROOT`, `%USERPROFILE%\vcpkg`, or `C:\vcpkg`), installs zlib if needed,
and configures and builds:

```bat
scripts\build_windows.cmd
```

To set it up by hand instead:

```bat
git clone https://github.com/microsoft/vcpkg.git C:\vcpkg
C:\vcpkg\bootstrap-vcpkg.bat -disableMetrics
C:\vcpkg\vcpkg.exe install zlib:x64-windows-static
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake -DVCPKG_TARGET_TRIPLET=x64-windows-static
cmake --build build --config Release --parallel
```

Install a complete package tree containing the executables, scripts,
documentation, and third-party notices:

```sh
cmake --install build --prefix package/spc2vgm
```

GitHub Actions builds downloadable ZIP packages for macOS Intel, macOS Apple
silicon, Windows Intel, Linux Intel, and Linux ARM. Tagged builds also attach
all five packages to the GitHub release.

The `spc2vgm`, `spc_trace`, `spc_render`, `vgm_cmp`, and `unarr_extract`
executables do not require Python. The soundtrack download and VGMRips
packaging helpers require Python 3.10 or newer, but use only Python's standard
library; no third-party modules or `pip install` step are needed. Without
Python, the native conversion tools continue to work, but those two helper
scripts cannot run.

## Usage

Convert one SPC to a Furnace module (the default output format):

```sh
build/spc2vgm song.spc -o converted/song.fur
```

Fur output uses standard tracker notes by default, with each sample's tuning
calibrated from the pitches assigned to it. Any remaining fine pitch offset is
written with Furnace's `E5xx` pitch effect on the note cell (normally no effect
is needed when the pitch matches a semitone exactly). Use `--fur-notes raw` to
emit raw DSP pitch notes instead (for direct register values):
```sh
build/spc2vgm song.spc -o converted/song-raw.fur --fur-notes raw
```

By default, Fur output attempts to estimate the song's tempo from the key-on
lattice and aligns the tracker row grid to that tempo (with a fallback to the
original 60.0988 Hz frame grid when no confident lattice is found). Override it
with a quarter-note BPM or force the legacy frame grid:
```sh
build/spc2vgm song.spc -o converted/song-170.fur --tempo 170
build/spc2vgm song.spc -o converted/song-frame.fur --tempo frame
```
The estimated/selected grid is printed in the `wrote ...` summary.

Use `--format fur|vgm` to select the output explicitly. Fur is the default;
VGM retains the OPL4 approximation:

```sh
build/spc2vgm --format vgm song.spc --auto-playback -o converted/song.vgm
```

Add `--wav` with `--format vgm` to also render the resulting calibrated VGM
into the current working directory:

```sh
build/spc2vgm --format vgm song.spc --auto-playback --wav -o converted/song.vgm
```

This writes `./song.wav`. The WAV is rendered from the exact VGM bytes written
to disk. `--wav` accepts a single SPC and cannot be combined with batch, debug
mode, or `--format fur`. Other VGM-only options (`--manifest`,
`--manifest-output`, `--opl4-ram-kib`, `--playback-gain-db`,
`--hardware-gain-db`, `--minimum-tl`, `--solo-voice`, `--prune-samples`, and
`--debug`) are rejected when `--format fur` is selected. Conversely,
`--fur-notes` and `--tempo` are rejected when `--format vgm` is selected.

Convert every SPC in a directory:

```sh
build/spc2vgm --batch music
```

Batch conversion uses all detected host CPU cores by default. Use `--jobs N`
to set the maximum number of concurrent conversions, or `--jobs 1` for
sequential conversion.

Without `--batch-output`, batch conversion writes into a `fur` directory (or
`vgm` with `--format vgm`) one level below the input directory:

```text
music/song.spc
music/fur/song.fur
```

Output filenames use the original SPC stem with a `.fur` extension by default,
or `.vgm` with `--format vgm`. Use `--batch-output DIR` to override the default
directory.

VGM files contain a GD3 metadata block. Track title, game name, and music
author are copied from the SPC's ID666 metadata when available; the title
falls back to the SPC filename. The original system is identified as
`Super Nintendo Entertainment System`, and notes record that the file was
converted to YMF278B/OPL4 with `spc2vgm`.

Set the GD3 creator field for single or batch conversion with:

```sh
build/spc2vgm song.spc --creator "Your Name"
build/spc2vgm --batch music --creator "Your Name"
```

The default creator is `spc2vgm`.

Download a soundtrack and screenshot from SNESmusic.org, extract its SPCs,
convert the complete soundtrack, optimize it, and create a VGMRips-style ZIP:

```sh
scripts/fetch_snesmusic.py "Plok!" --creator "Your Name"
```

On Windows, use `scripts\fetch_snesmusic.cmd` instead. The `.cmd` launcher
locates Python and prints a clear requirement message when Python 3.10 or newer
is unavailable.

The script searches SNESmusic's soundtrack index and prints all matching
regional releases. It selects the first result by default; use `--match N` to
choose another result. Use `--output DIR` to select the parent output directory
and `--jobs N` to control conversion concurrency.

The resulting directory contains the downloaded RSN, extracted SPCs, converted
VGMs, screenshot, and final ZIP. `--download-only` stops after downloading and
extracting the SPCs. `--profile URL` bypasses search and converts a specific
SNESmusic profile.

Manifests are not written by default. In VGM mode, use `--manifest FILE` for a
single conversion or `--manifest-output DIR` for batch manifests. Batch
manifest filenames use the original stem with a `.csv` extension.

Useful playback controls:

```text
--format fur|vgm
--fur-notes normal|raw
--tempo auto|frame|BPM
--playback SECONDS
--fallback-seconds SECONDS
--no-loop-detect
--max-samples N
--jobs N
```

VGM mode additionally accepts `--playback-gain-db DB`, `--hardware-gain-db DB`,
`--minimum-tl VALUE`, `--solo-voice 0..7`, `--prune-samples`, and
`--opl4-ram-kib N`.

`--auto-playback` uses SPC timing metadata and detected musical loops. Batch
conversion enables the same timed playback behavior by default.

`--prune-samples` reduces the embedded OPL4 sample bank to instruments that
receive a key-on during the exported playback interval. This can substantially
reduce file size, especially for short tracks that share a large SPC instrument
bank. Used samples keep their original OPL4 wave numbers, while their payloads
are tightly packed into the selected target RAM. The VGM
contains multiple sparse RAM data blocks that omit unused headers and payloads.
This preserves the wave-number mapping and rendered audio while reducing RAM
requirements, file size, and MSX upload time.
It also prevents unused or invalid-looking SPC directory entries from consuming
the configured OPL4 RAM budget.

`--opl4-ram-kib` selects the target OPL4 sample-RAM capacity. It defaults
to 256 KiB and accepts multiples of 128 KiB through 2048 KiB. For example,
`--opl4-ram-kib 512` permits a 512 KiB decoded sample bank. Files requiring
more RAM will not play correctly on cartridges with less installed sample RAM.

`fetch_snesmusic.py` enables sample pruning by default and accepts the same
choice, for example `fetch_snesmusic.py "Game" --opl4-ram-kib 512`.

Run `vgm_cmp` over every top-level VGM in a directory and replace each original
with its optimized version:

```sh
scripts/optimize_vgm_directory.sh music/vgm
```

The script prefers the bundled `vgm_cmp` from the installed package or local
build, then checks `PATH`, `VGM_CMP`, and the adjacent `vgmtools` checkout.
Existing `_optimized.vgm` files are skipped.

Create a VGMRips-style ZIP package containing numbered VGZ files, an M3U
playlist, a descriptive TXT file, and a PNG image:

```sh
scripts/package_vgmrips.py music/vgm
scripts/package_vgmrips.py music/vgm --name "Game Name" --creator "Your Name"
```

On Windows, use `scripts\package_vgmrips.cmd`.

Track titles are taken from VGM GD3 metadata when present. Otherwise, the
script looks for matching SPC files in the VGM directory and its parent and
uses their ID666 titles, then falls back to the original filename. Use
`--spc-dir DIR` when the matching SPC files live elsewhere. The TXT song list
includes track and loop lengths read directly from the VGM headers.

The input directory must contain exactly one top-level PNG image. It is copied
into the ZIP and renamed to match the package. The script reports that VGMRips
will not accept the package and stops when the image is missing.

Before building the package, the script optimizes the input directory's VGM
files using the bundled `vgm_cmp`. This applies any remaining lossless
optimizations in place. Files that have already been optimized are left
unchanged. The standalone `optimize_vgm_directory.sh` provides the same
behavior for Bash users. Packaging stops if optimization fails.

The TXT notes include the version reported by the bundled or local
`spc2vgm --version`, so packages record which converter release created them.

Package metadata can be supplied with `--game-name`, `--music-author`,
`--developer`, `--publisher`, `--release-date`, `--system`, `--hardware`,
`--version`, and `--notes`. Run `scripts/package_vgmrips.py --help` for all
options. The package defaults identify the original system as
`Super Nintendo Entertainment System` and playback hardware as
`OPL4 (YMF278B)`.

## Debugging tools

The CMake build also creates two small SPC debugging tools:

```sh
build/spc_trace song.spc 60 > song-trace.csv
build/spc_render song.spc 60 song-original.wav
build/spc_render song.spc 60 voice-5.wav 5
```

`spc_trace` records every SNES DSP register write with its SPC clock timestamp.
It is useful for checking key-ons, source-number changes, pitch updates,
volumes, envelopes, noise, pitch modulation, and echo configuration.

`spc_render` renders the original SPC to WAV using the bundled SNES SPC
emulator. Its optional final argument solos one DSP voice from `0` through `7`,
which makes it easier to compare individual voices with `spc2vgm --format vgm --solo-voice`.

The converter can export all eight original and converted OPL4 voices in one
step (VGM mode):

```sh
build/spc2vgm --format vgm --debug song.spc
```

This single-SPC mode writes comparison and routing-isolation WAV files into
`./debug/` in the current working directory:

```text
debug/song-spc-voice-0.wav
debug/song-vgm-voice-0.wav
debug/song-vgm-voice-0-direct.wav
debug/song-vgm-voice-0-echo.wav
...
debug/song-spc-voice-7.wav
debug/song-vgm-voice-7.wav
debug/song-vgm-voice-7-direct.wav
debug/song-vgm-voice-7-echo.wav
```

Each `vgm-voice-N.wav` contains the direct OPL4 voice plus any synthetic echo
slots sourced from that voice, matching its contribution to the complete VGM.
The `-direct.wav` and `-echo.wav` files isolate those two parts. Echo-only files
are silent when that source voice receives no synthetic OPL4 echo.

Use `--playback SECONDS` to limit the debug render duration.

## Current approximations

- Fur tempo alignment (`--tempo auto|frame|BPM`, default `auto`) estimates a
  row grid from key-on spacing and phase coherence, falling back to the
  original 60.0988 Hz frame grid if the estimate is not confident. Furnace
  rows are always fixed-duration; sub-frame timing is quantized to the chosen
  row grid. SPC captures do not include DSP sample positions or echo RAM
  history, so voices active at capture restart from the start of their sample;
  runtime `ESA` relocations and FLG soft-reset/mute bits are not represented.
- Furnace notes use standard tracker note values with `E5xx` fine pitch offsets
  by default. Each sample's center rate is calibrated from the pitches assigned
  to it; a note cell whose eight effect columns are already occupied falls back
  to a raw DSP pitch note. Use `--fur-notes raw` (or the web "Raw pitch" Fur
  notes option) to force raw DSP pitches for every note.
- SNES instruments are grouped into normalized sample + envelope-shape bases
  rather than one instrument per gain value. Direct-gain changes are folded
  into output panning effects (so they survive Furnace's instrument reload on
  note-on), while ADSR/gain-mode differences use column effects where safe.
  Fast gain-silence writes (direct gain 0 or gain decrease rates 24–31) become
  tracker note-offs; other runtime gain-mode changes restore the instrument
  envelope on same-instrument retriggers so they do not cut subsequent notes.
- VGM output approximates SNES DSP behavior through OPL4.
- SNES echo and FIR filtering cannot be reproduced exactly by OPL4.
- Echo uses stereo `EVOL`, `EDL`, feedback, echo-write-disable state, and a
  conservative FIR-response estimate.
- Sustained looped notes use one continuously tracked delayed voice. Finite
  notes use one or two bounded taps based on feedback and estimated duration.
- After sustained notes end, explicit `EDL`-spaced level updates approximate
  the remaining `EFB`-decaying sound already circulating in the echo buffer.
- OPL4 cannot reproduce arbitrary SNES FIR phase, polarity, or frequency
  response exactly.
- Pitch modulation and noise are approximated when a track uses them.
- SNES ADSR and GAIN envelopes are followed using traced live `ENVX` level
  updates. OPL4 autonomous ADSR is kept neutral because static rate mapping
  caused sustain and percussion regressions.

## Browser converter / GitHub Pages

The `web/` interface converts a local RSN archive (or individual SPC files) into
an ordinary ZIP of Furnace `.fur` files by default, or OPL4 `.vgm` files when
the OPL4 output format is selected. The Fur controls also include tempo
alignment (`auto`, `frame`, or a manual BPM). All extraction, conversion, optional
`vgm_cmp` optimization for VGM, and ZIP creation happen in the browser. No
music files are uploaded. This is not the image-dependent VGMRips packager.

The web build uses Emscripten **4.0.23**, CMake 3.25+, and the same pinned
submodules as the native build:

```sh
git submodule update --init --recursive
# Install/activate Emscripten 4.0.23 and source emsdk_env.sh first.
scripts/build_web.sh
python3 -m http.server 8000 --directory web
```

Open `http://localhost:8000` (opening `index.html` as a `file:` URL will not
load workers correctly). Generated JS/WASM and copied notices are build
outputs, not committed binaries.

For GitHub Pages, set the repository's **Settings → Pages → Build and
deployment → Source** to **GitHub Actions**. The `pages.yml` workflow builds,
checks native/WebAssembly conversion parity and archive/ZIP handling, then
publishes `web/` on pushes to `main`. Pull requests build and test without
publishing. The intended project URL is
`https://niekvlessert.github.io/spc2vgm/`.

The browser build runs one single-threaded native conversion in a fresh Web
Worker per track. This keeps the interface responsive, allows cancellation,
and releases each native heap before the next track. It does not require
SharedArrayBuffer or custom cross-origin-isolation headers. Native CLI builds
retain their existing multithreaded batch processing.

Browser output defaults to Furnace `.fur` with automatic duration and normal
tracker notes; a Fur notes selector switches between normal and raw pitch. The
OPL4 RAM and `vgm_cmp` controls appear only when OPL4 `.vgm` output is selected. VGM mode
matches the soundtrack helper: automatic duration and volume matching, sample
pruning, 256 KiB target sample RAM, and optional `vgm_cmp` optimization enabled.
Track-length overrides are available for quick tests. Increasing RAM requires
matching OPL4 hardware. A conversion report in the ZIP lists successful and
failed tracks; failures do not silently disappear.

To keep memory bounded, the initial web version accepts 64 MiB of total input,
at most 2,000 extracted SPCs, 16 MiB per extracted entry, 256 MiB of extracted
SPCs, and 512 MiB of uncompressed VGM output. Memory availability varies by
browser, especially on phones. One archive per run is supported. The bundled
unarr determines supported RAR compression variants; an `.rsn` extension alone
does not guarantee compatibility. Archives with duplicate SPC basenames are
rejected rather than overwriting tracks during flattened extraction.

### Web verification

After building the web modules and a native reference in `build-native/`:

```sh
node tests/web-smoke.cjs
python3 tests/prepare_archives.py
node tests/extract-test.cjs
node tests/zip-test.mjs
python3 tests/check_zip.py
```

Fixtures are original synthetic SPC programs (tone, noise, and echo), with
ZIP and RAR4/RSN packs generated locally. No commercial soundtracks are
included. Byte parity on these fixtures is a regression check; real soundtrack
compatibility and performance should also be tested before declaring a release.

For the optional browser integration checks, run `npm ci`,
`npx playwright install chromium`, `npm run test:browser`, and
`python3 tests/check_browser_zip.py`. CI runs these checks automatically under
the `/spc2vgm/` URL prefix to verify project-site asset paths.
