# Game inputs and preparation

This project never stores or downloads game content. The build reads your own
files, validates them, and writes derived data only to the ignored work cache
(`~/.cache/liberty-auto-4-deko3d` by default).

## Required files

### Base game: Xbox 360 USA GTA IV disc

- Format: ISO (GDFX image) or an already extracted folder containing
  `default.xex` and `common.rpf`.
- Region: USA / NTSC. PAL and other regional executables are rejected.
- Base executable version: 0.0.0.5.
- Base `default.xex` expected SHA-256:
  `586f29cdf8c6c06115ec007d2aa3ee4f39c0c22a5a508209138a6df0efa0ac37`.
- The image is checked by SHA-256 before patching. A modified executable, a PC
  copy, or another regional release fails with a clear error.

### Title Update 8: extracted package directory

- Version: 0.0.8.5, the USA Title Update 8 delta patch.
- The build needs the **extracted Title Update payload directory**, which
  contains:
  - the raw `default.xexp` delta patch (SHA-256
    `480aee5e2b42707791e7571bb8407c5bb3f6c7534f07f9beb426db4cfc648fd3`);
  - the update's `shaders/*.fxc` files (three effect files that contain 65
    additional shader containers).
- Both parts are required for the full 1,435-shader package. A raw
  `default.xexp` without the update shader files fails preparation with an
  explanatory error.
- If you have the official STFS/XContent update package, extract its payload
  directory with an Xbox 360 container tool. Pass that directory as `--tu8`.
  Alternatively pass the raw file with `--tu8 default.xexp --update-dir <dir>`.
- The console installer in the NRO can read the official STFS update package
  directly, so console-only installation does not need a manual extraction.
  See [INSTALL.md](INSTALL.md).

## How to pass inputs

Use command-line options:

```bash
bash scripts/prepare_inputs.sh --iso /path/to/game.iso --tu8 /path/to/tu8-directory
```

or an extracted folder:

```bash
bash scripts/prepare_inputs.sh --game-dir /path/to/extracted --tu8 /path/to/tu8-directory
```

If your update files are separate:

```bash
bash scripts/prepare_inputs.sh --iso game.iso --tu8 default.xexp --update-dir /path/to/update-payload
```

Or place the files in the ignored `inputs/` directory:

```text
inputs/
├── game.iso
└── tu8/
    ├── default.xexp
    └── shaders/
        └── .../*.fxc
```

Then run `bash scripts/prepare_inputs.sh` without options. The scripts also
read `GTA4_ISO`, `GTA4_GAME_DIR`, `GTA4_TU8`, and `GTA4_UPDATE_DIR` from the
environment. If more than one candidate matches in `inputs/`, pass the path
explicitly.

## What preparation generates

All generated files are game-derived and stay outside git:

| Output | Location | Purpose |
|---|---|---|
| Patched executable | `upstream/glue/rexglue-sdk-main/gta4-recomp/assets/default_v8.xex` | Uncompressed XEX2 with TU8 applied for codegen. |
| Patched image | `state/default_v8.img` | Loaded image used to find embedded shader containers. |
| RPF key | `upstream/LibertyRecompLib/aes_key.bin` | 32-byte key extracted from your base XEX image; bundled in the NRO for installation. |
| Generated C++ | `upstream/glue/rexglue-sdk-main/gta4-recomp/generated/` | Static recompilation of the game; optimized for Switch. |
| Shader containers | `shaders/containers/` and `manifest.tsv` | 1,435 unique valid Xenos shader containers from `common.rpf`, the patched image, and the title-update `.fxc` files. |
| SPIR-V and GLSL | `shaders/spirv/`, `shaders/deko3d/` | Intermediate translation files. |
| Shader package | `upstream/.../renut_shaders/deko3d_glsl.bin` | Compressed GLSL package embedded in the NRO. |
| Shader table | `upstream/.../renut_shaders/shader_cache_switch.cpp` | Renut shader metadata with no DXIL or SPIR-V blobs. |
| Package include | `upstream/.../renut_shaders/deko3d_glsl_switch.cpp` | `.incbin` reference to the package. |

The `aes_key.bin` extraction uses a marker pattern in the user's own base XEX
image. No game RPF key, RPF key hash, patched executable, or container is
committed to this repository.

## Verifying inputs yourself

On Linux or WSL:

```bash
sha256sum /path/to/game.iso
# extract default.xex from the ISO first if you want to check it directly
sha256sum /path/to/extracted/default.xex
sha256sum /path/to/default.xexp
```

Compare `default.xex` and `default.xexp` with the hashes above. The extracted
update directory must contain `default.xexp` and at least three `.fxc` files
under `shaders/` (65 shader containers in total). The ISO hash depends on the
dump and is not fixed; the executable inside the ISO is checked instead.

## Optional user-supplied resources

The build works without these. It uses the game's own installed fonts and the
default button prompt textures present in your installation.

### Font atlases and button prompts

If you have your own derived resources, place them in:

```text
inputs/assets/
├── font_atlases/
│   ├── font1.png, font2.png, font3.png, manifest.json
│   ├── tlad/...
│   └── tbogt/...
└── private/
    └── button_prompts/
        └── <variant>/buttons_360.xtd
```

`prepare_inputs.py` copies them into the work tree before CMake configures.
They are not included in this repository and are not required for a working
build. The upstream font builder and its requirements are in
`LibertyRecompLib/font_atlases/tools/` in the prepared work tree; those tools
need your own licensed font files and extracted XTDs.

### Episode DLC (TLAD and TBOGT)

Not required to build or start the base game. Install episodes on the console
through the game's installer if you own them (see [INSTALL.md](INSTALL.md)).

### `Lossless.dll`

Not required to build or start the game. It is optional input for LSFG-Deko3D
frame generation. The host tool (`scripts/prepare_lsfg.sh`) reads your own
Lossless Scaling DLL and writes shader caches for the console. It accepts
Lossless Scaling 3.2.2 and older DLLs (SPIR-V) and 3.3 and newer DLLs (DXBC).
The DLL itself is not copied to the console or committed to this repository.
The generated cache is user data and is not committed either. See
[INSTALL.md](INSTALL.md#optional-frame-generation-lsfg-deko3d).

## Re-preparing

```bash
bash scripts/prepare_inputs.sh --force --iso inputs/game.iso --tu8 inputs/tu8
```

`--force` ignores the ready stamp and regenerates codegen and shaders. Use it
after replacing an input file. Run `bash scripts/setup.sh` after changing the
upstream pin or overlay.
