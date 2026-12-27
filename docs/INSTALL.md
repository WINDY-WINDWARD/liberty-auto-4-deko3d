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

## Optional: Home Menu forwarder (NSP)

A forwarder NSP adds a `Liberty Auto 4` icon to the HOME Menu. It does not
contain the NRO or game data. It only launches the existing file at:

```text
sdmc:/switch/gta4nx/gta4nx.nro
```

Keep the NRO at that exact path. When you update `gta4nx.nro`, the installed
forwarder uses the new file without rebuilding the NSP. The forwarder also
needs `gta4.toml` beside the NRO, as in the normal installation.

Use your own 256x256 icon that you have the right to use. Do not use Rockstar
artwork or other game assets in a shared forwarder NSP. Never commit an NSP to
this repository.

### Option 1: Generate on the console (recommended)

The on-console tool needs no `prod.keys` file and can install the NSP directly.

1. Download `switch-nsp-forwarder.nro` version 0.0.8 or newer from
   [TooTallNate/switch-nsp-forwarder releases](https://github.com/TooTallNate/switch-nsp-forwarder/releases).
2. Copy it to `sd:/switch/switch-nsp-forwarder.nro`.
3. Open the Homebrew Menu in full-memory mode. On Atmosphère, hold `R` while
   starting an installed game from the HOME Menu to redirect to the Homebrew
   Menu. Do not start the generator from the Album applet.
4. Run `switch-nsp-forwarder.nro`.
5. Select `sdmc:/switch/gta4nx/gta4nx.nro` from the app list or file picker.
6. Set:
   - **Title:** `Liberty Auto 4`
   - **Author / Publisher:** `WINDY-WINDWARD`
   - **Version:** `0.1.0`
   - **Icon:** the default or your own 256x256 image
7. Choose **Generate**. Version 0.0.5 and newer can install the NSP directly
   from the success page. Select **Install**.
8. Return to the HOME Menu and start the new **Liberty Auto 4** icon.

If you use an older version, copy the generated `.nsp` to the SD card and
install it with a title manager that accepts unsigned homebrew NSPs. After
launch, pressing `+` in a forwarded NRO returns to the HOME Menu in version
0.0.8 and newer.

### Option 2: Generate in a desktop browser

The web generator runs in the browser and requires your own console
`prod.keys` file. Do not share or commit that file.

1. Open [nsp-forwarder.n8.io](https://nsp-forwarder.n8.io/).
2. Keep the **NRO Forwarder** tab selected.
3. Click **Click to select NRO or image file** and select your built
   `dist/gta4nx.nro` (or a 256x256 icon image).
4. Enter these values:
   - **App Title:** `Liberty Auto 4`
   - **Publisher:** `WINDY-WINDWARD`
   - **NRO Path:** `/switch/gta4nx/gta4nx.nro`
   - **Prod Keys:** your own `prod.keys` file
5. Open **Advanced Mode** to set **Version** to `0.1.0` and confirm the
   **Title ID** is 16 hexadecimal digits and not all zeros. Click **Random**
   if it is empty or zero. Do not reuse a Title ID from a retail game.
6. Click **Generate NSP**. The browser downloads
   `Liberty Auto 4 [title-id].nsp`.
7. Copy the `.nsp` to your SD card. Install it with a title manager that
   accepts unsigned homebrew NSPs.
8. Return to the HOME Menu and start the new **Liberty Auto 4** icon.

If the icon does not appear or the launch fails, confirm that
`sd:/switch/gta4nx/gta4nx.nro` exists with that exact spelling and case.

## Optional: Frame generation (LSFG-Deko3D)

The Renut/deko3d path can interpolate one extra frame with LSFG. This is
optional and is off in the default config (`deko3d_lsfg_mode = 0`). It is not
an upscaler. It does not raise the 1280x720 render resolution.

The game needs a shader cache prepared from your own purchased copy of
Lossless Scaling. This repository contains neither the DLL nor the cache. The
preparer accepts Lossless Scaling 3.2.2 and older DLLs (SPIR-V) and 3.3 and
newer DLLs (DXBC, translated on the PC to the LSFG 3.1 shader network; the
LSFG 4.0 model is not used). The conversion runs on the host PC, not on the
console.

1. On the PC, run:

   ```bash
   bash scripts/prepare_lsfg.sh
   ```

   If your `Lossless.dll` is not in the default WSL Steam path, pass
   `--dll "/mnt/c/path/to/Lossless.dll"`. The script builds the host tool on
   first use and writes `dist/lsfg/Cache/Deko3D/Performance` and
   `dist/lsfg/Cache/Deko3D/Quality`.
2. Copy `dist/lsfg/Cache/Deko3D` to `sdmc:/config/lsfg/Cache/Deko3D` on the SD
   card. The final files are
   `sdmc:/config/lsfg/Cache/Deko3D/Performance/manifest.bin` and `*.dksh`.
3. Add these lines to `gta4.toml`:

   ```toml
   deko3d_lsfg_mode = 1            # 30 -> 60 (2 = 25 -> 50, 3 = 20 -> 40)
   deko3d_lsfg_performance = true  # true: Performance cache; false: Quality
   deko3d_lsfg_flow = 4            # keep the value used by the preparer
   deko3d_lsfg_max_height = 720
   ```

   Keep `gta4_frame_limit = 30`. Restart the game after you change these keys.
4. If you change `deko3d_lsfg_flow`, regenerate the cache with the same
   `--flow` value. Keep `deko3d_lsfg_performance` matched to the cache folder.

If the cache is missing or does not match the config (for example, the
Performance/Quality choice or flow value), the game logs a warning and keeps
real frames. You can also put the cache under
`sdmc:/switch/gta4nx/lsfg/Cache/Deko3D` or change the root with
`deko3d_lsfg_folder`.

Frame generation adds input latency and can show motion artifacts. At stock
clocks, start with the Performance cache. Never commit `Lossless.dll` or the
prepared cache to this repository.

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
