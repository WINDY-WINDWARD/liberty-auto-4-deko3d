# Liberty Auto 4 - deko3d

![Platform](https://img.shields.io/badge/platform-Nintendo%20Switch-e60012)
![Renderer](https://img.shields.io/badge/renderer-Renut%20%2F%20deko3d-2ea44f)
![Build](https://img.shields.io/badge/build-Debian%2013%20%2F%20WSL2-informational)
![License](https://img.shields.io/badge/license-GPL--3.0-blue)

**Liberty Auto 4** is a native Nintendo Switch homebrew port of Grand Theft
Auto IV. It uses static recompilation and draws every frame with **Renut** on
**plume/deko3d**.

This repository is a small, auditable overlay on the pinned
[LibertyRecompAndroid](https://github.com/vaduur/LibertyRecompAndroid) tree at
commit `7c97c58e`. It contains port source changes, portable build scripts,
configuration, and documentation only.

> [!IMPORTANT]
> **The game is not in this repository.** It contains no Rockstar Games code,
> game assets, executable images, game RPF keys, fonts, shader caches, or
> prebuilt Nintendo Switch files (`NRO`). You must own a legal Xbox 360 USA
> copy of Grand Theft Auto IV and its Title Update 8 (version 0.0.8.5). The
> build scripts read those files from your computer and keep every generated
> file outside git.

> [!NOTE]
> This project is not affiliated with, endorsed by, or supported by Rockstar
> Games, Take-Two Interactive, or Nintendo. Do not distribute game data or
> NRO builds that contain game data. See [Legal and privacy](#legal-and-privacy).

## At a glance

| | |
|---|---|
| **Platform** | Nintendo Switch homebrew (Atmosphère / NRO) |
| **Renderer** | Renut on plume/deko3d. No Vulkan driver is linked |
| **Game input** | Your own Xbox 360 USA GTA IV disc + Title Update 8 |
| **Build hosts** | Windows 10/11 with WSL2, or Debian/Linux x86_64 |
| **Output** | `dist/gta4nx.nro` (~48 MB) and `dist/gta4.toml` |
| **License** | GPL-3.0 for the port overlay and scripts |

## Highlights

- **Renut on deko3d:** Direct3D-level rendering through Renut and plume's
  deko3d backend. The build does not include the old Vulkan renderer plugin
  and does not link the Mesa NVK Vulkan driver.
- **No gameplay shader hitching:** every game shader is translated ahead of
  time, packed into the NRO, and compiled into the console shader cache at
  startup behind a progress bar.
- **Stable frame pacing:** 30 FPS cap, relaxed display sync, one extra frame in
  flight, non-volatile guest memory for recompiled code, loop barriers, and
  exact vertex-stream validation.
- **Own your inputs:** the build applies Title Update 8, generates recompiled
  C++ from your own executable, translates your own shader containers, and
  extracts the RPF key from your own files.
- **Optional frame generation:** LSFG-Deko3D is off by default. Cache files
  can be prepared from your own Lossless Scaling DLL (3.2.2 or older, or 3.3
  and newer). It adds latency and is not an upscaler.
- **Portable tooling:** the same Bash/Python workflow runs in WSL2 or native
  Linux. No IDE, AI service, PowerShell, Visual Studio, Wine, or prebuilt host
  binary is required.

macOS is not supported or tested in this release.

## Requirements

1. **Operating system:** Windows 10/11 with WSL2 (Debian or Ubuntu), or a
   Linux distribution. Debian 13 x86_64 was verified with both Windows-drive
   and ext4-only clone paths.
2. **Game data you own:**
   - Xbox 360 **USA** disc image of Grand Theft Auto IV (base version
     0.0.0.5; the build checks its SHA-256);
   - extracted **Title Update 8** package (version 0.0.8.5) containing the
     raw `default.xexp` and the update's `shaders/*.fxc` files. Both are
     required for the complete 1,435-shader package.
3. **Toolchain:** Git, Python 3.10+, CMake 3.29+, Ninja, Clang 18+, zstd,
   host development packages, and devkitPro **devkitA64 / libnx / deko3d**.
   Exact commands are in [docs/BUILDING.md](docs/BUILDING.md).
4. **Disk and memory:** about 20 GB free in the Linux file system and 8 GB
   RAM. The first build generates about 180 MB of C++ and a 50 MB NRO.

No Mesa/NVK Vulkan driver is needed for this Renut build.

## Quick start (WSL2 or Linux)

```bash
git clone https://github.com/WINDY-WINDWARD/liberty-auto-4-deko3d.git
cd liberty-auto-4-deko3d
mkdir -p inputs

# Copy your own files here (both are ignored by git):
#   inputs/game.iso   Xbox 360 USA GTA IV disc image
#   inputs/tu8/       extracted Title Update 8 directory
#                     (default.xexp and shaders/*.fxc)

bash scripts/build.sh --iso inputs/game.iso --tu8 inputs/tu8
```

The build script performs the full sequence on the first run:

1. fetches upstream at the pinned commit and initializes only the required
   dependencies;
2. removes upstream game-derived files (`overlay-deletions.txt`) and applies
   the port patch set (`overlay/`);
3. builds host tools from source (`spirv-cross`, `uam`, `XenosRecomp`,
   `rexglue`, `extract-xiso`, `lzxdelta`);
4. applies Title Update 8 to your executable and extracts the RPF key;
5. runs `rexglue codegen`, applies Switch code fixes, and optimizes generated
   code;
6. extracts shader containers, translates them, optimizes GLSL, and builds
   the compressed deko3d shader package;
7. configures and builds `gta4nx.nro`.

Results are written to `dist/gta4nx.nro` and `dist/gta4.toml`. Generated
sources and the upstream work tree live in
`~/.cache/liberty-auto-4-deko3d` by default, never inside the repository. On
WSL the cache is on the fast Linux file system even when the repo is on a
Windows drive.

Install the NRO and config on your SD card as described in
[docs/INSTALL.md](docs/INSTALL.md). To add a Home Menu icon that launches the
NRO, follow the optional forwarder NSP steps in
[docs/INSTALL.md](docs/INSTALL.md#optional-home-menu-forwarder-nsp).

## Project status

The source, build pipeline, repository checks, and clean-clone matrix are in
place. Hardware validation is ongoing. This repository does not distribute
prebuilt NROs, shader caches, or game data. Report build and console results
through the issue tracker using the reporting checklist in
[docs/TESTING.md](docs/TESTING.md).

## Repository layout

```text
README.md                  Project overview and quick start
CONTRIBUTING.md            How to contribute safely
LICENSE                    GPL-3.0 for the port overlay and scripts
THIRD_PARTY_NOTICES.md     Credits and third-party licenses
config/gta4.toml           Default production config (Renut, 30 FPS, etc.)
overlay/                   Port source changes mirroring upstream paths
overlay-deletions.txt      Upstream paths removed because they are game data
patches/generated-switch.patch   Fixes applied to freshly generated code
scripts/                   Setup, input preparation, build, deploy, checks
docs/                      Building, inputs, installation, architecture, tests
```

## Documentation

- [Building from source](docs/BUILDING.md)
- [Game inputs and legal rules](docs/INPUTS.md)
- [Installing on the console](docs/INSTALL.md)
- [Architecture and build pipeline](docs/ARCHITECTURE.md)
- [Testing and verification](docs/TESTING.md)
- [Contributing](CONTRIBUTING.md)
- [Provenance and permissions](docs/PROVENANCE.md)

## Legal and privacy

- **Bring your own game.** You must legally own the Xbox 360 disc and the
  title update you use. Do not upload game files, patched executables,
  extracted keys, shader caches, or NROs that contain game data.
- **No game keys or assets are stored here.** `aes_key.bin`, patched
  executables, generated code, shader containers, and the shader package are
  generated locally from your own files into the ignored cache. The only key
  constant in the tree is the public Xbox 360 XEX2 loader key from ReXGlue,
  used to read your own executable.
- **Optional items.** Episode DLC (TLAD/TBOGT), custom font atlases, custom
  button prompts, and `Lossless.dll` are not included. `Lossless.dll` belongs
  to Lossless Scaling. It is only needed to prepare optional frame-generation
  caches on your PC. See [docs/INPUTS.md](docs/INPUTS.md) and
  [docs/INSTALL.md](docs/INSTALL.md#optional-frame-generation-lsfg-deko3d).
- **No console keys or piracy tools.** This repository never asks for console
  keys, Nintendo certificates, or game downloads.

## Credits and licenses

This port builds on Liberty Recompiled, LibertyRecompAndroid, ReXGlue,
XenosRecomp, Renut, plume, devkitPro, and other open-source projects. The
overlay and scripts are licensed under GPL-3.0. See
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and the license files placed
under `overlay/` by upstream.
