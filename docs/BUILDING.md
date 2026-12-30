# Building from source

This guide produces `dist/gta4nx.nro` from a fresh clone and your own game
files. The tested host is Debian 13 x86_64, with clones on a Windows drive
under WSL2 and on Linux ext4 paths. The build runs entirely inside Linux or
WSL; it does not depend on an AI tool, Visual Studio, PowerShell, or Wine.

## 1. Prepare the Linux environment

You need Bash, Git, Python 3.10+, CMake 3.29+, Ninja, Clang 18+ (with LLD),
zstd, pkg-config, and the host libraries required by the ReXGlue host build.

### WSL2 on Windows

1. Install WSL2 and Debian from an elevated Windows terminal:
   ```powershell
   wsl --install -d Debian
   ```
2. Open Debian and install packages:
   ```bash
   sudo apt update
   sudo apt install -y git cmake ninja-build clang lld python3 zstd pkg-config \
     libx11-xcb-dev libwayland-dev libxkbcommon-dev libncurses-dev ca-certificates wget
   ```
3. Check the versions:
   ```bash
   cmake --version   # 3.29 or newer
   clang++ --version # 18 or newer
   ```
   If your distribution ships an older CMake, install a newer CMake from
   Kitware or `pipx` and make sure it is first on `PATH`.

4. Clone this repository. You can clone on a Windows drive (`C:` or `D:`) and
   run the scripts from WSL. Generated files and host builds always go to the
   Linux file system at `~/.cache/liberty-auto-4-deko3d`, so `/mnt/c` speed
   does not affect compilation.

### Native Linux

Use the same package list as above on Debian/Ubuntu, or the equivalent
packages on your distribution. Arch packages include `base-devel git python
cmake ninja clang lld pkgconf zstd libx11 libxcb libxkbcommon wayland`. The
host build configures ReXGlue with Vulkan headers; install `vulkan-headers`
and `vulkan-loader` if your distribution does not pull them in.

Verify that `cmake`, `ninja`, `clang++`, `python3`, and `zstd` work before
continuing.

## 2. Install devkitPro for Nintendo Switch

Install devkitA64, libnx, switch-tools (`nacptool`, `elf2nro`), and deko3d.
The standard devkitPro pacman repository works in WSL and Linux:

```bash
wget https://apt.devkitpro.org/install-devkitpro-pacman
chmod +x install-devkitpro-pacman
sudo ./install-devkitpro-pacman
sudo dkp-pacman -Syu
sudo dkp-pacman -Su --needed switch-dev
```

The default install prefix is `/opt/devkitpro`. If yours is different, export
`DEVKITPRO=/your/devkitpro`. Confirm:

```bash
ls /opt/devkitpro/devkitA64/bin/aarch64-none-elf-g++
ls /opt/devkitpro/libnx/switch.specs
ls /opt/devkitpro/tools/bin/nacptool /opt/devkitpro/tools/bin/elf2nro
```

`libvulkan.a` (Mesa NVK) is **not** required. This port runs Renut only on
deko3d and does not link a Vulkan driver or the old Vulkan renderer plugin.

## 3. Supply your own game files

You need:

| Input | Required | Notes |
|---|---|---|
| Xbox 360 USA GTA IV disc (`game.iso`) | Yes | Base version 0.0.0.5. The script checks SHA-256 `586f29cd...0efa0ac37`. |
| Title Update 8 (`default.xexp` + `shaders/`) | Yes | Extracted TU 0.0.8.5 directory. The build checks the XEXP SHA-256 and needs the update's `.fxc` files for all 1,435 shaders. |
| TLAD / TBOGT DLC | No | Optional for console play, not used by build-time codegen. |
| Font atlases, button prompts | No | Optional user-supplied extras in `inputs/assets/`. |
| `Lossless.dll` | No | Optional input for LSFG frame-generation cache preparation on the PC; never shipped here. |

Put the files in the ignored `inputs/` directory:

```text
inputs/
├── game.iso
└── tu8/
    ├── default.xexp
    └── shaders/      (contains *.fxc update shader files)
```

If you already have the disc extracted, pass `--game-dir /path/to/folder`
instead of `--iso`. The folder must contain `default.xex` and `common.rpf`.
See [INPUTS.md](INPUTS.md) for accepted variants and how the checks work.

## 4. Build

From the repository root:

```bash
bash scripts/build.sh --iso inputs/game.iso --tu8 inputs/tu8
```

On the first run this script:

1. runs `scripts/setup.sh`;
2. runs `scripts/prepare_inputs.py` with your files;
3. configures CMake with `toolchains/switch-devkitA64.cmake`;
4. builds the `gta4nx` target and copies `dist/gta4nx.nro` and
   `dist/gta4.toml`.

Expected first-run time: roughly 30-60 minutes for setup and code generation
on a modern x86_64 machine, plus the large C++ build of the generated code.
Compilation time depends on CPU and memory. Use `JOBS=4` (or another number)
to control parallel compile jobs. Each generated file needs roughly 2 GB of
RAM per parallel job; the script uses all cores by default.

### Manual sequence

You can run each step separately:

```bash
bash scripts/setup.sh
bash scripts/prepare_inputs.sh --iso inputs/game.iso --tu8 inputs/tu8
bash scripts/build.sh
```

`scripts/setup.sh` also builds the host LSFG cache preparer (`lsfg-prep`).
Optional frame generation caches are prepared separately with
`bash scripts/prepare_lsfg.sh`. See
[INSTALL.md](INSTALL.md#optional-frame-generation-lsfg-deko3d).

### Rebuilds

- `prepare_inputs.py` writes `~/.cache/liberty-auto-4-deko3d/state/inputs-ok`.
  `build.sh` reuses prepared code and shaders while that stamp and its files
  exist.
- Run `bash scripts/prepare_inputs.sh --force --iso ... --tu8 ...` after
  changing game files (the update argument may be the extracted TU directory
  or its raw `default.xexp` plus `--update-dir ./tu8`).
- `bash scripts/build.sh --clean` removes the CMake build directory and
  relinks. It keeps prepared sources and host tools.
- `bash scripts/setup.sh` refreshes the pinned upstream tree, reapplies the
  overlay, rebuilds host tools, and clears the prepared-input stamp.

### Work directory and caches

The default work directory is `~/.cache/liberty-auto-4-deko3d` on WSL and
Linux. Override it with `GTA4_WORK_DIR=/some/fast/path`. It contains:

```text
upstream/       pinned upstream + overlay + generated files (never commit)
tools/          built host tools, liblzxdelta.so, and lsfg-prep
build/          CMake build tree and gta4nx.nro
state/          logs, patched executable, ready stamps
game/           extracted ISO when an ISO was supplied
shaders/        extracted containers, SPIR-V, GLSL, package
codegen/        rexglue staging directory
```

`prepare_inputs.py` runs these stages with logs in `state/`:

1. `xexp_patch.py`: applies TU8 and writes an uncompressed patched XEX2.
2. `rexglue codegen`: generates C++ from the patched executable.
3. `patches/generated-switch.patch`, `scripts/optimize_generated.py`, and
   `scripts/store_cards_generated.py`: apply Switch ABI fixes, direct-call
   optimization, loop barriers, prefetch hints, and the store-card marks for
   Renut's cached-stream write tracking.
4. `XenosRecomp`: translates every shader container extracted from
   `common.rpf` and the patched executable.
5. `deko3d_shaders.py`, `deko3d_glsl_opt.py`, `deko3d_shader_package.py`:
   build the compressed GLSL shader package and its C++ include.
6. `renut_switch_shader_cache.py`: writes the shader table used by Renut.

## 5. Common problems

| Symptom | Cause and fix |
|---|---|
| `missing 'clang'` or old Clang | Install Clang 18+ or select it with `CC=clang CXX=clang++`. |
| CMake version too old | Install CMake 3.29+ and check `which cmake`. |
| `devkitA64 not found` | Install `switch-dev` or export `DEVKITPRO` to the prefix containing `devkitA64/`. |
| `default.xex is not the supported ...` | Wrong region, disc revision, or extracted directory. Use an Xbox 360 USA retail disc image. |
| `default.xexp is not the supported ...` | Wrong update. Extract the raw `default.xexp` from the USA Title Update 8 (0.0.8.5) package. |
| `only N shader containers found` | Incomplete extraction or wrong game files. Verify `common.rpf` and that the ISO extracted fully. |
| `hash mismatch` or `lzxdelta failed` | Corrupt ISO or XEXP. Re-copy the files and verify their SHA-256. |
| Out-of-memory while compiling generated code | Lower `JOBS`, for example `JOBS=2`. |
| `gta4nx.nro was not produced` | Read the last `error:` line above; fix the reported missing host tool or dependency and rerun. |

Do not include your `inputs/`, `dist/`, `~/.cache`, logs, or game-derived
files in a commit or bug report.
