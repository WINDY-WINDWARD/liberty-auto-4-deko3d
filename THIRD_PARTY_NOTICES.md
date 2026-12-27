# Third-party notices and credits

This repository contains only porting code, scripts, configuration, and
documentation. It does not include game data or prebuilt third-party binaries.
During setup, upstream projects and pinned dependencies are fetched and built
from source; their licenses remain in their own directories.

## Main projects

| Project | Use in this port | License |
|---|---|---|
| [LibertyRecomp](https://github.com/OZORDI/LibertyRecomp) | Original GTA IV static recompilation foundation | GPL-3.0 |
| [LibertyRecompAndroid](https://github.com/vaduur/LibertyRecompAndroid) | Pinned upstream tree at `7c97c58e` | GPL-3.0 |
| [ReXGlue](https://github.com/rexglue/rexglue-sdk) (Tom Clay and contributors, derived from Xenia) | Runtime, codegen, Switch platform | BSD-3-Clause (see `glue/rexglue-sdk-main/LICENSE`) |
| [XenosRecomp](https://github.com/hedge-dev/XenosRecomp) / reblue fork | Xenos shader-to-HLSL/SPIR-V translator | MIT |
| ReNut (masterspike52) with banjo-nx / sa2-nx additions | Direct3D-level renderer on deko3d | No standalone license file in source; reused with recorded permission, see below |
| [reNut / sa2-nx](https://github.com/ChanseyIsTheBest) | Renderer and Switch compatibility sources | Permission recorded in upstream `thirdparty/renut/README.md`; preserve attribution comments |
| [plume](https://github.com/renderbag/plume) | deko3d/Vulkan rendering abstraction | MIT |
| [Dear ImGui](https://github.com/ocornut/imgui) | Runtime overlay and installer UI | MIT |
| [devkitPro](https://devkitpro.org) / libnx / deko3d | Switch toolchain and graphics API | Zlib / ISC style licenses in devkitPro |
| [SPIRV-Cross](https://github.com/KhronosGroup/SPIRV-Cross) | SPIR-V to GLSL host tool | Apache-2.0 |
| [uam](https://github.com/devkitPro/uam) (SwitchWakerHD patches) | GLSL validation and host shader blobs | Zlib for uam files; MIT/other for Mesa-imported files |
| [libmspack](https://github.com/kyz/libmspack) | LZX delta decompression | LGPL-2.1 (see upstream license) |
| [extract-xiso](https://github.com/XboxDev/extract-xiso) | ISO extraction host tool | BSD-style (see submodule `LICENSE.TXT`) |
| [Microsoft DirectXShaderCompiler](https://github.com/microsoft/DirectXShaderCompiler) | DXC binaries fetched by `tools/XenosRecomp` submodule | UIUC / MIT-style license in fetched submodule |
| [zstd](https://github.com/facebook/zstd) | Shader package compression and build | BSD-3-Clause / GPL-2.0 dual |
| [XXH3 / xxHash](https://github.com/Cyan4973/xxHash) | Shader container hashing | BSD-2-Clause |
| [fmt](https://github.com/fmtlib/fmt) | Formatting | MIT |
| [lsfg-deko3d](https://github.com/NaGaa95/Cemu-nx) (PalindromicBreadLoaf) | LSFG cache format and deko3d runtime subset under `overlay/thirdparty/lsfg-deko3d` | GPL-3.0-or-later (see `overlay/thirdparty/lsfg-deko3d/LICENSE`) |
| [megabonk-nx](https://github.com/BanhMi93P/megabonk-nx) / nfsmw-nx contributors (StevensND, Bánh Mì) | LSFG host preparation: DXBC to SPIR-V, SPIR-V to GLSL, and uam compile glue under `scripts/native/lsfg_prepare` | GPL-3.0-or-later |
| Lossless Scaling (THS) | Optional user-supplied `Lossless.dll` for frame-generation cache preparation | Separate commercial product; not included |

Other bundled libraries and tools in the upstream tree carry their own
licenses. See the fetched upstream files and submodule directories.

## Renut permission record

Upstream's `thirdparty/renut/README.md` states that ReNut
(https://github.com/masterspike52/reNut) has no license file, that
ChanseyIsTheBest's ports reuse it with permission, and that for the GTA IV
port the owner confirmed both ChanseyIsTheBest's authorisation to reuse
renut-nx / banjo-nx / sa2-nx code and masterspike52's consent to reuse ReNut
code (recorded 2026-11-10). The original author names and comments must stay
in the source. This repository does not grant a new license for that code.

## Game content

Grand Theft Auto IV is a trademark of Take-Two Interactive. Rockstar Games,
Take-Two, Microsoft, and Nintendo are not affiliated with this project. No
game code, executable, art, audio, fonts, keys, or other game content is
distributed here.
