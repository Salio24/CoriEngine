# Stream bench

Measures how fast the engine streams textures, and what the stream does to the frame and to a (synthetic) simulated game work beside it. Linux only.

One launch of the program: a fixed GPU load, a frame that changes 4 MiB of its data and writes the changes into the GPU memory, a game-sim with 60 updates a second, and 13 streams of 300 textures (4K, BC3, LZ4). The first stream warms up, the others count. Between the streams nothing is loaded, those seconds are the comparison. Tracy records the launch, only its zones, and all times come from this recording.

## Setup

1. Build the engine with Tracy, `-DCMAKE_BUILD_TYPE=RelWithDebInfo -DCORI_ENABLE_TRACY_PROFILER=ON`.
2. Run `./BuildTracy.sh` in the top folder of the repository. It builds Tracy's profiler, capture and csvexport into `Tools`, the bench needs the last two.
3. Put `TestTextures.tar` into `Snowflake/assets/StreamTest/` and run `./run.sh unpack`. It makes the three texture sets, 10.7 GB. `./run.sh unpack z2-c128w32` only makes the one that nearly all presets use.
4. `sudo Tools/profiling-env.sh install` allows the render thread its real-time priority and `perf` the memory counters.

Then, before measuring, fix the GPU clocks, choose the performance power profile, close other programs.

## Run it

    ./run.sh list
    ./run.sh --pc laptop --build Snowflake/bin/cmake-build-profiling show

`show` is a suite, `list` names all suites and presets and says how long they take. Several suites, single presets or `all` work too. `--pc` chooses the settings that fit the PC: `PCS` in `presets.py` has my two, another one needs its own line there, see below. `--pc`, `--build`, `--output` and `--env` are remembered, so later `./run.sh holds` is enough.

- Every preset runs 4 times, in a new order each time. `--passes 1` is enough for a look.
- Don't touch the PC while it runs. Ctrl+C stops it, `./run.sh continue` goes on. If the build or a preset has changed since, it stops and says so, `--anyway` continues nevertheless.
- `--show` prints the settings and the steps of the presets and starts nothing.
- `--keep-traces` keeps Tracy's recording of every launch, `trace.tracy`, 45 MB each. Without it a recording is deleted once its numbers are read, only the first one of each preset stays, and the first three of `naive` and `finished`.
- `--env VK_DRIVER_FILES=...` gives the program a variable that this PC needs.

## PC presets

If you want to add another PC profile, copy a line in `PCS` that is closer to your PC and give it a name for `--pc`:

- **Graphics card:** with AMD take `desktop`. Its variable `RADV_EXPERIMENTAL` makes Mesa offer the queue that only copies. With NVIDIA take `laptop`.
- `gmc.TextueMemoryPoolTotalSizeMiB`: the memory for the textures. A stream needs 4800 MiB with 12 copies, and the program about 0.6 GB more. With less free memory take fewer `copies`, 400 MiB each.
- `burn.TargetFps`: the frame rate that the GPU load aims at. **The screen has to refresh faster than that**, or every frame waits for it and no launch counts. For a screen with 60 Hz write `"burn.TargetFps": "50"`.
- `helper_cpu`: a thread of the CPU where Tracy and the bench's own sampler run. `None` lets the system choose.

The `v3` presets also need resizable BAR and a driver with `VK_EXT_host_image_copy`. The `v1` presets run without them.

## What comes out

`Snowflake/userdata/stream_bench/results/<date>-<suite>/`:

| file | what |
|---|---|
| `summary.txt` | the tables, with an explanation of every column |
| `streams.csv` | one row per stream, everything that was measured |
| `system.txt`, `launches.txt` | the PC and the build, one line per launch |
| `runs/<pass>-<preset>/` | `run.json` (settings, variables, steps), `log.txt`, `streams.json`, `frames.json.gz` (every frame and update), `trace.tracy` |

A launch that went wrong is repeated once. If it fails again, it is named in the summary and left out of the tables.

## Folders

All of them come from the aliases in `Snowflake/bin/fsgame.json`, git ignores them:

| folder | what |
|---|---|
| `ASSET_DIR/StreamTest/sets/` | the texture sets |
| `USER_DATA/stream_bench/results/` | the results |
| `USER_DATA/stream_bench/run/` | settings and logs of the program while the bench runs it, so `cvars.json` in the userdata stays as it is |

## Texture sets

A set is a folder with 12 copies of 25 textures: `sets/z2-c128w32/TestTex_4k_00/textures/TestTex_00_Albedo.bc3.lz4.ctex` up to `TestTex_4k_11/textures/TestTex_24_Albedo.bc3.lz4.ctex`. They have to be real copies.

`./run.sh unpack` takes care of all that, and of the two btrfs settings below. For sets that you put there yourself, on btrfs with compression, run `chattr +C sets` before you fill the folder, because compressed files are read through the page cache. Also make sure to disable checksumming for more cleaner numbers, with checksumming kernel loads the read data into cache to calculate it's checksums.

The name of a set says how it was encoded: `z` is the λ of the encoder's RDO, `c` the size of a chunk in KiB, `w` the encoder's search window in KiB. Without `w` it is the encoder's own window, 128 bytes. All three are fixed in the files, no setting changes them. So a preset that compares one of them needs its own set:

| set | who needs it |
|---|---|
| `z2-c128w32` | all presets except these two |
| `z2-c64w32` | `v3-c64-ring6by4`: smaller chunks |
| `z2-c128` | `v1-wait-window`: the encoder's own small window. Beside `v1-wait` it shows what the 32 KiB window brings |

`./run.sh pack` makes the archive again, out of all sets that are in the folder or only the ones you name.

The materials and the json files are in `Snowflake/assets/StreamTest`. They find the textures through the link `set` there. The bench points it to the set of the current launch.

# Test textures

25 materials from [Poly Haven](https://polyhaven.com)

Encoded with [bc7enc_rdo](https://github.com/richgel999/bc7enc_rdo): `bc7enc -g -3 -L18 -z2 -zc32768`. `-z` is λ, `-zc` the search window in bytes. The sets without a `w` in their name were made without `-zc`, that is 128 bytes. Then cut into chunks, and every chunk is packed by itself with LZ4 HC, level 12 (LZ4 1.10.0).

| | material | | material | | material |
|---|---|---|---|---|---|
| 00 | red_brick | 09 | cobblestone_floor_04 | 18 | rock_pitted_mossy |
| 01 | coast_sand_rocks_02 | 10 | factory_wall | 19 | snow_02 |
| 02 | plywood | 11 | aerial_beach_01 | 20 | oak_veneer_01 |
| 03 | metal_plate | 12 | laminate_floor_02 | 21 | marble_01 |
| 04 | brown_leather | 13 | concrete_floor_02 | 22 | aerial_rocks_02 |
| 05 | concrete_floor_worn_001 | 14 | aerial_asphalt_01 | 23 | wood_table_001 |
| 06 | brown_mud_leaves_01 | 15 | asphalt_02 | 24 | wood_table_worn |
| 07 | interior_tiles | 16 | beige_wall_001 |  |  |
| 08 | bark_brown_02 | 17 | gravelly_sand |  |  |

## Names of the presets

`v1` is staging, `v3` is host image copy. `./run.sh list` explains every preset in one line. Three kinds of names need a word more:

- `ring3by2`: a texture may have up to 3 decoded chunks waiting for their copy (`gmc.DecodeAhead`), and a copy starts when at least 2 of them are ready (`gmc.MinHostCopyRequest`). The finished version uses 3 and 2.
- `c64`: this preset is meant for textures with chunks of 64 KiB and loads a set that has them. No setting chooses the size of a chunk, it is fixed in the texture file. `v3-c64-ring6by4` belongs beside `v3-wait`: 6 and 4 chunks of 64 KiB are as many KiB as 3 and 2 of 128, so only the size of the chunks differs. Without a `c` in the name the chunks have 128 KiB.
- `w8-r4`: 8 texture workers with 4 as the io_uring depth.

## Add a preset

In `presets.py`. A preset is `BASE` plus the settings it names, then its name goes into a suite. The bench checks names and values against `RendererSettings.hpp` before it starts, because the engine moves a value outside of a setting's range to the nearest end and says nothing.

Settings that start with `gmc.` or `rc.` are only read at the start of the program. So the number of reads per worker needs one launch for each value, while waiting for the game (`gms.`) can change between two streams of a launch.
