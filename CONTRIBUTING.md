# Contributing

Thank you for improving Liberty Auto 4 - deko3d. This project keeps a strict
boundary between source code and game data. Read this file before opening a
pull request.

## Ground rules

1. **Never commit game data.** Do not add ISOs, XEX/XEXP files, RPF archives,
   game executables, extracted keys (`aes_key.bin`), font atlases, button
   prompt textures, generated game C++, shader containers, SPIR-V, GLSL
   packages, or compiled NRO/ELF files.
2. **Never commit secrets or personal paths.** Do not add IP addresses,
   console FTP credentials, Windows user names, drive paths, or tokens.
3. **Renut only.** The Switch target uses Renut on plume/deko3d. Do not add a
   Vulkan renderer path, a Vulkan driver, or a second renderer to the NRO.
4. **Build tools from source.** Do not commit prebuilt `spirv-cross`, `uam`,
   `rexglue`, or other host binaries. Put source changes in `overlay/` or
   `scripts/` and extend `scripts/setup.sh` if a new host tool is required.
5. **Keep the startup contract.** Game shaders are compiled ahead of time and
   cached at startup behind the progress bar. Gameplay must not compile
   shaders. Do not delete `deko3d_shaders.bin`, its `.idx`, or
   `pipeline_list.bin` in normal operation.
6. **Keep the proven defaults.** `gta4_renderer = "renut"`, 30 FPS limit,
   population scales at 1.0, exact streams, and the startup shader cache
   settings stay enabled unless a change is explicitly validated on console.
7. **Do not claim a graphical fix works from a black or corrupted screen.**
   Attach a real gameplay observation and logs.

## What belongs where

| Change | Location |
|---|---|
| Port source change to an upstream file | `overlay/<same path>` |
| New port-only source file | `overlay/<same path>` |
| Remove an upstream game-derived file | `overlay-deletions.txt` |
| Build/setup/input automation | `scripts/` |
| Generated-code fix | `patches/` or `scripts/optimize_generated.py` |
| Default console config | `config/gta4.toml` |
| User or developer documentation | `README.md`, `docs/` |
| New third-party license | `THIRD_PARTY_NOTICES.md` and the copied license text |

`overlay/` is applied after the upstream reset, so edits there replace the
upstream checkout. Do not commit a complete upstream tree to this repository.
When adding a deletion, use the path relative to the upstream root and put it
in sorted order.

## Development setup

1. Prepare the environment in [docs/BUILDING.md](docs/BUILDING.md).
2. Own the required Xbox 360 USA base game and Title Update 8 payload. Do not
   share those files in issues or pull requests.
3. Run the normal flow:

   ```bash
   bash scripts/setup.sh
   bash scripts/prepare_inputs.sh --iso inputs/game.iso --tu8 inputs/tu8
   bash scripts/build.sh
   ```

4. After editing files under `overlay/`, reapply them to an existing work tree
   without rebuilding host tools:

   ```bash
   bash scripts/sync_overlay.sh     # optional quick helper
   ```

   or rerun `scripts/setup.sh` for a full clean verification.

## Verification before a pull request

Run at least:

```bash
python3 scripts/verify_repo.py
bash -n scripts/*.sh
python3 -m py_compile scripts/*.py
```

If you changed C++ or CMake:

```bash
bash scripts/build.sh --clean
```

Report the exact commands, host OS (WSL2/Debian or native Linux), compiler
versions, build result, and NRO size. If the change can affect console
behavior, include what was tested on hardware and the relevant `gta4.log`
lines (remove personal paths).

The maintainers run the final Windows WSL and Linux clean-clone matrix
described in [docs/TESTING.md](docs/TESTING.md).

## Code style

- Match the surrounding code and keep the project's existing comments and
  attribution headers.
- Prefer small, focused commits. One logical change per commit.
- Remove dead code, unused diagnostics, temporary dumps, and obsolete scripts
  instead of leaving them commented out.
- Do not add new dependencies unless they are pinned, licensed compatibly, and
  built from source by setup. Update `THIRD_PARTY_NOTICES.md` and the license
  files.
- Scripts must work with only Bash, Python 3 standard library, CMake, Ninja,
  Clang, and zstd on Linux/WSL. Do not rely on PowerShell, Wine, Visual
  Studio, or an AI service for the user build.
- Use clear error messages that say which input is wrong and how to fix it.
- Do not hard-code a path or network address.

## Testing changes to the upstream pin

1. Update the commit in `scripts/setup.sh` and the matching dependency hint in
   `scripts/prepare_inputs.py` if they name files or paths.
2. Rebuild `overlay-deletions.txt` from the new upstream tree; remove any new
   game-derived files.
3. Run `scripts/setup.sh` from a new `GTA4_WORK_DIR`.
4. Run preparation with `--force`, build, deploy to hardware, and test gameplay.

Do not bump upstream and the overlay in one giant commit. Keep the pin change
reviewable.

## Pull requests and issues

- Explain the problem, what changed, and how you tested it.
- Do not attach game files, logs with personal data, keys, or entire NROs;
  a small diagnostic excerpt is enough.
- Do not push to the upstream `vaduur/LibertyRecompAndroid` remote or to any
  game-content repository.
- This overlay and scripts are licensed under GPL-3.0. By contributing you
  agree that your changes may be distributed under that license and the
  compatible third-party licenses listed in `THIRD_PARTY_NOTICES.md`.

## Reporting a bug

Include:

- repository commit and NRO size;
- Windows/WSL or Linux build host, console model, firmware/Atmosphere version;
- whether the startup shader progress bar finished;
- steps to reproduce and whether the screen is visible or corrupted;
- relevant lines from `sdmc:/switch/gta4nx/gta4.log`, with personal paths
  removed.

Use the public issue tracker of the private-to-collaborators repository only
after confirming that no game data, personal data, or credentials are
attached.
