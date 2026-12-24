# Installing on Nintendo Switch

The build produces two user files:

```text
dist/gta4nx.nro        the homebrew application (about 50 MB)
dist/gta4.toml         production configuration
```

Copy them to the SD card at:

```text
sd:/switch/gta4nx/gta4nx.nro
sd:/switch/gta4nx/gta4.toml
```

Use a recent Atmosphère / homebrew setup that can launch NRO files from the
Homebrew Menu or a forwarder. Custom firmware, SD card access, and launching
homebrew are your responsibility.

## First installation: supply your own game files

The NRO does not contain the game. On first launch, the application installs
your legal copy into:

```text
sd:/switch/gta4nx/game/
```

Place the sources in:

```text
sd:/switch/gta4nx/install/
```

The Switch build automatically scans that folder. Put:

- your **Xbox 360 USA GTA IV disc image** (`game.iso` or any `*.iso`) there, or
  an extracted folder holding `default.xex`;
- the **Title Update 8** package there: either the official STFS update package
  (name it with a `TU_` prefix) or the raw `default.xexp`.

The application detects the files, validates the USA base executable and
version 0.0.8.5 update, and installs them. The extracted game needs more than
7 GB of free space. An ISO larger than 4 GB needs an exFAT SD card or USB
storage. FAT32 cannot hold the ISO directly; extract the disc to a folder and
copy that folder instead.

Installation runs inside the application before the game starts. Do not
remove the SD card or power off during installation. Afterwards the
`install/` sources may be deleted if you need the space; keep `game/` and the
rest of the folder.

If your console already has a valid `game/` folder from an earlier version of
this port, you can skip this step and only update the NRO and TOML.

Episode DLC (The Lost and Damned, The Ballad of Gay Tony) is optional. The base
game does not require it to boot. This release does not promise an automatic
Switch installer flow for DLC; use only content you legally own.

## What happens at startup

1. Your `gta4.toml` is loaded.
2. Renut initializes plume/deko3d. No Vulkan renderer is selected.
3. The NRO's prebuilt shader package is checked against the console shader
   cache. Missing variants are compiled **now**, before gameplay, while a
   black screen with a progress bar is shown.
4. When precompilation finishes, the game starts and runs at the 30 FPS cap.

The first launch after installing a new NRO (or after clearing the cache) can
spend a noticeable time at the progress bar. This is expected. Let it finish.
After that, gameplay does not compile shaders.

**Do not delete `deko3d_shaders.bin`, its `.idx` file, or `pipeline_list.bin`.**
They are the compiled shader cache beside the NRO. Deleting them makes the
console repeat the long startup compilation. Never interrupt the console
during the progress bar.

## Default configuration

`config/gta4.toml` (copied to `dist/gta4.toml`) contains the tested settings:

```toml
gta4_renderer = "renut"
gta4_frame_limit = 30
gta4_frame_wait_sleep = true
gta4_extra_frames_in_flight = 1
gta4_renut_vsync_relaxed = true

gta4_traffic_density_scale = 1.0
gta4_parked_car_density_scale = 1.0
gta4_ped_density_scale = 1.0
gta4_scenario_ped_density_scale = 1.0

banjo_renut_exact_streams = true
banjo_deko3d_tiled_cache = false
banjo_deko3d_zcull = true
banjo_deko3d_depth_compression = true
banjo_deko3d_vs_outputs = true
banjo_deko3d_depth_handover = false
banjo_deko3d_barrier_merge = true
banjo_deko3d_barrier_lean = true
```

Keep `gta4_renderer = "renut"`. Do not enable diagnostic dump flags in normal
play. Diagnostic logs are written to `sdmc:/switch/gta4nx/gta4.log`.

### Power supply

Use the official dock or charger during play. Earlier testing on a
low-power charger or on battery at around 58% showed the console going to
sleep. The port disables the automatic sleep request, but a weak charger or
low battery can still suspend the console. This is a power-management
condition, not a renderer failure.

## Updating

1. Replace `sd:/switch/gta4nx/gta4nx.nro` and `gta4.toml`.
2. Keep `game/` and the shader cache files (`deko3d_shaders.bin`, `*.idx`,
   `pipeline_list.bin`).
3. If the NRO contains a different shader package, the next launch shows the
   startup progress bar again and rebuilds the cache. Do not delete the old
   cache manually; the application updates it.

## Testing checklist

After installing a build:

- start the game from the Homebrew Menu;
- confirm the screen is visible and not black or corrupted after the progress
  bar;
- load the story and drive through traffic;
- check for stutter, audio drops, and crashes for several minutes;
- connect the charger before deep testing.

If something fails, report the NRO commit, console model, custom firmware
version, exact steps, and the contents of `sdmc:/switch/gta4nx/gta4.log`.
Do not attach game files or large NRO files.

## Troubleshooting

| Problem | Check |
|---|---|
| The progress bar never finishes | Give it time on first run. Confirm the SD card is not full or very slow. Do not power off early. |
| Setup screen asks for files | Both an ISO/extracted folder and a valid update must be in `sd:/switch/gta4nx/install/`. |
| "Title update does not match" | Use the USA/base 0.0.0.5 disc and USA Title Update 8 (0.0.8.5). |
| Game stutters only on first minutes | Confirm the startup progress bar completed and the shader cache files remain beside the NRO. |
| Console sleeps | Use the official charger/dock. Check battery level; low-power chargers can fail to supply enough power. |
| No game image after startup | Check `gta4.log`. A black screen is a failure; report it instead of assuming success. |
| Corrupted image or wrong colours | Use the default `gta4.toml`, keep `banjo_deko3d_tiled_cache = false`, and report the exact build and log. |

## Removing the installation

Delete `sd:/switch/gta4nx/` after backing up anything you want to keep from
`game/` or saves. Save data location depends on your homebrew setup. Never
share a copy of the folder: it contains your game data and generated shader
cache.
