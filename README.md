# Liberty Auto 4 - deko3d

A port of **Grand Theft Auto IV** for **Nintendo Switch**, drawn by the
**Renut** renderer on **plume/deko3d**. This repository is a small, auditable
overlay on the pinned
[LibertyRecompAndroid](https://github.com/vaduur/LibertyRecompAndroid) tree at
commit `7c97c58e`. It contains porting source changes, portable build scripts,
configuration, and documentation only.

**The game is not in this repository.** It contains no Rockstar Games code,
game assets, executable images, encryption keys, fonts, shader caches, or
prebuilt Nintendo Switch files (`NRO`). You must own a legal Xbox 360 USA copy
of Grand Theft Auto IV and its Title Update 8 (version 0.0.8.5). The build
scripts read those files from your own computer and keep every generated file
outside git.

> This project is not affiliated with, endorsed by, or supported by Rockstar
> Games, Take-Two Interactive, or Nintendo. Do not distribute game data or
> NRO builds that contain game data. See [Legal and privacy](#legal-and-privacy).

## What this port changes

- **Renderer:** Renut's Direct3D-level renderer on plume's deko3d backend.
  The Switch build selects Renut only. It does not build the old Vulkan
  renderer plugin and does not link the Mesa NVK Vulkan driver.
- **No stutter from shader compilation:** all game shaders are translated ahead
  of time, packaged into the NRO, and compiled into the console shader cache at
  startup. A progress bar shows the startup work. Gameplay does not compile
  shaders.
- **Stable frame pacing:** 30 FPS cap, relaxed display sync, one extra frame in
  flight, non-volatile guest memory for recompiled code, loop barriers, and
  exact vertex-stream validation.
- **Prepared inputs:** the port applies Title Update 8, generates recompiled
  C++ from your own executable, translates your own shader containers, and
  extracts the RPF keys from your own files during the build.
- **Portable tooling:** Windows users run the scripts inside WSL2. Native Linux
  uses the same scripts. No IDE, AI service, or prebuilt host binary is
  required.

macOS is not supported or tested in this release.

## Requirements

1. **Operating system:** Windows 10/11 with WSL2 (Debian or Ubuntu), or a
   Linux distribution (Debian 13 x86_64 tested, including ext4-only paths).
2. **Game data you own:**
   - Xbox 360 **USA** disc image of Grand Theft Auto IV (base version
     0.0.0.5; the build checks its SHA-256);
   - extracted **Title Update 8** package (version 0.0.8.5) containing the
     raw `default.xexp` and the update's `shaders/*.fxc` files (both are
     required for the complete 1,435-shader package).
3. **Toolchain:** Git, Python 3.10+, CMake 3.29+, Ninja, Clang 18+, zstd,
   host development packages, and devkitPro **devkitA64 / libnx / deko3d**.
   Exact commands are in [docs/BUILDING.md](docs/BUILDING.md).
4. **Disk and memory:** about 20 GB free in the Linux file system and 8 GB
   RAM. The first build generates about 180 MB of C++ and builds a 50 MB NRO.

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
4. applies Title Update 8 to your executable and extracts the RPF AES key;
5. runs `rexglue codegen`, applies Switch code fixes, and optimizes generated
   code;
6. extracts your shader containers, translates them, optimizes GLSL, and
   builds the compressed deko3d shader package;
7. configures and builds `gta4nx.nro`.

Results are written to `dist/gta4nx.nro` and `dist/gta4.toml`. Generated
sources and the upstream work tree live in
`~/.cache/liberty-auto-4-deko3d` by default, never inside the repository. On
WSL the cache is on the fast Linux file system even when the repo is on a
Windows drive.

Install the NRO and config on your SD card as described in
[docs/INSTALL.md](docs/INSTALL.md).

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

## Legal and privacy

- **Bring your own game.** You must legally own the Xbox 360 disc and the
  title update you use. Do not upload game files, patched executables,
  extracted keys, shader caches, or NROs that contain game data.
- **No keys or assets are stored here.** `aes_key.bin`, patched executables,
  generated code, shader containers, and the shader package are generated
  locally from your own files into the ignored cache.
- **Optional items.** Episode DLC (TLAD/TBOGT), custom font atlases, custom
  button prompts, and `Lossless.dll` are not included. `Lossless.dll` belongs
  to Lossless Scaling and is not needed for this Renut build. See
  [docs/INPUTS.md](docs/INPUTS.md).
- **No console keys or piracy tools.** This repository never asks for console
  keys, Nintendo certificates, or game downloads.

## Credits and licenses

This port builds on Liberty Recompiled, LibertyRecompAndroid, ReXGlue,
XenosRecomp, Renut, plume, devkitPro, and other open-source projects. The
overlay and scripts are licensed under GPL-3.0. See
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and the license files placed
under `overlay/` by upstream.
