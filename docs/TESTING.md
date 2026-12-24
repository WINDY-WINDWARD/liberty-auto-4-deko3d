# Testing and verification

This page records the checks for repository hygiene and clean-clone builds.
The supported build hosts are Windows 10/11 with WSL2 (Debian) and native
Debian Linux on x86_64. macOS is not supported or tested.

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

Test both hosts from a new clone and a new work directory. Do not reuse the
developer cache.

| Case | Host | Repository location | Work directory location |
|---|---|---|---|
| WSL | Debian on WSL2, x86_64 | Windows drive (`/mnt/<drive>/...`) | Linux ext4 (`~/.cache/...`) |
| Linux | Debian Linux, x86_64 | Linux ext4 | Linux ext4 |

Use your own legal Xbox 360 USA GTA IV disc image and the complete extracted
Title Update 8 payload (`default.xexp` and the update `*.fxc` files). Do not
copy game files into git.

### Procedure

```bash
git clone --no-local <repository> <fresh-clone>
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
- `prepare_inputs.py` scans the Title Update directory recursively for
  `default.xexp` and `*.fxc`. The documented `inputs/tu8/` layout works.
- On WSL the clone can stay on the Windows drive. Keep `GTA4_WORK_DIR` on the
  Linux file system.

### Expected output

The build log must show these milestones:

1. `Setup complete` with the pinned upstream commit.
2. `Inputs ready` with `1435 shaders`.
3. `containers: 1435 unique` and `SPIR-V files: 1435`.
4. `deko3d_shader_package: 1435 shaders`.
5. `Build complete` and a `dist/gta4nx.nro` file of about 48 MB.
6. `dist/gta4.toml` is byte-identical to `config/gta4.toml`.

Run `verify_repo.py` again after the build. It must still print `OK`.

## 3. Observed clean-clone results

Results from the release verification on 2026-12-24 (UTC):

| Case | Host / versions | Code commit | Setup | Prepare | Build | NRO size | NRO SHA-256 |
|---|---|---|---|---|---|---|---|
| WSL | Debian WSL2, CMake 3.31.6, Clang 19.1.7, devkitA64 15.2.0 | `PENDING` | `PENDING` | `PENDING` | `PENDING` | `PENDING` | `PENDING` |
| Linux | `PENDING` | `PENDING` | `PENDING` | `PENDING` | `PENDING` | `PENDING` | `PENDING` |

Config SHA-256 (`dist/gta4.toml`): `PENDING`

The shader package hash must match for both hosts. The NRO must not contain a
Vulkan driver archive.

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
