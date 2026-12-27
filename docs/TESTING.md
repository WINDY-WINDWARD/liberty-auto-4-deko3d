# Testing and verification

This page records the checks for repository hygiene and clean-clone builds.
The supported hosts are Windows 10/11 with WSL2 (Debian) and Debian Linux
x86_64. macOS is not supported or tested.

This release verification ran on Debian 13 x86_64 under WSL2: once with the
clone on a Windows drive and the work cache on ext4, and once with both the
clone and work cache on ext4. A separate bare-metal Linux host was not
available.

## 1. Repository checks

Run these commands in any clone. They need no game files.

```bash
python3 scripts/verify_repo.py
bash -n scripts/*.sh
python3 -m py_compile scripts/*.py
```

`verify_repo.py` must print `OK` and exit with code 0. It checks that:

- no game data, binaries, archives, images, or generated outputs are tracked;
- no local paths, LAN addresses, or game key bytes appear in text files;
- all required files exist and `overlay-deletions.txt` is consistent;
- shell and Python scripts have valid syntax.

## 2. Clean-clone build matrix

Test both cases from a new clone and a new work directory. Do not reuse the
developer cache.

| Case | Host | Repository location | Work directory location |
|---|---|---|---|
| WSL | Debian 13 x86_64 on WSL2 | Windows drive | Linux ext4 |
| Linux paths | Debian 13 x86_64 on WSL2 | Linux ext4 | Linux ext4 |

Use your own legal Xbox 360 USA GTA IV disc image and the complete extracted
Title Update 8 payload (`default.xexp` and the update `*.fxc` files). Do not
copy game files into git.

### Procedure

```bash
git clone <repository> <fresh-clone>
cd <fresh-clone>
mkdir -p inputs/tu8/shaders
cp /path/to/game.iso inputs/game.iso
cp /path/to/tu8/default.xexp inputs/tu8/
cp /path/to/tu8/shaders/*.fxc inputs/tu8/shaders/
export GTA4_WORK_DIR="$HOME/.cache/liberty-auto-4-deko3d-test"

time bash scripts/build.sh
sha256sum dist/gta4nx.nro dist/gta4.toml
python3 scripts/verify_repo.py
```

Notes:

- The ISO can be a symbolic link at `inputs/game.iso`.
- For an extracted disc, pass `--game-dir /path/to/extracted` instead of
  placing `game.iso` in `inputs/`.
- `prepare_inputs.py` scans the Title Update directory recursively for
  `default.xexp` and `*.fxc`. The documented `inputs/tu8/` layout works.
- `scripts/build.sh` calls `setup.sh` and `prepare_inputs.py` on the first
  run. The manual sequence (`setup.sh`, `prepare_inputs.sh`, `build.sh`) also
  works.
- On WSL the clone can stay on the Windows drive. Keep `GTA4_WORK_DIR` on the
  Linux file system.

### Expected output

The build and state logs in the work directory must show these milestones:

1. `Setup complete` with the pinned upstream commit.
2. `Inputs ready` with `1435 shaders`.
3. `containers: 1435 unique` and `SPIR-V files: 1435`.
4. `deko3d_shader_package: 1435 shaders` in
   `state/deko3d_shader_package.log`.
5. `Build complete` and a `dist/gta4nx.nro` file of about 48 MB.
6. `dist/gta4.toml` is byte-identical to `config/gta4.toml`.

The deko3d GLSL package SHA-256 must be
`d3ca555f401c551757ecd879b593c2f5605c88aa81b47c805ea7c8241258b93b`
(1,356,728 bytes).

Check the link line in the prepared work tree (`build/build.ninja`). It must
contain `libdeko3d.a` and `libplume.a`, and must not contain `libvulkan.a` or
`libnvk.a`. The upstream plume and LSFG archives compile generic Vulkan
helper objects, but the Renut path does not initialize them and no Vulkan
driver archive is linked.

Run `verify_repo.py` again after the build. It must still print `OK`.

## 3. Observed clean-clone results

Results from the release verification on 2026-12-24 (UTC). Host versions:
Debian 13 (trixie), kernel 6.18.33.2-microsoft-standard-WSL2, CMake 3.31.6,
Clang 19.1.7, devkitA64 15.2.0, Python 3.13.5, zstd 1.5.7. Code commit:
`3c3fa3c76a3b0520829fec453964a3196334466e`.

| Case | Setup | Prepare | Build | Total | NRO size | NRO SHA-256 |
|---|---:|---:|---:|---:|---:|---|
| WSL (repo on Windows drive) | 946 s | 552 s | 1336 s | 2834 s | 48,294,721 | `cc9c6954b7cacdd040080c560476667e1dec577dcb1c742e448d30e4e3262ae3` |
| Linux ext4 paths (single `build.sh`) | 883 s | 371 s | 1270 s | 2524 s | 48,298,817 | `996bfb23e257b97ae023bd3ae6c7f487e239cdd1e73cee41456c8406a523f0eb` |

Config SHA-256 (`dist/gta4.toml`):
`dec6831c5c82c333c9d17ce83362177fbf87aaeab6092988398796f7fcf6f41c`

Verified on both cases:

- the WSL case used the documented `inputs/` auto-discovery and the manual
  `setup.sh` / `prepare_inputs.sh` / `build.sh` sequence;
- the Linux ext4 case used one `scripts/build.sh --game-dir ... --tu8 ...`
  invocation with an extracted disc directory and a combined Title Update
  directory;
- both produced 1,435 shader containers, 1,435 SPIR-V files, and the same
  shader package hash;
- `verify_repo.py` passed after each build;
- `dist/gta4.toml` matched `config/gta4.toml` byte for byte.

NRO sizes and hashes are not identical across hosts. The binary embeds
absolute source paths from `__FILE__`, so the work-directory path changes the
read-only data and alignment. The functional code path is the same.

### Hook-fix rebuild

After the initial matrix, commit `0a4559b` fixed
`scripts/optimize_generated.py` so Direct3D hook addresses defined in the
Renut sources are not rewritten into direct calls. The prepared inputs were
regenerated with `prepare_inputs.sh --force` (372.6 s, 1,435 shaders, the
same shader package hash), and `scripts/build.sh` rebuilt the NRO. The
resulting NRO is 48,294,721 bytes with SHA-256
`576a456381fd734b2127780fbf0e1eafdbccffd0bbc97d5a69c415b2cd0024fd`.
`verify_repo.py` passed after the rebuild. The full clean-clone matrix above
was run on the preceding commit and should be rerun for a new release tag.

Console test status: clean-clone build verification passed. A black-screen
failure on the earlier build was traced to the hook-rewrite bug above. The
fixed NRO was deployed, but hardware confirmation was not available before
publication. A black or corrupted screen remains a failure.

### LSFG-Deko3D host preparation

`scripts/prepare_lsfg.sh` was run against a Steam Lossless Scaling 3.3.0.0
`Lossless.dll` (6,267,904 bytes, DXBC only, no SPIR-V resources). The host tool
translated the DXBC shaders and compiled 25 compute shaders for the
Performance and Quality chains with default quarter-flow settings. The cache
loader from `overlay/thirdparty/lsfg-deko3d` accepted both caches for
1280x720 (`Performance`: 25 passes, 167 images; `Quality`: 25 passes, 268
images). This checks host preparation and cache loading only.

The first console test showed that the bridge was compiled only into the
unused `rex::ui::deko3d::Deko3DPresenter`; Renut presents through
`renut_engine/gpu/backend/present.cpp`. The bridge now lives in
`overlay/thirdparty/renut/renut_engine/gpu/backend/` and hooks Renut's
present path.

The next build (NRO SHA-256 `770b5606f2a3a96857f1dbfec2dafff17e308fb839b9147a6f61c90a49a1c652`)
crashed at startup when LSFG first activated. The crash report showed
`std::thread::detach()` throwing `std::system_error: Function not
implemented` (the Switch C++ runtime does not implement that call). The
bridge now creates its present worker with libnx `threadCreate` / `threadStart`.
NRO SHA-256 `94057bf8c95e7ac4d4bd22956ab66544529541c63178c742c007bfcab20c2161`
was deployed for a third hardware test.

The third test ran with LSFG active (`30.1 real fps, 60.0 shown` at first).
The user reported heavy flicker, artifacts, and uneven pacing. Two causes
were identified:

- Renut created hardware-compressed swapchain images (`format 117,
  compressed`). LSFG copies frames into these images with the 2D engine.
  `options.swapchainCompression` is now false when `deko3d_lsfg_mode > 0`.
- The present worker submitted the generated and real frames back to back.
  It now waits for the generated frame's share of the real frame interval,
  and uses swap interval 1 for the real frame.

NRO SHA-256 `cf606556f882ea129f9a9f8a7bc528dd56755fb9b9fc2b5b7c6400b7fd472685`
was deployed for a fourth hardware test.

The fourth test showed the swapchain was uncompressed and the generated and
real frames were paced evenly (`15.6 real fps, 31.2 shown; gen 32.3 ms, real
31.8 ms`). The user still saw flicker and no smoothness gain.

The bridge allocated every intermediate LSFG image as `RGBA16_Float`. LSFG
needs different formats (`RGBA8`, `R8`, or `RGBA16_Float`) per image. The
bridge also gave every sampler clamp-to-edge wrapping. Both faults corrupt
the optical-flow chain and the generated frames. The bridge now uses the
format from the LSFG graph, matches the reference sampler setup, validates
the shaders and bindings, and falls back to real frames only on failure.

NRO SHA-256 `8140c6a9255216d3794a88166bd5eee8ef0b5584968b0e5ec03decd0ca23face`
(48,380,737 bytes) was deployed for a fifth hardware test. Frame generation
on console hardware is not yet verified.

## 5. On-screen FPS display

The NRO draws an FPS counter with the SDK's ImGui overlay when
`sdmc:/switch/gta4nx/fps_overlay.flag` exists. It shows the shown frame rate
and, when LSFG is active, the real frame rate below it. The Ultrahand package
`/switch/.packages/LSFG/package.ini` has a `GTA4 FPS Overlay` option that
creates or deletes this flag file while the game is running. The package's
GTA IV frame generation and quality options now write `deko3d_lsfg_mode` and
`deko3d_lsfg_performance`.

NRO SHA-256 `0afdf1e2d6a3be78e0f4f97ed798fe97cbaa1c4de28a88d9696ec202e8bf3be0`
(48,380,737 bytes) was deployed with the FPS overlay and package change.

## 4. Install and console test

Deploy the NRO and config as described in [INSTALL.md](INSTALL.md). Replace
only `switch/gta4nx/gta4nx.nro` and `switch/gta4nx/gta4.toml`. Keep the
existing `deko3d_shaders.bin`, its `.idx` file, `pipeline_list.bin`, and the
`game/` folder.

On the console:

1. Connect the official charger or dock.
2. Start `gta4nx` from the Homebrew Menu.
3. Confirm the startup progress bar completes. This can take a while after a
   new NRO or shader package.
4. Confirm the game menu and gameplay are visible. A black or corrupted
   screen is a failure.
5. Load a save, drive through traffic, and play for several minutes.
6. Check for stutter, audio drops, corruption, or crashes.
7. Report the NRO commit, console model, firmware/Atmosphere version, exact
   steps, and relevant `sdmc:/switch/gta4nx/gta4.log` lines. Remove personal
   data and do not attach game files.
