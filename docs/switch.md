# Nintendo Switch (experimental)

A homebrew NRO for a Switch running Atmosphère, built from the same recompiled game code as the PC port.
**No game files are included**: copy the files of your own package to the SD card.

## On the console

| Path on the SD card | What it holds |
| --- | --- |
| `/switch/tmnt/tmnt.nro` | The program (start it from hbmenu, with full RAM: hold R while you open a game) |
| `/switch/tmnt/game/` | Your package's files: `default.xex`, `TMNT_r.xex`, `Data/`, ... (the same files as the PC `game` folder) |
| `/switch/tmnt/settings.txt` | Your settings; the game writes it when the settings menu closes |
| `/switch/tmnt/tmnt_log_<build id>.txt` | The log of a build (`<version>-<build time>`); each start adds to it, up to 4 MB. Send it with a bug report |

The compiled shaders are inside the NRO. The full game runs without an unlock file.

### Controls and settings

In the game the buttons have the places of the Xbox 360 pad: the bottom button (B) is the 360's A, the right one (A) is its B,
the left one (Y) is its X, the top one (X) is its Y. In menus **A** confirms and **B** cancels. The button pictures in the game
are the Xbox ones. Rumble works.

**L3 + R3** opens and closes the settings menu:

| Item | Values |
| --- | --- |
| FRAME RATE | 30 (default) or 60, see below |
| RESOLUTION * | 720P (default) or 540P |
| RUMBLE | on (default) or off |
| VOLUME | 0 to 100 |
| FPS COUNTER | on (default) or off |
| SKIP INTRO * | off (default) or on |
| LANGUAGE * | en, fr, de, it, es, pt-BR |
| EXIT GAME | back to hbmenu |

Items with * work after a restart.
The game hooks of the PC build are in, except online play: the FIRE menu has no Xbox Live entries.

### Frame rate and speed

The game measures real time, so it runs at its normal speed at any frame rate. **30** shows one frame per 33.3 ms and holds it.
**60** shows every frame the console can make. Build 0.177 held 60 in our test of the first level; heavier scenes can drop below.
The counter shows the fps, the share of the mode's frame rate that is reached, and the CPU and GPU times.
The log has the same as `[speed]` (per 300 level frames) and `[nx] dk time/s` lines.

Empty files in `/switch/tmnt/` for a measurement run (delete them afterwards, the first two slow the game):

| File | Effect |
| --- | --- |
| `dk_trail` | `dk_gpu_times_<n>.txt`: the GPU time of each step of the first level frames |
| `prof` | memory test at the start, thread, wait and phase times in the log, call stacks in `tmnt_stacks_<build id>.bin` (`tools/stacks.py` reads them with the ELF of the same build) |
| `dk_no_color_comp` | colour targets without hardware compression, for an A/B |

### GPU fault capture

Create an empty `/switch/tmnt/dk_gpu_checkpoints` file on the SD card and restart the game.
Save any previous `dk_gpu_fault_<n>.txt` and `dk_gpu_pending.txt` before testing.
Reproduce the fault, then collect the new reports and the newest `tmnt_log_<build id>.txt` from the same folder.
The report shows the last completed checkpoint and the next checkpoint in the command list.
If the fence stays busy for 120 skipped frames, `dk_gpu_pending.txt` records a snapshot while the GPU may still be running.
With the marker present, the renderer ignores the `dk_skip` shader list.
The extra GPU barriers can change when the fault occurs. Remove the marker to return to normal timing.

## Building

The build runs in WSL or Linux with devkitPro (devkitA64, libnx, deko3d, uam) and a mesa-switch NVK build.

1. ReXGlue v0.10.0 at the commit in `patches/rexglue-sdk/baseline.env`, with every common and `.linux` patch of
   `patches/rexglue-sdk` applied and committed (the build resets the SDK to that commit when its edits change).
   Build the host CLI from it (`cmake --preset linux-amd64`, target `rexglue`, clang 20).
2. Your package's files in `$TMNT_ROOT/src/game/extracted`.
3. `switch/build.sh` copies the checkout to `$TMNT_ROOT/src`, applies `switch/sdk-edits.py` and
   `switch/sdk-edits-tmnt.py` to the SDK, runs codegen and builds `tmnt.nro` plus `stage/` (the NRO, the
   shaders as DKSH). The hbmenu icon is made from your `banner.png` and `title_icon.png` (kept outside git).
   `TMNT_LTO=ON switch/build.sh` builds with link-time optimisation into `out/build/switch-lto` (opt-in, not timed yet).
4. `TMNT_FTP=<ip>:<port> switch/deploy.sh push` copies the NRO to the console over FTP, reads it back, checks its SHA-1 and
   deletes older `tmnt-<version>` entries from `/switch`.

## How it is put together

| Part | Files |
| --- | --- |
| CMake | `CMakeLists.txt` hands a Switch build to `switch/switch.cmake` and returns; the PC targets are untouched |
| Entry | `switch/tmnt_nx_main.cpp`: the plain ReXApp with the game hooks, without the launcher, online play and overlays |
| Host layer | `switch/host/`: memory, fibers, exceptions, threads, window, input with rumble, the settings menu |
| SDK edits | `switch/sdk-edits.py` (Horizon support), `switch/sdk-edits-tmnt.py` (GCC fixes for this repo's patches) |
| Renderer | `src/gpu/deko3d_backend.cpp` (deko3d), `src/gpu/trace_backend.cpp` (shader dumps), `tools/xenos2glsl.py` |
| TMNT_r.xex | linked into the executable (Horizon has no `dlopen`), its function table from `tools/dlc_modules.py tables` |

The host layer, the SDK edits and the renderer come from the Castlevania: Harmony of Despair Switch port at the
commit in `switch/CVHD_COMMIT`.
