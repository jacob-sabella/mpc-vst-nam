<a id="readme-top"></a>

[![Contributors][contributors-shield]][contributors-url]
[![Forks][forks-shield]][forks-url]
[![Stargazers][stars-shield]][stars-url]
[![Issues][issues-shield]][issues-url]
[![MIT License][license-shield]][license-url]
[![CI](https://github.com/jacob-sabella/mpc-vst-nam/actions/workflows/ci.yml/badge.svg)](https://github.com/jacob-sabella/mpc-vst-nam/actions/workflows/ci.yml)
[![Build](https://github.com/jacob-sabella/mpc-vst-nam/actions/workflows/build.yml/badge.svg)](https://github.com/jacob-sabella/mpc-vst-nam/actions/workflows/build.yml)
[![Secret Scan](https://github.com/jacob-sabella/mpc-vst-nam/actions/workflows/secrets.yml/badge.svg)](https://github.com/jacob-sabella/mpc-vst-nam/actions/workflows/secrets.yml)

# NAM (MPC VST Plugin)

> **MPC OS.** From 1.0.9, this works on **MPC OS 2.x and 3.x**: its skin is written in the MPC OS 2.x format, which 3.x reads
> too. The skin is checked against MPC OS 2.15.1's own skins; it has not been tried on a 2.x unit yet. The
> [catalog](https://open-mpc.github.io/) shows which MPC OS each release works on. Earlier releases are 3.x only.
> See [MPC OS 2.x vs 3.x](https://github.com/open-mpc/mpc-vst-plugins#mpc-os-2x-vs-3x) in the main repo.

**NAM** — a native MPC OS VST2 effect plugin for Akai MPC standalone
devices: run [Neural Amp Modeler](https://github.com/sdatkinson/neural-amp-modeler)
amp and pedal captures as an insert effect, with a cab IR, tone stack,
gate, pitch, delay and reverb behind it, a model browser, and a
[TONE3000](https://www.tone3000.com) tab that downloads new captures
straight onto the device, all on the MPC screen with its own skin and
Q-Links.

Loaded by MPC's own built-in plugin host. There's no companion app and no
separate GUI process: Tone3000 sign-in is a code you enter at tone3000.com/activate.

## Screenshots

| BROWSE | AMP |
|---|---|
| ![BROWSE tab](docs/screenshots/browse.png) | ![AMP tab](docs/screenshots/amp.png) |
| **TONE** | **CAB** |
| ![TONE tab](docs/screenshots/tone.png) | ![CAB tab](docs/screenshots/cab.png) |
| **PITCH** | **DELAY** |
| ![PITCH tab](docs/screenshots/pitch.png) | ![DELAY tab](docs/screenshots/delay.png) |
| **REVERB** | **TONE3000** |
| ![REVERB tab](docs/screenshots/reverb.png) | ![TONE3000 tab](docs/screenshots/tone3000.png) |

## What it is

- **Engine**: [NeuralAmpModelerCore](https://github.com/sdatkinson/NeuralAmpModelerCore)
  (Steven Atkinson, MIT), vendored in `src/`. It runs A2 "slimmable" captures at their
  Lite size by default (`QUALITY` on the AMP tab), which is what makes a
  WaveNet fit on a Cortex-A17 next to MPC. See [CPU](#cpu).
- **Signal path** (mono inside, since one capture is one mono amp): stereo in → mono sum →
  input gain → pitch shift → noise gate → NAM model → tone stack (bass/mid/treble) →
  cab IR → delay → reverb → output gain → both outputs.
- **BROWSE**: every `.nam` under the models folder, with packs shown as
  folders (`+ Pack (N)`). ALL / FAVORITES / RECENT filters, FAVORITE and a
  two-tap DELETE. Delete moves the file to `models-removed/` rather than
  erasing it. New files show up within a second, without reloading the project.
- **TONE3000**: browse Trending / Newest / Most downloaded / your
  favorited tones, pick one and DOWNLOAD. A single capture lands in the
  models folder, and a pack gets its own folder named after the tone.
  Filters narrow the list:
  - **ARCH**: `MPC` (the default: A2 captures at Lite/Feather/Nano size, the ones
    that fit on the CPU, see [CPU](#cpu)), `A2` (every A2 size) or `STD` (the
    site's default, A1 and custom architectures). DOWNLOAD follows it too: under
    `MPC`, a pack saves only its Lite/Feather/Nano captures, so heavier sizes
    only arrive if you switch ARCH yourself. This applies to the favorites sort as well.
  - **QUALITY**: any, calibrated, verified creators, or both.
  - **GEAR**: amp, amp+cab, pedal, cab, outboard, space or experimental.
  - **MAKE**: a list of common amp makers (Fender, Marshall, Mesa Boogie, Vox, …).

  SORT, ARCH, GEAR and MAKE sit on the four Q-Links. The favorites sort
  ignores the filters, since the API doesn't filter that list.
- **PITCH**: a single-reader pitch shifter (±24 semitones, in whole
  semitones: one Q-Link tick or data wheel click is one semitone) for drop
  tunings and octaves. It sits in front of the amp model, like a pitch pedal
  in front of an amp, so a riff shifted down sounds like a downtuned guitar
  rather than a detuned recording. It re-splices only when it has to,
  choosing each splice point by cross-correlation so the crossfade stays in
  phase, and on a pick attack it jumps to the newest input so the attack
  isn't late (within about 3 ms). See `vst/pitch_shift.h`.
- **Skin**: a native MPC screen skin (`TUI.json` + Q-Links) built from
  `vst/layout.conf` with [mpc-vst-plugins](https://github.com/open-mpc/mpc-vst-plugins)'
  `gen_vst.py`, then `vst/skin_post.py` for the synthwave knob strips.

## How it works

- `vst/nam_vst.cpp` is a hand-written VST2 effect (no Steinberg SDK; the
  AEffect ABI is declared in the file). The framework's generic wrapper is
  synth-only (no audio input), so this follows its `poc/gain.c` effect
  path instead (mpc-vst-plugins `docs/PORTING.md`, category 2).
- Parameters are **append-only**: MPC stores Q-Link and automation mappings by
  index, so `params.json`, the `P_*` enum and `PINFO` in `nam_vst.cpp` must
  stay in the same order. State is saved as a `key=value` chunk. The model
  and cab are saved by name (relative path), so a project still finds its
  model after the library is reorganised.
- MPC never re-polls a parameter's display text on its own. Whenever
  background work changes something on screen (a rescan, a download, a
  status line), the plugin calls `audioMasterUpdateDisplay`.
- `vst/t3k.cpp` is the Tone3000 client: one process-wide worker thread
  plus a tiny HTTP server on port **8090** that shows the sign-in code.
  Sign-in is OAuth device authorization (RFC 8628), so nothing has to
  reach the MPC over the LAN for it to work.
  libcurl is `dlopen`'d from the device, so the plugin still loads, and
  only the TONE3000 tab is affected, on a system without it. Nothing
  touches the audio thread.
- Models, cab IRs, favorites and the recycle folder all sit next to the
  `.so`. See `models_dir()` / `cabs_dir()` in `nam_vst.cpp`. The release
  declares them as user data (`--user-data` in `release.yml`), so the
  installer keeps them across upgrades and uninstalls.

## Requirements

- An MPC OS standalone device: Gen1 (32-bit ARM, the `-mpc-armv7.zip`) or
  Gen2 (64-bit ARM: MPC Live III, One/Key G2, and the MPC Sample, the
  `-mpc-aarch64.zip`). Developed and measured on an MPC Key 37 (RK3288).
- On the MPC Sample, NAM draws its own page on the screen when
  [mpc-addin-sample-draw-handler](https://github.com/jacob-sabella/mpc-addin-sample-draw-handler)
  is installed: the model, LITE/FULL, the cab and in/out meters. The keys above
  the screen and the data dial step through your local models (no TONE3000
  there), and the third key switches K1-K3 between the AMP (input, gate,
  output), TONE (bass, mid, treble) and FX (pitch, delay, reverb) banks.
  The Sample has no plugin browser: add NAM with
  [mpc-addin-sample-rack](https://github.com/jacob-sabella/mpc-addin-sample-rack).
- **MPC OS 3.10.1 or later** (Gen1 or Gen2 MPC): no SSH needed. Copy the plugin
  folder to a drive and switch on External Plugin Support (see
  [Installation](#installation)). On **MPC OS 3.9.1 and on the Force**, and on
  the MPC Sample, **root shell access (SSH)** to the device is needed instead,
  and stock firmware doesn't offer it, so that route needs a modded unit.
- A network connection, for the TONE3000 tab only.
- Installing third-party plugins is unofficial. Back up first and use at your
  own risk.

## Build

Requires Docker with armhf emulation (`arm32v7/gcc:11-bullseye`, `--platform
linux/arm/v7`), plus an [mpc-vst-plugins](https://github.com/open-mpc/mpc-vst-plugins)
checkout for the skin:

```sh
./vst/build.sh                          # compile vst/build/nam_vst.so (+ vst/build/bench)
MPC_VST=../mpc-vst-plugins ./vst/build.sh aarch64   # Gen2: vst/build/aarch64/nam_vst.so, with the MPC Sample page
MPC_VST=../mpc-vst-plugins ./vst/gen_skin.sh   # build the MPC skin into vst/build/skin/
```

- The Gen2 build runs in `arm64v8/gcc:12-bookworm` (`--platform linux/arm64`,
  glibc 2.36). Without `MPC_VST` it builds without the MPC Sample page.
- Building the NAM core under emulation takes a while. With a local armv7
  hard-float cross toolchain (bootlin `armv7-eabihf--glibc--stable`),
  `ARM_TC=<toolchain dir> ./vst/build.sh` does the same build natively.
- `DOCKER=1 ./vst/gen_skin.sh` runs the skin step in `python:3.11-slim` if
  your python has no Pillow.
- `./vst/build.sh host` builds an x86 copy and runs `vst/host_test.c`
  against it: ABI checks, audio through the plugin, then Pitch stepping
  (Q-Link and wheel ticks both ways, a fast spin, drags, a direct set).
- `vst/pitch_test.cpp` compares the pitch shifter offline against a
  two-tap reference (pitch accuracy, amplitude wobble, clicks, latency per shift):
  `g++ -O2 -std=c++17 -Ivst vst/pitch_test.cpp -o vst/build/pitch_test && vst/build/pitch_test`.

CI (`.github/workflows/ci.yml`) runs the host build, `host_test` and
`pitch_test` on every push and pull request. `.github/workflows/build.yml`
builds the armhf `.so` and the skin on every push to `main` and uploads
them as a run artifact. `.github/workflows/secrets.yml` runs
[TruffleHog](https://github.com/trufflesecurity/trufflehog) over the full git
history on every push, pull request and weekly; `scripts/secret-scan.sh` runs
the same scan locally (Docker).

`vst/build.sh` also prints the plugin's exported symbols (only
`VSTPluginMain`), needed shared libs and highest glibc version. Check them
against the target device before shipping.

## Installation

Pick the route for your MPC OS:

| Your unit | Route |
|---|---|
| MPC OS **3.10.1 or later**, Gen1 or Gen2 | [Plugin folder in `VST2 Plugins`](#mpc-os-3101-and-later-plugin-folder) (no SSH) |
| MPC OS 3.9.1, or the Force | [Catalog, installer or release zip over SSH](#mpc-os-391-and-the-force-over-ssh) |
| MPC Sample | The SSH route below, with the Gen2 zip |

### MPC OS 3.10.1 and later: plugin folder

1. Get `NAM-<version>-mpc-sdk.zip` from the [MPC OS Plugin Catalog](https://open-mpc.github.io/)
   or the [releases](https://github.com/jacob-sabella/mpc-vst-nam/releases). It holds one folder, `jacob-sabella - VST - NAM`,
   with both the Gen1 (32-bit) and Gen2 (64-bit) builds; MPC picks the right one.
2. Unzip it into a folder named exactly `VST2 Plugins` at the root of a drive MPC reads (a USB stick,
   an SD card or the internal drive), so you end up with
   `<drive>/VST2 Plugins/jacob-sabella - VST - NAM/plugin.json` next to the `.so` files.
3. On the MPC, open **Preferences > Enhancements** and switch on **Enhancements** and **External Plugin Support**.
   With External Plugin Support off, plugins are hidden and projects that use them won't load them.
4. Restart MPC. NAM appears in the plugin browser under **External Plugins**; add it as an insert effect.

Put `.nam` captures in `jacob-sabella - VST - NAM/models/` (one folder level of packs is fine) and cab IRs
(`.wav`) in `cabs/`, or download captures from the TONE3000 tab. They live inside the plugin folder, so
keep that folder (or its `models/` and `cabs/`) when you update: replace only the `.so` files,
`plugin.json`, `version.xml` and `Plugin Skins`, or move your `models/` and `cabs/` into the new copy.

**Upgrading from an older install** (a `Synths` copy from 3.9.1 or the installer app):

1. Copy your user data into the new `VST2 Plugins` folder first. For catalog, installer or `install.sh` installs it is in
   `.../Synths/jacob-sabella - VST - NAM/` (`models/`, `cabs/`, plus `models-removed/` and `favorites.txt`). For a hand
   install it is `.../Synths/NAM/models/` and `cabs/`.
2. Remove the old copy. While it exists, saved projects keep loading the old NAM binary, so the upgrade does not take
   effect for them. MPC may also keep drawing the old copy's `Plugin Skins` over the new one. Remove the old plugin
   (the old route's uninstall, or delete its folder once your data is moved) and restart MPC. Saved projects then use the
   `VST2 Plugins` copy. If you only want the new skin, rename the old `Plugin Skins` instead, but projects still load the old binary.

The migration script `tools/vst2_migrate.sh` in
[mpc-vst-plugins](https://github.com/open-mpc/mpc-vst-plugins) renames the old `Plugin Skins` for every installed plugin
over SSH (dry run by default); it does not remove the old copy, so saved projects keep the old binary until you do.

### MPC OS 3.9.1 and the Force: over SSH

These routes need **root SSH access** to the device (see [Requirements](#requirements)).

#### From the MPC OS Plugin Catalog

NAM is listed in the
[MPC OS Plugin Catalog](https://open-mpc.github.io/), which
shows each release with its checksum. Either:

- **Installer app**: download the
  [MPC plugin installer](https://github.com/open-mpc/mpc-vst-plugins/releases/latest)
  (Windows, Mac, Linux), connect to your device and tick **NAM**. It checks
  the download, backs up your settings and restarts MPC once.
- **One command from your computer**: the catalog page builds it for you
  when you select NAM. It fetches `mpc-store.sh` and installs:

  ```sh
  ssh -t root@<device-ip> "wget -qO /tmp/mpc-store.sh https://open-mpc.github.io/mpc-store.sh && sh /tmp/mpc-store.sh install nam"
  ```

  The same script also does `update`, `remove nam` and `list`.

#### From a release zip

Unzip a per-build release (`-mpc-armv7.zip` for Gen1 and the Force, `-mpc-aarch64.zip` for Gen2, or build the
payload yourself), copy it to the device, and run its installer:

```sh
scp -r NAM-<version> root@<device-ip>:/tmp/
ssh root@<device-ip> sh /tmp/NAM-<version>/install.sh
```

The installer checks the device architecture and copies the files. It then
**stops MPC** (save your project first), backs up `MPC.settings`, adds the
plugin to MPC's plugin list (`pluginList-arm`), and restarts MPC.

Then add **NAM** (listed under jacob-sabella) as an insert effect. Put `.nam` captures in
`/sdcard/Synths/jacob-sabella - VST - NAM/models/` (one folder level of packs is fine), or
download them from the TONE3000 tab. Upgrading or uninstalling keeps your
`models/`, `cabs/`, `models-removed/` and `favorites.txt`.

#### By hand

1. Copy the files:
   - `vst/build/nam_vst.so` → `/storage/Synths/NAM/nam_vst.so`
   - `vst/build/skin/jacob-sabella - VST - NAM/` →
     `/storage/Synths/jacob-sabella - VST - NAM/`
   - your captures → `/storage/Synths/NAM/models/`, cab IRs (`.wav`) →
     `/storage/Synths/NAM/cabs/`
2. Stop MPC: `systemctl stop acvs`.
3. Back up `/data/Settings/MPC/MPC.settings`.
4. Inside `<VALUE name="pluginList-arm"><KNOWNPLUGINS>`, add the
   `<PLUGIN .../>` line from `vst/build/pluginlist-entry.xml`. If there is no
   `pluginList-arm` value yet, create it just before `</PROPERTIES>`.
5. Start MPC: `systemctl start acvs`. If MPC comes up with default
   settings, restore your backup, because the XML was malformed.

### Development deploy

`scripts/deploy.sh <device-ip>` pushes a fresh build and skin over an existing 3.9.1 install (under `Synths`), keeping a
backup of both, and restarts MPC. For MPC OS 3.10.1 and later, `scripts/deploy.sh <device-ip> --vst2 <drive-root>
[--arch armv7|aarch64]` does the same into `<drive-root>/VST2 Plugins/jacob-sabella - VST - NAM/`, in the layout of
the SDK zip. Both replace only the binary, skin and `plugin.json` and never touch `models/` or `cabs/`.

## Tone3000 sign-in

Open the TONE3000 tab. While signed out, it shows
`Sign in: tone3000.com/activate  code XXXX-XXXX`. Go to
[tone3000.com/activate](https://www.tone3000.com/activate) on any phone or
computer, enter the code and approve it. The tab flips to "Signed in" by
itself. A code lasts 10 minutes and is renewed twice; after that, change
SORT to get a new one. `http://<device-ip>:8090` shows the same code with a
one-tap link, if your browser lets you open a plain-http address. Tokens are kept in `/storage/nam-tone3000/tokens.json` and
refreshed automatically. Only a rejected refresh signs you out; a
network outage doesn't.

## CPU

Measured on an MPC Key 37 (Cortex-A17 @ 1.6 GHz, 44.1 kHz / 128-sample
blocks) with `vst/build/bench`, as % of one core:

| Capture | avg | worst block | before the NEON kernels |
|---|---|---|---|
| A2 slimmable, **Lite** (default) | 10% | 12% | 15% |
| A2 slimmable, Full | 34% | 48% | 59% |
| A1 standard WaveNet | 37% | 55% | 102% |
| A1 lite | 16% | 18% | 25% |
| A1 feather | 8% | 9% | 9% |
| LSTM | 4% | 9% | same |

Worst-block figures move by several points from run to run on the device.

The cab IR adds about 1.5–2% of a core when it's on (a full 4096-sample IR; it
was about 14% before the switch to FFT convolution), the pitch shifter about 1%
and the reverb under 0.5%. A2 Lite with the cab, pitch, delay and reverb all on
averages about 13%.

Standard A1 and full-size A2 fit because of a NEON patch to the vendored core
([src/VENDORED.md](src/VENDORED.md)): a hand-scheduled 8x4 multiply-accumulate
kernel for 8- and 16-channel layers, with each WaveNet layer fused into two
passes, a one-pass kernel for A2 Lite's 3-channel layers, and one for A2's
single-output head. LSTM captures run the core's own `-DNAM_USE_INLINE_GEMM`
kernels, which beat Eigen's general GEMM at these sizes. If a capture still averages more than 70% of the block on some device,
the plugin bypasses it (dry signal) and says so on screen rather than
crackling. To measure on the device:

```sh
scp vst/build/bench vst/build/nam_vst.so root@<device-ip>:/tmp/
ssh root@<device-ip> 'NAM_MODELS_DIR=/storage/Synths/NAM/models BENCH_RT=1 /tmp/bench /tmp/nam_vst.so 0 10 128'
```

## Known limitations

- No free-text search: the skin framework has no text-entry widget, so
  the TONE3000 tab browses by sort order plus the filters above, and the
  BROWSE tab by filter/pack. MAKE is a fixed list for the same reason.
- Mono inside. The processed signal is the same on both outputs.
- Cab IRs are truncated to ~93 ms (4096 samples).
- Parameters are append-only (see [How it works](#how-it-works)).
- Developed on a Key 37. Other devices are only as tested as each
  release's `tested.json` says.
- The [CPU](#cpu) figures are for the Key 37 (Gen1).

## Credit

- **NAM engine**: [Steven Atkinson](https://github.com/sdatkinson),
  [NeuralAmpModelerCore](https://github.com/sdatkinson/NeuralAmpModelerCore), MIT,
  with [Eigen](https://eigen.tuxfamily.org) (MPL2) and
  [nlohmann/json](https://github.com/nlohmann/json) (MIT). See `src/VENDORED.md`.
- **Plugin framework, skin generator and release tooling**:
  [open-mpc/mpc-vst-plugins](https://github.com/open-mpc/mpc-vst-plugins).
- **Fonts**: Orbitron and Titillium Web, SIL OFL (`vst/fonts/OFL.txt`).
- **New for this project**: the VST effect and DSP chain around the core
  (`vst/nam_vst.cpp`), the Tone3000 client (`vst/t3k.cpp`), the skin
  layout and knob art, and the build/deploy scripts.

## Releases

Releases follow [semantic versioning](https://semver.org) and are built by
[open-mpc/mpc-vst-plugins](https://github.com/open-mpc/mpc-vst-plugins)' shared
release workflow (its `docs/RELEASING.md`). Run **Release** from the Actions tab
(or `gh workflow run release.yml -f version=1.2.0`); tick *dry run* to get the
zips and skin previews as run artifacts without a release.

`.github/workflows/release.yml` runs the same checks as CI, builds the armhf
and aarch64 plugins and the skin, and packages them with mpc-vst-plugins' `tools/release.py`
(installer, uninstaller, `INSTALL.md`, checksums, and the `plugin.json` that
MPC OS 3.10.1 lists plugins by). It attaches `NAM-<version>-mpc-armv7.zip`,
`NAM-<version>-mpc-aarch64.zip` (Gen2) and `NAM-<version>-mpc-sdk.zip` (Akai's plugin SDK layout) to a **draft** release
tagged `nam-vst-v<version>`; publish it after testing the zip on a device.
Releases up to 1.0.10 were tagged `v<version>` by an older, tag-driven workflow.

The build stamps the version into the plugin via `scripts/version.py`: the
release's version input on a release, `git describe` for local builds (e.g. `1.2.0-3-gabc1234`).

### Repository settings

`scripts/repo-settings.sh` applies the settings that keep `main` and releases
owner-controlled (run it as a repo admin; it is idempotent):

- workflows get a read-only token and can't approve PRs; only GitHub-owned,
  verified-creator and listed actions run; fork PRs from outside
  contributors wait for approval before their workflows run
- `main`: changes go through a squash-merged PR approved by a code owner
  (`.github/CODEOWNERS`) with passing `Linux (host)` and `TruffleHog`
  checks; no force-push or deletion; admins can bypass
- `v*` tags: only admins can create, move or delete them, so only admins
  can publish a release

Fork-PR approval and rulesets need a public repository (or GitHub Pro); on a
private free-plan repository the script applies the rest and says what it
skipped. Re-run it after making the repository public.

## Vibe Coded

This project was built with [Claude Code](https://claude.ai/code): the
plugin, DSP chain, Tone3000 client, skin layout and the build tooling.

## License

Distributed under the MIT License. See [LICENSE](LICENSE). Vendored code
under `src/` keeps its own licenses (`src/VENDORED.md`), and the fonts
under `vst/fonts/` are SIL OFL 1.1.

Third-party, unsupported project. Not affiliated with or endorsed by
Akai, inMusic, Neural Amp Modeler or TONE3000. Captures you download are
subject to TONE3000's terms and each creator's license.

<p align="right">(<a href="#readme-top">back to top</a>)</p>

[contributors-shield]: https://img.shields.io/github/contributors/jacob-sabella/mpc-vst-nam.svg?style=for-the-badge
[contributors-url]: https://github.com/jacob-sabella/mpc-vst-nam/graphs/contributors
[forks-shield]: https://img.shields.io/github/forks/jacob-sabella/mpc-vst-nam.svg?style=for-the-badge
[forks-url]: https://github.com/jacob-sabella/mpc-vst-nam/network/members
[stars-shield]: https://img.shields.io/github/stars/jacob-sabella/mpc-vst-nam.svg?style=for-the-badge
[stars-url]: https://github.com/jacob-sabella/mpc-vst-nam/stargazers
[issues-shield]: https://img.shields.io/github/issues/jacob-sabella/mpc-vst-nam.svg?style=for-the-badge
[issues-url]: https://github.com/jacob-sabella/mpc-vst-nam/issues
[license-shield]: https://img.shields.io/github/license/jacob-sabella/mpc-vst-nam.svg?style=for-the-badge
[license-url]: https://github.com/jacob-sabella/mpc-vst-nam/blob/main/LICENSE
