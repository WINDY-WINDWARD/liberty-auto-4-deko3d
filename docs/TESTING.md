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

The NRO draws an FPS counter with the SDK's ImGui overlay. It is on by default
(`gta4_fps_overlay = true`) and also turns on if
`sdmc:/switch/gta4nx/fps_overlay.flag` exists. With LSFG off it shows one
line, `FPS`, measured from guest `D3DDevice_Swap` calls (`g_sa2_game_frames`).
With LSFG on it shows `FPS` (frames shown on the display, counted when the
present queue acquires swapchain images) and `real` (guest swap rate).

The game reads `sdmc:/switch/gta4nx/perf_menu.ini` (`[perf]` section) every
500 ms. Supported keys are `fps_overlay` (0/1), `lsfg_mode` (0-3, calls
`lsfg_bridge::SetMode`), `lsfg_quality` (0/1 -> `deko3d_lsfg_performance`),
`lsfg_max_height` (360-1080 -> `deko3d_lsfg_max_height`), and `gpu_profile`
(`renut_gpu_profile`). The Ultrahand package
`/switch/.packages/LSFG/package.ini` `GTA IV` options write these keys with
`set-ini-val /switch/gta4nx/perf_menu.ini perf <key> <value>` so mode,
quality, generator height, and the FPS overlay change live without a restart.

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

## 6. Real-30 FPS optimization build (2026-12-28)

Code commit: `bc79a367bce5062d250bb0baa348de3ad69f3547` on branch
`perf-30-real-fps` (cut from `main` at `1c9c5d6`). Built with
`scripts/build.sh` and `cmake --build` under WSL2 Debian (devkitA64 15.2.0).
The link line contains `libdeko3d.a` and `libplume.a` and contains no
`libvulkan.a` or `libnvk.a`. Renut runs on plume/deko3d only. No Vulkan
driver or renderer is active.

Built NRO (`gta4nx.nro`):

- Size: `48,290,625` bytes
- SHA-256: `b8bb28c9d7f2656b419ae78a88e97f8a10ffef3f05158bff66296bbe0a66a432`

Changes in this build:

- Clocks: requests CPU 1785 MHz, GPU 921 MHz (previously capped at 768 MHz),
  and memory 1600 MHz. Removed the init-only latch on
  `gta4_renut_render_height`.
- Thread scheduling and contention:
  - `pthread_setschedparam` maps out-of-band priorities into Horizon values
    (48 for 24 and above, 59 for below 24) and passes 28-59 through. Earlier
    this prevented host threads at priority 44-59 from being preempted by
    threads given POSIX priority 1-32. A Switch thread handle registry backs
    cross-thread priority calls.
  - `RexSetGuestThreadCoreLayout` is now implemented (it was a stub): guest
    main thread prefers core 0, other guest threads use mask `0xE` with
    preferred core 2 and priority capped at 48. Host audio and kernel
    threads are skipped, and masks intersect the process core mask.
  - Yield backoff in `MaybeYield` reduces zero-length `svcSleepThread(0)`
    loops (about 58,000/s before).
  - `TimeoutTicksToMs` rounds sub-millisecond negative wait timeouts up to
    1 ms so guest short timeouts do not spin.
- Exact stream validation (`banjo_renut_exact_streams = true`) stays on. On
  Switch, cached vertex/index copy hashes now run on two background workers
  (priority 59 in the first build, priority 46 / 0x2E after commit `5bdcd94`, preferred cores 2 and 3
  with full process mask kept) starting
  from first use in each `g_flush_serial` interval. A cached copy is never
  bound until its worker hash for the current serial completes and matches.
  Until then, draws use fresh guest data (indices read guest memory directly;
  vertex streams are freshly converted and deduplicated per frame). Mismatch
  drops the copy as before. Queue backlog is capped at 4096 jobs and orphaned
  jobs are skipped. Non-Switch keeps the original memoized `ExactHash`.
- GPU cuts (`deko3d_perf_gpu_cuts`, default `true`): enables depth handover
  and precise/lazy depth resolve. Tiled cache setting is unchanged.
- LSFG GPU savings and live control (in that first build LSFG was off at
  boot via `deko3d_lsfg_boot_mode = 0`, later changed to on by default; legacy
  `deko3d_lsfg_mode` no longer selects boot mode):
  - Wave-sorted LSFG dispatches (`lsfg_order.h`) and precomputed phase
    bindings with hazard fallback.
  - Generator internal height default `deko3d_lsfg_max_height = 480` in that
    first build (`540` with a `500` floor after `5bdcd94`),
    upscaled on present with `Blit` (scene itself still renders at native
    1280x720). Generator dispatches use `(gw, gh)` dimensions.
  - Shown-frame counting uses acquire counts. Swapchain compression is off
    unconditionally.
  - `Mode()`/`SetMode()` are mutex-guarded (`SetMode` sets the init flag so
    lazy config init cannot overwrite an earlier `SetMode`). LSFG history
    resets on re-enable on the render thread. Image resize drains pending
    jobs and calls `dkQueueWaitIdle` before recreating images.
- FPS display: `gta4_fps_overlay` defaults to true and shows real guest swap
  FPS (and shown FPS while LSFG is on). Live `perf_menu.ini` polling runs
  every 500 ms. Removed the `RexSwitchPerfCount` no-op stub from
  `gta4_renut_compat.cpp` so `switch_perf.cpp` runs and feeds SaltyNX's
  `NxFpsSharedBlock` through `switch_saltynx::Latir`/`Actualizar` for Status
  Monitor.
- Kept unchanged: startup shader precompile and progress bar, cached shaders
  (`deko3d_shaders.bin`, `.idx`, `pipeline_list.bin`), 30 FPS cap, and
  population 1.0.
- Internal scene resolution is still 1280x720. Built-in `deko3d_glsl.bin` has
  zero shaders with the package-scale bit extraction, so `PackageScales()`
  is false and `surfaces.cpp` keeps 1x scale. Lowering scene render scale to
  480p would require regenerating the GLSL shader package and was not done
  to protect `deko3d_shaders.bin` compatibility.

Hardware verification status: **not run on console yet.** The console was
offline and was never contacted or modified during this work. Real FPS on
hardware, the on-screen counter, and Status Monitor FPS remain unverified
until a console run.

### First console run result (`b8bb28c9...`)

Hardware test on 2026-12-28. Clocks reached CPU 1785 MHz, GPU 921 MHz, memory
1600 MHz (sys-clk accepted all three). SaltyNX shared FPS block published at
0.05 s and received per-frame `Latir` updates. Precompile and cached DKSH
shaders loaded (1070 variants, 0 uam compiles at startup). Real FPS regressed
in gameplay from about 15.4-15.8 to about 9-13.5 before LSFG, and about 8-13.6
real (about 2x shown) with LSFG on.

Cause found in `gta4.log` and `rex_perfil.log`: `g_flush_serial` advances on
every GPU kick (about 80-100 kicks/s, 6-8 per frame). Hash workers at
priority 59 were starved by guest threads at priorities 48-59, so most jobs
were orphaned at the next kick before hashing. Cached copies stayed unproven
and draws converted fresh vertex data every interval (`fills` rose from
0.02 ms to 20-44 ms/frame and `geometry` from 4.6 ms to 14-24 ms/frame).
Render thread CPU on core 1 rose from 73% to about 93%.

LSFG also rejected `deko3d_lsfg_max_height = 480` (`LSFG rejected: an output
extent the chain rounds away to nothing`). At quarter flow (`1/4`),
`graph::evaluate` rounds an internal image height to 0 below `gh = 500`
(minimum passing height is 500 for `(888, 500)`; verified by running upstream
`image_graph.cpp` on host). LSFG only initialized after `lsfg_max_height` was
raised to 720 in Ultrahand.

### Second build for console (`5bdcd94`)

Changes on top of `bc79a36`:

- `deko3d_lsfg_boot_mode` default `1` (LSFG mode 1 on at boot, x2) and
  `deko3d_lsfg_max_height` default `540`, with `max_h` clamped to at least
  `500` in the bridge so quarter flow cannot reject the extent. Generated
  frames at `(gw, gh)` are upscaled to 1280x720 on present with `Blit`.
  `deko3d_lsfg_performance` stays `true` (light network). Ultrahand `GTA IV`
  flow height options are `540p`, `576p`, `720p` (480p removed).
- Exact-hash workers run at priority `46` (`0x2E`: preempts guest worker
  threads at 48 and 59, below main 45 and render 44). Condition variable
  tracks `sleepers` under `mutex` and calls `notify_one` only when
  `sleepers > 0`, and workers take up to 64 jobs per wake. Exact stream
  validation and the never-bind-unproven rule are unchanged.
- Deploy `perf_menu.ini` defaults: `fps_overlay = 1`, `lsfg_mode = 1`,
  `lsfg_quality = 1`, `lsfg_max_height = 540`.

Built `gta4nx.nro`:

- Size: `48,290,625` bytes
- SHA-256: `df49c71fa16b57155859d0681ad49420a65b148c2f69a7b84f2b0ae49533e637`
- `verify_repo.py` and `git diff main...HEAD --check` passed. Link libraries
  unchanged (`libdeko3d.a`, `libplume.a`, no `libvulkan.a` or `libnvk.a`).

Hardware result for this second NRO (measured 2026-12-28): LSFG initialized at
`960x540 performance` (`flow 1/4`) with no rejection, confirming the `500`
minimum floor fix. Indoor real FPS reached `20.3-21.1` (`rt` busy about
27 ms/frame, `GPU` about 45 ms/frame). Outdoor real FPS stayed low at `9.9-13.6`
because exact worker results for serial S were discarded at the next kick
before most streams were drawn again (~6-8 kicks per frame). Outdoor `fills`
stayed at 22-40 ms/frame and `rt` busy at 65-98 ms/frame. Hash workers at
priority 46 used about 8-9% CPU each, hashing bytes whose results were dropped
unread.

### Third build for console (`d1f020f`)

- `draw.cpp` restored byte-for-byte to baseline `main` exact stream check
  (`ExactHash` inline per interval on first use, cached copy bound only after
  matching hash, `fills` expected back near 0.02 ms/frame). This removes the
  fresh-conversion regression without changing exact-validation timing.
- Worker-assisted exact hashing (`ddc1c3c`) was built and reviewed but not
  kept for hardware: interval-start prehash widens the read window before draw
  use compared with baseline's hash-at-first-use.
- LSFG stays on at boot by user request (`deko3d_lsfg_boot_mode = 1`, mode 1 x2,
  Performance network, `deko3d_lsfg_max_height = 540` -> 960x540 upscaled to
  1280x720 with `Blit`). Clocks, core layout, priority mapping, `gpu_cuts` and
  FPS overlay from earlier slices are unchanged.
- Diagnostics enabled on SD for this measurement run: `gpu_profile = 10` in
  `perf_menu.ini` (per-target GPU ms breakdown every 10 s in `gta4.log`) and
  `logs/rex/perfil_pilas.flag` (1 kHz round-robin CPU stack sampling into
  `rex_perfil.log`).

Built `gta4nx.nro`:

- Size: `48,417,601` bytes
- SHA-256: `674c25264de7711a5ef4a7a22e3bb520c5144db3d6e4dc08c90b33eea1530d00`
- `verify_repo.py` and `git diff --check` passed. `draw.cpp` diff vs `main` is
  empty.

Hardware result for this third NRO (2026-12-28): user reported driving
smoother at about 14 real FPS with dips to 7-9 on collisions and 20-22 only
indoors. Logs confirmed `fills` back to 0.0-0.9 ms/frame. Render thread `lr`
samples showed `ContentHash64` exact stream hashing as the top CPU work item
(about 10-15 ms/frame) and guest main largely waiting/waking on address waits.
`GPU profile` averaged about 50.6 ms/frame in gameplay (`1280x720 color+depth`
26.8 ms, `1280x1280 depth` shadow pass 13.5 ms, resolves plus depth resolves
about 7.7 ms). GPU pass breakdown kept `Draw` bound by GPU about 45-55 ms.

### Fourth and fifth builds (`0b57570`, `0835179`)

Fourth build (`0b57570`) enabled Maxwell tiled cache (`banjo_deko3d_tiled_cache`
default true), `dataOnlyInvalidate`, `vsInputMask`, `decompressMerge`,
`blendWordsNeeded`, `srgbRegisterKept` and PMULL `pldl1keep` prefetch at +1024
bytes. `perf_menu.ini` can live-toggle `tiled_cache`, `data_only_inv`,
`vs_input_mask`. NRO SHA-256 `6743183476dd7a13df3fc073e6a792c89696cdab37a8cb8608c75a56235c7ac3`
(48,417,601 bytes). Indoor GPU time fell from about 45 ms to about 40-42 ms
(22.3-22.6 real FPS indoors). Driving measured 13-18 real FPS (several 17-19
windows) with exact hash checks still about 11-16 ms/frame on render thread
and game `Swap` to `Swap` 60-77 ms with collision spikes to 105-123 ms.

Fifth build (`0835179`) rebalances guest thread cores from mask `0xE`
(preferred 2 for all, so core 0 sat about 38% idle and workers piled on core 2
and spilled onto render thread's core 1) to mask `0xD` (cores 0, 2, 3: core 0
allowed, render core 1 kept free of guest workers) with round-robin preferred
cores across 0, 2, 3. `switch_core3_priority` default is now `48` (XAudio2
below render 44 and main 45 instead of tying render at 44). Diagnostic
profilers (`perfil_pilas.flag` and `gpu_profile`) were turned off on SD for an
unprofiled FPS measurement.

Built `gta4nx.nro` (fifth build):

- Size: `48,417,601` bytes
- SHA-256: `d2163ce074ee8695e73e3bb8c5467ab98f1265c8f739e19f48f1c619598ec6d6`
- `verify_repo.py` passed.

Hardware result for the fifth NRO (2026-12-28, unprofiled: `gpu_profile = 0`,
`perfil_pilas.flag` removed): held a steady 22.83 real FPS plateau for about
2.5 minutes (`15:51:49` to `15:54:29`, render thread busy about 15.9 ms/frame,
GPU about 41.0 ms/frame, present wall about 28.5 ms/frame). Driving averaged
about 14-18 real FPS with dips to 11-14 (`draw` 30-63 ms/frame, exact checks
7-19 ms/frame, GPU 43-57 ms/frame). `cached streams` showed about 2.8-5.2 GB of
guest streams hashed per 10 s with 0 interval memo hits (the 4,096-entry
direct-mapped table and per-kick `proven_flush` interval). The core layout
`0,2,3` applied as logged; XAudio2 ran at priority 48 preferring core 3.
`deko3d: 1280x1280` shadow pass remained about 12.5 ms of GPU time.

### Sixth build (`e39a9ab`)

Changes: exact `ColorOverDepthLocked` memo in `surfaces.cpp` keyed by
`(depth, g_surface_epoch, g_surface_write_clock, depth->restored_clock)`;
`ExactHash` interval memo widened to 16,384 entries with 64-bit Fibonacci hash
mixing (same exact key and `g_flush_serial` guard); `BindStreams` L2-only
(`pldl2keep`) prefetch of used streams' guest hash ranges before exact checks;
`sub_821DFFE8` and `gta4_draw_distance_guest.inc` allow
`gta4_draw_distance_scale != 1.0` under Renut (stock 1.0 path stays pure retail,
restores 1.0f input on return) with `gta4_draw_distance_scale = 0.8` in root
config and live `draw_distance` key in `perf_menu.ini` (`PollPerfMenu`). Draw
population keys stay 1.0, `banjo_renut_exact_streams` stays true. Two verifier
rounds run: round 1 findings fixed in `e39a9ab`, round 2 APPROVE.

Built `gta4nx.nro` (sixth build):

- Size: `48,810,817` bytes
- SHA-256: `8757cde1071cf571bb29c0f794d119d2f4417f9c395c1304b6b15cea3eea5083`
- `verify_repo.py` passed.

Hardware result for the sixth NRO (2026-12-28, unprofiled): driving windows
(`< 28.5` fps, `n = 43` including menu/transition edges) averaged 17.70 real FPS
(typical driving 15-20 real FPS; dips mostly around 12, one texture-eviction dip
to 10.8 where `textures` phase jumped to 41.4 ms). LSFG showed about 27-35 fps.
User confirmed floor no longer drops below about 12 and asked to keep
optimizing. `cached streams` interval memo hits stayed 0 (each `CachedStream`
already sets `proven_flush = g_flush_serial`, so `ExactHash` is only called for
a copy once per interval). Render thread busy 26-44 ms a frame, GPU 43-61 ms.

### Seventh and eighth builds (`1649ddb`, `414fe8e`)

User reported black water in select places, black on red tail lights, and
black cab-company windows, and clarified the artifacts were present in all
runs rather than new in run 6. `deko3d_perf_gpu_cuts` (introduced in `2cb088f`
before run 1) defaulted true and OR'd `depth_handover` (overriding `gta4.toml`'s
`banjo_deko3d_depth_handover = false`), `precise_depth_resolve` and
`lazy_depth_resolve` (both default false on `main`). Eighth build sets
`deko3d_perf_gpu_cuts` default false and sets all four keys false in
`config/gta4.toml` and deploy root keys, restoring `main`'s exact depth-resolve
behavior. Also keeps `tiled_cache` off (`banjo_deko3d_tiled_cache` default false,
`perf_menu.ini` `tiled_cache = 0`) after finding plume's binning flush only runs
on `DkBarrier_Full`.

Texture eviction changes (`1649ddb`, verified APPROVE): `kTextureDescriptorCount`
raised from 8,192 to 16,384 (`DkResHandle` uses 20 bits for texture slot index,
`u32 texture_indices` in `SharedConstants`, each `DkImageDescriptor` is 32 bytes),
`kEvictPressureSlots` becomes 12,288 (working set measured about 6,170 slots).
`AllocateTextureSlotLocked` uses a rotating `texture_slot_hint` (O(1) amortized
instead of scanning 6,000+ slots per allocation). `banjo_deko3d_memory_budget_mb`
raised 1024 -> 1152 and `banjo_renut_textures_reserve_mb` lowered 192 -> 128 so
cold (120-frame idle) eviction only starts above 1024 MB of live deko3d blocks
instead of 832 MB, with the 0.85 budget / 600-frame idle backstop still active
and GPU-written resolve targets still protected by `banjo_renut_keep_gpu_written`.
Note real free RAM in late driving was about 210-270 MB, which caps how far the
block budget can be raised.

Built `gta4nx.nro` (eighth build, commit `414fe8e`):

- Size: `48,810,817` bytes
- SHA-256: `2a64b5147307e7b2a216b6eca234212f2df63f5f30f425e6ab410c3361fe719f`
- `verify_repo.py` passed, both verifier reviews APPROVE.

Hardware result for the eighth NRO (2026-12-28): user confirmed the black water,
tail lights, and cab-window reflections are fixed (so `deko3d_perf_gpu_cuts`'s
depth handover / precise / lazy depth-resolve shortcuts were their cause).
User saw a big FPS hit in the first part of the run and reported part of the
run was on battery and part on charger. Logs and `rex_perfil.log` `relojes`
proved why: from `18:09:40` to `18:11:49` (`charger 0`, `enough power no`)
Horizon capped GPU at **460.8 MHz** (half of 921.6 MHz) and GPU frame time was
63-75 ms (12.7-14.8 real FPS). At `18:11:49` the charger was plugged in
(`charger 1`, `enough power yes`), GPU jumped to **921.6 MHz**, CPU to
2091 MHz, and GPU frame time immediately dropped to **27-45 ms** on the same
NRO and config. On charger (`18:12:00` to `18:13:10`), real FPS was 13.9-16.9
(`Swap to Swap` 59-72 ms) with GPU ~45 ms, render thread busy 33-45 ms,
`present` only ~1.8 ms, and render thread idle ~35% waiting for queued draws.
Thread CPU: main (core 0, prio 45) ~65% with ~22 ms/frame blocked; XAudio2
(prio 48, mask `0xF`) ~61% plus XMA Decoder ~25% at prio 48 roaming over all
cores and preempting priority-59 guest workers (mask `0xD` excluded them from
core 1).

### Ninth build (`5c9839f`)

Changes:
- Lossless `banjo_deko3d_precise_depth_resolve = true` only (skips depth
  decompression of unchanged depth images bound read-only dozens of times per
  frame by lighting passes; `plume_deko3d.h:1547` documents no pixel change),
  while `deko3d_perf_gpu_cuts`, `banjo_deko3d_depth_handover`, and
  `banjo_deko3d_lazy_depth_resolve` stay `false` to keep reflections clean.
- `tiled_cache` stays `false` (`banjo_deko3d_tiled_cache = false` and
  `perf_menu.ini` `tiled_cache = 0`).
- `RexSetGuestThreadCoreLayout(0, 0xF, 2)`: priority-59 guest workers allowed on
  all cores with round-robin preferred 0-3 so they fill core 1's ~24 ms/frame
  idle gaps (render 44 and main 45 preempt them instantly).
- Non-strict core-3 pin in `RexSwitchPinCurrentThreadToProcessCore` now uses
  mask `(0xC & process_mask) | only` (cores 2-3, prefer 3) for XAudio2, XMA
  Decoder and Audio Worker at priority 48, keeping them off core 0 and core 1
  without starving on core 3 alone.
- Skips `PhaseScope(ExactStreams)` timer construction on render thread when
  the stream/index range is already proven in this flush interval (exact
  checks and `CacheCheckDue` fallback unchanged).

Built `gta4nx.nro` (ninth build, commit `5c9839f`):

- Size: `48,810,817` bytes
- SHA-256: `88e5ed16709fd407f16a08654cd8b8296784bb4c7d7904caca17efcfa4895c31`
- `verify_repo.py` passed, verifier APPROVE. Hardware result not yet recorded.

### Tenth build (`perf-30-real-fps`, built 2026-12-29)

Changes:
- Guest CPU: `non_argument_as_local = true` (r0, r2, r11, r12 and f0
  as C++ locals). 27 functions that read one of those registers before
  writing it are marked `share_registers`; the six strong
  `switch_audio_fast.cpp` overrides are marked `sync_registers`.
  `scripts/codegen_config.py` applies both sets to `gta4_config.toml` and
  `scripts/check_generated_locals.py` rejects a codegen output with a local
  read before write. The overlay `context.cpp` keeps non-argument registers
  in ctx for sharing/hooked functions and copies caller locals into ctx
  around those calls. `REX_FUNC` also adds `__restrict` to `base`.
  Generated source is 1.1 MB smaller; the ELF is 67,608,984 bytes (run 9
  was 69,036,136). Non-argument ctx accesses fell from 1,116,373 to 528.
- GPU: scale-free deko3d GLSL package for 540p internal render (960x540).
  `RenderScale` code 3 changes from 2x (1440p) to 3/4 (540p) and
  `shader_common.h renutTextureScale` maps code 3 to 0.75. The package is
  built without the `scale1` and `fragscale` passes (1,435 shaders, 0 uam
  check failures; `deko3d_glsl.bin` 1,362,488 bytes). `prepare_inputs.py`
  now builds this package. Default `gta4_renut_render_height = 540`; live
  `render_height` key in `perf_menu.ini` (480/540/720/1080). The first boot
  recompiles the cached variants for the new shader keys at startup
  precompile; old `deko3d_shaders.bin` records stay untouched.
- Keeps run 8 clean depth behavior: `banjo_deko3d_precise_depth_resolve =
  false` (run 9 change reverted, no gain), `deko3d_perf_gpu_cuts = false`,
  `depth_handover = false`, `lazy_depth_resolve = false`, `tiled_cache =
  false`. Reverts run 9 guest-worker core mask `0xF` to `0xD`.
- PGO: CMake options `GTA4NX_PGO_GENERATE`, `GTA4NX_PGO_USE`,
  `GTA4NX_PGO_PREFIX_PATH`; `__gcov_dump()` in `ExitProcess`, exit request
  handling, and every 60 s in `switch_perf.cpp` under `GTA4NX_PGO`. These
  are off in the measured build.

Built `gta4nx.nro` (tenth build):

- Size: `47,381,313` bytes
- SHA-256: `b126dbd5b3899378b2c98bf13d8f931e10cbcbcebcec6ebf6f9c40e4580b979c`
- `deko3d_glsl.bin`: 1,362,488 bytes, SHA-256
  `4fb17110cc30900a40279e007d5606d9691573c630f7f21d295ae79416f72eb5`
- `gta4.toml`: 2,567 bytes, SHA-256
  `c09c893a57b98556a58a9cd4642896ce72f19036aeb67d8af98f4ea1be4e8e72`
- `verify_repo.py` passed. Hardware result not yet recorded (Switch offline at
  build time; deploy and test in the morning on charger).
