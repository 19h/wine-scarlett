# Offline Vulkan scene replay

The replay runner consumes a trimmed GFXReconstruct trace and stores the full
presentation from each recorded frame. It can replace Wine's captured SPIR-V
with output from a rebuilt offline Wine shader compiler. The trace contains the
Vulkan work that Wine submitted, so testing changes to uploads, descriptors,
or command recording requires capturing those changes through Wine.

The capture and replay tools were exercised with GFXReconstruct
`4401228c791b11fb7ea15b93795cbd1e938307c0` on native Wayland. Apply
`gfxreconstruct-trim.diff` to that revision before building the Vulkan layer.
It lets the layer take a trim snapshot while a concurrent Vulkan wait is
pending. It also copies mapped memory into system RAM before passing it to
the compressor, which reduces repeated reads from uncached GPU memory.
Build the Vulkan layer, its JSON manifest, and the `gfxrecon-replay`, `gfxrecon-info`,
`gfxrecon-extract`, and `gfxrecon-convert` targets. The runner uses Python
3.11 or later, ImageMagick for live screenshot comparison, and SPIRV-Tools
for replacement validation. Keep traces, screenshots, and shader corpora in
the private runtime workspace.

## Capture

Compile the optional file trigger in the private workspace.

```sh
cc -std=c11 -O2 -Wall -Wextra -Werror -fPIC -shared \
    tools/xs-replay/trigger.c -ldl -pthread -o "$scene/trigger.so"
```

Set these variables for the title process. Create the request file once the
desired shot is visible. The trigger consumes it, and GFXReconstruct starts
at the next presentation boundary. Use `gfxrecon-info` to check the original
frame numbers and verify the number of captured presents. The trace writer
appends `_trim_trigger` to the file name. Keep the loaded layer file at a
stable path for the entire capture. The trigger must resolve the loaded copy.

```sh
VK_LAYER_PATH="$gfxrecon_build/layer"
VK_INSTANCE_LAYERS=VK_LAYER_LUNARG_gfxreconstruct
GFXRECON_MEMORY_TRACKING_MODE=unassisted
GFXRECON_CAPTURE_TRIGGER=F10
GFXRECON_CAPTURE_TRIGGER_FRAMES=2
GFXRECON_CAPTURE_COMPRESSION_TYPE=ZSTD
GFXRECON_CAPTURE_FILE_TIMESTAMP=0
GFXRECON_CAPTURE_FILE="$scene/wine.gfxr"
XS_REPLAY_CAPTURE_REQUEST="$scene/wine.request"
XS_REPLAY_CAPTURE_LAYER="$gfxrecon_build/layer/libVkLayer_gfxreconstruct.so"
LD_PRELOAD="$scene/trigger.so"
```

For a known interval, use `GFXRECON_CAPTURE_FRAMES` with the original 1-based
frame numbers. In the cube fixture, the Mesa screenshot layer numbered the
same presents from zero. Keep the two matching live screenshots for comparison.
For unassisted memory tracking, keep enough space for a full copy of mapped
GPU memory at each submit.

## Inspect a trim snapshot

GFXReconstruct saves initialized Vulkan images at the trim boundary. If the
recorder stops before presenting, those images can still supply an offline
reference for the frame. The tool below makes a contact sheet from the
snapshot. Pass `--ids` with image handles from the sheet to save the raw
mip-zero bytes and PNG previews for those images.

```sh
python3 tools/xs-replay/snapshot-images.py "$trace" \
    "$gfxrecon_build/tools/convert/gfxrecon-convert" "$scene/snapshot"
```

Snapshot inspection uses NumPy, Pillow and the `zstd` CLI. Color and depth
previews are for inspection. Use the raw attachments for numeric comparisons.
For `VK_FORMAT_D32_SFLOAT_S8_UINT`, the raw output contains the depth aspect.

## Replay and substitute modules

Put `scene.json` in the same private directory as the captured files.
The frame range passed to replay starts at 1 for a trimmed two-frame trace.

```json
{
  "version": 1,
  "captures": {
    "wine": {
      "trace": "wine_trim_trigger.gfxr",
      "frames": "1-2",
      "presents": 2,
      "live": ["wine-live-first.png", "wine-live-second.png"]
    }
  }
}
```

Add a `victory` entry for the reference trace and its matching live screenshots.
An optional `resources` field points to a GFXReconstruct resource dump JSON file.
Use block indices from `gfxrecon-convert` to select the commands that produced
the resources for comparison.

```sh
python3 tools/xs-replay/xs-replay.py "$scene" --baseline wine \
    --replayer "$gfxrecon_build/tools/replay/gfxrecon-replay" \
    --output "$scene/replay-01"
```

The output includes PNGs, a replay log, and `presents.json` with checksums and
pixel comparison results. Repeat baseline replays into fresh directories
before comparing shader changes. Each baseline must agree with the live
screenshots when supplied.

```sh
gfxrecon-extract --dir "$scene/wine-modules" "$scene/wine_trim_trigger.gfxr"
python3 tools/xs-replay/map_modules.py "$scene" --extracted "$scene/wine-modules" \
    --corpus "$captured_corpus" --cache "$baseline_wine_spirv"
```

Merge the printed `modules` and `corpus` fields into the Wine capture entry.
The mapper pairs modules by exact host shader bytes and saves the measured
coverage in `module-coverage.json`. Include only unique matches. It copies
the corresponding compiler inputs into the scene directory.

To recompile and substitute a module, add `--wine-build`, `--shaderc`,
`--prefix`, and `--shader sh123` to the replay command. Use an initialized
compiler prefix. Repeat `--shader` for several handles, or omit it to rebuild
all mapped modules. The runner checks each changed module's SPIR-V and shader
interface before substituting it.
