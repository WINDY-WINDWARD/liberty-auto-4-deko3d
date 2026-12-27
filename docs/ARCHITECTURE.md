# Architecture

## Repository model

This repository has its own history and carries only porting work. It does
not vendor the upstream source tree. `scripts/setup.sh` fetches
`vaduur/LibertyRecompAndroid` at the pinned commit `7c97c58e1294331dffd617a5eb7267be55debdfc`,
initializes the required submodules, removes game-derived upstream files listed
in `overlay-deletions.txt`, and copies `overlay/` over the tree.

`overlay/` mirrors upstream paths. It contains:

- Switch platform code, toolchain, SDK changes, and Renut integration;
- Renut's engine, plume deko3d backend, and vendored XenosRecomp translator;
- offline host shader tools and their Python front ends;
- the GTA IV Switch app CMake target and source fixes;
- the Renut/deko3d tuning and stability changes used by this port.

Upstream's Android, desktop, and unrelated tooling remain in the work tree
only as source context. The Switch CMake target does not build them.

## Build pipeline

```text
Your files                         Derived files (work cache only)
----------                         --------------------------------
Xbox 360 USA game.iso    -->  extract-xiso --> extracted game
  default.xex            -->  validate SHA-256
  common.rpf             -->  RPF reader --> shader containers
TU8 package              -->  raw default.xexp
  default.xexp           -->  xexp_patch.py --> patched XEX2 + image
  shaders/*.fxc          -->  RPF/FXC reader --> update containers

patched XEX2             -->  rexglue codegen --> generated C++
  generated-switch.patch + optimize_generated.py --> optimized generated C++
shader containers        -->  XenosRecomp --> SPIR-V --> SPIRV-Cross/uam GLSL
  deko3d_glsl_opt.py     -->  optimized GLSL
  deko3d_shader_package.py --> compressed deko3d_glsl.bin
  renut_switch_shader_cache.py --> shader_cache_switch.cpp
base XEX image           -->  marker extraction --> aes_key.bin

upstream + overlay + generated + shader package + key
                         -->  CMake/Ninja + devkitA64 --> gta4nx.nro
```

All derived files stay in `~/.cache/liberty-auto-4-deko3d` by default. The
repository stays clean and can be verified without game files.

## Host tools

`scripts/setup.sh` builds every required host tool from source:

| Tool | Source | Purpose |
|---|---|---|
| `spirv-cross` | upstream `thirdparty/MoltenVK/SPIRV-Cross` at commit `41c2648c` | SPIR-V to Vulkan GLSL 4.60. |
| `uam` | upstream `thirdparty/uam` | GLSL compile check and host-shader deko3d blobs. |
| `XenosRecomp` | `thirdparty/renut/reblue-XenosRecomp` with `RENUT_RECOMP` | Xenos shader to SPIR-V/HLSL translator. |
| `rexglue` | upstream `glue/rexglue-sdk-main` | Static recompiler for the game executable. |
| `extract-xiso` | upstream `tools/extract-xiso` | Extract your ISO. |
| `liblzxdelta.so` | `scripts/native/lzxdelta.cpp` + upstream libmspack | Apply the Title Update delta. |

The DXC binaries needed during translation come from the pinned
`tools/XenosRecomp/thirdparty/dxc-bin` submodule, fetched by setup. No
prebuilt `spirv-cross` or `uam` binary is stored in this repository.

## Title Update and shader extraction

`scripts/xexp_patch.py` validates the base executable SHA-256, the update
SHA-256, target version 0.0.8.5, source version 0.0.0.5, and the delta
signature binding. It applies the LZX delta header and image blocks exactly as
upstream `XexModule::ApplyPatch` does, then writes a self-contained,
uncompressed XEX2 so `rexglue codegen` can read it without sibling lookup.

`scripts/prepare_inputs.py` extracts shader containers from:

- `shaders/fxl_final/*.fxc` entries inside `common.rpf`;
- the patched executable image (RAGE effects compiled into the executable);
- `*.fxc` files in the extracted Title Update payload.

The three sources yield exactly 1,435 unique valid containers for the
supported USA base + TU8 inputs. Missing update shaders fail preparation
instead of silently building a partial package.

The GLSL package contains one compressed shader per container. Runtime
specializations are compiled from this package at startup and stored in the
console shader cache; the game does not compile game shaders during play.

## Switch renderer

The Switch target is Renut only:

- `gta4_renderer = "renut"` selects Renut's Direct3D-level renderer.
- Renut uses plume's deko3d backend.
- The old gta4-native Vulkan plugin and the legacy gta4_deko3d target are not
  built. The SDK's Switch target no longer links `rex::nvk`, and setup does
  not require Mesa NVK or `libvulkan.a`.
- `gta4_renderer = "renut"` selects plume's deko3d backend. Upstream plume
  and LSFG static archives still compile their generic Vulkan helper objects,
  but the link line contains no `libvulkan.a` or NVK driver, and the Renut
  path never initializes those helpers.
- The startup NRO links Renut, plume's deko3d backend, libnx deko3d, and the
  static runtime.
- Renut's deko3d present path (`gpu/backend/present.cpp`) has an optional
  LSFG-Deko3D frame-generation bridge, off by default. It reads caches
  prepared on the host from the user's own Lossless Scaling DLL by
  `scripts/prepare_lsfg.sh`.

The game still needs the normal Switch runtime for input, audio, SD access,
and NRO packaging. ReXGlue's runtime is compiled with Switch platform sources
from this overlay.

## Code generation and optimization

The manifest uses the patched executable (`assets/default_v8.xex`). The
generated C++ is transformed by:

- `patches/generated-switch.patch`: GCC weak-alias emission, non-volatile
  guest memory macros, loop barriers, prefetch macros, and Switch lock rules;
- `scripts/optimize_generated.py`: direct calls through `__imp__` aliases for
  unhooked functions, compiler barriers on loop back-edges, and `dcbt`/`dcbtst`
  prefetch hints. It is idempotent and skips already marked files.

## Game-data boundary

Never commit:

- `inputs/` and anything extracted from an ISO, update package, or executable;
- `dist/` and any `.nro`/`.elf` output;
- generated C++ under `gta4-recomp/generated/`;
- `renut_shaders/`, `renut_private/`, shader containers, SPIR-V, GLSL, caches;
- `aes_key.bin` or patched executable images;
- font atlases, button-prompt textures, or `Lossless.dll`.

`overlay-deletions.txt` removes upstream copies of game-derived files,
including the RPF key, font atlases, private button prompts, shader caches,
and generated shader test data. Optional user resources can be installed
from `inputs/assets/` at preparation time.

## Renut provenance and permission

The reused Renut engine and banjo-nx/sa2-nx additions carry their original
comments and names. Upstream's `thirdparty/renut/README.md` records the
following provenance: the owner confirmed ChanseyIsTheBest's authorisation to
reuse renut-nx / banjo-nx / sa2-nx code and masterspike52's consent to reuse
ReNut code (recorded 2026-11-10). This repository preserves that record in the
overlay rather than claiming a new license for ReNut. See the license files in
the overlay and upstream for the other components.
